#include "codec_base.h"

#include <avif/avif.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <string>
#include <vector>

namespace clona::codecs
{

namespace
{

GainMapParams fromAvifGainMap(const avifGainMap & gm)
{
	auto sRat = [](avifSignedFraction f) -> float
	{ return (f.d != 0) ? static_cast<float>(static_cast<double>(f.n) / static_cast<double>(f.d)) : 0.0f; };
	auto uRat = [](avifUnsignedFraction f) -> float
	{ return (f.d != 0) ? static_cast<float>(static_cast<double>(f.n) / static_cast<double>(f.d)) : 0.0f; };

	GainMapParams p;
	for (int c = 0; c < 3; ++c)
	{
		p.gainMapMin[c] = sRat(gm.gainMapMin[c]);
		p.gainMapMax[c] = sRat(gm.gainMapMax[c]);
		p.gamma[c] = std::max(uRat(gm.gainMapGamma[c]), 0.01f);
		p.offsetSdr[c] = sRat(gm.baseOffset[c]);
		p.offsetHdr[c] = sRat(gm.alternateOffset[c]);
	}
	p.hdrCapacityMin = uRat(gm.baseHdrHeadroom);
	p.hdrCapacityMax = uRat(gm.alternateHdrHeadroom);
	p.baseIsHdr = (p.hdrCapacityMin > p.hdrCapacityMax);
	p.useBaseColorSpace = (gm.useBaseColorSpace == AVIF_TRUE);
	p.isMultichannel = (p.gainMapMin[0] != p.gainMapMin[1] || p.gainMapMin[0] != p.gainMapMin[2] ||
	                    p.gainMapMax[0] != p.gainMapMax[1] || p.gainMapMax[0] != p.gainMapMax[2]);
	return p;
}

ImageBuffer avifImageToBuffer(const avifImage * avif, bool preferGray = false)
{
	ImageBuffer out;
	if (!avif || avif->width == 0 || avif->height == 0) return out;

	if (preferGray && avif->yuvFormat == AVIF_PIXEL_FORMAT_YUV400 && avif->yuvPlanes[AVIF_CHAN_Y])
	{
		out.allocate(static_cast<int>(avif->width), static_cast<int>(avif->height), PixelFormat::Gray8, false);
		const int shift = (avif->depth > 8) ? static_cast<int>(avif->depth - 8) : 0;
		for (uint32_t y = 0; y < avif->height; ++y)
		{
			uint8_t * dst = out.scanLine(static_cast<int>(y));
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
	             use16 ? PixelFormat::Rgba16 : PixelFormat::Rgba8, avif->alphaPlane != nullptr);

	avifRGBImage rgb{};
	avifRGBImageSetDefaults(&rgb, avif);
	rgb.format = AVIF_RGB_FORMAT_RGBA;
	rgb.depth = use16 ? 16 : 8;
	rgb.pixels = out.rawData();
	rgb.rowBytes = static_cast<uint32_t>(out.strideBytes);
	if (avifImageYUVToRGB(avif, &rgb) != AVIF_RESULT_OK) return {};
	return out;
}

/// 'irot' turns anti-clockwise in quarter turns; as an orientation that turns clockwise.
Orientation orientationForIrot(int angle) noexcept
{
	switch (angle & 3)
	{
	case 1:
		return Orientation::Rotate270;
	case 2:
		return Orientation::Rotate180;
	case 3:
		return Orientation::Rotate90;
	default:
		return Orientation::Normal;
	}
}

/// Composes the AVIF transformative properties into a geometry for the stored pixels. libavif does not
/// record their order, so the order MIAF requires is assumed: 'clap', then 'irot', then 'imir'.
ImageGeometry readTransformations(const avifImage & img, std::vector<std::string> & ignored)
{
	ImageGeometry geometry;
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
			geometry.crop = PixelRect{static_cast<int>(rect.x), static_cast<int>(rect.y), static_cast<int>(rect.width),
			                          static_cast<int>(rect.height)};
		}
	}
	if (img.transformFlags & AVIF_TRANSFORM_IROT)
	{
		geometry.orientation = composeOrientations(geometry.orientation, orientationForIrot(img.irot.angle));
	}
	if (img.transformFlags & AVIF_TRANSFORM_IMIR)
	{
		// Axis 0 exchanges the top and bottom, axis 1 the left and right.
		geometry.orientation = composeOrientations(
		    geometry.orientation, img.imir.axis == 0 ? Orientation::MirrorVertical : Orientation::MirrorHorizontal);
	}
	if ((img.transformFlags & AVIF_TRANSFORM_PASP) && img.pasp.hSpacing != img.pasp.vSpacing)
	{
		ignored.push_back(std::format("pixel aspect ratio {}:{}", img.pasp.hSpacing, img.pasp.vSpacing));
	}
	return geometry;
}

/// Writes @p orientation as 'irot' followed by an optional left-right 'imir'.
void writeOrientation(avifImage & img, Orientation orientation) noexcept
{
	img.transformFlags &= ~static_cast<avifTransformFlags>(AVIF_TRANSFORM_IROT | AVIF_TRANSFORM_IMIR);
	for (int angle = 0; angle < 4; ++angle)
	{
		for (const bool mirror : {false, true})
		{
			const Orientation candidate = composeOrientations(
			    orientationForIrot(angle), mirror ? Orientation::MirrorHorizontal : Orientation::Normal);
			if (candidate != orientation) continue;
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

class AvifCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }
	bool preservesGainMap() const noexcept override { return true; }
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const QString & /*path*/) const override
	{
		std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)> dec(avifDecoderCreate(), avifDecoderDestroy);
		if (!dec) return std::unexpected("Failed to create avifDecoder.");

		dec->imageContentToDecode = AVIF_IMAGE_CONTENT_ALL;
		if (avifDecoderSetIOMemory(dec.get(), bytes.data(), bytes.size()) != AVIF_RESULT_OK ||
		    avifDecoderParse(dec.get()) != AVIF_RESULT_OK)
		{
			return std::unexpected("Failed to parse AVIF header.");
		}

		std::vector<std::string> ignored;
		const ImageGeometry geometry = readTransformations(*dec->image, ignored);
		const int w = static_cast<int>(dec->image->width);
		const int h = static_cast<int>(dec->image->height);
		ImageProbeInfo info{geometry.displayWidth(w, h), geometry.displayHeight(w, h), std::nullopt, "AVIF"};
		if (dec->image->gainMap) info.gainMap = fromAvifGainMap(*dec->image->gainMap);
		return info;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes, const QString & /*path*/,
	                                                 int maxDimension, bool decodeGainMap) const override
	{
		std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)> dec(avifDecoderCreate(), avifDecoderDestroy);
		if (!dec) return std::unexpected("Failed to create avifDecoder.");

