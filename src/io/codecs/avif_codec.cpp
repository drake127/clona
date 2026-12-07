#include "codec_base.h"

#include <avif/avif.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

gain_map_params from_avif_gain_map(const avifGainMap & gm)
{
	auto s_rat = [](avifSignedFraction f) -> float
	{ return (f.d != 0) ? static_cast<float>(static_cast<double>(f.n) / static_cast<double>(f.d)) : 0.0f; };
	auto u_rat = [](avifUnsignedFraction f) -> float
	{ return (f.d != 0) ? static_cast<float>(static_cast<double>(f.n) / static_cast<double>(f.d)) : 0.0f; };

	gain_map_params p;
	for (int c = 0; c < 3; ++c)
	{
		p.gain_map_min[c] = s_rat(gm.gainMapMin[c]);
		p.gain_map_max[c] = s_rat(gm.gainMapMax[c]);
		p.gamma[c] = std::max(u_rat(gm.gainMapGamma[c]), 0.01f);
		p.offset_sdr[c] = s_rat(gm.baseOffset[c]);
		p.offset_hdr[c] = s_rat(gm.alternateOffset[c]);
	}
	p.hdr_capacity_min = u_rat(gm.baseHdrHeadroom);
	p.hdr_capacity_max = u_rat(gm.alternateHdrHeadroom);
	p.base_is_hdr = (p.hdr_capacity_min > p.hdr_capacity_max);
	p.use_base_color_space = (gm.useBaseColorSpace == AVIF_TRUE);
	p.is_multichannel = (p.gain_map_min[0] != p.gain_map_min[1] || p.gain_map_min[0] != p.gain_map_min[2] ||
	                     p.gain_map_max[0] != p.gain_map_max[1] || p.gain_map_max[0] != p.gain_map_max[2]);
	return p;
}

image_buffer avif_image_to_buffer(const avifImage * avif, bool prefer_gray = false)
{
	image_buffer out;
	if (!avif || avif->width == 0 || avif->height == 0)
		return out;

	if (prefer_gray && avif->yuvFormat == AVIF_PIXEL_FORMAT_YUV400 && avif->yuvPlanes[AVIF_CHAN_Y])
	{
		out.allocate(static_cast<int>(avif->width), static_cast<int>(avif->height), pixel_format::gray8, false);
		const int shift = (avif->depth > 8) ? static_cast<int>(avif->depth - 8) : 0;
		for (uint32_t y = 0; y < avif->height; ++y)
		{
			uint8_t * dst = out.scan_line(static_cast<int>(y));
			if (avif->depth <= 8)
			{
				std::memcpy(dst, avif->yuvPlanes[AVIF_CHAN_Y] + y * avif->yuvRowBytes[AVIF_CHAN_Y], avif->width);
			}
			else
			{
				const auto * src = reinterpret_cast<const uint16_t *>(avif->yuvPlanes[AVIF_CHAN_Y] +
				                                                      y * avif->yuvRowBytes[AVIF_CHAN_Y]);
				for (uint32_t x = 0; x < avif->width; ++x)
				{
					dst[x] = static_cast<uint8_t>(std::min<uint32_t>(src[x] >> shift, 255));
				}
			}
		}
		return out;
	}

	const bool use16 = (avif->depth > 8);
	out.allocate(static_cast<int>(avif->width), static_cast<int>(avif->height),
	             use16 ? pixel_format::rgba16 : pixel_format::rgba8, avif->alphaPlane != nullptr);

	avifRGBImage rgb{};
	avifRGBImageSetDefaults(&rgb, avif);
	rgb.format = AVIF_RGB_FORMAT_RGBA;
	rgb.depth = use16 ? 16 : 8;
	rgb.pixels = out.raw_data();
	rgb.rowBytes = static_cast<uint32_t>(out.stride_bytes());
	if (avifImageYUVToRGB(avif, &rgb) != AVIF_RESULT_OK)
		return {};
	return out;
}

avif_decode_error libavif_error(const avifDecoder & dec, avifResult res)
{
	return avif_decode_error(std::format("libavif: {} ({})", avifResultToString(res), dec.diag.error), res);
}

