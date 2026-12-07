#pragma once

#include "image_geometry.h"
#include "image_metadata.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace clona::core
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

/// Color primaries the renderer can display, numbered by their ITU-T H.273 (CICP) code points.
enum class ColorPrimaries : uint8_t
{
	Bt709 = 1,      ///< sRGB / Rec.709 (D65).
	Bt470M = 4,     ///< BT.470 System M (C).
	Bt601_625 = 5,  ///< BT.601 625-line, EBU (D65).
	Bt601_525 = 6,  ///< BT.601 525-line, SMPTE C (D65).
	Bt2020 = 9,     ///< Rec.2020 / Rec.2100 (D65).
	Dci = 11,       ///< DCI-P3 (DCI white).
	DisplayP3 = 12, ///< DCI-P3 primaries with D65 white point.
	Ebu3213 = 22,   ///< EBU Tech. 3213-E (D65).
};

/// Transfer functions the renderer can display, numbered by their ITU-T H.273 (CICP) code points.
enum class TransferFunction : uint8_t
{
	Bt709 = 1,   ///< Rec.709 camera curve, shown with the BT.1886 display curve.
	Gamma22 = 4, ///< Pure power 2.2.
	Gamma28 = 5, ///< Pure power 2.8.
	Linear = 8,  ///< Linear light, 1.0 = SDR white.
	Srgb = 13,   ///< IEC 61966-2-1 sRGB.
	Pq = 16,     ///< SMPTE ST 2084 (Rec.2100 PQ).
	Hlg = 18,    ///< ARIB STD-B67 (Rec.2100 HLG).
};

/// Contiguous, reference-counted pixel buffer for images and gain maps (zero-copy across cache & UI,
/// uninitialized overwrite allocation with zero memset overhead).
struct ImageBuffer
{
	int width = 0;
	int height = 0;
	PixelFormat format = PixelFormat::Rgba8;
	bool hasAlpha = false;
	size_t strideBytes = 0;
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

