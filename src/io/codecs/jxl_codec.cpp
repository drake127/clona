#include "codec_base.h"
#include "iso_gain_map.h"

#include <jxl/decode.h>
#include <jxl/decode_cxx.h>
#include <jxl/encode.h>
#include <jxl/encode_cxx.h>
#include <jxl/thread_parallel_runner.h>
#include <jxl/thread_parallel_runner_cxx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <new>
#include <optional>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

/// Shared helper to accumulate a JXL container box while decoding or probing.
struct jhgm_box_reader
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

	void on_box_start(JxlDecoder * dec)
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

	void on_need_more_output(JxlDecoder * dec)
	{
		if (!active)
			return;
		flush(dec);
		active = true;
		chunk.resize(65536);
		JxlDecoderSetBoxBuffer(dec, chunk.data(), chunk.size());
	}
};

std::vector<uint8_t> drain_encoder(JxlEncoder * enc)
{
	std::vector<uint8_t> out;
	std::vector<uint8_t> chunk(65536);
	for (;;)
	{
		uint8_t * next_out = chunk.data();
		size_t avail_out = chunk.size();
		const JxlEncoderStatus st = JxlEncoderProcessOutput(enc, &next_out, &avail_out);
		const size_t written = static_cast<size_t>(next_out - chunk.data());
		if (written > 0)
			out.insert(out.end(), chunk.data(), chunk.data() + written);
		if (st == JXL_ENC_SUCCESS)
			break;
		if (st != JXL_ENC_NEED_MORE_OUTPUT)
			throw encode_error("libjxl encoding error.");
	}
	return out;
}

/// @p enc as a parametric description, if it is one Clona can display that way.
std::optional<parametric_color> to_parametric_color(const JxlColorEncoding & enc)
{
	if (enc.color_space != JXL_COLOR_SPACE_RGB && enc.color_space != JXL_COLOR_SPACE_GRAY)
		return std::nullopt;
	parametric_color color;
	// Gray is the same with any primaries of its white point.
	const bool rgb = (enc.color_space == JXL_COLOR_SPACE_RGB);
	if (enc.white_point == JXL_WHITE_POINT_D65 && (!rgb || enc.primaries == JXL_PRIMARIES_SRGB))
		color.primaries = color_primaries::bt709;
	else if (enc.white_point == JXL_WHITE_POINT_D65 && enc.primaries == JXL_PRIMARIES_2100)
		color.primaries = color_primaries::bt2020;
	else if (enc.white_point == JXL_WHITE_POINT_D65 && enc.primaries == JXL_PRIMARIES_P3)
		color.primaries = color_primaries::display_p3;
	else if (enc.white_point == JXL_WHITE_POINT_DCI && enc.primaries == JXL_PRIMARIES_P3)
		color.primaries = color_primaries::dci;
	else
		return std::nullopt;

	switch (enc.transfer_function)
	{
	case JXL_TRANSFER_FUNCTION_709:
		color.transfer = transfer_function::bt709;
		break;
	case JXL_TRANSFER_FUNCTION_LINEAR:
		color.transfer = transfer_function::linear;
		break;
	case JXL_TRANSFER_FUNCTION_SRGB:
		color.transfer = transfer_function::srgb;
		break;
	case JXL_TRANSFER_FUNCTION_PQ:
		color.transfer = transfer_function::pq;
		break;
	case JXL_TRANSFER_FUNCTION_HLG:
		color.transfer = transfer_function::hlg;
		break;
	case JXL_TRANSFER_FUNCTION_GAMMA:
		// JxlColorEncoding::gamma is the encoding exponent, e.g. 1/2.2.
		if (std::abs(enc.gamma - 1.0 / 2.2) < 1e-4)
			color.transfer = transfer_function::gamma22;
		else if (std::abs(enc.gamma - 1.0 / 2.8) < 1e-4)
			color.transfer = transfer_function::gamma28;
		else
			return std::nullopt;
		break;
	default:
		return std::nullopt;
	}
	return color;
}

