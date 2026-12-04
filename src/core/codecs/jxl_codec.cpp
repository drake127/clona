#include "../iso_gain_map.h"
#include "codec_base.h"

#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/thread_parallel_runner.h>
#include <jxl/thread_parallel_runner_cxx.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace clona::codecs
{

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
		if (!active) return;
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
		if (!active) return;
		flush(dec);
		active = true;
		chunk.resize(65536);
		JxlDecoderSetBoxBuffer(dec, chunk.data(), chunk.size());
	}
};

std::expected<ImageDocument, std::string> decodeJxlBytes(std::span<const uint8_t> bytes, int maxDimension,
                                                         bool decodeGainMap, bool asGray = false)
{
	auto dec = JxlDecoderMake(nullptr);
	if (!dec) return std::unexpected("Failed to create JxlDecoder.");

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

	JxlDecoderSetInput(dec.get(), bytes.data(), bytes.size());
	JxlDecoderCloseInput(dec.get());

	ImageDocument doc;
	JxlBasicInfo info{};
	bool haveInfo = false;
	JhgmBoxReader jhgm;

	for (;;)
	{
		const JxlDecoderStatus status = JxlDecoderProcessInput(dec.get());
		if (status == JXL_DEC_ERROR) return std::unexpected("libjxl decoding error.");
		if (status == JXL_DEC_NEED_MORE_INPUT) return std::unexpected("Truncated JPEG XL input.");
		if (status == JXL_DEC_BASIC_INFO)
		{
			if (JxlDecoderGetBasicInfo(dec.get(), &info) != JXL_DEC_SUCCESS)
			{
				return std::unexpected("JxlDecoderGetBasicInfo failed.");
			}
			haveInfo = true;
		}
		else if (status == JXL_DEC_COLOR_ENCODING)
		{
			size_t iccSize = 0;
			if (JxlDecoderGetICCProfileSize(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, &iccSize) == JXL_DEC_SUCCESS &&
			    iccSize > 0)
			{
				doc.color.iccProfile.resize(iccSize);
				if (JxlDecoderGetColorAsICCProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA,
				                                   doc.color.iccProfile.data(), iccSize) != JXL_DEC_SUCCESS)
				{
					doc.color.iccProfile.clear();
				}
			}
			JxlColorEncoding enc{};
			if (JxlDecoderGetColorAsEncodedProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, &enc) == JXL_DEC_SUCCESS)
			{
				if (enc.primaries == JXL_PRIMARIES_P3)
					doc.color.primaries = ColorPrimaries::DisplayP3;
				else if (enc.primaries == JXL_PRIMARIES_2100)
					doc.color.primaries = ColorPrimaries::Bt2020;
				else
					doc.color.primaries = ColorPrimaries::Bt709;
				doc.color.isLinear = (enc.transfer_function == JXL_TRANSFER_FUNCTION_LINEAR);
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
			if (!haveInfo) return std::unexpected("JXL image frame before basic info.");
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

	if (doc.primary.isEmpty()) return std::unexpected("JXL contained no image frame.");
	FormatCodec::populateColorDescription(doc.color);

	if (decodeGainMap && !jhgm.data.empty())
	{
		if (auto parsed = parseJhgmBox(jhgm.data))
		{
			if (auto params = parseIso214961(parsed->isoMetadata))
			{
				if (auto gmDoc = decodeJxlBytes(parsed->gainMapCodestream, 0, false, !params->isMultichannel))
				{
					doc.gainMap = GainMapData{*params, std::move(gmDoc->primary), {}};
				}
			}
		}
	}

	if (maxDimension > 0) doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
	return doc;
}

class JxlCodec final : public FormatCodec
{
public:
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const QString & /*path*/) const override
	{
		auto dec = JxlDecoderMake(nullptr);
		if (!dec) return std::unexpected("Failed to create JxlDecoder.");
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
			if (auto parsed = parseJhgmBox(jhgm.data)) out.gainMap = parseIso214961(parsed->isoMetadata);
		}
		return out;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes, const QString & /*path*/,
	                                                 int maxDimension, bool decodeGainMap) const override
	{
		return decodeJxlBytes(bytes, maxDimension, decodeGainMap, false);
	}
};

} // namespace

const FormatCodec & jxlCodec()
{
	static const JxlCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
