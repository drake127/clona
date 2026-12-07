#include "codec_base.h"

#include <libheif/heif.h>
#include <libheif/heif_properties.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <new>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

/// Throws the decoding error @p err, if it is one.
void check(const heif_error & err)
{
	if (err.code != heif_error_Ok)
		throw heif_decode_error(std::format("libheif: {}", err.message ? err.message : "unknown error"), err.code,
		                        err.subcode);
}

using decoding_options_ptr = std::unique_ptr<heif_decoding_options, decltype(&heif_decoding_options_free)>;

/// Decoding options that keep the stored pixels: the transformative properties are read separately.
decoding_options_ptr stored_pixels_options()
{
	decoding_options_ptr options(heif_decoding_options_alloc(), heif_decoding_options_free);
	if (options)
		options->ignore_transformations = 1;
	return options;
}

/// Composes the transformative properties of item @p id ('irot', 'imir', 'clap', in file order) into a
/// geometry for its stored pixels of @p stored_width x @p stored_height, or std::nullopt if it has none.
std::optional<image_geometry> read_transformations(heif_context * ctx, heif_item_id id, int stored_width,
                                                   int stored_height, std::vector<std::string> & ignored)
{
	const int count = heif_item_get_transformation_properties(ctx, id, nullptr, 0);
	if (count <= 0)
		return std::nullopt;
	std::vector<heif_property_id> props(static_cast<size_t>(count));
	heif_item_get_transformation_properties(ctx, id, props.data(), count);

	image_geometry geometry;
	for (const heif_property_id prop : props)
	{
		switch (heif_item_get_property_type(ctx, id, prop))
		{
		case heif_item_property_type_transform_rotation:
		{
			// 'irot' turns anti-clockwise.
			const int ccw = heif_item_get_property_transform_rotation_ccw(ctx, id, prop);
			const orientation turn = (ccw == 90)    ? orientation::rotate270
			                         : (ccw == 180) ? orientation::rotate180
			                         : (ccw == 270) ? orientation::rotate90
			                                        : orientation::normal;
			geometry.orientation = compose_orientations(geometry.orientation, turn);
			break;
		}
		case heif_item_property_type_transform_mirror:
		{
			const heif_transform_mirror_direction dir = heif_item_get_property_transform_mirror(ctx, id, prop);
			if (dir == heif_transform_mirror_direction_invalid)
			{
				ignored.push_back("invalid 'imir' mirror");
				break;
			}
			const orientation flip = (dir == heif_transform_mirror_direction_vertical) ? orientation::mirror_vertical
			                                                                           : orientation::mirror_horizontal;
			geometry.orientation = compose_orientations(geometry.orientation, flip);
			break;
		}
		case heif_item_property_type_transform_crop:
		{
			// The crop applies to the image as transformed so far.
			const int w = geometry.display_width(stored_width, stored_height);
			const int h = geometry.display_height(stored_width, stored_height);
			int left = 0, top = 0, right = 0, bottom = 0;
			heif_item_get_property_transform_crop_borders(ctx, id, prop, w, h, &left, &top, &right, &bottom);
			crop_displayed(geometry, stored_width, stored_height,
			               pixel_rect{left, top, w - left - right, h - top - bottom});
			break;
		}
		default:
			break;
		}
	}
	// A 'clap' covering the whole image (or one libheif cannot apply, which yields zero borders) crops nothing.
	if (geometry.crop && geometry.crop->x == 0 && geometry.crop->y == 0 && geometry.crop->width == stored_width &&
	    geometry.crop->height == stored_height)
	{
		geometry.crop.reset();
	}
	return geometry;
}

/// Whether two images present their stored pixels alike, comparing crops relative to their sizes.
bool presents_alike(const image_geometry & a, int aw, int ah, const image_geometry & b, int bw, int bh)
{
	if (a.orientation != b.orientation || a.crop.has_value() != b.crop.has_value())
		return false;
	if (!a.crop)
		return true;
	const auto close = [](double u, double v) { return std::abs(u - v) <= 0.01; };
	return close(double(a.crop->x) / aw, double(b.crop->x) / bw) &&
	       close(double(a.crop->y) / ah, double(b.crop->y) / bh) &&
	       close(double(a.crop->width) / aw, double(b.crop->width) / bw) &&
	       close(double(a.crop->height) / ah, double(b.crop->height) / bh);
}

