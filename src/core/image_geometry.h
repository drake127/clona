#pragma once

#include <cstdint>
#include <optional>

namespace clona::core
{

/// How stored pixels are transformed for display, using the EXIF Orientation values 1–8.
enum class Orientation : uint8_t
{
	Normal = 1,
	MirrorHorizontal = 2,
	Rotate180 = 3,
	MirrorVertical = 4,
	Transpose = 5,  ///< Mirror horizontally, then rotate 270° clockwise.
	Rotate90 = 6,   ///< Rotate 90° clockwise.
	Transverse = 7, ///< Mirror horizontally, then rotate 90° clockwise.
	Rotate270 = 8,  ///< Rotate 270° clockwise.
};

/// Returns the orientation for an EXIF Orientation value, or std::nullopt outside 1–8.
[[nodiscard]] std::optional<Orientation> orientationFromExif(int value) noexcept;

/// An orientation split into the steps libplacebo applies: an optional horizontal mirror of the
/// stored pixels, followed by clockwise quarter turns.
struct OrientationSteps
{
	bool mirror = false;
	int clockwiseTurns = 0;
};

[[nodiscard]] OrientationSteps orientationSteps(Orientation orientation) noexcept;

/// The orientation that presents pixels like applying @p first and then @p second.
[[nodiscard]] Orientation composeOrientations(Orientation first, Orientation second) noexcept;

/// The size of an image in pixels.
struct Size
{
	int width = 0;
	int height = 0;
	bool operator==(const Size &) const = default;
};

/// What to decode of an image: today the whole image, reduced to fit into @c pixels as it is displayed.
struct ImageRegion
{
	Size pixels;
};

/// Integer rectangle in stored pixel coordinates.
struct PixelRect
{
	int x = 0;
	int y = 0;
	int width = 0;
	int height = 0;
};

/// Rectangle given by two corners. As in libplacebo, x0 > x1 denotes a horizontal mirror.
struct RectF
{
	float x0 = 0.0f;
	float y0 = 0.0f;
	float x1 = 0.0f;
	float y1 = 0.0f;
};

/// How the stored pixels of an image are presented: the crop is applied first, in stored
/// coordinates, then the orientation. Decoders describe the geometry instead of applying it.
struct ImageGeometry
{
	Orientation orientation = Orientation::Normal;
	std::optional<PixelRect> crop;

	/// Width and height of the image as displayed, for stored pixels of @p storedWidth x @p storedHeight.
	[[nodiscard]] int displayWidth(int storedWidth, int storedHeight) const noexcept;
	[[nodiscard]] int displayHeight(int storedWidth, int storedHeight) const noexcept;
};

/// Where to sample the stored pixels so that @p displayRect (in display coordinates of an image with
/// @p geometry and stored size @p storedWidth x @p storedHeight) ends up upright: @c crop is in stored
/// coordinates (mirrored as x0 > x1) and is rotated by @c clockwiseTurns onto the target.
struct StoredSampling
{
	RectF crop;
	int clockwiseTurns = 0;
};

[[nodiscard]] StoredSampling mapDisplayRectToStored(const ImageGeometry & geometry, int storedWidth, int storedHeight,
                                                    RectF displayRect) noexcept;

/// Crops the image as currently displayed by @p geometry to @p displayRect, given in display coordinates
/// (for formats whose crop can follow a rotation, e.g. HEIF 'clap' after 'irot').
void cropDisplayed(ImageGeometry & geometry, int storedWidth, int storedHeight, PixelRect displayRect) noexcept;

/// Scales the crop of @p geometry when the stored pixels are resampled from @p fromWidth x @p fromHeight
/// to @p toWidth x @p toHeight (e.g. decoding a thumbnail).
void scaleCrop(ImageGeometry & geometry, int fromWidth, int fromHeight, int toWidth, int toHeight) noexcept;

} // namespace clona::core
