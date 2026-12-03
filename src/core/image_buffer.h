#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

namespace clona
{

/// Native pixel formats used throughout Clona's decode, edit, and Vulkan upload pipeline (zero QImage).
enum class PixelFormat
{
	Gray8,   ///< 1-channel 8-bit unsigned normalized (e.g. monochrome gain map).
	Rgba8,   ///< 4-channel 8-bit unsigned normalized RGBA.
	Rgba16,  ///< 4-channel 16-bit unsigned normalized RGBA.
	Rgba16F, ///< 4-channel IEEE 754 binary16 half-float RGBA (linear HDR / wide gamut).
	Rgba32F, ///< 4-channel 32-bit float RGBA.
};

/// Contiguous, reference-counted pixel buffer for images and gain maps (zero-copy across cache & UI,
/// uninitialized overwrite allocation with zero memset overhead).
struct ImageBuffer
{
	int width = 0;
	int height = 0;
	PixelFormat format = PixelFormat::Rgba8;
	bool hasAlpha = false;
	int strideBytes = 0;
	size_t byteCount = 0;
	std::shared_ptr<uint8_t[]> data;

	[[nodiscard]] bool isEmpty() const noexcept { return width <= 0 || height <= 0 || !data || byteCount == 0; }

	[[nodiscard]] static int channelCount(PixelFormat fmt) noexcept { return (fmt == PixelFormat::Gray8) ? 1 : 4; }

	[[nodiscard]] static int bitsPerChannel(PixelFormat fmt) noexcept
	{
		switch (fmt)
		{
		case PixelFormat::Gray8:
		case PixelFormat::Rgba8:
			return 8;
		case PixelFormat::Rgba16:
		case PixelFormat::Rgba16F:
			return 16;
		case PixelFormat::Rgba32F:
			return 32;
		}
		return 8;
	}

	[[nodiscard]] static int bytesPerPixel(PixelFormat fmt) noexcept
	{
		switch (fmt)
		{
		case PixelFormat::Gray8:
			return 1;
		case PixelFormat::Rgba8:
			return 4;
		case PixelFormat::Rgba16:
		case PixelFormat::Rgba16F:
			return 8;
		case PixelFormat::Rgba32F:
			return 16;
		}
		return 4;
	}

	[[nodiscard]] static bool isFloatFormat(PixelFormat fmt) noexcept
	{
		return fmt == PixelFormat::Rgba16F || fmt == PixelFormat::Rgba32F;
	}

	[[nodiscard]] int channels() const noexcept { return channelCount(format); }
	[[nodiscard]] int bits() const noexcept { return bitsPerChannel(format); }
	[[nodiscard]] int bpp() const noexcept { return bytesPerPixel(format); }
	[[nodiscard]] bool isFloat() const noexcept { return isFloatFormat(format); }
	[[nodiscard]] size_t sizeInBytes() const noexcept { return byteCount; }
	[[nodiscard]] uint8_t * rawData() noexcept { return data.get(); }
	[[nodiscard]] const uint8_t * rawData() const noexcept { return data.get(); }

	void allocate(int w, int h, PixelFormat fmt, bool alpha = false)
	{
		width = w;
		height = h;
		format = fmt;
		hasAlpha = alpha && (fmt != PixelFormat::Gray8);
		strideBytes = w * bytesPerPixel(fmt);
		byteCount = static_cast<size_t>(strideBytes) * static_cast<size_t>(h);
		data = (byteCount > 0) ? std::make_shared_for_overwrite<uint8_t[]>(byteCount) : nullptr;
	}

	/// Ensures unique ownership before mutating pixels in-place (copy-on-write).
	void detach()
	{
		if (data && data.use_count() > 1 && byteCount > 0)
		{
			auto copy = std::make_shared_for_overwrite<uint8_t[]>(byteCount);
			std::memcpy(copy.get(), data.get(), byteCount);
			data = std::move(copy);
		}
	}

	[[nodiscard]] uint8_t * scanLine(int y) noexcept { return data.get() + static_cast<size_t>(y) * strideBytes; }
	[[nodiscard]] const uint8_t * constScanLine(int y) const noexcept
	{
		return data.get() + static_cast<size_t>(y) * strideBytes;
	}

	/// Applies EXIF orientation tag (1..8) in-place/returned copy.
	[[nodiscard]] ImageBuffer applyExifOrientation(int orientation) const;

	/// High-quality box/bilinear downscale to fit within @p maxDimension (preserving aspect ratio).
	[[nodiscard]] ImageBuffer downscaleToMaxDim(int maxDimension) const;

	/// Format conversion helpers.
	[[nodiscard]] ImageBuffer convertToRgba8() const;
	[[nodiscard]] ImageBuffer convertToRgba16() const;
	[[nodiscard]] ImageBuffer convertToRgba16F() const;
	[[nodiscard]] ImageBuffer convertToGray8() const;
};

} // namespace clona