class heif_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/,
	                      const image_metadata & /*metadata*/, const std::optional<image_region> & /*region*/,
	                      std::stop_token stop) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx)
			throw std::bad_alloc();
		check(heif_context_read_from_memory_without_copy(ctx.get(), bytes.data(), bytes.size(), nullptr));

		heif_image_handle * handle = nullptr;
		check(heif_context_get_primary_image_handle(ctx.get(), &handle));
		std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> h_guard(handle,
		                                                                                 heif_image_handle_release);

		const bool has_alpha = (heif_image_handle_has_alpha_channel(handle) != 0);
		const int bpp = heif_image_handle_get_luma_bits_per_pixel(handle);
		const bool use16 = (bpp > 8);

		const decoding_options_ptr dec_opts = stored_pixels_options();
		if (!dec_opts)
			throw std::bad_alloc();
		// libheif asks between the tiles of a grid image.
		dec_opts->progress_user_data = &stop;
		dec_opts->cancel_decoding = [](void * stop_token)
		{ return static_cast<const std::stop_token *>(stop_token)->stop_requested() ? 1 : 0; };

		heif_image * h_img = nullptr;
		const heif_chroma chroma = use16 ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA;
		check(heif_decode_image(handle, &h_img, heif_colorspace_RGB, chroma, dec_opts.get()));
		std::unique_ptr<heif_image, decltype(&heif_image_release)> img_guard(h_img, heif_image_release);
		throw_if_stopped(stop);

		int stride = 0;
		const uint8_t * plane = heif_image_get_plane_readonly(h_img, heif_channel_interleaved, &stride);
		const int w = heif_image_get_width(h_img, heif_channel_interleaved);
		const int h = heif_image_get_height(h_img, heif_channel_interleaved);
		if (!plane || w <= 0 || h <= 0)
			throw heif_decode_error("libheif: the decoded image is empty.", heif_error_Ok, heif_suberror_Unspecified);

		image_document doc;
		if (auto geometry = read_transformations(ctx.get(), heif_image_handle_get_item_id(handle), w, h, doc.ignored))
		{
			doc.geometry = *geometry;
		}
		uint32_t aspect_h = 1, aspect_v = 1;
		if (heif_image_handle_get_pixel_aspect_ratio(handle, &aspect_h, &aspect_v) != 0 && aspect_h != aspect_v)
		{
			doc.ignored.push_back(std::format("pixel aspect ratio {}:{}", aspect_h, aspect_v));
		}
		doc.primary.allocate(w, h, use16 ? pixel_format::rgba16 : pixel_format::rgba8, has_alpha);
		if (use16)
		{
			const int shift = std::max(0, 16 - bpp);
			for (int y = 0; y < h; ++y)
			{
				const auto * s = reinterpret_cast<const uint16_t *>(plane + static_cast<size_t>(y) * stride);
				auto * d = reinterpret_cast<uint16_t *>(doc.primary.scan_line(y));
				for (int i = 0; i < w * 4; ++i)
					d[i] = static_cast<uint16_t>(s[i] << shift);
			}
		}
		else
		{
			for (int y = 0; y < h; ++y)
			{
				std::memcpy(doc.primary.scan_line(y), plane + static_cast<size_t>(y) * stride,
				            static_cast<size_t>(w) * 4);
			}
		}

		const size_t icc_size = heif_image_handle_get_raw_color_profile_size(handle);
		if (icc_size > 0)
		{
			std::vector<uint8_t> icc(icc_size);
			if (heif_image_handle_get_raw_color_profile(handle, icc.data()).code == heif_error_Ok)
			{
				doc.color = icc_profile{std::move(icc)};
			}
		}
		else
		{
			heif_color_profile_nclx * nclx = nullptr;
			if (heif_image_handle_get_nclx_color_profile(handle, &nclx).code == heif_error_Ok && nclx)
			{
				parametric_color color =
				    color_from_cicp(nclx->color_primaries, nclx->transfer_characteristics, doc.ignored);
				heif_nclx_color_profile_free(nclx);
				if (heif_content_light_level clli{}; heif_image_handle_get_content_light_level(handle, &clli))
				{
					color.hdr.max_cll_nits = clli.max_content_light_level;
					color.hdr.max_fall_nits = clli.max_pic_average_light_level;
				}
				heif_mastering_display_colour_volume mdcv{};
				heif_decoded_mastering_display_colour_volume decoded{};
				if (heif_image_handle_get_mastering_display_colour_volume(handle, &mdcv) &&
				    heif_mastering_display_colour_volume_decode(&mdcv, &decoded).code == heif_error_Ok)
				{
					color.hdr.mastering_min_nits = static_cast<float>(decoded.min_display_mastering_luminance);
					color.hdr.mastering_max_nits = static_cast<float>(decoded.max_display_mastering_luminance);
				}
				doc.color = color;
				record_unknown_hdr_peak(doc);
			}
		}

		throw_if_stopped(stop);
		const int n_aux = heif_image_handle_get_number_of_auxiliary_images(handle, 0);
		if (n_aux > 0)
		{
			std::vector<heif_item_id> ids(static_cast<size_t>(n_aux));
			heif_image_handle_get_list_of_auxiliary_image_IDs(handle, 0, ids.data(), n_aux);
			for (heif_item_id id : ids)
			{
				heif_image_handle * aux_h = nullptr;
				if (heif_image_handle_get_auxiliary_image_handle(handle, id, &aux_h).code == heif_error_Ok && aux_h)
				{
					const char * aux_type = nullptr;
					bool is_gm = false;
					if (heif_image_handle_get_auxiliary_type(aux_h, &aux_type).code == heif_error_Ok && aux_type)
					{
						is_gm = (std::strstr(aux_type, "hdrgainmap") != nullptr);
						heif_image_handle_release_auxiliary_type(aux_h, &aux_type);
					}
					if (is_gm)
					{
						heif_image * gm_h_img = nullptr;
						if (heif_decode_image(aux_h, &gm_h_img, heif_colorspace_monochrome, heif_chroma_monochrome,
						                      dec_opts.get())
						            .code == heif_error_Ok &&
						    gm_h_img)
						{
							int gm_stride = 0;
							const uint8_t * gm_plane =
							    heif_image_get_plane_readonly(gm_h_img, heif_channel_Y, &gm_stride);
							const int gw = heif_image_get_width(gm_h_img, heif_channel_Y);
							const int gh = heif_image_get_height(gm_h_img, heif_channel_Y);
							// A gain map without transformations of its own is stored like the image.
							const auto gm_geometry = read_transformations(
							    ctx.get(), heif_image_handle_get_item_id(aux_h), gw, gh, doc.ignored);
							if (gm_geometry && !presents_alike(*gm_geometry, gw, gh, doc.geometry, w, h))
							{
								doc.ignored.push_back("gain map stored in another orientation or crop than the image");
							}
							else if (gm_plane && gw > 0 && gh > 0)
							{
								gain_map_data gm;
								gm.params.gain_map_max = {2.0f, 2.0f, 2.0f};
								gm.params.hdr_capacity_max = 2.0f;
								doc.guesses.push_back("Apple gain map parameters (assumed headroom of 2 stops)");
								gm.image.allocate(gw, gh, pixel_format::gray8, false);
								for (int y = 0; y < gh; ++y)
								{
									std::memcpy(gm.image.scan_line(y), gm_plane + static_cast<size_t>(y) * gm_stride,
									            static_cast<size_t>(gw));
								}
								doc.gain_map = std::move(gm);
							}
							heif_image_release(gm_h_img);
						}
					}
					heif_image_handle_release(aux_h);
				}
			}
		}
		return doc;
	}
	void encode(const std::filesystem::path & dst_path, const image_document & doc, const export_settings & settings,
	            const prepared_metadata & meta) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx)
			throw encode_error("Failed to allocate heif_context.");

		heif_encoder * encoder = nullptr;
		if (heif_context_get_encoder_for_format(ctx.get(), heif_compression_HEVC, &encoder).code != heif_error_Ok ||
		    !encoder)
		{
			throw encode_error("No HEVC encoder available in libheif.");
		}
		std::unique_ptr<heif_encoder, decltype(&heif_encoder_release)> enc_guard(encoder, heif_encoder_release);

		if (settings.heic_lossless)
			heif_encoder_set_lossless(encoder, 1);
		else
			heif_encoder_set_lossy_quality(encoder, std::clamp(settings.heic_quality, 1, 100));

		const image_buffer src = doc.primary.convert_to_rgba8();
		heif_image * h_img = nullptr;
		if (heif_image_create(src.width(), src.height(), heif_colorspace_RGB,
		                      src.has_alpha() ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB, &h_img)
		            .code != heif_error_Ok ||
		    !h_img)
		{
			throw encode_error("heif_image_create failed.");
		}
		std::unique_ptr<heif_image, decltype(&heif_image_release)> img_guard(h_img, heif_image_release);

		if (heif_image_add_plane(h_img, heif_channel_interleaved, src.width(), src.height(), 8).code != heif_error_Ok)
		{
			throw encode_error("heif_image_add_plane failed.");
		}
		int stride = 0;
		uint8_t * dst = heif_image_get_plane(h_img, heif_channel_interleaved, &stride);
		if (src.has_alpha())
		{
			for (int y = 0; y < src.height(); ++y)
			{
				std::memcpy(dst + static_cast<size_t>(y) * stride, src.const_scan_line(y),
				            static_cast<size_t>(src.width()) * 4);
			}
		}
		else
		{
			const std::vector<uint8_t> rgb = strip_alpha_to_rgb8(src);
			for (int y = 0; y < src.height(); ++y)
			{
				std::memcpy(dst + static_cast<size_t>(y) * stride,
				            rgb.data() + static_cast<size_t>(y) * src.width() * 3,
				            static_cast<size_t>(src.width()) * 3);
			}
		}

		if (const std::span<const uint8_t> icc = icc_bytes(doc.color); !settings.strip_icc && !icc.empty())
		{
			heif_image_set_raw_color_profile(h_img, "prof", icc.data(), icc.size());
		}

		// libheif writes 'irot'/'imir' for the orientation; the pixels are encoded as stored.
		std::unique_ptr<heif_encoding_options, decltype(&heif_encoding_options_free)> enc_opts(
		    heif_encoding_options_alloc(), heif_encoding_options_free);
		if (!enc_opts)
			throw encode_error("Failed to allocate heif_encoding_options.");
		enc_opts->image_orientation = static_cast<heif_orientation>(doc.geometry.orientation);

		heif_image_handle * out_handle = nullptr;
		const heif_error enc_err = heif_context_encode_image(ctx.get(), h_img, encoder, enc_opts.get(), &out_handle);
		if (enc_err.code != heif_error_Ok)
		{
			throw encode_error(std::string("heif_context_encode_image failed: ") +
			                   (enc_err.message ? enc_err.message : "unknown"));
		}
		if (out_handle)
		{
			if (const auto exif_blob = meta.encode_exif_blob(); !exif_blob.empty())
			{
				heif_context_add_exif_metadata(ctx.get(), out_handle, exif_blob.data(),
				                               static_cast<int>(exif_blob.size()));
			}
			if (const auto xmp_blob = meta.encode_xmp_blob(); !xmp_blob.empty())
			{
				heif_context_add_XMP_metadata(ctx.get(), out_handle, xmp_blob.data(),
				                              static_cast<int>(xmp_blob.size()));
			}
			heif_image_handle_release(out_handle);
		}

		const heif_error wr_err = heif_context_write_to_file(ctx.get(), dst_path.c_str());
		if (wr_err.code != heif_error_Ok)
		{
			throw encode_error(std::string("heif_context_write_to_file failed: ") +
			                   (wr_err.message ? wr_err.message : "unknown"));
		}
	}
};

} // namespace

const format_codec & heif_codec()
{
	static const heif_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
