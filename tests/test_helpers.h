#pragma once

#include "image_buffer.h"
#include "vulkan_renderer.h"

#include <QFile>
#include <QFloat16>
#include <QString>
#include <QTest>

#include <avif/avif.h>
#include <lcms2.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace clona::test_helpers
{

/// The file system path of @p path with the bytes of its name as Qt encodes them.
[[nodiscard]] inline std::filesystem::path fsPath(const QString & path)
{
	return QFile::encodeName(path).toStdString();
}

struct CmsProfileDeleter
{
	void operator()(cmsHPROFILE p) const noexcept
	{
		if (p)
			cmsCloseProfile(p);
	}
};

struct CmsTransformDeleter
{
	void operator()(cmsHTRANSFORM t) const noexcept
	{
		if (t)
			cmsDeleteTransform(t);
	}
};

struct CmsToneCurveDeleter
{
	void operator()(cmsToneCurve * c) const noexcept
	{
		if (c)
			cmsFreeToneCurve(c);
	}
};

using UniqueProfile = std::unique_ptr<void, CmsProfileDeleter>;
using UniqueTransform = std::unique_ptr<void, CmsTransformDeleter>;
using UniqueToneCurve = std::unique_ptr<cmsToneCurve, CmsToneCurveDeleter>;

struct ScopedGpuTex
{
	VulkanRenderer & r;
	GpuTexture tex;
	~ScopedGpuTex() { r.destroyTexture(tex); }
};

inline std::vector<uint8_t> createDisplayP3Icc()
{
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE kP3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
	constexpr cmsFloat64Number kSrgbParams[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	UniqueToneCurve trc(cmsBuildParametricToneCurve(nullptr, 4, kSrgbParams));
	cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
	UniqueProfile prof(cmsCreateRGBProfile(&kD65, &kP3, curves));
	cmsUInt32Number sz = 0;
	if (!prof || !cmsSaveProfileToMem(prof.get(), nullptr, &sz) || sz == 0)
		return {};
	std::vector<uint8_t> out(sz);
	if (!cmsSaveProfileToMem(prof.get(), out.data(), &sz))
		return {};
	out.resize(sz);
	return out;
}

/// The tile of @p texture with @p color, described as ImageLoader::loadForGpu() and PhotoItem do it.
inline TileDraw tileWithColor(const GpuTexture & texture, const ColorInfo & color)
{
	TileDraw tile{};
	tile.texture = &texture;
	tile.color = &color;
	tile.iccSignature = VulkanRenderer::computeIccSignature(iccBytes(color));
	tile.gainMapPrimaries = estimatePrimaries(color);
	return tile;
}

/// A display whose peak is @p headroom times its reference white of 203 nits.
inline DisplayLuminance displayWithHeadroom(float headroom)
{
	return {.minNits = 0.0f, .maxNits = kSdrWhiteNits * headroom, .referenceNits = kSdrWhiteNits};
}

/// Renders @p tile over the whole offscreen frame as Canvas places it, see VulkanRenderer::renderOffscreen(). The
/// frame is @p dstW x @p dstH, or the size of the tile's crop (turned by its rotation) when they are 0.
inline bool renderTile(VulkanRenderer & renderer, const TileDraw & tile, ImageBuffer & out,
                       const std::optional<DisplayLuminance> & display = std::nullopt, bool encodeOutput = false,
                       bool gamutOverlay = false, int dstW = 0, int dstH = 0,
                       Downscaler downscaler = Downscaler::Hermite)
{
	if (!tile.texture || !*tile.texture)
		return false;
	const bool hasCrop = tile.srcX0 != tile.srcX1 || tile.srcY0 != tile.srcY1;
	TileDraw placed = tile;
	if (!hasCrop)
	{
		placed.srcX1 = static_cast<float>(tile.texture->width);
		placed.srcY1 = static_cast<float>(tile.texture->height);
	}
	const int cropW = static_cast<int>(std::lround(std::abs(placed.srcX1 - placed.srcX0)));
	const int cropH = static_cast<int>(std::lround(std::abs(placed.srcY1 - placed.srcY0)));
	const bool swapped = (tile.clockwiseTurns % 2) != 0;
	const int w = (dstW > 0) ? dstW : (swapped ? cropH : cropW);
	const int h = (dstH > 0) ? dstH : (swapped ? cropW : cropH);
	placed.dstX0 = 0.0f;
	placed.dstY0 = 0.0f;
	placed.dstX1 = static_cast<float>(w);
	placed.dstY1 = static_cast<float>(h);
	return renderer.renderOffscreen(std::span<const TileDraw>(&placed, 1), w, h, out, display, encodeOutput, downscaler,
	                                gamutOverlay);
}

inline std::array<float, 4> readFp16Pixel(const ImageBuffer & buf, int x, int y)
{
	const auto * px = reinterpret_cast<const qfloat16 *>(buf.constScanLine(y) + static_cast<size_t>(x) * 8);
	std::array<float, 4> out{};
	qFloatFromFloat16(out.data(), px, 4);
	return out;
}

inline bool writeBytesFile(const QString & path, std::span<const uint8_t> data)
{
	QFile f(path);
	if (!f.open(QIODevice::WriteOnly))
		return false;
	return f.write(reinterpret_cast<const char *>(data.data()), static_cast<qint64>(data.size())) ==
	       static_cast<qint64>(data.size());
}

/// Writes 16-bit RGB pixels as a lossless AVIF that describes its colors only by the CICP code points @p primaries
/// and @p transfer.
inline bool writeAvifCicp(const QString & path, int w, int h, int bitDepth, avifColorPrimaries primaries,
                          avifTransferCharacteristics transfer, const std::vector<uint16_t> & rgb16,
                          uint16_t maxCllNits = 0)
{
	std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
	    avifImageCreate(static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(bitDepth),
		                AVIF_PIXEL_FORMAT_YUV444),
	    avifImageDestroy);
	if (!img)
		return false;
	img->colorPrimaries = primaries;
	img->transferCharacteristics = transfer;
	img->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
	img->yuvRange = AVIF_RANGE_FULL;
	img->clli.maxCLL = maxCllNits;

	avifRGBImage rgb{};
	avifRGBImageSetDefaults(&rgb, img.get());
	rgb.format = AVIF_RGB_FORMAT_RGB;
	rgb.depth = 16;
	rgb.pixels = reinterpret_cast<uint8_t *>(const_cast<uint16_t *>(rgb16.data()));
	rgb.rowBytes = static_cast<uint32_t>(w * 6);
	if (avifImageRGBToYUV(img.get(), &rgb) != AVIF_RESULT_OK)
		return false;

	std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> enc(avifEncoderCreate(), avifEncoderDestroy);
	if (!enc)
		return false;
	enc->quality = AVIF_QUALITY_LOSSLESS;
	enc->speed = 10;
	avifRWData outData = AVIF_DATA_EMPTY;
	const avifResult res = avifEncoderWrite(enc.get(), img.get(), &outData);
	const bool ok = (res == AVIF_RESULT_OK) && writeBytesFile(path, {outData.data, outData.size});
	avifRWDataFree(&outData);
	return ok;
}

/// Asymmetric image with 4 distinct quadrant colors, so that every orientation looks different:
/// TL = Red (255,0,0), TR = Green (0,255,0), BL = Blue (0,0,255), BR = White (255,255,255).
inline ImageBuffer makeQuadrantRgba8(int w, int h)
{
	ImageBuffer img;
	img.allocate(w, h, PixelFormat::Rgba8, false);
	for (int y = 0; y < h; ++y)
	{
		uint8_t * row = img.scanLine(y);
		for (int x = 0; x < w; ++x)
		{
			const bool right = (x >= w / 2);
			const bool bottom = (y >= h / 2);
			const uint8_t r = (!bottom && !right) || (bottom && right) ? 255 : 0;
			const uint8_t g = right ? 255 : 0;
			const uint8_t b = bottom ? 255 : 0;
			row[x * 4 + 0] = r;
			row[x * 4 + 1] = g;
			row[x * 4 + 2] = b;
			row[x * 4 + 3] = 255;
		}
	}
	return img;
}

/// Gray8 image whose 4 quadrants hold distinct values (0, 85, 170, 255 in reading order).
inline ImageBuffer makeQuadrantGray8(int w, int h)
{
	ImageBuffer img;
	img.allocate(w, h, PixelFormat::Gray8, false);
	for (int y = 0; y < h; ++y)
	{
		uint8_t * row = img.scanLine(y);
		for (int x = 0; x < w; ++x)
		{
			row[x] = static_cast<uint8_t>(85 * ((x >= w / 2 ? 1 : 0) + (y >= h / 2 ? 2 : 0)));
		}
	}
	return img;
}

/// Reference orientation for tests, written from the EXIF definitions: returns @p stored as displayed with
/// @p orientation, reading for every display pixel (x, y) the stored pixel the EXIF table names.
inline ImageBuffer orientOnCpu(const ImageBuffer & stored, Orientation orientation)
{
	const int w = stored.width;
	const int h = stored.height;
	const bool swap = static_cast<int>(orientation) >= 5;
	ImageBuffer out;
	out.allocate(swap ? h : w, swap ? w : h, stored.format, stored.hasAlpha);
	const int bpp = stored.bpp();
	for (int y = 0; y < out.height; ++y)
	{
		for (int x = 0; x < out.width; ++x)
		{
			int sx = x;
			int sy = y;
			switch (orientation)
			{
			case Orientation::Normal:
				break;
			case Orientation::MirrorHorizontal:
				sx = w - 1 - x;
				break;
			case Orientation::Rotate180:
				sx = w - 1 - x;
				sy = h - 1 - y;
				break;
			case Orientation::MirrorVertical:
				sy = h - 1 - y;
				break;
			case Orientation::Transpose:
				sx = y;
				sy = x;
				break;
			case Orientation::Rotate90:
				sx = y;
				sy = h - 1 - x;
				break;
			case Orientation::Transverse:
				sx = w - 1 - y;
				sy = h - 1 - x;
				break;
			case Orientation::Rotate270:
				sx = w - 1 - y;
				sy = x;
				break;
			}
			std::memcpy(out.scanLine(y) + x * bpp, stored.constScanLine(sy) + sx * bpp, static_cast<size_t>(bpp));
		}
	}
	return out;
}

/// Presents Rgba8 @p stored pixels with @p geometry on the CPU, sampling each display pixel through
/// mapDisplayRectToStored(), as a reference for decoders and the renderer.
inline ImageBuffer presentOnCpu(const ImageBuffer & stored, const ImageGeometry & geometry)
{
	const int w = geometry.displayWidth(stored.width, stored.height);
	const int h = geometry.displayHeight(stored.width, stored.height);
	ImageBuffer out;
	out.allocate(w, h, PixelFormat::Rgba8, stored.hasAlpha);
	for (int y = 0; y < h; ++y)
	{
		for (int x = 0; x < w; ++x)
		{
			const RectF pixel{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + 1),
			                  static_cast<float>(y + 1)};
			const RectF s = mapDisplayRectToStored(geometry, stored.width, stored.height, pixel).crop;
			const int sx = static_cast<int>(std::min(s.x0, s.x1));
			const int sy = static_cast<int>(std::min(s.y0, s.y1));
			std::memcpy(out.scanLine(y) + x * 4, stored.constScanLine(sy) + sx * 4, 4);
		}
	}
	return out;
}

} // namespace clona::test_helpers
