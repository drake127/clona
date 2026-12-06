#include "../iso_gain_map.h"
#include "codec_base.h"

#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/encode.h>
#include <jxl/encode_cxx.h>
#include <jxl/thread_parallel_runner.h>
#include <jxl/thread_parallel_runner_cxx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

/// Shared helper to accumulate a JXL container box while decoding or probing.
struct JhgmBoxReader
{
	std::vector<uint8_t> data;
	std::vector<uint8_t> chunk;
	bool active = false;

	void flush(JxlDecoder * dec)
	{
		if (!active)
			return;
		const size_t rem = JxlDecoderReleaseBoxBuffer(dec);
		if (rem <= chunk.size())
		{
			data.insert(data.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(chunk.size() - rem));
		}
		active = false;
	}

	void onBoxStart(JxlDecoder * dec)
	{
		flush(dec);
		JxlBoxType type{};
		if (JxlDecoderGetBoxType(dec, type, JXL_TRUE) == JXL_DEC_SUCCESS && std::memcmp(type, "jhgm", 4) == 0)
		{
			active = true;
			chunk.resize(65536);
			JxlDecoderSetBoxBuffer(dec, chunk.data(), chunk.size());
		}
	}

	void onNeedMoreOutput(JxlDecoder * dec)
	{
		if (!active)
			return;
		flush(dec);
		active = true;
		chunk.resize(65536);
		JxlDecoderSetBoxBuffer(dec, chunk.data(), chunk.size());
	}
};

std::expected<std::vector<uint8_t>, std::string> drainEncoder(JxlEncoder * enc)
{
	std::vector<uint8_t> out;
	std::vector<uint8_t> chunk(65536);
	for (;;)
	{
		uint8_t * nextOut = chunk.data();
		size_t availOut = chunk.size();
		const JxlEncoderStatus st = JxlEncoderProcessOutput(enc, &nextOut, &availOut);
		const size_t written = static_cast<size_t>(nextOut - chunk.data());
		if (written > 0)
			out.insert(out.end(), chunk.data(), chunk.data() + written);
		if (st == JXL_ENC_SUCCESS)
			break;
		if (st != JXL_ENC_NEED_MORE_OUTPUT)
			return std::unexpected("libjxl encoding error.");
	}
	return out;
}

/// @p enc as a parametric description, if it is one Clona can display that way.
std::optional<ParametricColor> parametricColor(const JxlColorEncoding & enc)
{
	if (enc.color_space != JXL_COLOR_SPACE_RGB && enc.color_space != JXL_COLOR_SPACE_GRAY)
		return std::nullopt;
	ParametricColor color;
	// Gray is the same with any primaries of its white point.
	const bool rgb = (enc.color_space == JXL_COLOR_SPACE_RGB);
	if (enc.white_point == JXL_WHITE_POINT_D65 && (!rgb || enc.primaries == JXL_PRIMARIES_SRGB))
		color.primaries = ColorPrimaries::Bt709;
	else if (enc.white_point == JXL_WHITE_POINT_D65 && enc.primaries == JXL_PRIMARIES_2100)
		color.primaries = ColorPrimaries::Bt2020;
	else if (enc.white_point == JXL_WHITE_POINT_D65 && enc.primaries == JXL_PRIMARIES_P3)
		color.primaries = ColorPrimaries::DisplayP3;
	else if (enc.white_point == JXL_WHITE_POINT_DCI && enc.primaries == JXL_PRIMARIES_P3)
		color.primaries = ColorPrimaries::Dci;
	else
		return std::nullopt;

	switch (enc.transfer_function)
	{
	case JXL_TRANSFER_FUNCTION_709:
		color.transfer = TransferFunction::Bt709;
		break;
	case JXL_TRANSFER_FUNCTION_LINEAR:
		color.transfer = TransferFunction::Linear;
		break;
	case JXL_TRANSFER_FUNCTION_SRGB:
		color.transfer = TransferFunction::Srgb;
		break;
	case JXL_TRANSFER_FUNCTION_PQ:
		color.transfer = TransferFunction::Pq;
		break;
	case JXL_TRANSFER_FUNCTION_HLG:
		color.transfer = TransferFunction::Hlg;
		break;
	case JXL_TRANSFER_FUNCTION_GAMMA:
		// JxlColorEncoding::gamma is the encoding exponent, e.g. 1/2.2.
		if (std::abs(enc.gamma - 1.0 / 2.2) < 1e-4)
			color.transfer = TransferFunction::Gamma22;
		else if (std::abs(enc.gamma - 1.0 / 2.8) < 1e-4)
			color.transfer = TransferFunction::Gamma28;
		else
			return std::nullopt;
		break;
	default:
		return std::nullopt;
	}
	return color;
}