	/// Allocates an uninitialized @p w x @p h buffer (non-positive dimensions yield an empty buffer).
	/// Throws std::bad_alloc on OOM, or std::bad_array_new_length when the size is not representable.
	void allocate(int w, int h, PixelFormat fmt, bool alpha = false)
	{
		const size_t stride = (w > 0) ? static_cast<size_t>(w) * static_cast<size_t>(bytesPerPixel(fmt)) : 0;
		const size_t rows = (h > 0) ? static_cast<size_t>(h) : 0;
		if (rows != 0 && stride > std::numeric_limits<size_t>::max() / rows)
			throw std::bad_array_new_length();
		const size_t bytes = stride * rows;
		data = (bytes > 0) ? std::make_shared_for_overwrite<uint8_t[]>(bytes) : nullptr;
		width = w;
		height = h;
		format = fmt;
		hasAlpha = alpha && (fmt != PixelFormat::Gray8);
		strideBytes = stride;
		byteCount = bytes;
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

	/// High-quality box/bilinear downscale to fit within @p maxWidth x @p maxHeight (preserving aspect ratio).
	[[nodiscard]] ImageBuffer downscaleToFit(int maxWidth, int maxHeight) const;

	/// Copies the pixels inside @p rect (clamped to the image) without resampling.
	[[nodiscard]] ImageBuffer copyRect(const PixelRect & rect) const;

	/// Format conversion helpers.
	[[nodiscard]] ImageBuffer convertToRgba8() const;
	[[nodiscard]] ImageBuffer convertToRgba16() const;
	[[nodiscard]] ImageBuffer convertToRgba16F() const;
	[[nodiscard]] ImageBuffer convertToGray8() const;
};

/// Colorimetric metadata associated with an ImageBuffer.
/// Static HDR metadata in nits (SMPTE ST 2086 mastering display, CTA-861.3 content light level); 0 is unknown.
struct HdrMetadata
{
	float masteringMinNits = 0.0f;
	float masteringMaxNits = 0.0f;
	float maxCllNits = 0.0f;  ///< Brightest pixel.
	float maxFallNits = 0.0f; ///< Brightest frame average.
	bool operator==(const HdrMetadata &) const = default;
};

/// Color described by parameters (CICP and similar), the only form that can describe HDR.
struct ParametricColor
{
	ColorPrimaries primaries = ColorPrimaries::Bt709;
	TransferFunction transfer = TransferFunction::Srgb;
	HdrMetadata hdr;
	bool operator==(const ParametricColor &) const = default;
};

/// Color described by an embedded ICC profile (SDR only: ICC is relative to media white).
struct IccProfile
{
	std::vector<uint8_t> bytes;
	bool operator==(const IccProfile &) const = default;
};

/// Color of the decoded pixels as the file states it, after the precedence rules of its format.
/// Holds only what the renderer can display; anything else is reported in ImageDocument::ignored.
using ColorInfo = std::variant<ParametricColor, IccProfile>;

/// Primaries of @p color: the parametric ones, or those detectPrimariesFromIcc() estimates for an ICC profile.
[[nodiscard]] ColorPrimaries estimatePrimaries(const ColorInfo & color);

/// The ICC profile of @p color, empty when it is described by parameters.
[[nodiscard]] inline std::span<const uint8_t> iccBytes(const ColorInfo & color) noexcept
{
	const auto * icc = std::get_if<IccProfile>(&color);
	return icc ? std::span<const uint8_t>(icc->bytes) : std::span<const uint8_t>{};
}

/// Human-readable name of @p color (the ICC profile description, or the parametric primaries).
[[nodiscard]] std::string describeColor(const ColorInfo & color);

/// ISO/IEC 21496-1 / Ultra HDR Gain Map parameters (log2 domain, supports 1- or 3-channel maps).
struct GainMapParams
{
	std::array<float, 3> gainMapMin = {0.0f, 0.0f, 0.0f};
	std::array<float, 3> gainMapMax = {0.0f, 0.0f, 0.0f};
	std::array<float, 3> gamma = {1.0f, 1.0f, 1.0f};
	std::array<float, 3> offsetSdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
	std::array<float, 3> offsetHdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
	float hdrCapacityMin = 0.0f; ///< Base HDR headroom (log2).
	float hdrCapacityMax = 0.0f; ///< Alternate HDR headroom (log2).
	bool baseIsHdr = false;
	bool useBaseColorSpace = true;
	bool isMultichannel = false;
};

/// Decoded Gain Map image + ISO 21496-1 parameters + optional alternate ICC profile.
struct GainMapData
{
	GainMapParams params;
	ImageBuffer image;                  ///< Gray8 (1-ch) or Rgba8 (3-ch) gain map aligned to primary image.
	std::vector<uint8_t> altIccProfile; ///< Optional alternate rendition ICC profile.
};

/// Complete decoded image document: the stored primary raster, how to present it, color info, and an
/// optional gain map in the same stored coordinates as the primary (possibly at a lower resolution).
struct ImageDocument
{
	ImageBuffer primary;
	/// Stored size of the image in the file, larger than @c primary when it is decoded reduced.
	Size sourceSize;
	ImageGeometry geometry;
	ColorInfo color;
	std::optional<GainMapData> gainMap;
	ImageMetadata metadata;
	/// Features of the file that are deliberately not applied, e.g. a gain map stored in another
	/// orientation than its image. Logged when the image is loaded so that nothing is lost silently.
	std::vector<std::string> ignored;
	/// Values the file does not give and Clona has to guess, e.g. the peak luminance of a PQ image.
	/// Logged as errors when the image is loaded.
	std::vector<std::string> guesses;
};

/// Returns the human-readable ICC profile description via lcms2 (or empty string if invalid).
[[nodiscard]] std::string describeIccProfile(std::span<const uint8_t> icc);

/// Inspects an ICC profile via lcms2 to classify its gamut primaries (BT.709, Display P3, or BT.2020).
[[nodiscard]] ColorPrimaries detectPrimariesFromIcc(std::span<const uint8_t> icc);

} // namespace clona::core