/// Decodes a JPEG XL image and, if @p decode_gain_map, the gain map in its 'jhgm' box, on one thread when it is
/// @p reduced afterwards. Stops between the events of libjxl.
image_document decode_jxl_bytes(std::span<const uint8_t> bytes, bool reduced, bool decode_gain_map, bool as_gray,
                                const std::stop_token & stop)
{
	auto dec = JxlDecoderMake(nullptr);
	if (!dec)
		throw std::bad_alloc();

	const size_t jxl_threads =
	    reduced ? 1u : std::min<size_t>(4u, std::max<size_t>(1u, JxlThreadParallelRunnerDefaultNumWorkerThreads()));
	auto runner = JxlThreadParallelRunnerMake(nullptr, jxl_threads);
	if (JxlDecoderSetParallelRunner(dec.get(), JxlThreadParallelRunner, runner.get()) != JXL_DEC_SUCCESS)
	{
		throw jxl_decode_error("Failed to set JxlDecoder parallel runner.");
	}

	int events = JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE;
	if (decode_gain_map)
	{
		events |= JXL_DEC_BOX;
		JxlDecoderSetDecompressBoxes(dec.get(), JXL_TRUE);
	}
	if (JxlDecoderSubscribeEvents(dec.get(), events) != JXL_DEC_SUCCESS)
	{
		throw jxl_decode_error("JxlDecoderSubscribeEvents failed.");
	}
	// Keep the stored pixels; the orientation from the codestream header is reported as geometry.
	// (An Exif orientation in a JPEG XL file is ignored by design: the codestream is authoritative.)
	if (JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE) != JXL_DEC_SUCCESS)
	{
		throw jxl_decode_error("JxlDecoderSetKeepOrientation failed.");
	}

	JxlDecoderSetInput(dec.get(), bytes.data(), bytes.size());
	JxlDecoderCloseInput(dec.get());

	image_document doc;
	JxlBasicInfo info{};
	bool have_info = false;
	jhgm_box_reader jhgm;

	for (;;)
	{
		throw_if_stopped(stop);
		const JxlDecoderStatus status = JxlDecoderProcessInput(dec.get());
		if (status == JXL_DEC_ERROR)
			throw jxl_decode_error("libjxl decoding error.");
		if (status == JXL_DEC_NEED_MORE_INPUT)
			throw jxl_decode_error("Truncated JPEG XL input.");
		if (status == JXL_DEC_BASIC_INFO)
		{
			if (JxlDecoderGetBasicInfo(dec.get(), &info) != JXL_DEC_SUCCESS)
			{
				throw jxl_decode_error("JxlDecoderGetBasicInfo failed.");
			}
			have_info = true;
			doc.geometry.orientation =
			    orientation_from_exif(static_cast<int>(info.orientation)).value_or(orientation::normal);
		}
		else if (status == JXL_DEC_COLOR_ENCODING)
		{
			// The encoded description is exact; the ICC profile libjxl synthesizes from it tone-maps HDR to SDR and
			// clips linear values above 1.0. Only an image without one has its color in an ICC profile alone.
			JxlColorEncoding enc{};
			const bool encoded =
			    JxlDecoderGetColorAsEncodedProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, &enc) == JXL_DEC_SUCCESS;
			if (const std::optional<parametric_color> parametric = encoded ? to_parametric_color(enc) : std::nullopt)
			{
				parametric_color color = *parametric;
				// For PQ the bound on the brightest pixel; what it means for linear values is not defined.
				if (color.transfer == transfer_function::pq)
					color.hdr.max_cll_nits = info.intensity_target;
				doc.color = color;
			}
			else
			{
				size_t icc_size = 0;
				std::vector<uint8_t> icc;
				if (JxlDecoderGetICCProfileSize(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, &icc_size) ==
				        JXL_DEC_SUCCESS &&
				    icc_size > 0)
				{
					icc.resize(icc_size);
					if (JxlDecoderGetColorAsICCProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_DATA, icc.data(),
					                                   icc_size) != JXL_DEC_SUCCESS)
					{
						icc.clear();
					}
				}
				if (!icc.empty())
					doc.color = icc_profile{std::move(icc)};
				const bool hdr = encoded && (enc.transfer_function == JXL_TRANSFER_FUNCTION_PQ ||
				                             enc.transfer_function == JXL_TRANSFER_FUNCTION_HLG);
				if (hdr)
					doc.ignored.push_back("HDR range of the color encoding (shown as SDR through its ICC profile)");
			}
		}
		else if (status == JXL_DEC_BOX)
		{
			jhgm.on_box_start(dec.get());
		}
		else if (status == JXL_DEC_BOX_NEED_MORE_OUTPUT)
		{
			jhgm.on_need_more_output(dec.get());
		}
		else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
		{
			if (!have_info)
				throw jxl_decode_error("JXL image frame before basic info.");
			const bool has_alpha = (info.alpha_bits > 0);
			pixel_format dst_fmt = pixel_format::rgba8;
			JxlPixelFormat jxl_fmt{};
			jxl_fmt.endianness = JXL_NATIVE_ENDIAN;
			jxl_fmt.align = 0;

			if (as_gray && info.num_color_channels == 1)
			{
				dst_fmt = pixel_format::gray8;
				jxl_fmt.num_channels = 1;
				jxl_fmt.data_type = JXL_TYPE_UINT8;
			}
			else if (info.exponent_bits_per_sample > 0)
			{
				dst_fmt = pixel_format::rgba16f;
				jxl_fmt.num_channels = 4;
				jxl_fmt.data_type = JXL_TYPE_FLOAT16;
			}
			else if (info.bits_per_sample > 8)
			{
				dst_fmt = pixel_format::rgba16;
				jxl_fmt.num_channels = 4;
				jxl_fmt.data_type = JXL_TYPE_UINT16;
			}
			else
			{
				dst_fmt = pixel_format::rgba8;
				jxl_fmt.num_channels = 4;
				jxl_fmt.data_type = JXL_TYPE_UINT8;
			}

			doc.primary.allocate(static_cast<int>(info.xsize), static_cast<int>(info.ysize), dst_fmt, has_alpha);
			if (JxlDecoderSetImageOutBuffer(dec.get(), &jxl_fmt, doc.primary.raw_data(), doc.primary.size_in_bytes()) !=
			    JXL_DEC_SUCCESS)
			{
				throw jxl_decode_error("JxlDecoderSetImageOutBuffer failed.");
			}
		}
		else if (status == JXL_DEC_SUCCESS)
		{
			jhgm.flush(dec.get());
			break;
		}
	}

	if (doc.primary.is_empty())
		throw jxl_decode_error("JXL contained no image frame.");
	format_codec::record_unknown_hdr_peak(doc);

	if (decode_gain_map && !jhgm.data.empty())
	{
		if (auto parsed = parse_jhgm_box(jhgm.data))
		{
			if (auto params = parse_iso214961(parsed->iso_metadata))
			{
				try
				{
					image_document gm_doc =
					    decode_jxl_bytes(parsed->gain_map_codestream, reduced, false, !params->is_multichannel, stop);
					// A gain map without an orientation of its own is stored like the primary image.
					const orientation gm_orient = gm_doc.geometry.orientation;
					if (gm_orient != orientation::normal && gm_orient != doc.geometry.orientation)
					{
						doc.ignored.push_back("gain map stored in another orientation than the image");
					}
					else
					{
						doc.gain_map = gain_map_data{*params, std::move(gm_doc.primary)};
					}
				}
				catch (const jxl_decode_error & e)
				{
					doc.ignored.push_back(std::format("gain map that cannot be decoded ({})", e.what()));
				}
			}
		}
	}
	return doc;
}