std::expected<ImageDocument, std::string> decodeJxlBytes(std::span<const uint8_t> bytes, int maxDimension,
                                                         bool decodeGainMap, bool asGray = false)
{
	auto dec = JxlDecoderMake(nullptr);
	if (!dec)
		return std::unexpected("Failed to create JxlDecoder.");

	const size_t jxlThreads =
	    (maxDimension > 0)
	        ? 1u
	        : std::min<size_t>(4u, std::max<size_t>(1u, JxlThreadParallelRunnerDefaultNumWorkerThreads()));
	auto runner = JxlThreadParallelRunnerMake(nullptr, jxlThreads);
	if (JxlDecoderSetParallelRunner(dec.get(), JxlThreadParallelRunner, runner.get()) != JXL_DEC_SUCCESS)
	{
		return std::unexpected("Failed to set JxlDecoder parallel runner.");
	}

	int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE;
	if (decodeGainMap)
	{
		events |= JXL_DEC_BOX;
		JxlDecoderSetDecompressBoxes(dec.get(), JXL_TRUE);
	}
	if (JxlDecoderSubscribeEvents(dec.get(), events) != JXL_DEC_SUCCESS)
	{
		return std::unexpected("JxlDecoderSubscribeEvents failed.");
	}
	// Keep the stored pixels; the orientation from the codestream header is reported as geometry.
	// (An Exif orientation in a JPEG XL file is ignored by design: the codestream is authoritative.)
	if (JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE) != JXL_DEC_SUCCESS)
	{
		return std::unexpected("JxlDecoderSetKeepOrientation failed.");
	}

	JxlDecoderSetInput(dec.get(), bytes.data(), bytes.size());
	JxlDecoderCloseInput(dec.get());

	ImageDocument doc;
	JxlBasicInfo info{};
	bool haveInfo = false;
	JhgmBoxReader jhgm;

	for (;;)
	{
		const JxlDecoderStatus status = JxlDecoderProcessInput(dec.get());
		if (status == JXL_DEC_ERROR)
			return std::unexpected("libjxl decoding error.");
		if (status == JXL_DEC_NEED_MORE_INPUT)
			return std::unexpected("Truncated JPEG XL input.");
		if (status == JXL_DEC_BASIC_INFO)
		{
			if (JxlDecoderGetBasicInfo(dec.get(), &info) != JXL_DEC_SUCCESS)
			{
				return std::unexpected("JxlDecoderGetBasicInfo failed.");
			}
			haveInfo = true;
			doc.geometry.orientation =
			    orientationFromExif(static_cast<int>(info.orientation)).value_or(Orientation::Normal);
		}
		else if (status == JXL_DEC_COLOR_ENCODING)
		{
			// The encoded description is exact; the ICC profile libjxl synthesizes from it tone-maps HDR to SDR and
			// clips linear values above 1.0. Only an image without one has its color in an ICC profile alone.
			JxlColorEncoding enc{};
			const bool encoded =
			    JxlDecoderGetColorAsEncodedProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, &enc) == JXL_DEC_SUCCESS;
			if (const std::optional<ParametricColor> parametric = encoded ? parametricColor(enc) : std::nullopt)
			{
				ParametricColor color = *parametric;
				// For PQ the bound on the brightest pixel; what it means for linear values is not defined.
				if (color.transfer == TransferFunction::Pq)
					color.hdr.maxCllNits = info.intensity_target;
				doc.color = color;
			}
			else
			{
				size_t iccSize = 0;
				std::vector<uint8_t> icc;
				if (JxlDecoderGetICCProfileSize(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, &iccSize) ==
				        JXL_DEC_SUCCESS &&
				    iccSize > 0)
				{
					icc.resize(iccSize);
					if (JxlDecoderGetColorAsICCProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, icc.data(), iccSize) !=
					    JXL_DEC_SUCCESS)
					{
						icc.clear();
					}
				}
				if (!icc.empty())
					doc.color = IccProfile{std::move(icc)};
				const bool hdr = encoded && (enc.transfer_function == JXL_TRANSFER_FUNCTION_PQ ||
				                             enc.transfer_function == JXL_TRANSFER_FUNCTION_HLG);
				if (hdr)
					doc.ignored.push_back("HDR range of the color encoding (shown as SDR through its ICC profile)");
			}
		}
		else if (status == JXL_DEC_BOX)
		{
			jhgm.onBoxStart(dec.get());
		}
		else if (status == JXL_DEC_BOX_NEED_MORE_OUTPUT)
		{
			jhgm.onNeedMoreOutput(dec.get());
		}
		else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
		{
			if (!haveInfo)
				return std::unexpected("JXL image frame before basic info.");
			const bool hasAlpha = (info.alpha_bits > 0);
			PixelFormat dstFmt = PixelFormat::Rgba8;
			JxlPixelFormat jxlFmt{};
			jxlFmt.endianness = JXL_NATIVE_ENDIAN;
			jxlFmt.align = 0;

			if (asGray && info.num_color_channels == 1)
			{
				dstFmt = PixelFormat::Gray8;
				jxlFmt.num_channels = 1;
				jxlFmt.data_type = JXL_TYPE_UINT8;
			}
			else if (info.exponent_bits_per_sample > 0)
			{
				dstFmt = PixelFormat::Rgba16F;
				jxlFmt.num_channels = 4;
				jxlFmt.data_type = JXL_TYPE_FLOAT16;
			}
			else if (info.bits_per_sample > 8)
			{
				dstFmt = PixelFormat::Rgba16;
				jxlFmt.num_channels = 4;
				jxlFmt.data_type = JXL_TYPE_UINT16;
			}
			else
			{
				dstFmt = PixelFormat::Rgba8;
				jxlFmt.num_channels = 4;
				jxlFmt.data_type = JXL_TYPE_UINT8;
			}

			doc.primary.allocate(static_cast<int>(info.xsize), static_cast<int>(info.ysize), dstFmt, hasAlpha);
			if (JxlDecoderSetImageOutBuffer(dec.get(), &jxlFmt, doc.primary.rawData(), doc.primary.sizeInBytes()) !=
			    JXL_DEC_SUCCESS)
			{
				return std::unexpected("JxlDecoderSetImageOutBuffer failed.");
			}
		}
		else if (status == JXL_DEC_SUCCESS)
		{
			jhgm.flush(dec.get());
			break;
		}
	}

	if (doc.primary.isEmpty())
		return std::unexpected("JXL contained no image frame.");
	FormatCodec::recordUnknownHdrPeak(doc);

	if (decodeGainMap && !jhgm.data.empty())
	{
		if (auto parsed = parseJhgmBox(jhgm.data))
		{
			if (auto params = parseIso214961(parsed->isoMetadata))
			{
				if (auto gmDoc = decodeJxlBytes(parsed->gainMapCodestream, 0, false, !params->isMultichannel))
				{
					// A gain map without an orientation of its own is stored like the primary image.
					const Orientation gmOrient = gmDoc->geometry.orientation;
					if (gmOrient != Orientation::Normal && gmOrient != doc.geometry.orientation)
					{
						doc.ignored.push_back("gain map stored in another orientation than the image");
					}
					else
					{
						doc.gainMap = GainMapData{*params, std::move(gmDoc->primary), {}};
					}
				}
			}
		}
	}

	if (maxDimension > 0)
		doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
	return doc;
}

