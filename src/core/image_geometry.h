#pragma once

#include <cstdint>
#include <optional>

namespace clona::core
{

/// How stored pixels are transformed for display, using the EXIF Orientation values 1–8.
enum class orientation : uint8_t
{
	normal = 1,
	mirror_horizontal = 2,
	rotate180 = 3,
	mirror_vertical = 4,
	transpose = 5,  ///< Mirror horizontally, then rotate 270° clockwise.
	rotate90 = 6,   ///< Rotate 90° clockwise.
	transverse = 7, ///< Mirror horizontally, then rotate 90° clockwise.
	rotate270 = 8,  ///< Rotate 270° clockwise.
};

/// Returns the orientation for an EXIF Orientation value, or std::nullopt outside 1–8.
[[nodiscard]] std::optional<orientation> orientation_from_exif(int value) noexcept;

/// The orientation that presents pixels like applying @p first and then @p second.
[[nodiscard]] orientation compose_orientations(orientation first, orientation second) noexcept;

/// The size of an image in pixels.
struct image_size
{
	int width = 0;
	int height = 0;
	bool operator==(const image_size &) const = default;
};

/// What to decode of an image: today the whole image, reduced to fit into @c pixels as it is displayed.
struct image_region
{
	image_size pixels;
	bool operator==(const image_region &) const = default;
};

/// Integer rectangle in stored pixel coordinates.
struct pixel_rect
{
	int x = 0;
	int y = 0;
	int width = 0;
	int height = 0;
};

/// Rectangle given by two corners. As in libplacebo, x0 > x1 denotes a horizontal mirror.
struct rect_f
{
	float x0 = 0.0f;
	float y0 = 0.0f;
	float x1 = 0.0f;
	float y1 = 0.0f;
};

/// How the stored pixels of an image are presented: the crop is applied first, in stored
/// coordinates, then the orientation. Decoders describe the geometry instead of applying it.
struct image_geometry
{
	core::orientation orientation = core::orientation::normal;
	std::optional<pixel_rect> crop;

	/// The size of the image as displayed, for stored pixels of size @p stored.
	[[nodiscard]] image_size display_size(image_size stored) const noexcept;
};

/// Where to sample the stored pixels so that @p display_rect (in display coordinates of an image with
/// @p geometry and stored size @p stored_width x @p stored_height) ends up upright: @c crop is in stored
/// coordinates (mirrored as x0 > x1) and is rotated by @c clockwise_turns onto the target.
struct stored_sampling
{
	rect_f crop;
	int clockwise_turns = 0;
};

[[nodiscard]] stored_sampling map_display_rect_to_stored(const image_geometry & geometry, int stored_width,
                                                         int stored_height, rect_f display_rect) noexcept;

/// Crops the image as currently displayed by @p geometry to @p display_rect, given in display coordinates
/// (for formats whose crop can follow a rotation, e.g. HEIF 'clap' after 'irot').
void crop_displayed(image_geometry & geometry, int stored_width, int stored_height, pixel_rect display_rect) noexcept;

/// The size of the image as displayed in pixels of the file, for @p stored pixels decoded reduced from @p source
/// pixels in the file: the crop scaled to the file, then oriented. Without @p source, the size of @p stored.
[[nodiscard]] image_size source_display_size(const image_geometry & geometry, image_size stored,
                                             image_size source) noexcept;

/// Scales the crop of @p geometry when the stored pixels are resampled from @p from_width x @p from_height
/// to @p to_width x @p to_height (e.g. decoding a thumbnail).
void scale_crop(image_geometry & geometry, int from_width, int from_height, int to_width, int to_height) noexcept;

} // namespace clona::core
