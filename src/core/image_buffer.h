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

/// Pixel formats of decoded images and gain maps.
enum class pixel_format
{
	gray8,   ///< 1-channel 8-bit unsigned normalized (e.g. monochrome gain map).
	rgba8,   ///< 4-channel 8-bit unsigned normalized RGBA.
	rgba16,  ///< 4-channel 16-bit unsigned normalized RGBA.
	rgba16f, ///< 4-channel IEEE 754 binary16 half-float RGBA (linear HDR / wide gamut).
};

/// Color primaries the renderer can display, numbered by their ITU-T H.273 (CICP) code points.
enum class color_primaries : uint8_t
{
	bt709 = 1,       ///< sRGB / Rec.709 (D65).
	bt470m = 4,      ///< BT.470 System M (C).
	bt601_625 = 5,   ///< BT.601 625-line, EBU (D65).
	bt601_525 = 6,   ///< BT.601 525-line, SMPTE C (D65).
	bt2020 = 9,      ///< Rec.2020 / Rec.2100 (D65).
	dci = 11,        ///< DCI-P3 (DCI white).
	display_p3 = 12, ///< DCI-P3 primaries with D65 white point.
	ebu3213 = 22,    ///< EBU Tech. 3213-E (D65).
};

/// Transfer functions the renderer can display, numbered by their ITU-T H.273 (CICP) code points.
enum class transfer_function : uint8_t
{
	bt709 = 1,   ///< Rec.709 camera curve, shown with the BT.1886 display curve.
	gamma22 = 4, ///< Pure power 2.2.
	gamma28 = 5, ///< Pure power 2.8.
	linear = 8,  ///< Linear light, 1.0 = SDR white.
	srgb = 13,   ///< IEC 61966-2-1 sRGB.
	pq = 16,     ///< SMPTE ST 2084 (Rec.2100 PQ).
	hlg = 18,    ///< ARIB STD-B67 (Rec.2100 HLG).
};

/// Pixels of an image or gain map, in rows of stride_bytes(). Copies share the pixels until one of them writes
/// through a non-const accessor, which first copies them.
class image_buffer
{
public:
	[[nodiscard]] int width() const noexcept { return width_; }
	[[nodiscard]] int height() const noexcept { return height_; }
	[[nodiscard]] pixel_format format() const noexcept { return format_; }
	[[nodiscard]] bool has_alpha() const noexcept { return has_alpha_; }
	[[nodiscard]] size_t stride_bytes() const noexcept { return stride_bytes_; }
	[[nodiscard]] size_t size_in_bytes() const noexcept { return byte_count_; }
	[[nodiscard]] bool is_empty() const noexcept { return width_ <= 0 || height_ <= 0 || !data_; }
	[[nodiscard]] int bpp() const noexcept { return bytes_per_pixel(format_); }
	[[nodiscard]] bool is_float() const noexcept { return format_ == pixel_format::rgba16f; }

	[[nodiscard]] const uint8_t * raw_data() const noexcept { return data_.get(); }
	[[nodiscard]] uint8_t * raw_data()
	{
		detach();
		return data_.get();
	}
	[[nodiscard]] const uint8_t * const_scan_line(int y) const noexcept
	{
		return data_.get() + static_cast<size_t>(y) * stride_bytes_;
	}
	[[nodiscard]] uint8_t * scan_line(int y)
	{
		detach();
		return data_.get() + static_cast<size_t>(y) * stride_bytes_;
	}

	/// Allocates an uninitialized @p w x @p h buffer (non-positive dimensions yield an empty buffer).
	/// Throws std::bad_alloc on OOM, or std::bad_array_new_length when the size is not representable.
	void allocate(int w, int h, pixel_format fmt, bool alpha = false)
	{
		const size_t stride = (w > 0) ? static_cast<size_t>(w) * static_cast<size_t>(bytes_per_pixel(fmt)) : 0;
		const size_t rows = (h > 0) ? static_cast<size_t>(h) : 0;
		if (rows != 0 && stride > std::numeric_limits<size_t>::max() / rows)
			throw std::bad_array_new_length();
		const size_t bytes = stride * rows;
		data_ = (bytes > 0) ? std::make_shared_for_overwrite<uint8_t[]>(bytes) : nullptr;
		width_ = w;
		height_ = h;
		format_ = fmt;
		has_alpha_ = alpha && (fmt != pixel_format::gray8);
		stride_bytes_ = stride;
		byte_count_ = bytes;
	}

	/// Box-filtered Rgba8 copy that fits within @p max_width x @p max_height (preserving aspect ratio).
	[[nodiscard]] image_buffer downscale_to_fit(int max_width, int max_height) const;

	/// Copies the pixels inside @p rect (clamped to the image) without resampling.
	[[nodiscard]] image_buffer copy_rect(const pixel_rect & rect) const;