std::expected<std::vector<uint8_t>, std::string> encodeJxlGainMapCodestream(const ImageBuffer & gmImg)
{
	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		return std::unexpected("Failed to create JxlEncoder for gain map.");

	const bool isGray = (gmImg.format == PixelFormat::Gray8);
	const ImageBuffer src = isGray ? gmImg : gmImg.convertToRgba8();

	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(src.width);
	info.ysize = static_cast<uint32_t>(src.height);
	info.bits_per_sample = 8;
	info.num_color_channels = isGray ? 1 : 3;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
	{
		return std::unexpected("JxlEncoderSetBasicInfo (gain map) failed.");
	}

	JxlColorEncoding colorEnc{};
	JxlColorEncodingSetToSRGB(&colorEnc, isGray ? JXL_TRUE : JXL_FALSE);
	colorEnc.transfer_function = JXL_TRANSFER_FUNCTION_LINEAR;
	if (JxlEncoderSetColorEncoding(enc.get(), &colorEnc) != JXL_ENC_SUCCESS)
	{
		return std::unexpected("JxlEncoderSetColorEncoding (gain map) failed.");
	}

	JxlPixelFormat pixFmt{isGray ? 1u : 3u, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
	std::vector<uint8_t> rgbBuf;
	const void * ptr = src.rawData();
	size_t sz = src.sizeInBytes();
	if (!isGray)
	{
		rgbBuf = FormatCodec::stripAlphaToRgb8(src);
		ptr = rgbBuf.data();
		sz = rgbBuf.size();
	}

	JxlEncoderFrameSettings * fs = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
	JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 7);
	JxlEncoderSetFrameLossless(fs, JXL_TRUE);
	if (JxlEncoderAddImageFrame(fs, &pixFmt, ptr, sz) != JXL_ENC_SUCCESS)
	{
		return std::unexpected("JxlEncoderAddImageFrame (gain map) failed.");
	}
	JxlEncoderCloseInput(enc.get());
	return drainEncoder(enc.get());
}

class JxlCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }
	bool preservesGainMap() const noexcept override { return true; }
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/) const override
	{
		auto dec = JxlDecoderMake(nullptr);
		if (!dec)
			return std::unexpected("Failed to create JxlDecoder.");
		JxlDecoderSetDecompressBoxes(dec.get(), JXL_TRUE);
		if (JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_BOX) != JXL_DEC_SUCCESS)
		{
			return std::unexpected("JxlDecoderSubscribeEvents failed.");
		}
		JxlDecoderSetInput(dec.get(), bytes.data(), bytes.size());
		JxlDecoderCloseInput(dec.get());

		ImageProbeInfo out;
		out.formatName = "JPEG XL";
		JhgmBoxReader jhgm;

		for (;;)
		{
			const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
			if (st == JXL_DEC_BASIC_INFO)
			{
				JxlBasicInfo info{};
				if (JxlDecoderGetBasicInfo(dec.get(), &info) == JXL_DEC_SUCCESS)
				{
					out.width = static_cast<int>(info.xsize);
					out.height = static_cast<int>(info.ysize);
				}
			}
			else if (st == JXL_DEC_BOX)
			{
				jhgm.onBoxStart(dec.get());
			}
			else if (st == JXL_DEC_BOX_NEED_MORE_OUTPUT)
			{
				jhgm.onNeedMoreOutput(dec.get());
			}
			else if (st == JXL_DEC_SUCCESS || st == JXL_DEC_ERROR || st == JXL_DEC_NEED_MORE_INPUT)
			{
				jhgm.flush(dec.get());
				break;
			}
		}

		if (out.width <= 0 || out.height <= 0)
		{
			return std::unexpected("Invalid or truncated JPEG XL header.");
		}
		if (!jhgm.data.empty())
		{
			if (auto parsed = parseJhgmBox(jhgm.data))
				out.gainMap = parseIso214961(parsed->isoMetadata);
		}
		return out;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/, int maxDimension,
	                                                 bool decodeGainMap) const override
	{
		return decodeJxlBytes(bytes, maxDimension, decodeGainMap, false);
	}

	std::expected<void, std::string> encode(const std::filesystem::path & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		auto enc = JxlEncoderMake(nullptr);
		if (!enc)
			return std::unexpected("Failed to create libjxl encoder.");

		auto runner = JxlThreadParallelRunnerMake(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());
		if (JxlEncoderSetParallelRunner(enc.get(), JxlThreadParallelRunner, runner.get()) != JXL_ENC_SUCCESS)
		{
			return std::unexpected("Failed to set libjxl parallel runner.");
		}

		const std::vector<uint8_t> exifBlob = meta.encodeExifBlob();
		const std::vector<uint8_t> xmpBlob = meta.encodeXmpBlob();
		const bool needBoxes = doc.gainMap.has_value() || !exifBlob.empty() || !xmpBlob.empty();
		if (needBoxes && (JxlEncoderUseContainer(enc.get(), JXL_TRUE) != JXL_ENC_SUCCESS ||
		                  JxlEncoderUseBoxes(enc.get()) != JXL_ENC_SUCCESS))
		{
			return std::unexpected("Failed to enable JXL container boxes.");
		}

		const bool useAlpha = doc.primary.hasAlpha;
		const bool lossless = settings.jxlLossless;
		// Quality 100 maps to distance 0 in libjxl, which requires the original profile just like lossless mode.
		const bool distanceZero = lossless || settings.jxlQuality >= 100;

		JxlBasicInfo basicInfo{};
		JxlEncoderInitBasicInfo(&basicInfo);
		basicInfo.xsize = static_cast<uint32_t>(doc.primary.width);
		basicInfo.ysize = static_cast<uint32_t>(doc.primary.height);
		basicInfo.orientation = static_cast<JxlOrientation>(doc.geometry.orientation);
		basicInfo.num_color_channels = 3;
		basicInfo.num_extra_channels = useAlpha ? 1 : 0;
		basicInfo.uses_original_profile = distanceZero ? JXL_TRUE : JXL_FALSE;

		JxlPixelFormat pixFmt{useAlpha ? 4u : 3u, JXL_TYPE_FLOAT16, JXL_NATIVE_ENDIAN, 0};
		std::vector<uint8_t> tightBuf;
		ImageBuffer converted;

		if (lossless && (doc.primary.format == PixelFormat::Rgba8 || doc.primary.format == PixelFormat::Gray8))
		{
			converted = doc.primary.convertToRgba8();
			basicInfo.bits_per_sample = 8;
			basicInfo.alpha_bits = useAlpha ? 8 : 0;
			pixFmt.data_type = JXL_TYPE_UINT8;
			if (!useAlpha)
				tightBuf = stripAlphaToRgb8(converted);
		}
		else if (lossless)
		{
			converted = doc.primary.convertToRgba16();
			basicInfo.bits_per_sample = 16;
			basicInfo.alpha_bits = useAlpha ? 16 : 0;
			pixFmt.data_type = JXL_TYPE_UINT16;
			if (!useAlpha)
				tightBuf = stripAlphaToRgb16(converted);
		}
		else
		{
			converted = doc.primary.convertToRgba16F();
			basicInfo.bits_per_sample = 16;
			basicInfo.exponent_bits_per_sample = 5;
			basicInfo.alpha_bits = useAlpha ? 16 : 0;
			basicInfo.alpha_exponent_bits = useAlpha ? 5 : 0;
			pixFmt.data_type = JXL_TYPE_FLOAT16;
			if (!useAlpha)
				tightBuf = stripAlphaToRgb16(converted);
		}
		const void * pixelPtr = useAlpha ? converted.rawData() : tightBuf.data();
		const size_t pixelBytes = useAlpha ? converted.sizeInBytes() : tightBuf.size();

		if (JxlEncoderSetBasicInfo(enc.get(), &basicInfo) != JXL_ENC_SUCCESS)
		{
			return std::unexpected("JxlEncoderSetBasicInfo failed.");
		}

		if (const std::span<const uint8_t> icc = iccBytes(doc.color); !settings.stripIcc && !icc.empty())
		{
			if (JxlEncoderSetICCProfile(enc.get(), icc.data(), icc.size()) != JXL_ENC_SUCCESS)
			{
				return std::unexpected("JxlEncoderSetICCProfile failed.");
			}
		}
		else
		{
			JxlColorEncoding colorEnc{};
			JxlColorEncodingSetToSRGB(&colorEnc, JXL_FALSE);
			if (const auto * parametric = std::get_if<ParametricColor>(&doc.color))
			{
				switch (parametric->primaries)
				{
				case ColorPrimaries::Bt709:
					break;
				case ColorPrimaries::DisplayP3:
					colorEnc.primaries = JXL_PRIMARIES_P3;
					break;
				case ColorPrimaries::Bt2020:
					colorEnc.primaries = JXL_PRIMARIES_2100;
					break;
				default:
					return std::unexpected("The JPEG XL encoder does not support the color primaries.");
				}
				switch (parametric->transfer)
				{
				case TransferFunction::Srgb:
					break;
				case TransferFunction::Linear:
					colorEnc.transfer_function = JXL_TRANSFER_FUNCTION_LINEAR;
					break;
				default:
					return std::unexpected("The JPEG XL encoder does not support the transfer function.");
				}
			}
			if (JxlEncoderSetColorEncoding(enc.get(), &colorEnc) != JXL_ENC_SUCCESS)
			{
				return std::unexpected("JxlEncoderSetColorEncoding failed.");
			}
		}

		JxlEncoderFrameSettings * fs = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
		JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, std::clamp(settings.jxlEffort, 1, 9));
		if (lossless)
		{
			JxlEncoderSetFrameLossless(fs, JXL_TRUE);
		}
		else
		{
			JxlEncoderSetFrameDistance(
			    fs, JxlEncoderDistanceFromQuality(static_cast<float>(std::clamp(settings.jxlQuality, 1, 100))));
		}
		if (JxlEncoderAddImageFrame(fs, &pixFmt, pixelPtr, pixelBytes) != JXL_ENC_SUCCESS)
		{
			return std::unexpected("JxlEncoderAddImageFrame failed.");
		}

		if (needBoxes)
		{
			if (!exifBlob.empty())
			{
				std::vector<uint8_t> jxlExif(4 + exifBlob.size(), 0);
				std::memcpy(jxlExif.data() + 4, exifBlob.data(), exifBlob.size());
				JxlEncoderAddBox(enc.get(), "Exif", jxlExif.data(), jxlExif.size(), JXL_FALSE);
			}
			if (!xmpBlob.empty())
			{
				JxlEncoderAddBox(enc.get(), "xml ", xmpBlob.data(), xmpBlob.size(), JXL_FALSE);
			}
			if (doc.gainMap)
			{
				auto gmCodeRes = encodeJxlGainMapCodestream(doc.gainMap->image);
				if (!gmCodeRes)
					return std::unexpected(gmCodeRes.error());
				auto iso = serializeIso214961(doc.gainMap->params);
				if (!iso)
					return std::unexpected(iso.error());
				const std::vector<uint8_t> jhgmBuf = serializeJhgmBox(*iso, *gmCodeRes);
				if (JxlEncoderAddBox(enc.get(), "jhgm", jhgmBuf.data(), jhgmBuf.size(), JXL_FALSE) != JXL_ENC_SUCCESS)
				{
					return std::unexpected("JxlEncoderAddBox(jhgm) failed.");
				}
			}
			JxlEncoderCloseBoxes(enc.get());
		}
		JxlEncoderCloseInput(enc.get());

		auto outBytes = drainEncoder(enc.get());
		if (!outBytes)
			return std::unexpected(outBytes.error());
		return writeWholeFile(dstPath, *outBytes);
	}
};

} // namespace

const FormatCodec & jxlCodec()
{
	static const JxlCodec kInstance;
	return kInstance;
}

} // namespace clona::io::codecs
