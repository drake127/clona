#include "image_geometry.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace clona::core
{

std::optional<Orientation> orientationFromExif(int value) noexcept
{
	if (value < 1 || value > 8)
		return std::nullopt;
	return static_cast<Orientation>(value);
}

namespace
{

/// An orientation split into the steps libplacebo applies: an optional horizontal mirror of the
/// stored pixels, followed by clockwise quarter turns.
struct OrientationSteps
{
	bool mirror = false;
	int clockwiseTurns = 0;
};

OrientationSteps orientationSteps(Orientation orientation) noexcept
{
	switch (orientation)
	{
	case Orientation::Normal:
		return {false, 0};
	case Orientation::MirrorHorizontal:
		return {true, 0};
	case Orientation::Rotate180:
		return {false, 2};
	case Orientation::MirrorVertical:
		return {true, 2};
	case Orientation::Transpose:
		return {true, 3};
	case Orientation::Rotate90:
		return {false, 1};
	case Orientation::Transverse:
		return {true, 1};
	case Orientation::Rotate270:
		return {false, 3};
	}
	return {false, 0};
}

} // namespace

Orientation composeOrientations(Orientation first, Orientation second) noexcept
{
	// Each orientation is Rotate(turns) after an optional mirror. A mirror reverses the direction of
	// turns applied before it, so second(first) = Rotate(t2 +/- t1) after mirror(m1 xor m2).
	const OrientationSteps a = orientationSteps(first);
	const OrientationSteps b = orientationSteps(second);
	const bool mirror = a.mirror != b.mirror;
	const int turns = (((b.clockwiseTurns + (b.mirror ? -a.clockwiseTurns : a.clockwiseTurns)) % 4) + 4) % 4;
	for (int value = 1; value <= 8; ++value)
	{
		const auto candidate = static_cast<Orientation>(value);
		const OrientationSteps c = orientationSteps(candidate);
		if (c.mirror == mirror && c.clockwiseTurns == turns)
			return candidate;
	}
	return Orientation::Normal;
}

namespace
{

Size croppedSize(const ImageGeometry & geometry, int storedWidth, int storedHeight) noexcept
{
	if (geometry.crop)
		return {geometry.crop->width, geometry.crop->height};
	return {storedWidth, storedHeight};
}

} // namespace

int ImageGeometry::displayWidth(int storedWidth, int storedHeight) const noexcept
{
	const Size s = croppedSize(*this, storedWidth, storedHeight);
	return (orientationSteps(orientation).clockwiseTurns % 2 == 1) ? s.height : s.width;
}

int ImageGeometry::displayHeight(int storedWidth, int storedHeight) const noexcept
{
	const Size s = croppedSize(*this, storedWidth, storedHeight);
	return (orientationSteps(orientation).clockwiseTurns % 2 == 1) ? s.width : s.height;
}

StoredSampling mapDisplayRectToStored(const ImageGeometry & geometry, int storedWidth, int storedHeight,
                                      RectF displayRect) noexcept
{
	const Size cropped = croppedSize(geometry, storedWidth, storedHeight);
	const OrientationSteps steps = orientationSteps(geometry.orientation);
	const float cw = static_cast<float>(cropped.width);
	const float ch = static_cast<float>(cropped.height);

	// Maps a display point back into cropped stored coordinates. The display transform mirrors
	// first and then turns, so the inverse undoes the turns first and then the mirror.
	const auto toCropped = [&](float x, float y)
	{
		// Size of the space the point is currently in, starting with the display size.
		float width = (steps.clockwiseTurns % 2 == 1) ? ch : cw;
		float height = (steps.clockwiseTurns % 2 == 1) ? cw : ch;
		for (int i = 0; i < steps.clockwiseTurns; ++i)
		{
			// A clockwise turn maps (x, y) to (width_after - y, x); undo it and swap the size back.
			const float prevX = y;
			const float prevY = width - x;
			x = prevX;
			y = prevY;
			std::swap(width, height);
		}
		if (steps.mirror)
			x = cw - x;
		return std::pair{x, y};
	};

	const auto [ax, ay] = toCropped(displayRect.x0, displayRect.y0);
	const auto [bx, by] = toCropped(displayRect.x1, displayRect.y1);

	const float offsetX = geometry.crop ? static_cast<float>(geometry.crop->x) : 0.0f;
	const float offsetY = geometry.crop ? static_cast<float>(geometry.crop->y) : 0.0f;

	RectF crop{offsetX + std::min(ax, bx), offsetY + std::min(ay, by), offsetX + std::max(ax, bx),
	           offsetY + std::max(ay, by)};
	if (steps.mirror)
		std::swap(crop.x0, crop.x1);
	return {crop, steps.clockwiseTurns};
}

void cropDisplayed(ImageGeometry & geometry, int storedWidth, int storedHeight, PixelRect displayRect) noexcept
{
	const RectF display{static_cast<float>(displayRect.x), static_cast<float>(displayRect.y),
	                    static_cast<float>(displayRect.x + displayRect.width),
	                    static_cast<float>(displayRect.y + displayRect.height)};
	const RectF stored = mapDisplayRectToStored(geometry, storedWidth, storedHeight, display).crop;
	const int x0 = static_cast<int>(std::lround(std::min(stored.x0, stored.x1)));
	const int x1 = static_cast<int>(std::lround(std::max(stored.x0, stored.x1)));
	const int y0 = static_cast<int>(std::lround(std::min(stored.y0, stored.y1)));
	const int y1 = static_cast<int>(std::lround(std::max(stored.y0, stored.y1)));
	geometry.crop = PixelRect{x0, y0, x1 - x0, y1 - y0};
}

void scaleCrop(ImageGeometry & geometry, int fromWidth, int fromHeight, int toWidth, int toHeight) noexcept
{
	if (!geometry.crop || fromWidth <= 0 || fromHeight <= 0)
		return;
	const double sx = static_cast<double>(toWidth) / fromWidth;
	const double sy = static_cast<double>(toHeight) / fromHeight;
	const PixelRect c = *geometry.crop;
	const int x0 = static_cast<int>(std::lround(c.x * sx));
	const int y0 = static_cast<int>(std::lround(c.y * sy));
	const int x1 = static_cast<int>(std::lround((c.x + c.width) * sx));
	const int y1 = static_cast<int>(std::lround((c.y + c.height) * sy));
	geometry.crop = PixelRect{x0, y0, std::max(x1 - x0, 1), std::max(y1 - y0, 1)};
}

} // namespace clona::core