std::vector<uint8_t> encode_jxl_gain_map_codestream(const image_buffer & gm_img)
{
	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		throw encode_error("Failed to create JxlEncoder for gain map.");

	const bool is_gray = (gm_img.format() == pixel_format::gray8);
	const image_buffer src = is_gray ? gm_img : gm_img.convert_to_rgba8();

	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(src.width());
	info.ysize = static_cast<uint32_t>(src.height());
	info.bits_per_sample = 8;
	info.num_color_channels = is_gray ? 1 : 3;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
	{
		throw encode_error("JxlEncoderSetBasicInfo (gain map) failed.");
	}

	JxlColorEncoding color_enc{};
	JxlColorEncodingSetToSRGB(&color_enc, is_gray ? JXL_TRUE : JXL_FALSE);
	color_enc.transfer_function = JXL_TRANSFER_FUNCTION_LINEAR;
	if (JxlEncoderSetColorEncoding(enc.get(), &color_enc) != JXL_ENC_SUCCESS)
	{
		throw encode_error("JxlEncoderSetColorEncoding (gain map) failed.");
	}

	JxlPixelFormat pix_fmt{is_gray ? 1u : 3u, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
	std::vector<uint8_t> rgb_buf;
	const void * ptr = src.raw_data();
	size_t sz = src.size_in_bytes();
	if (!is_gray)
	{
		rgb_buf = format_codec::strip_alpha_to_rgb8(src);
		ptr = rgb_buf.data();
		sz = rgb_buf.size();
	}

	JxlEncoderFrameSettings * fs = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
	JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 7);
	JxlEncoderSetFrameLossless(fs, JXL_TRUE);
	if (JxlEncoderAddImageFrame(fs, &pix_fmt, ptr, sz) != JXL_ENC_SUCCESS)
	{
		throw encode_error("JxlEncoderAddImageFrame (gain map) failed.");
	}
	JxlEncoderCloseInput(enc.get());
	return drain_encoder(enc.get());
}