/// 'irot' turns anti-clockwise in quarter turns; as an orientation that turns clockwise.
orientation orientation_for_irot(int angle) noexcept
{
	switch (angle & 3)
	{
	case 1:
		return orientation::rotate270;
	case 2:
		return orientation::rotate180;
	case 3:
		return orientation::rotate90;
	default:
		return orientation::normal;
	}
}

/// Composes the AVIF transformative properties into a geometry for the stored pixels. libavif does not
/// record their order, so the order MIAF requires is assumed: 'clap', then 'irot', then 'imir'.
image_geometry read_transformations(const avifImage & img, std::vector<std::string> & ignored)
{
	image_geometry geometry;
	if (img.transformFlags & AVIF_TRANSFORM_CLAP)
	{
		avifCropRect rect{};
		avifDiagnostics diag{};
		if (!avifCropRectFromCleanApertureBox(&rect, &img.clap, img.width, img.height, &diag))
		{
			ignored.push_back("invalid 'clap' crop");
		}
		else if (rect.x != 0 || rect.y != 0 || rect.width != img.width || rect.height != img.height)
		{
			geometry.crop = pixel_rect{static_cast<int>(rect.x), static_cast<int>(rect.y), static_cast<int>(rect.width),
			                           static_cast<int>(rect.height)};
		}
	}
	if (img.transformFlags & AVIF_TRANSFORM_IROT)
	{
		geometry.orientation = compose_orientations(geometry.orientation, orientation_for_irot(img.irot.angle));
	}
	if (img.transformFlags & AVIF_TRANSFORM_IMIR)
	{
		// Axis 0 exchanges the top and bottom, axis 1 the left and right.
		geometry.orientation = compose_orientations(
		    geometry.orientation, img.imir.axis == 0 ? orientation::mirror_vertical : orientation::mirror_horizontal);
	}
	if ((img.transformFlags & AVIF_TRANSFORM_PASP) && img.pasp.hSpacing != img.pasp.vSpacing)
	{
		ignored.push_back(std::format("pixel aspect ratio {}:{}", img.pasp.hSpacing, img.pasp.vSpacing));
	}
	return geometry;
}

/// Writes @p target as 'irot' followed by an optional left-right 'imir'.
void write_orientation(avifImage & img, orientation target) noexcept
{
	img.transformFlags &= ~static_cast<avifTransformFlags>(AVIF_TRANSFORM_IROT | AVIF_TRANSFORM_IMIR);
	for (int angle = 0; angle < 4; ++angle)
	{
		for (const bool mirror : {false, true})
		{
			const orientation candidate = compose_orientations(
			    orientation_for_irot(angle), mirror ? orientation::mirror_horizontal : orientation::normal);
			if (candidate != target)
				continue;
			if (angle != 0)
			{
				img.transformFlags |= AVIF_TRANSFORM_IROT;
				img.irot.angle = static_cast<uint8_t>(angle);
			}
			if (mirror)
			{
				img.transformFlags |= AVIF_TRANSFORM_IMIR;
				img.imir.axis = 1;
			}
			return;
		}
	}
}

