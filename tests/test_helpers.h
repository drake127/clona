#pragma once

#include "image_buffer.h"
#include "thread_pool.h"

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
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace clona::test_helpers
{

/// Starts an operation with @p start(callback) and waits for its value; rethrows the exception it fails with.
template <typename T, typename Start> T await(Start && start)
{
	std::promise<core::result<T>> done;
	const core::task task = start([&done](core::result<T> result) { done.set_value(std::move(result)); });
	core::result<T> result = done.get_future().get();
	if (!result)
		std::rethrow_exception(result.error());
	if constexpr (!std::is_void_v<T>)
		return std::move(*result);
}

/// The file system path of @p path with the bytes of its name as Qt encodes them.
[[nodiscard]] inline std::filesystem::path fs_path(const QString & path)
{
	return QFile::encodeName(path).toStdString();
}

struct cms_profile_deleter
{
	void operator()(cmsHPROFILE p) const noexcept
	{
		if (p)
			cmsCloseProfile(p);
	}
};

struct cms_transform_deleter
{
	void operator()(cmsHTRANSFORM t) const noexcept
	{
		if (t)
			cmsDeleteTransform(t);
	}
};

struct cms_tone_curve_deleter
{
	void operator()(cmsToneCurve * c) const noexcept
	{
		if (c)
			cmsFreeToneCurve(c);
	}
};

using unique_profile = std::unique_ptr<void, cms_profile_deleter>;
using unique_transform = std::unique_ptr<void, cms_transform_deleter>;
using unique_tone_curve = std::unique_ptr<cmsToneCurve, cms_tone_curve_deleter>;

inline std::vector<uint8_t> create_display_p3_icc()
{
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE p3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
	constexpr cmsFloat64Number srgb_params[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	unique_tone_curve trc(cmsBuildParametricToneCurve(nullptr, 4, srgb_params));
	cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
	unique_profile prof(cmsCreateRGBProfile(&d65, &p3, curves));
	cmsUInt32Number sz = 0;
	if (!prof || !cmsSaveProfileToMem(prof.get(), nullptr, &sz) || sz == 0)
		return {};
	std::vector<uint8_t> out(sz);
	if (!cmsSaveProfileToMem(prof.get(), out.data(), &sz))
		return {};
	out.resize(sz);
	return out;
}

inline std::array<float, 4> read_fp16_pixel(const core::image_buffer & buf, int x, int y)
{
	const auto * px = reinterpret_cast<const qfloat16 *>(buf.const_scan_line(y) + static_cast<size_t>(x) * 8);
	std::array<float, 4> out{};
	qFloatFromFloat16(out.data(), px, 4);
	return out;
}

/// Builds a minimal little-endian TIFF EXIF APP1 payload carrying only Tag 0x0112 (Orientation).
inline std::vector<uint8_t> build_exif_orientation_app1(uint16_t orientation)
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

inline bool write_bytes_file(const QString & path, std::span<const uint8_t> data)
{
	QFile f(path);
	if (!f.open(QIODevice::WriteOnly))
		return false;
	return f.write(reinterpret_cast<const char *>(data.data()), static_cast<qint64>(data.size())) ==
	       static_cast<qint64>(data.size());
}

/// Writes 16-bit RGB pixels as a lossless AVIF that describes its colors only by the CICP code points @p primaries
/// and @p transfer.
inline bool write_avif_cicp(const QString & path, int w, int h, int bit_depth, avifColorPrimaries primaries,
                            avifTransferCharacteristics transfer, const std::vector<uint16_t> & rgb16,
                            uint16_t max_cll_nits = 0)
{
	std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
	    avifImageCreate(static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(bit_depth),
		                AVIF_PIXEL_FORMAT_YUV444),
	    avifImageDestroy);
	if (!img)
		return false;
	img->colorPrimaries = primaries;
	img->transferCharacteristics = transfer;
	img->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
	img->yuvRange = AVIF_RANGE_FULL;
	img->clli.maxCLL = max_cll_nits;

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
	avifRWData out_data = AVIF_DATA_EMPTY;
	const avifResult res = avifEncoderWrite(enc.get(), img.get(), &out_data);
	const bool ok = (res == AVIF_RESULT_OK) && write_bytes_file(path, {out_data.data, out_data.size});
	avifRWDataFree(&out_data);
	return ok;
}

/// Asymmetric image with 4 distinct quadrant colors, so that every orientation looks different:
/// TL = Red (255,0,0), TR = Green (0,255,0), BL = Blue (0,0,255), BR = White (255,255,255).
inline core::image_buffer make_quadrant_rgba8(int w, int h)
{
	core::image_buffer img;
	img.allocate(w, h, core::pixel_format::rgba8, false);
	for (int y = 0; y < h; ++y)
	{
		uint8_t * row = img.scan_line(y);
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
inline core::image_buffer make_quadrant_gray8(int w, int h)
{
	core::image_buffer img;
	img.allocate(w, h, core::pixel_format::gray8, false);
	for (int y = 0; y < h; ++y)
	{
		uint8_t * row = img.scan_line(y);
		for (int x = 0; x < w; ++x)
		{
			row[x] = static_cast<uint8_t>(85 * ((x >= w / 2 ? 1 : 0) + (y >= h / 2 ? 2 : 0)));
		}
	}
	return img;
}

/// Reference orientation for tests, written from the EXIF definitions: returns @p stored as displayed with
/// @p orientation, reading for every display pixel (x, y) the stored pixel the EXIF table names.
inline core::image_buffer orient_on_cpu(const core::image_buffer & stored, core::orientation orientation)
{
	const int w = stored.width();
	const int h = stored.height();
	const bool swap = static_cast<int>(orientation) >= 5;
	core::image_buffer out;
	out.allocate(swap ? h : w, swap ? w : h, stored.format(), stored.has_alpha());
	const int bpp = stored.bpp();
	for (int y = 0; y < out.height(); ++y)
	{
		for (int x = 0; x < out.width(); ++x)
		{
			int sx = x;
			int sy = y;
			switch (orientation)
			{
			case core::orientation::normal:
				break;
			case core::orientation::mirror_horizontal:
				sx = w - 1 - x;
				break;
			case core::orientation::rotate180:
				sx = w - 1 - x;
				sy = h - 1 - y;
				break;
			case core::orientation::mirror_vertical:
				sy = h - 1 - y;
				break;
			case core::orientation::transpose:
				sx = y;
				sy = x;
				break;
			case core::orientation::rotate90:
				sx = y;
				sy = h - 1 - x;
				break;
			case core::orientation::transverse:
				sx = w - 1 - y;
				sy = h - 1 - x;
				break;
			case core::orientation::rotate270:
				sx = w - 1 - y;
				sy = x;
				break;
			}
			std::memcpy(out.scan_line(y) + x * bpp, stored.const_scan_line(sy) + sx * bpp, static_cast<size_t>(bpp));
		}
	}
	return out;
}

/// Presents Rgba8 @p stored pixels with @p geometry on the CPU, sampling each display pixel through
/// map_display_rect_to_stored(), as a reference for decoders and the renderer.
inline core::image_buffer present_on_cpu(const core::image_buffer & stored, const core::image_geometry & geometry)
{
	const auto [w, h] = geometry.display_size({stored.width(), stored.height()});
	core::image_buffer out;
	out.allocate(w, h, core::pixel_format::rgba8, stored.has_alpha());
	for (int y = 0; y < h; ++y)
	{
		for (int x = 0; x < w; ++x)
		{
			const core::rect_f pixel{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + 1),
			                         static_cast<float>(y + 1)};
			const core::rect_f s =
			    core::map_display_rect_to_stored(geometry, stored.width(), stored.height(), pixel).crop;
			const int sx = static_cast<int>(std::min(s.x0, s.x1));
			const int sy = static_cast<int>(std::min(s.y0, s.y1));
			std::memcpy(out.scan_line(y) + x * 4, stored.const_scan_line(sy) + sx * 4, 4);
		}
	}
	return out;
}

} // namespace clona::test_helpers
