#include "tile.h"

#include <algorithm>

namespace clona::render
{

using namespace core;

namespace
{

/// Magnification of the stored pixels from which auto_nearest switches to nearest-neighbor sampling.
constexpr float auto_nearest_threshold = 4.0f;

/// The displayed size of the stored pixels of @p image.
point_f displayed_size(const render_image & image) noexcept
{
	const image_size stored = image.stored_size();
	return {static_cast<float>(image.geometry().display_width(stored.width, stored.height)),
	        static_cast<float>(image.geometry().display_height(stored.width, stored.height))};
}

/// Pixels of the file per stored pixel: more than 1 for a preview.
float source_per_stored(const render_image & image) noexcept
{
	const image_size stored = image.stored_size();
	const image_size source = image.source_size();
	return (stored.width > 0 && source.width > 0) ? static_cast<float>(source.width) / static_cast<float>(stored.width)
	                                              : 1.0f;
}

/// Physical pixels per stored pixel at which @p t shows its image.
float stored_scale(const tile & t) noexcept
{
	const point_f shown = displayed_size(*t.image);
	if (shown.x <= 0.0f || shown.y <= 0.0f)
		return 1.0f;
	const float base = (t.view.mode == scale_mode::fit)
	                       ? std::min((t.rect.x1 - t.rect.x0) / shown.x, (t.rect.y1 - t.rect.y0) / shown.y)
	                       : source_per_stored(*t.image);
	return base * t.view.zoom;
}

point_f rect_center(const rect_f & rect) noexcept
{
	return {0.5f * (rect.x0 + rect.x1), 0.5f * (rect.y0 + rect.y1)};
}

} // namespace

rect_f image_rect(const tile & t) noexcept
{
	if (!t.image)
		return {};
	const point_f shown = displayed_size(*t.image);
	const float scale = stored_scale(t);
	const float w = shown.x * scale;
	const float h = shown.y * scale;
	const point_f c = rect_center(t.rect);
	const float x0 = c.x - t.view.center.x * w;
	const float y0 = c.y - t.view.center.y * h;
	return {x0, y0, x0 + w, y0 + h};
}

float scale_of(const tile & t) noexcept
{
	if (!t.image)
		return 1.0f;
	return stored_scale(t) / source_per_stored(*t.image);
}

bool upscales_nearest(const tile & t) noexcept
{
	switch (t.view.upscaler)
	{
	case upscaler::nearest:
		return true;
	case upscaler::ewa_lanczos_sharp:
		return false;
	case upscaler::auto_nearest:
		return t.image && stored_scale(t) >= auto_nearest_threshold;
	}
	return false;
}

tile_view zoomed_at(const tile & t, float zoom, point_f anchor) noexcept
{
	tile_view view = t.view;
	const rect_f before = image_rect(t);
	const float w = before.x1 - before.x0;
	const float h = before.y1 - before.y0;
	if (w <= 0.0f || h <= 0.0f || t.view.zoom <= 0.0f)
	{
		view.zoom = zoom;
		return view;
	}
	// The point of the image under the anchor, and where it is relative to the center of the tile.
	const point_f at{(anchor.x - before.x0) / w, (anchor.y - before.y0) / h};
	const point_f c = rect_center(t.rect);
	const float factor = zoom / t.view.zoom;
	view.zoom = zoom;
	view.center = {at.x - (anchor.x - c.x) / (w * factor), at.y - (anchor.y - c.y) / (h * factor)};
	return view;
}

tile_view panned_by(const tile & t, point_f delta) noexcept
{
	tile_view view = t.view;
	const rect_f shown = image_rect(t);
	const float w = shown.x1 - shown.x0;
	const float h = shown.y1 - shown.y0;
	if (w > 0.0f && h > 0.0f)
		view.center = {view.center.x - delta.x / w, view.center.y - delta.y / h};
	return view;
}

} // namespace clona::render