	/// Format conversion helpers.
	[[nodiscard]] image_buffer convert_to_rgba8() const;
	[[nodiscard]] image_buffer convert_to_rgba16() const;
	[[nodiscard]] image_buffer convert_to_rgba16f() const;

private:
	[[nodiscard]] static int bytes_per_pixel(pixel_format fmt) noexcept
	{
		switch (fmt)
		{
		case pixel_format::gray8:
			return 1;
		case pixel_format::rgba8:
			return 4;
		case pixel_format::rgba16:
		case pixel_format::rgba16f:
			return 8;
		}
		return 4;
	}

	/// Copies the pixels if another buffer shares them.
	void detach()
	{
		if (data_ && data_.use_count() > 1)
		{
			auto copy = std::make_shared_for_overwrite<uint8_t[]>(byte_count_);
			std::memcpy(copy.get(), data_.get(), byte_count_);
			data_ = std::move(copy);
		}
	}

	int width_ = 0;
	int height_ = 0;
	pixel_format format_ = pixel_format::rgba8;
	bool has_alpha_ = false;
	size_t stride_bytes_ = 0;
	size_t byte_count_ = 0;
	std::shared_ptr<uint8_t[]> data_;
};

/// Colorimetric metadata associated with an image_buffer.
/// Static HDR metadata in nits (SMPTE ST 2086 mastering display, CTA-861.3 content light level); 0 is unknown.
struct hdr_metadata
{
	float mastering_min_nits = 0.0f;
	float mastering_max_nits = 0.0f;
	float max_cll_nits = 0.0f;  ///< Brightest pixel.
	float max_fall_nits = 0.0f; ///< Brightest frame average.
	bool operator==(const hdr_metadata &) const = default;
};

/// Color described by parameters (CICP and similar), the only form that can describe HDR.
struct parametric_color
{
	color_primaries primaries = color_primaries::bt709;
	transfer_function transfer = transfer_function::srgb;
	hdr_metadata hdr;
	bool operator==(const parametric_color &) const = default;
};

/// Color described by an embedded ICC profile (SDR only: ICC is relative to media white).
struct icc_profile
{
	std::vector<uint8_t> bytes;
	bool operator==(const icc_profile &) const = default;
};

/// Color of the decoded pixels as the file states it, after the precedence rules of its format.
/// Holds only what the renderer can display; anything else is reported in image_document::ignored.
using color_info = std::variant<parametric_color, icc_profile>;

/// Primaries of @p color: the parametric ones, or the closest of BT.709, Display P3 and BT.2020 to those of an
/// ICC profile.
[[nodiscard]] color_primaries estimate_primaries(const color_info & color);

/// The ICC profile of @p color, empty when it is described by parameters.
[[nodiscard]] inline std::span<const uint8_t> icc_bytes(const color_info & color) noexcept
{
	const auto * icc = std::get_if<icc_profile>(&color);
	return icc ? std::span<const uint8_t>(icc->bytes) : std::span<const uint8_t>{};
}

/// Human-readable name of @p color (the ICC profile description, or the parametric primaries).
[[nodiscard]] std::string describe_color(const color_info & color);

/// ISO/IEC 21496-1 / Ultra HDR Gain Map parameters (log2 domain, supports 1- or 3-channel maps).
struct gain_map_params
{
	std::array<float, 3> gain_map_min = {0.0f, 0.0f, 0.0f};
	std::array<float, 3> gain_map_max = {0.0f, 0.0f, 0.0f};
	std::array<float, 3> gamma = {1.0f, 1.0f, 1.0f};
	std::array<float, 3> offset_sdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
	std::array<float, 3> offset_hdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
	float hdr_capacity_min = 0.0f; ///< Base HDR headroom (log2).
	float hdr_capacity_max = 0.0f; ///< Alternate HDR headroom (log2).
	bool base_is_hdr = false;
	bool use_base_color_space = true;
	bool is_multichannel = false;
};

/// Decoded gain map image and its ISO 21496-1 parameters.
struct gain_map_data
{
	gain_map_params params;
	image_buffer image; ///< Gray8 (1-ch) or Rgba8 (3-ch) gain map aligned to primary image.
};

/// Complete decoded image document: the stored primary raster, how to present it, color info, and an
/// optional gain map in the same stored coordinates as the primary (possibly at a lower resolution).
struct image_document
{
	image_buffer primary;
	/// Stored size of the image in the file, larger than @c primary when it is decoded reduced.
	image_size source_size;
	image_geometry geometry;
	color_info color;
	std::optional<gain_map_data> gain_map;
	image_metadata metadata;
	/// Features of the file that are deliberately not applied, e.g. a gain map stored in another
	/// orientation than its image, for the application to report so that nothing is lost silently.
	std::vector<std::string> ignored;
	/// Values the file does not give and Clona has to guess, e.g. the peak luminance of a PQ image, for the
	/// application to report as errors.
	std::vector<std::string> guesses;
};

} // namespace clona::core
