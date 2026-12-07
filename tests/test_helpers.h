#pragma once

#include "image_buffer.h"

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

inline std::array<float, 4> readFp16Pixel(const core::ImageBuffer & buf, int x, int y)
{
	const auto * px = reinterpret_cast<const qfloat16 *>(buf.constScanLine(y) + static_cast<size_t>(x) * 8);
	std::array<float, 4> out{};
	qFloatFromFloat16(out.data(), px, 4);
	return out;
}

/// Builds a minimal little-endian TIFF EXIF APP1 payload carrying only Tag 0x0112 (Orientation).
inline std::vector<uint8_t> buildExifOrientationApp1(uint16_t orientation)
{
	// "Exif\0\0" (6) + TIFF header (8) + IFD count (2) + 1 entry (12) + next IFD (4) = 32 bytes
	std::vector<uint8_t> buf = {
	    'E',
	    'x',
	    'i',
	    'f',
	    0x00,
	    0x00, // Exif signature
	    'I',
	    'I',
	    0x2A,
	    0x00, // Little-endian TIFF magic 42
	    0x08,
	    0x00,
	    0x00,
	    0x00, // Offset to IFD0 = 8
	    0x01,
	    0x00, // 1 IFD entry
	    0x12,
	    0x01, // Tag 0x0112 = Orientation
	    0x03,
	    0x00, // Type 3 = SHORT
	    0x01,
	    0x00,
	    0x00,
	    0x00, // Count = 1
	    static_cast<uint8_t>(orientation & 0xFF),
	    static_cast<uint8_t>(orientation >> 8),
	    0x00,
	    0x00,
	    0x00,
	    0x00,
	    0x00,
	    0x00, // Next IFD = 0
	};
	return buf;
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
inline core::ImageBuffer makeQuadrantRgba8(int w, int h)
{
	core::ImageBuffer img;
	img.allocate(w, h, core::PixelFormat::Rgba8, false);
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
inline core::ImageBuffer makeQuadrantGray8(int w, int h)
{
	core::ImageBuffer img;
	img.allocate(w, h, core::PixelFormat::Gray8, false);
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
inline core::ImageBuffer orientOnCpu(const core::ImageBuffer & stored, core::Orientation orientation)
{
	const int w = stored.width();
	const int h = stored.height();
	const bool swap = static_cast<int>(orientation) >= 5;
	core::ImageBuffer out;
	out.allocate(swap ? h : w, swap ? w : h, stored.format(), stored.hasAlpha());
	const int bpp = stored.bpp();
	for (int y = 0; y < out.height(); ++y)
	{
		for (int x = 0; x < out.width(); ++x)
		{
			int sx = x;
			int sy = y;
			switch (orientation)
			{
			case core::Orientation::Normal:
				break;
			case core::Orientation::MirrorHorizontal:
				sx = w - 1 - x;
				break;
			case core::Orientation::Rotate180:
				sx = w - 1 - x;
				sy = h - 1 - y;
				break;
			case core::Orientation::MirrorVertical:
				sy = h - 1 - y;
				break;
			case core::Orientation::Transpose:
				sx = y;
				sy = x;
				break;
			case core::Orientation::Rotate90:
				sx = y;
				sy = h - 1 - x;
				break;
			case core::Orientation::Transverse:
				sx = w - 1 - y;
				sy = h - 1 - x;
				break;
			case core::Orientation::Rotate270:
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
inline core::ImageBuffer presentOnCpu(const core::ImageBuffer & stored, const core::ImageGeometry & geometry)
{
	const int w = geometry.displayWidth(stored.width(), stored.height());
	const int h = geometry.displayHeight(stored.width(), stored.height());
	core::ImageBuffer out;
	out.allocate(w, h, core::PixelFormat::Rgba8, stored.hasAlpha());
	for (int y = 0; y < h; ++y)
	{
		for (int x = 0; x < w; ++x)
		{
			const core::RectF pixel{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + 1),
			                        static_cast<float>(y + 1)};
			const core::RectF s = core::mapDisplayRectToStored(geometry, stored.width(), stored.height(), pixel).crop;
			const int sx = static_cast<int>(std::min(s.x0, s.x1));
			const int sy = static_cast<int>(std::min(s.y0, s.y1));
			std::memcpy(out.scanLine(y) + x * 4, stored.constScanLine(sy) + sx * 4, 4);
		}
	}
	return out;
}

} // namespace clona::test_helpers