		dec->maxThreads = 4;
		dec->imageContentToDecode = decodeGainMap ? (AVIF_IMAGE_CONTENT_COLOR_AND_ALPHA | AVIF_IMAGE_CONTENT_GAIN_MAP)
		                                          : AVIF_IMAGE_CONTENT_COLOR_AND_ALPHA;

		if (avifDecoderSetIOMemory(dec.get(), bytes.data(), bytes.size()) != AVIF_RESULT_OK ||
		    avifDecoderParse(dec.get()) != AVIF_RESULT_OK || avifDecoderNextImage(dec.get()) != AVIF_RESULT_OK)
		{
			return std::unexpected("Failed to decode AVIF image.");
		}

		ImageDocument doc;
		doc.primary = avifImageToBuffer(dec->image, false);
		if (doc.primary.isEmpty()) return std::unexpected("AVIF YUV->RGB conversion failed.");
		// libavif leaves the pixels as stored; a gain map must have the same transformations as its image.
		doc.geometry = readTransformations(*dec->image, doc.ignored);

		if (dec->image->icc.data && dec->image->icc.size > 0)
		{
			doc.color =
			    IccProfile{std::vector<uint8_t>(dec->image->icc.data, dec->image->icc.data + dec->image->icc.size)};
		}
		else
		{
			ParametricColor parametric;
			if (dec->image->colorPrimaries == AVIF_COLOR_PRIMARIES_SMPTE432)
			{
				parametric.primaries = ColorPrimaries::DisplayP3;
			}
			else if (dec->image->colorPrimaries == AVIF_COLOR_PRIMARIES_BT2020)
			{
				parametric.primaries = ColorPrimaries::Bt2020;
			}
			if (dec->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_LINEAR)
			{
				parametric.transfer = TransferFunction::Linear;
			}
			doc.color = parametric;
			reportUnappliedCicp(dec->image->colorPrimaries, dec->image->transferCharacteristics, doc.ignored);
		}