class jxl_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/,
	                      const image_metadata & /*metadata*/, const std::optional<image_region> & region,
	                      std::stop_token stop) const override
	{
		return decode_jxl_bytes(bytes, region.has_value(), true, false, stop);
	}

	void encode(const std::filesystem::path & dst_path, const image_document & doc, const export_settings & settings,
	            const prepared_metadata & meta) const override
	{
		auto enc = JxlEncoderMake(nullptr);
		if (!enc)
			throw encode_error("Failed to create libjxl encoder.");

		auto runner = JxlThreadParallelRunnerMake(nullptr, JxlThreadParallelRunnerDefaultNumWorkerThreads());
		if (JxlEncoderSetParallelRunner(enc.get(), JxlThreadParallelRunner, runner.get()) != JXL_ENC_SUCCESS)
		{
			throw encode_error("Failed to set libjxl parallel runner.");
		}

		const std::vector<uint8_t> exif_blob = meta.encode_exif_blob();
		const std::vector<uint8_t> xmp_blob = meta.encode_xmp_blob();
		const bool need_boxes = doc.gain_map.has_value() || !exif_blob.empty() || !xmp_blob.empty();
		if (need_boxes && (JxlEncoderUseContainer(enc.get(), JXL_TRUE) != JXL_ENC_SUCCESS ||
		                   JxlEncoderUseBoxes(enc.get()) != JXL_ENC_SUCCESS))
		{
			throw encode_error("Failed to enable JXL container boxes.");
		}

		const bool use_alpha = doc.primary.has_alpha();
		const bool lossless = settings.jxl_lossless;
		// Quality 100 maps to distance 0 in libjxl, which requires the original profile just like lossless mode.
		const bool distance_zero = lossless || settings.jxl_quality >= 100;

		JxlBasicInfo basic_info{};
		JxlEncoderInitBasicInfo(&basic_info);
		basic_info.xsize = static_cast<uint32_t>(doc.primary.width());
		basic_info.ysize = static_cast<uint32_t>(doc.primary.height());
		basic_info.orientation = static_cast<JxlOrientation>(doc.geometry.orientation);
		basic_info.num_color_channels = 3;
		basic_info.num_extra_channels = use_alpha ? 1 : 0;
		basic_info.uses_original_profile = distance_zero ? JXL_TRUE : JXL_FALSE;

		JxlPixelFormat pix_fmt{use_alpha ? 4u : 3u, JXL_TYPE_FLOAT16, JXL_NATIVE_ENDIAN, 0};
		std::vector<uint8_t> tight_buf;
		image_buffer converted;

		if (lossless && (doc.primary.format() == pixel_format::rgba8 || doc.primary.format() == pixel_format::gray8))
		{
			converted = doc.primary.convert_to_rgba8();
			basic_info.bits_per_sample = 8;
			basic_info.alpha_bits = use_alpha ? 8 : 0;
			pix_fmt.data_type = JXL_TYPE_UINT8;
			if (!use_alpha)
				tight_buf = strip_alpha_to_rgb8(converted);
		}
		else if (lossless)
		{
			converted = doc.primary.convert_to_rgba16();
			basic_info.bits_per_sample = 16;
			basic_info.alpha_bits = use_alpha ? 16 : 0;
			pix_fmt.data_type = JXL_TYPE_UINT16;
			if (!use_alpha)
				tight_buf = strip_alpha_to_rgb16(converted);
		}
		else
		{
			converted = doc.primary.convert_to_rgba16f();
			basic_info.bits_per_sample = 16;
			basic_info.exponent_bits_per_sample = 5;
			basic_info.alpha_bits = use_alpha ? 16 : 0;
			basic_info.alpha_exponent_bits = use_alpha ? 5 : 0;
			pix_fmt.data_type = JXL_TYPE_FLOAT16;
			if (!use_alpha)
				tight_buf = strip_alpha_to_rgb16(converted);
		}
		const void * pixel_ptr = use_alpha ? converted.raw_data() : tight_buf.data();
		const size_t pixel_bytes = use_alpha ? converted.size_in_bytes() : tight_buf.size();

		if (JxlEncoderSetBasicInfo(enc.get(), &basic_info) != JXL_ENC_SUCCESS)
		{
			throw encode_error("JxlEncoderSetBasicInfo failed.");
		}

		if (const std::span<const uint8_t> icc = icc_bytes(doc.color); !settings.strip_icc && !icc.empty())
		{
			if (JxlEncoderSetICCProfile(enc.get(), icc.data(), icc.size()) != JXL_ENC_SUCCESS)
			{
				throw encode_error("JxlEncoderSetICCProfile failed.");
			}
		}
		else
		{
			JxlColorEncoding color_enc{};
			JxlColorEncodingSetToSRGB(&color_enc, JXL_FALSE);
			if (const auto * parametric = std::get_if<parametric_color>(&doc.color))
			{
				switch (parametric->primaries)
				{
				case color_primaries::bt709:
					break;
				case color_primaries::display_p3:
					color_enc.primaries = JXL_PRIMARIES_P3;
					break;
				case color_primaries::bt2020:
					color_enc.primaries = JXL_PRIMARIES_2100;
					break;
				default:
					throw encode_error("The JPEG XL encoder does not support the color primaries.");
				}
				switch (parametric->transfer)
				{
				case transfer_function::srgb:
					break;
				case transfer_function::linear:
					color_enc.transfer_function = JXL_TRANSFER_FUNCTION_LINEAR;
					break;
				default:
					throw encode_error("The JPEG XL encoder does not support the transfer function.");
				}
			}
			if (JxlEncoderSetColorEncoding(enc.get(), &color_enc) != JXL_ENC_SUCCESS)
			{
				throw encode_error("JxlEncoderSetColorEncoding failed.");
			}
		}

		JxlEncoderFrameSettings * fs = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
		JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, std::clamp(settings.jxl_effort, 1, 9));
		if (lossless)
		{
			JxlEncoderSetFrameLossless(fs, JXL_TRUE);
		}
		else
		{
			JxlEncoderSetFrameDistance(
			    fs, JxlEncoderDistanceFromQuality(static_cast<float>(std::clamp(settings.jxl_quality, 1, 100))));
		}
		if (JxlEncoderAddImageFrame(fs, &pix_fmt, pixel_ptr, pixel_bytes) != JXL_ENC_SUCCESS)
		{
			throw encode_error("JxlEncoderAddImageFrame failed.");
		}

		if (need_boxes)
		{
			if (!exif_blob.empty())
			{
				std::vector<uint8_t> jxl_exif(4 + exif_blob.size(), 0);
				std::memcpy(jxl_exif.data() + 4, exif_blob.data(), exif_blob.size());
				JxlEncoderAddBox(enc.get(), "Exif", jxl_exif.data(), jxl_exif.size(), JXL_FALSE);
			}
			if (!xmp_blob.empty())
			{
				JxlEncoderAddBox(enc.get(), "xml ", xmp_blob.data(), xmp_blob.size(), JXL_FALSE);
			}
			if (doc.gain_map)
			{
				const std::vector<uint8_t> gm_codestream = encode_jxl_gain_map_codestream(doc.gain_map->image);
				auto iso = serialize_iso214961(doc.gain_map->params);
				if (!iso)
					throw encode_error(iso.error());
				const std::vector<uint8_t> jhgm_buf = serialize_jhgm_box(*iso, gm_codestream);
				if (JxlEncoderAddBox(enc.get(), "jhgm", jhgm_buf.data(), jhgm_buf.size(), JXL_FALSE) != JXL_ENC_SUCCESS)
				{
					throw encode_error("JxlEncoderAddBox(jhgm) failed.");
				}
			}
			JxlEncoderCloseBoxes(enc.get());
		}
		JxlEncoderCloseInput(enc.get());

		write_whole_file(dst_path, drain_encoder(enc.get()));
	}
};

} // namespace

const format_codec & jxl_codec()
{
	static const jxl_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
