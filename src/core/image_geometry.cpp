#include "image_geometry.h"

#include <algorithm>
#include <utility>

namespace clona
{

std::optional<Orientation> orientationFromExif(int value) noexcept
{
	if (value < 1 || value > 8) return std::nullopt;
	return static_cast<Orientation>(value);
}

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

namespace
{

struct Size
{
	int width;
	int height;
};

Size croppedSize(const ImageGeometry & geometry, int storedWidth, int storedHeight) noexcept
{
	if (geometry.crop) return {geometry.crop->width, geometry.crop->height};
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
		if (steps.mirror) x = cw - x;
		return std::pair{x, y};
	};

	const auto [ax, ay] = toCropped(displayRect.x0, displayRect.y0);
	const auto [bx, by] = toCropped(displayRect.x1, displayRect.y1);

	const float offsetX = geometry.crop ? static_cast<float>(geometry.crop->x) : 0.0f;
	const float offsetY = geometry.crop ? static_cast<float>(geometry.crop->y) : 0.0f;

	RectF crop{offsetX + std::min(ax, bx), offsetY + std::min(ay, by), offsetX + std::max(ax, bx),
	           offsetY + std::max(ay, by)};
	if (steps.mirror) std::swap(crop.x0, crop.x1);
	return {crop, steps.clockwiseTurns};
}

} // namespace clona
