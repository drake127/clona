#include "codec_base.h"

#include <avif/avif.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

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

class AvifCodec final : public FormatCodec
{
public:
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

		ImageProbeInfo info{static_cast<int>(dec->image->width), static_cast<int>(dec->image->height), std::nullopt,
		                    "AVIF"};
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

		if (dec->image->icc.data && dec->image->icc.size > 0)
		{
			doc.color.iccProfile.assign(dec->image->icc.data, dec->image->icc.data + dec->image->icc.size);
		}
		else
		{
			if (dec->image->colorPrimaries == AVIF_COLOR_PRIMARIES_SMPTE432)
			{
				doc.color.primaries = ColorPrimaries::DisplayP3;
			}
			else if (dec->image->colorPrimaries == AVIF_COLOR_PRIMARIES_BT2020)
			{
				doc.color.primaries = ColorPrimaries::Bt2020;
			}
			doc.color.isLinear = (dec->image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_LINEAR);
		}
		populateColorDescription(doc.color);

		if (decodeGainMap && dec->image->gainMap && dec->image->gainMap->image)
		{
			GainMapParams params = fromAvifGainMap(*dec->image->gainMap);
			ImageBuffer gmImg = avifImageToBuffer(dec->image->gainMap->image, !params.isMultichannel);
			if (!gmImg.isEmpty()) doc.gainMap = GainMapData{params, std::move(gmImg), {}};
		}

		if (maxDimension > 0) doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
		return doc;
	}
};

} // namespace

const FormatCodec & avifCodec()
{
	static const AvifCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
