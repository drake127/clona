#include "image_geometry.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace clona::core
{

std::optional<orientation> orientation_from_exif(int value) noexcept
{
	if (value < 1 || value > 8)
		return std::nullopt;
	return static_cast<orientation>(value);
}

namespace
{

/// An orientation split into the steps libplacebo applies: an optional horizontal mirror of the
/// stored pixels, followed by clockwise quarter turns.
struct orientation_steps
{
	bool mirror = false;
	int clockwise_turns = 0;
};

orientation_steps steps_of(orientation orientation) noexcept
{
	switch (orientation)
	{
	case orientation::normal:
		return {false, 0};
	case orientation::mirror_horizontal:
		return {true, 0};
	case orientation::rotate180:
		return {false, 2};
	case orientation::mirror_vertical:
		return {true, 2};
	case orientation::transpose:
		return {true, 3};
	case orientation::rotate90:
		return {false, 1};
	case orientation::transverse:
		return {true, 1};
	case orientation::rotate270:
		return {false, 3};
	}
	return {false, 0};
}

} // namespace

orientation compose_orientations(orientation first, orientation second) noexcept
{
	// Each orientation is Rotate(turns) after an optional mirror. A mirror reverses the direction of
	// turns applied before it, so second(first) = Rotate(t2 +/- t1) after mirror(m1 xor m2).
	const orientation_steps a = steps_of(first);
	const orientation_steps b = steps_of(second);
	const bool mirror = a.mirror != b.mirror;
	const int turns = (((b.clockwise_turns + (b.mirror ? -a.clockwise_turns : a.clockwise_turns)) % 4) + 4) % 4;
	for (int value = 1; value <= 8; ++value)
	{
		const auto candidate = static_cast<orientation>(value);
		const orientation_steps c = steps_of(candidate);
		if (c.mirror == mirror && c.clockwise_turns == turns)
			return candidate;
	}
	return orientation::normal;
}

namespace
{

image_size cropped_size(const image_geometry & geometry, int stored_width, int stored_height) noexcept
{
	if (geometry.crop)
		return {geometry.crop->width, geometry.crop->height};
	return {stored_width, stored_height};
}

} // namespace

image_size image_geometry::display_size(image_size stored) const noexcept
{
	const image_size s = cropped_size(*this, stored.width, stored.height);
	return (steps_of(orientation).clockwise_turns % 2 == 1) ? image_size{s.height, s.width} : s;
}

stored_sampling map_display_rect_to_stored(const image_geometry & geometry, int stored_width, int stored_height,
                                           rect_f display_rect) noexcept
{
	const image_size cropped = cropped_size(geometry, stored_width, stored_height);
	const orientation_steps steps = steps_of(geometry.orientation);
	const float cw = static_cast<float>(cropped.width);
	const float ch = static_cast<float>(cropped.height);

	// Maps a display point back into cropped stored coordinates. The display transform mirrors
	// first and then turns, so the inverse undoes the turns first and then the mirror.
	const auto to_cropped = [&](float x, float y)
	{
		// Size of the space the point is currently in, starting with the display size.
		float width = (steps.clockwise_turns % 2 == 1) ? ch : cw;
		float height = (steps.clockwise_turns % 2 == 1) ? cw : ch;
		for (int i = 0; i < steps.clockwise_turns; ++i)
		{
			// A clockwise turn maps (x, y) to (width_after - y, x); undo it and swap the size back.
			const float prev_x = y;
			const float prev_y = width - x;
			x = prev_x;
			y = prev_y;
			std::swap(width, height);
		}
		if (steps.mirror)
			x = cw - x;
		return std::pair{x, y};
	};

	const auto [ax, ay] = to_cropped(display_rect.x0, display_rect.y0);
	const auto [bx, by] = to_cropped(display_rect.x1, display_rect.y1);

	const float offset_x = geometry.crop ? static_cast<float>(geometry.crop->x) : 0.0f;
	const float offset_y = geometry.crop ? static_cast<float>(geometry.crop->y) : 0.0f;

	rect_f crop{offset_x + std::min(ax, bx), offset_y + std::min(ay, by), offset_x + std::max(ax, bx),
	            offset_y + std::max(ay, by)};
	if (steps.mirror)
		std::swap(crop.x0, crop.x1);
	return {crop, steps.clockwise_turns};
}

void crop_displayed(image_geometry & geometry, int stored_width, int stored_height, pixel_rect display_rect) noexcept
{
	const rect_f display{static_cast<float>(display_rect.x), static_cast<float>(display_rect.y),
	                     static_cast<float>(display_rect.x + display_rect.width),
	                     static_cast<float>(display_rect.y + display_rect.height)};
	const rect_f stored = map_display_rect_to_stored(geometry, stored_width, stored_height, display).crop;
	const int x0 = static_cast<int>(std::lround(std::min(stored.x0, stored.x1)));
	const int x1 = static_cast<int>(std::lround(std::max(stored.x0, stored.x1)));
	const int y0 = static_cast<int>(std::lround(std::min(stored.y0, stored.y1)));
	const int y1 = static_cast<int>(std::lround(std::max(stored.y0, stored.y1)));
	geometry.crop = pixel_rect{x0, y0, x1 - x0, y1 - y0};
}

void scale_crop(image_geometry & geometry, int from_width, int from_height, int to_width, int to_height) noexcept
{
	if (!geometry.crop || from_width <= 0 || from_height <= 0)
		return;
	const double sx = static_cast<double>(to_width) / from_width;
	const double sy = static_cast<double>(to_height) / from_height;
	const pixel_rect c = *geometry.crop;
	const int x0 = static_cast<int>(std::lround(c.x * sx));
	const int y0 = static_cast<int>(std::lround(c.y * sy));
	const int x1 = static_cast<int>(std::lround((c.x + c.width) * sx));
	const int y1 = static_cast<int>(std::lround((c.y + c.height) * sy));
	geometry.crop = pixel_rect{x0, y0, std::max(x1 - x0, 1), std::max(y1 - y0, 1)};
}

image_size source_display_size(const image_geometry & geometry, image_size stored, image_size source) noexcept
{
	if (source.width <= 0 || source.height <= 0)
		return geometry.display_size(stored);
	image_geometry in_source = geometry;
	scale_crop(in_source, stored.width, stored.height, source.width, source.height);
	return in_source.display_size(source);
}

} // namespace clona::core
