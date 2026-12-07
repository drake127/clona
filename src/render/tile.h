#pragma once

#include "image_geometry.h"
#include "render_image.h"
#include "types.h"

#include <memory>

namespace clona::render
{

/// The size an image is shown at before zooming.
enum class scale_mode
{
	fit,        ///< The whole image fits into its tile.
	one_to_one, ///< One physical pixel per pixel of the file the image was decoded from.
};

/// What a tile shows instead of the plain image.
enum class filter
{
	none,
	gamut, ///< Dimmed gray inside sRGB, magenta outside it, amber above SDR white.
};

/// A point in physical pixels, or in normalized image coordinates.
struct point_f
{
	float x = 0.0f;
	float y = 0.0f;
};

/// How a tile shows its image: a value the application keeps and changes with zoomed_at() and panned_by().
struct tile_view
{
	scale_mode mode = scale_mode::fit;
	float zoom = 1.0f; ///< Relative to @c mode.
	/// The point of the displayed image at the center of the tile, from (0, 0) at its top left to (1, 1). Being
	/// independent of the resolution, it stays when a preview is replaced by the full image.
	point_f center{0.5f, 0.5f};
	render::upscaler upscaler = render::upscaler::auto_nearest;
	render::downscaler downscaler = render::downscaler::hermite;
	bool gain_map = true; ///< Weights the gain map of the image, if it has one, by the display's headroom.
	render::filter filter = render::filter::none;
};

/// One image in a rectangle of the frame, clipped to it.
struct tile
{
	core::rect_f rect; ///< In top-left physical pixels of the frame.
	std::shared_ptr<const render_image> image;
	tile_view view;
};

/// Where the whole displayed image of @p t lies in the frame, possibly beyond its tile. Empty without an image.
[[nodiscard]] core::rect_f image_rect(const tile & t) noexcept;

/// Physical pixels per pixel of the file that @p t shows its image at.
[[nodiscard]] float scale_of(const tile & t) noexcept;

/// Whether @p t magnifies its image with nearest-neighbor sampling.
[[nodiscard]] bool upscales_nearest(const tile & t) noexcept;

/// The view of @p t at @p zoom, which keeps the point of the image at @p anchor (in the frame) in place.
[[nodiscard]] tile_view zoomed_at(const tile & t, float zoom, point_f anchor) noexcept;

/// The view of @p t with its image dragged by @p delta physical pixels.
[[nodiscard]] tile_view panned_by(const tile & t, point_f delta) noexcept;

} // namespace clona::render
