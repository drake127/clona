#pragma once

#include <vector>

namespace clona
{

/// High-level presentation mode for the gallery canvas.
enum class ViewMode
{
	Single,    ///< Single photo filling the full physical canvas with zoom/pan/1:1 inspection.
	Filmstrip, ///< 3-photo centered comparison (prev | active | next) with synced zoom/pan.
	Browse,    ///< Gwenview-style dynamic grid (e.g. 3x2, 5x2, 6x3) driven by the tile-size slider.
};

/// Axis-aligned rectangle in top-left physical framebuffer pixels.
struct CellRect
{
	float x = 0.0f;
	float y = 0.0f;
	float w = 0.0f;
	float h = 0.0f;

	[[nodiscard]] bool contains(float px, float py) const noexcept
	{
		return px >= x && px < (x + w) && py >= y && py < (y + h);
	}
};

/// One laid-out slot produced by computeLayout(), decoupled from photo loading and GPU state.
struct LayoutCell
{
	int fileIndex = -1; ///< Index into the gallery file list (-1 = intentionally empty cell).
	CellRect rect; ///< Physical pixel bounds on the Vulkan swapchain (may partially clip top/bottom when scrolling).
	bool isActive = false;
};

/// Pure input parameters describing the current viewport, browse tile size, and scroll offset.
struct LayoutInput
{
	ViewMode mode = ViewMode::Single;
	int totalFiles = 0;
	int activeIndex = 0;
	int fbWidth = 1;
	int fbHeight = 1;
	float dpr = 1.0f;
	int browseTileSize = 320; ///< Target logical px per tile in Browse mode.
	int cellGapPx = 4;        ///< Physical pixel gap between neighboring cells.
	float scrollY = 0.0f;     ///< Current vertical scroll offset in physical pixels (Browse mode).
};

/// Pure output of the layout engine: grid dimensions, scroll range, and visible cells.
struct LayoutResult
{
	int cols = 1;
	int rows = 1;      ///< Visible rows fitting in viewport (used for pageStep).
	int totalRows = 1; ///< Total rows across the entire directory in Browse mode.
	int pageSize = 1;
	float rowStride = 1.0f; ///< Physical px per row (cellH + gap) in Browse mode.
	float contentHeight = 0.0f;
	float maxScrollY = 0.0f;
	std::vector<LayoutCell> cells;

	/// Computes a clamped target scrollY that brings @p fileIndex smoothly into view.
	[[nodiscard]] float targetScrollForIndex(int fileIndex, float currentScrollY, int fbHeight) const noexcept;
};

/// Pure, stateless layout engine that arranges photos into Single, Filmstrip (3-up centered),
/// or a smoothly scrollable Gwenview-style Browse grid fitting the viewport.
[[nodiscard]] LayoutResult computeLayout(const LayoutInput & in);

} // namespace clona
