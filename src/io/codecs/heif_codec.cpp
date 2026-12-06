#include "codec_base.h"

#include <libheif/heif.h>
#include <libheif/heif_properties.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

using DecodingOptionsPtr = std::unique_ptr<heif_decoding_options, decltype(&heif_decoding_options_free)>;

/// Decoding options that keep the stored pixels: the transformative properties are read separately.
DecodingOptionsPtr storedPixelsOptions()
{
	DecodingOptionsPtr options(heif_decoding_options_alloc(), heif_decoding_options_free);
	if (options)
		options->ignore_transformations = 1;
	return options;
}

/// Composes the transformative properties of item @p id ('irot', 'imir', 'clap', in file order) into a
/// geometry for its stored pixels of @p storedWidth x @p storedHeight, or std::nullopt if it has none.
std::optional<ImageGeometry> readTransformations(heif_context * ctx, heif_item_id id, int storedWidth, int storedHeight,
                                                 std::vector<std::string> & ignored)
{
	const int count = heif_item_get_transformation_properties(ctx, id, nullptr, 0);
	if (count <= 0)
		return std::nullopt;
	std::vector<heif_property_id> props(static_cast<size_t>(count));
	heif_item_get_transformation_properties(ctx, id, props.data(), count);

	ImageGeometry geometry;
	for (const heif_property_id prop : props)
	{
		switch (heif_item_get_property_type(ctx, id, prop))
		{
		case heif_item_property_type_transform_rotation:
		{
			// 'irot' turns anti-clockwise.
			const int ccw = heif_item_get_property_transform_rotation_ccw(ctx, id, prop);
			const Orientation turn = (ccw == 90)    ? Orientation::Rotate270
			                         : (ccw == 180) ? Orientation::Rotate180
			                         : (ccw == 270) ? Orientation::Rotate90
			                                        : Orientation::Normal;
			geometry.orientation = composeOrientations(geometry.orientation, turn);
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
			const Orientation flip = (dir == heif_transform_mirror_direction_vertical) ? Orientation::MirrorVertical
			                                                                           : Orientation::MirrorHorizontal;
			geometry.orientation = composeOrientations(geometry.orientation, flip);
			break;
		}
		case heif_item_property_type_transform_crop:
		{
			// The crop applies to the image as transformed so far.
			const int w = geometry.displayWidth(storedWidth, storedHeight);
			const int h = geometry.displayHeight(storedWidth, storedHeight);
			int left = 0, top = 0, right = 0, bottom = 0;
			heif_item_get_property_transform_crop_borders(ctx, id, prop, w, h, &left, &top, &right, &bottom);
			cropDisplayed(geometry, storedWidth, storedHeight,
			              PixelRect{left, top, w - left - right, h - top - bottom});
			break;
		}
		default:
			break;
		}
	}
	// A 'clap' covering the whole image (or one libheif cannot apply, which yields zero borders) crops nothing.
	if (geometry.crop && geometry.crop->x == 0 && geometry.crop->y == 0 && geometry.crop->width == storedWidth &&
	    geometry.crop->height == storedHeight)
	{
		geometry.crop.reset();
	}
	return geometry;
}

/// Whether two images present their stored pixels alike, comparing crops relative to their sizes.
bool presentsAlike(const ImageGeometry & a, int aw, int ah, const ImageGeometry & b, int bw, int bh)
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

class HeifCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx)
			return std::unexpected("Failed to allocate heif_context.");
		if (heif_context_read_from_memory_without_copy(ctx.get(), bytes.data(), bytes.size(), nullptr).code !=
		    heif_error_Ok)
		{
			return std::unexpected("Failed to parse HEIF container.");
		}
		heif_image_handle * handle = nullptr;
		if (heif_context_get_primary_image_handle(ctx.get(), &handle).code != heif_error_Ok || !handle)
		{
			return std::unexpected("Failed to get HEIF primary image handle.");
		}
		ImageProbeInfo info{heif_image_handle_get_width(handle), heif_image_handle_get_height(handle), std::nullopt,
		                    "HEIF"};

		const int nAux = heif_image_handle_get_number_of_auxiliary_images(handle, 0);
		if (nAux > 0)
		{
			std::vector<heif_item_id> ids(static_cast<size_t>(nAux));
			heif_image_handle_get_list_of_auxiliary_image_IDs(handle, 0, ids.data(), nAux);
			for (heif_item_id id : ids)
			{
				heif_image_handle * auxH = nullptr;
				if (heif_image_handle_get_auxiliary_image_handle(handle, id, &auxH).code == heif_error_Ok && auxH)
				{
					const char * auxType = nullptr;
					if (heif_image_handle_get_auxiliary_type(auxH, &auxType).code == heif_error_Ok && auxType)
					{
						if (std::strstr(auxType, "hdrgainmap") != nullptr)
						{
							GainMapParams p;
							p.gainMapMax = {2.0f, 2.0f, 2.0f};
							p.hdrCapacityMax = 2.0f;
							info.gainMap = p;
						}
						heif_image_handle_release_auxiliary_type(auxH, &auxType);
					}
					heif_image_handle_release(auxH);
				}
			}
		}
		heif_image_handle_release(handle);
		return info;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/, int maxDimension,
	                                                 bool decodeGainMap) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx)
			return std::unexpected("Failed to allocate heif_context.");
		if (heif_context_read_from_memory_without_copy(ctx.get(), bytes.data(), bytes.size(), nullptr).code !=
		    heif_error_Ok)
		{
			return std::unexpected("Failed to read HEIF container.");
		}

		heif_image_handle * handle = nullptr;
		if (heif_context_get_primary_image_handle(ctx.get(), &handle).code != heif_error_Ok || !handle)
		{
			return std::unexpected("Failed to get HEIF primary image handle.");
		}
		std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> hGuard(handle,
		                                                                                heif_image_handle_release);

		const bool hasAlpha = (heif_image_handle_has_alpha_channel(handle) != 0);
		const int bpp = heif_image_handle_get_luma_bits_per_pixel(handle);
		const bool use16 = (bpp > 8);

		const DecodingOptionsPtr decOpts = storedPixelsOptions();
		if (!decOpts)
			return std::unexpected("Failed to allocate heif_decoding_options.");

		heif_image * hImg = nullptr;
		const heif_chroma chroma = use16 ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA;
		if (heif_decode_image(handle, &hImg, heif_colorspace_RGB, chroma, decOpts.get()).code != heif_error_Ok || !hImg)
		{
			return std::unexpected("heif_decode_image failed.");
		}
		std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(hImg, heif_image_release);

		int stride = 0;
		const uint8_t * plane = heif_image_get_plane_readonly(hImg, heif_channel_interleaved, &stride);
		const int w = heif_image_get_width(hImg, heif_channel_interleaved);
		const int h = heif_image_get_height(hImg, heif_channel_interleaved);
		if (!plane || w <= 0 || h <= 0)
			return std::unexpected("HEIF decoded plane is empty.");

		ImageDocument doc;
		if (auto geometry = readTransformations(ctx.get(), heif_image_handle_get_item_id(handle), w, h, doc.ignored))
		{
			doc.geometry = *geometry;
		}
		uint32_t aspectH = 1, aspectV = 1;
		if (heif_image_handle_get_pixel_aspect_ratio(handle, &aspectH, &aspectV) != 0 && aspectH != aspectV)
		{
			doc.ignored.push_back(std::format("pixel aspect ratio {}:{}", aspectH, aspectV));
		}
		doc.primary.allocate(w, h, use16 ? PixelFormat::Rgba16 : PixelFormat::Rgba8, hasAlpha);
		if (use16)
		{
			const int shift = std::max(0, 16 - bpp);
			for (int y = 0; y < h; ++y)
			{
				const auto * s = reinterpret_cast<const uint16_t *>(plane + static_cast<size_t>(y) * stride);
				auto * d = reinterpret_cast<uint16_t *>(doc.primary.scanLine(y));
				for (int i = 0; i < w * 4; ++i)
					d[i] = static_cast<uint16_t>(s[i] << shift);
			}
		}
		else
		{
			for (int y = 0; y < h; ++y)
			{
				std::memcpy(doc.primary.scanLine(y), plane + static_cast<size_t>(y) * stride,
				            static_cast<size_t>(w) * 4);
			}
		}

		const size_t iccSize = heif_image_handle_get_raw_color_profile_size(handle);
		if (iccSize > 0)
		{
			std::vector<uint8_t> icc(iccSize);
			if (heif_image_handle_get_raw_color_profile(handle, icc.data()).code == heif_error_Ok)
			{
				doc.color = IccProfile{std::move(icc)};
			}
		}
		else
		{
			heif_color_profile_nclx * nclx = nullptr;
			if (heif_image_handle_get_nclx_color_profile(handle, &nclx).code == heif_error_Ok && nclx)
			{
				ParametricColor color =
				    colorFromCicp(nclx->color_primaries, nclx->transfer_characteristics, doc.ignored);
				heif_nclx_color_profile_free(nclx);
				if (heif_content_light_level clli{}; heif_image_handle_get_content_light_level(handle, &clli))
				{
					color.hdr.maxCllNits = clli.max_content_light_level;
					color.hdr.maxFallNits = clli.max_pic_average_light_level;
				}
				heif_mastering_display_colour_volume mdcv{};
				heif_decoded_mastering_display_colour_volume decoded{};
				if (heif_image_handle_get_mastering_display_colour_volume(handle, &mdcv) &&
				    heif_mastering_display_colour_volume_decode(&mdcv, &decoded).code == heif_error_Ok)
				{
					color.hdr.masteringMinNits = static_cast<float>(decoded.min_display_mastering_luminance);
					color.hdr.masteringMaxNits = static_cast<float>(decoded.max_display_mastering_luminance);
				}
				doc.color = color;
				recordUnknownHdrPeak(doc);
			}
		}

		if (decodeGainMap)
		{
			const int nAux = heif_image_handle_get_number_of_auxiliary_images(handle, 0);
			if (nAux > 0)
			{
				std::vector<heif_item_id> ids(static_cast<size_t>(nAux));
				heif_image_handle_get_list_of_auxiliary_image_IDs(handle, 0, ids.data(), nAux);
				for (heif_item_id id : ids)
				{
					heif_image_handle * auxH = nullptr;
					if (heif_image_handle_get_auxiliary_image_handle(handle, id, &auxH).code == heif_error_Ok && auxH)
					{
						const char * auxType = nullptr;
						bool isGm = false;
						if (heif_image_handle_get_auxiliary_type(auxH, &auxType).code == heif_error_Ok && auxType)
						{
							isGm = (std::strstr(auxType, "hdrgainmap") != nullptr);
							heif_image_handle_release_auxiliary_type(auxH, &auxType);
						}
						if (isGm)
						{
							heif_image * gmHImg = nullptr;
							if (heif_decode_image(auxH, &gmHImg, heif_colorspace_monochrome, heif_chroma_monochrome,
							                      decOpts.get())
							            .code == heif_error_Ok &&
							    gmHImg)
							{
								int gmStride = 0;
								const uint8_t * gmPlane =
								    heif_image_get_plane_readonly(gmHImg, heif_channel_Y, &gmStride);
								const int gw = heif_image_get_width(gmHImg, heif_channel_Y);
								const int gh = heif_image_get_height(gmHImg, heif_channel_Y);
								// A gain map without transformations of its own is stored like the image.
								const auto gmGeometry = readTransformations(
								    ctx.get(), heif_image_handle_get_item_id(auxH), gw, gh, doc.ignored);
								if (gmGeometry && !presentsAlike(*gmGeometry, gw, gh, doc.geometry, w, h))
								{
									doc.ignored.push_back(
									    "gain map stored in another orientation or crop than the image");
								}
								else if (gmPlane && gw > 0 && gh > 0)
								{
									GainMapData gm;
									gm.params.gainMapMax = {2.0f, 2.0f, 2.0f};
									gm.params.hdrCapacityMax = 2.0f;
									doc.guesses.push_back("Apple gain map parameters (assumed headroom of 2 stops)");
									gm.image.allocate(gw, gh, PixelFormat::Gray8, false);
									for (int y = 0; y < gh; ++y)
									{
										std::memcpy(gm.image.scanLine(y), gmPlane + static_cast<size_t>(y) * gmStride,
										            static_cast<size_t>(gw));
									}
									doc.gainMap = std::move(gm);
								}
								heif_image_release(gmHImg);
							}
						}
						heif_image_handle_release(auxH);
					}
				}
			}
		}

		if (maxDimension > 0)
		{
			doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
			scaleCrop(doc.geometry, w, h, doc.primary.width, doc.primary.height);
		}
		return doc;
	}
	std::expected<void, std::string> encode(const std::filesystem::path & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx)
			return std::unexpected("Failed to allocate heif_context.");

		heif_encoder * encoder = nullptr;
		if (heif_context_get_encoder_for_format(ctx.get(), heif_compression_HEVC, &encoder).code != heif_error_Ok ||
		    !encoder)
		{
			return std::unexpected("No HEVC encoder available in libheif.");
		}
		std::unique_ptr<heif_encoder, decltype(&heif_encoder_release)> encGuard(encoder, heif_encoder_release);

		if (settings.heicLossless)
			heif_encoder_set_lossless(encoder, 1);
		else
			heif_encoder_set_lossy_quality(encoder, std::clamp(settings.heicQuality, 1, 100));

		const ImageBuffer src = doc.primary.convertToRgba8();
		heif_image * hImg = nullptr;
		if (heif_image_create(src.width, src.height, heif_colorspace_RGB,
		                      src.hasAlpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB, &hImg)
		            .code != heif_error_Ok ||
		    !hImg)
		{
			return std::unexpected("heif_image_create failed.");
		}
		std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(hImg, heif_image_release);

		if (heif_image_add_plane(hImg, heif_channel_interleaved, src.width, src.height, 8).code != heif_error_Ok)
		{
			return std::unexpected("heif_image_add_plane failed.");
		}
		int stride = 0;
		uint8_t * dst = heif_image_get_plane(hImg, heif_channel_interleaved, &stride);
		if (src.hasAlpha)
		{
			for (int y = 0; y < src.height; ++y)
			{
				std::memcpy(dst + static_cast<size_t>(y) * stride, src.constScanLine(y),
				            static_cast<size_t>(src.width) * 4);
			}
		}
		else
		{
			const std::vector<uint8_t> rgb = stripAlphaToRgb8(src);
			for (int y = 0; y < src.height; ++y)
			{
				std::memcpy(dst + static_cast<size_t>(y) * stride, rgb.data() + static_cast<size_t>(y) * src.width * 3,
				            static_cast<size_t>(src.width) * 3);
			}
		}

		if (const std::span<const uint8_t> icc = iccBytes(doc.color); !settings.stripIcc && !icc.empty())
		{
			heif_image_set_raw_color_profile(hImg, "prof", icc.data(), icc.size());
		}

		// libheif writes 'irot'/'imir' for the orientation; the pixels are encoded as stored.
		std::unique_ptr<heif_encoding_options, decltype(&heif_encoding_options_free)> encOpts(
		    heif_encoding_options_alloc(), heif_encoding_options_free);
		if (!encOpts)
			return std::unexpected("Failed to allocate heif_encoding_options.");
		encOpts->image_orientation = static_cast<heif_orientation>(doc.geometry.orientation);

		heif_image_handle * outHandle = nullptr;
		const heif_error encErr = heif_context_encode_image(ctx.get(), hImg, encoder, encOpts.get(), &outHandle);
		if (encErr.code != heif_error_Ok)
		{
			return std::unexpected(std::string("heif_context_encode_image failed: ") +
			                       (encErr.message ? encErr.message : "unknown"));
		}
		if (outHandle)
		{
			if (const auto exifBlob = meta.encodeExifBlob(); !exifBlob.empty())
			{
				heif_context_add_exif_metadata(ctx.get(), outHandle, exifBlob.data(),
				                               static_cast<int>(exifBlob.size()));
			}
			if (const auto xmpBlob = meta.encodeXmpBlob(); !xmpBlob.empty())
			{
				heif_context_add_XMP_metadata(ctx.get(), outHandle, xmpBlob.data(), static_cast<int>(xmpBlob.size()));
			}
			heif_image_handle_release(outHandle);
		}

		const heif_error wrErr = heif_context_write_to_file(ctx.get(), dstPath.c_str());
		if (wrErr.code != heif_error_Ok)
		{
			return std::unexpected(std::string("heif_context_write_to_file failed: ") +
			                       (wrErr.message ? wrErr.message : "unknown"));
		}
		return {};
	}
};

} // namespace

const FormatCodec & heifCodec()
{
	static const HeifCodec kInstance;
	return kInstance;
}

} // namespace clona::io::codecs