		if (decodeGainMap && dec->image->gainMap && dec->image->gainMap->image)
		{
			GainMapParams params = fromAvifGainMap(*dec->image->gainMap);
			ImageBuffer gmImg = avifImageToBuffer(dec->image->gainMap->image, !params.isMultichannel);
			if (!gmImg.isEmpty()) doc.gainMap = GainMapData{params, std::move(gmImg), {}};
		}

		if (maxDimension > 0)
		{
			const int w = doc.primary.width;
			const int h = doc.primary.height;
			doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
			scaleCrop(doc.geometry, w, h, doc.primary.width, doc.primary.height);
		}
		return doc;
	}

	std::expected<void, std::string> encode(const QString & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		const bool lossless = settings.avifLossless;
		const uint32_t depth = (!lossless && doc.primary.format != PixelFormat::Rgba8) ? 10 : 8;

		std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
		    avifImageCreate(static_cast<uint32_t>(doc.primary.width), static_cast<uint32_t>(doc.primary.height), depth,
			                lossless ? AVIF_PIXEL_FORMAT_YUV444 : AVIF_PIXEL_FORMAT_YUV420),
		    avifImageDestroy);
		if (!img) return std::unexpected("Failed to allocate avifImage.");

		img->yuvRange = AVIF_RANGE_FULL;
		img->matrixCoefficients = lossless ? AVIF_MATRIX_COEFFICIENTS_IDENTITY : AVIF_MATRIX_COEFFICIENTS_BT601;
		// ColorPrimaries and TransferFunction are numbered by their CICP code points. An ICC profile describes the
		// color by itself.
		const auto * parametric = std::get_if<ParametricColor>(&doc.color);
		img->colorPrimaries =
		    parametric ? static_cast<avifColorPrimaries>(parametric->primaries) : AVIF_COLOR_PRIMARIES_UNSPECIFIED;
		img->transferCharacteristics = parametric ? static_cast<avifTransferCharacteristics>(parametric->transfer)
		                                          : AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED;

		if (const std::span<const uint8_t> icc = iccBytes(doc.color); !settings.stripIcc && !icc.empty())
		{
			(void)avifImageSetProfileICC(img.get(), icc.data(), icc.size());
		}
		if (const auto exifBlob = meta.encodeExifBlob(); !exifBlob.empty())
		{
			(void)avifImageSetMetadataExif(img.get(), exifBlob.data(), exifBlob.size());
		}
		// After the Exif, which libavif parses for an orientation of its own: the geometry is authoritative.
		writeOrientation(*img, doc.geometry.orientation);
		if (const auto xmpBlob = meta.encodeXmpBlob(); !xmpBlob.empty())
		{
			(void)avifImageSetMetadataXMP(img.get(), xmpBlob.data(), xmpBlob.size());
		}

		const ImageBuffer src = (depth > 8) ? doc.primary.convertToRgba16() : doc.primary.convertToRgba8();
		avifRGBImage rgb{};
		avifRGBImageSetDefaults(&rgb, img.get());
		rgb.format = AVIF_RGB_FORMAT_RGBA;
		rgb.depth = (depth > 8) ? 16 : 8;
		rgb.ignoreAlpha = doc.primary.hasAlpha ? AVIF_FALSE : AVIF_TRUE;
		rgb.pixels = const_cast<uint8_t *>(src.rawData());
		rgb.rowBytes = static_cast<uint32_t>(src.strideBytes);
		if (avifImageRGBToYUV(img.get(), &rgb) != AVIF_RESULT_OK)
		{
			return std::unexpected("avifImageRGBToYUV failed.");
		}

		if (doc.gainMap)
		{
			avifGainMap * gm = avifGainMapCreate();
			if (!gm) return std::unexpected("avifGainMapCreate failed.");
			img->gainMap = gm;

			const GainMapParams & p = doc.gainMap->params;
			bool representable = avifDoubleToUnsignedFraction(p.hdrCapacityMin, &gm->baseHdrHeadroom) &&
			                     avifDoubleToUnsignedFraction(p.hdrCapacityMax, &gm->alternateHdrHeadroom);
			for (int c = 0; c < 3 && representable; ++c)
			{
				representable = avifDoubleToSignedFraction(p.gainMapMin[c], &gm->gainMapMin[c]) &&
				                avifDoubleToSignedFraction(p.gainMapMax[c], &gm->gainMapMax[c]) &&
				                avifDoubleToUnsignedFraction(std::max(p.gamma[c], 0.01f), &gm->gainMapGamma[c]) &&
				                avifDoubleToSignedFraction(p.offsetSdr[c], &gm->baseOffset[c]) &&
				                avifDoubleToSignedFraction(p.offsetHdr[c], &gm->alternateOffset[c]);
			}
			if (!representable) return std::unexpected("Gain map parameters cannot be stored as AVIF fractions.");
			gm->useBaseColorSpace = p.useBaseColorSpace ? AVIF_TRUE : AVIF_FALSE;

			const bool isGray = (doc.gainMap->image.format == PixelFormat::Gray8);
			gm->image = avifImageCreate(static_cast<uint32_t>(doc.gainMap->image.width),
			                            static_cast<uint32_t>(doc.gainMap->image.height), 8,
			                            isGray ? AVIF_PIXEL_FORMAT_YUV400 : AVIF_PIXEL_FORMAT_YUV444);
			if (!gm->image) return std::unexpected("Failed to allocate AVIF gain map image.");
			gm->image->yuvRange = AVIF_RANGE_FULL;
			gm->image->colorPrimaries = AVIF_COLOR_PRIMARIES_UNSPECIFIED;
			gm->image->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
			gm->image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT601;

			if (isGray)
			{
				if (avifImageAllocatePlanes(gm->image, AVIF_PLANES_YUV) != AVIF_RESULT_OK)
				{
					return std::unexpected("avifImageAllocatePlanes (gain map) failed.");
				}
				for (int y = 0; y < doc.gainMap->image.height; ++y)
				{
					std::memcpy(gm->image->yuvPlanes[AVIF_CHAN_Y] + y * gm->image->yuvRowBytes[AVIF_CHAN_Y],
					            doc.gainMap->image.constScanLine(y), static_cast<size_t>(doc.gainMap->image.width));
				}
			}
			else
			{
				const ImageBuffer gmRgba = doc.gainMap->image.convertToRgba8();
				avifRGBImage gmRgb{};
				avifRGBImageSetDefaults(&gmRgb, gm->image);
				gmRgb.format = AVIF_RGB_FORMAT_RGBA;
				gmRgb.depth = 8;
				gmRgb.ignoreAlpha = AVIF_TRUE;
				gmRgb.pixels = const_cast<uint8_t *>(gmRgba.rawData());
				gmRgb.rowBytes = static_cast<uint32_t>(gmRgba.strideBytes);
				if (avifImageRGBToYUV(gm->image, &gmRgb) != AVIF_RESULT_OK)
				{
					return std::unexpected("avifImageRGBToYUV (gain map) failed.");
				}
			}
		}

		std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> enc(avifEncoderCreate(), avifEncoderDestroy);
		if (!enc) return std::unexpected("avifEncoderCreate failed.");
		enc->maxThreads = 4;
		enc->speed = 6;
		enc->quality = lossless ? AVIF_QUALITY_LOSSLESS : std::clamp(settings.avifQuality, 0, 100);
		enc->qualityAlpha = enc->quality;
		enc->qualityGainMap = 95;

		avifRWData outData = AVIF_DATA_EMPTY;
		const avifResult res = avifEncoderWrite(enc.get(), img.get(), &outData);
		if (res != AVIF_RESULT_OK)
		{
			avifRWDataFree(&outData);
			return std::unexpected(std::string("avifEncoderWrite failed: ") + avifResultToString(res));
		}
		auto wr = writeWholeFile(dstPath, {outData.data, outData.size});
		avifRWDataFree(&outData);
		return wr;
	}
};

} // namespace

const FormatCodec & avifCodec()
{
	static const AvifCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