class avif_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/,
	                      const image_metadata & /*metadata*/, const std::optional<image_region> & /*region*/,
	                      std::stop_token stop) const override
	{
		std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)> dec(avifDecoderCreate(), avifDecoderDestroy);
		if (!dec)
			throw std::bad_alloc();

		dec->maxThreads = 4;
		dec->imageContentToDecode = AVIF_IMAGE_CONTENT_COLOR_AND_ALPHA | AVIF_IMAGE_CONTENT_GAIN_MAP;

		avifResult res = avifDecoderSetIOMemory(dec.get(), bytes.data(), bytes.size());
		if (res == AVIF_RESULT_OK)
			res = avifDecoderParse(dec.get());
		throw_if_stopped(stop);
		if (res == AVIF_RESULT_OK)
			res = avifDecoderNextImage(dec.get());
		if (res != AVIF_RESULT_OK)
			throw libavif_error(*dec, res);
		throw_if_stopped(stop);

		image_document doc;
		doc.primary = avif_image_to_buffer(dec->image, false);
		if (doc.primary.is_empty())
			throw avif_decode_error("libavif: YUV to RGB conversion failed.", AVIF_RESULT_OK);
		// libavif leaves the pixels as stored; a gain map must have the same transformations as its image.
		doc.geometry = read_transformations(*dec->image, doc.ignored);

		if (dec->image->icc.data && dec->image->icc.size > 0)
		{
			doc.color =
			    icc_profile{std::vector<uint8_t>(dec->image->icc.data, dec->image->icc.data + dec->image->icc.size)};
		}
		else
		{
			parametric_color color =
			    color_from_cicp(dec->image->colorPrimaries, dec->image->transferCharacteristics, doc.ignored);
			color.hdr.max_cll_nits = dec->image->clli.maxCLL;
			color.hdr.max_fall_nits = dec->image->clli.maxPALL;
			doc.color = color;
			record_unknown_hdr_peak(doc);
		}

		if (dec->image->gainMap && dec->image->gainMap->image)
		{
			gain_map_params params = from_avif_gain_map(*dec->image->gainMap);
			image_buffer gm_img = avif_image_to_buffer(dec->image->gainMap->image, !params.is_multichannel);
			if (!gm_img.is_empty())
				doc.gain_map = gain_map_data{params, std::move(gm_img)};
		}
		return doc;
	}

	void encode(const std::filesystem::path & dst_path, const image_document & doc, const export_settings & settings,
	            const prepared_metadata & meta) const override
	{
		const bool lossless = settings.avif_lossless;
		const uint32_t depth = (!lossless && doc.primary.format() != pixel_format::rgba8) ? 10 : 8;

		std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
		    avifImageCreate(static_cast<uint32_t>(doc.primary.width()), static_cast<uint32_t>(doc.primary.height()),
			                depth, lossless ? AVIF_PIXEL_FORMAT_YUV444 : AVIF_PIXEL_FORMAT_YUV420),
		    avifImageDestroy);
		if (!img)
			throw encode_error("Failed to allocate avifImage.");

		img->yuvRange = AVIF_RANGE_FULL;
		img->matrixCoefficients = lossless ? AVIF_MATRIX_COEFFICIENTS_IDENTITY : AVIF_MATRIX_COEFFICIENTS_BT601;
		// color_primaries and transfer_function are numbered by their CICP code points. An ICC profile describes the
		// color by itself.
		const auto * parametric = std::get_if<parametric_color>(&doc.color);
		img->colorPrimaries =
		    parametric ? static_cast<avifColorPrimaries>(parametric->primaries) : AVIF_COLOR_PRIMARIES_UNSPECIFIED;
		img->transferCharacteristics = parametric ? static_cast<avifTransferCharacteristics>(parametric->transfer)
		                                          : AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED;

		if (const std::span<const uint8_t> icc = icc_bytes(doc.color); !settings.strip_icc && !icc.empty())
		{
			(void)avifImageSetProfileICC(img.get(), icc.data(), icc.size());
		}
		if (const auto exif_blob = meta.encode_exif_blob(); !exif_blob.empty())
		{
			(void)avifImageSetMetadataExif(img.get(), exif_blob.data(), exif_blob.size());
		}
		// After the Exif, which libavif parses for an orientation of its own: the geometry is authoritative.
		write_orientation(*img, doc.geometry.orientation);
		if (const auto xmp_blob = meta.encode_xmp_blob(); !xmp_blob.empty())
		{
			(void)avifImageSetMetadataXMP(img.get(), xmp_blob.data(), xmp_blob.size());
		}

		const image_buffer src = (depth > 8) ? doc.primary.convert_to_rgba16() : doc.primary.convert_to_rgba8();
		avifRGBImage rgb{};
		avifRGBImageSetDefaults(&rgb, img.get());
		rgb.format = AVIF_RGB_FORMAT_RGBA;
		rgb.depth = (depth > 8) ? 16 : 8;
		rgb.ignoreAlpha = doc.primary.has_alpha() ? AVIF_FALSE : AVIF_TRUE;
		rgb.pixels = const_cast<uint8_t *>(src.raw_data());
		rgb.rowBytes = static_cast<uint32_t>(src.stride_bytes());
		if (avifImageRGBToYUV(img.get(), &rgb) != AVIF_RESULT_OK)
		{
			throw encode_error("avifImageRGBToYUV failed.");
		}

		if (doc.gain_map)
		{
			avifGainMap * gm = avifGainMapCreate();
			if (!gm)
				throw encode_error("avifGainMapCreate failed.");
			img->gainMap = gm;

			const gain_map_params & p = doc.gain_map->params;
			bool representable = avifDoubleToUnsignedFraction(p.hdr_capacity_min, &gm->baseHdrHeadroom) &&
			                     avifDoubleToUnsignedFraction(p.hdr_capacity_max, &gm->alternateHdrHeadroom);
			for (int c = 0; c < 3 && representable; ++c)
			{
				representable = avifDoubleToSignedFraction(p.gain_map_min[c], &gm->gainMapMin[c]) &&
				                avifDoubleToSignedFraction(p.gain_map_max[c], &gm->gainMapMax[c]) &&
				                avifDoubleToUnsignedFraction(std::max(p.gamma[c], 0.01f), &gm->gainMapGamma[c]) &&
				                avifDoubleToSignedFraction(p.offset_sdr[c], &gm->baseOffset[c]) &&
				                avifDoubleToSignedFraction(p.offset_hdr[c], &gm->alternateOffset[c]);
			}
			if (!representable)
				throw encode_error("Gain map parameters cannot be stored as AVIF fractions.");
			gm->useBaseColorSpace = p.use_base_color_space ? AVIF_TRUE : AVIF_FALSE;

			const bool is_gray = (doc.gain_map->image.format() == pixel_format::gray8);
			gm->image = avifImageCreate(static_cast<uint32_t>(doc.gain_map->image.width()),
			                            static_cast<uint32_t>(doc.gain_map->image.height()), 8,
			                            is_gray ? AVIF_PIXEL_FORMAT_YUV400 : AVIF_PIXEL_FORMAT_YUV444);
			if (!gm->image)
				throw encode_error("Failed to allocate AVIF gain map image.");
			gm->image->yuvRange = AVIF_RANGE_FULL;
			gm->image->colorPrimaries = AVIF_COLOR_PRIMARIES_UNSPECIFIED;
			gm->image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
			gm->image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT601;

			if (is_gray)
			{
				if (avifImageAllocatePlanes(gm->image, AVIF_PLANES_YUV) != AVIF_RESULT_OK)
				{
					throw encode_error("avifImageAllocatePlanes (gain map) failed.");
				}
				for (int y = 0; y < doc.gain_map->image.height(); ++y)
				{
					std::memcpy(gm->image->yuvPlanes[AVIF_CHAN_Y] + y * gm->image->yuvRowBytes[AVIF_CHAN_Y],
					            doc.gain_map->image.const_scan_line(y),
					            static_cast<size_t>(doc.gain_map->image.width()));
				}
			}
			else
			{
				const image_buffer gm_rgba = doc.gain_map->image.convert_to_rgba8();
				avifRGBImage gm_rgb{};
				avifRGBImageSetDefaults(&gm_rgb, gm->image);
				gm_rgb.format = AVIF_RGB_FORMAT_RGBA;
				gm_rgb.depth = 8;
				gm_rgb.ignoreAlpha = AVIF_TRUE;
				gm_rgb.pixels = const_cast<uint8_t *>(gm_rgba.raw_data());
				gm_rgb.rowBytes = static_cast<uint32_t>(gm_rgba.stride_bytes());
				if (avifImageRGBToYUV(gm->image, &gm_rgb) != AVIF_RESULT_OK)
				{
					throw encode_error("avifImageRGBToYUV (gain map) failed.");
				}
			}
		}

		std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> enc(avifEncoderCreate(), avifEncoderDestroy);
		if (!enc)
			throw encode_error("avifEncoderCreate failed.");
		enc->maxThreads = 4;
		enc->speed = 6;
		enc->quality = lossless ? AVIF_QUALITY_LOSSLESS : std::clamp(settings.avif_quality, 0, 100);
		enc->qualityAlpha = enc->quality;
		enc->qualityGainMap = 95;

		avifRWData out_data = AVIF_DATA_EMPTY;
		const std::unique_ptr<avifRWData, decltype(&avifRWDataFree)> out_guard(&out_data, avifRWDataFree);
		const avifResult res = avifEncoderWrite(enc.get(), img.get(), &out_data);
		if (res != AVIF_RESULT_OK)
			throw encode_error(std::string("avifEncoderWrite failed: ") + avifResultToString(res));
		write_whole_file(dst_path, {out_data.data, out_data.size});
	}
};

} // namespace

const format_codec & avif_codec()
{
	static const avif_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
