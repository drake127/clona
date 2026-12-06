#include "view_layout.h"

#include <algorithm>
#include <cmath>

namespace clona
{

float LayoutResult::targetScrollForIndex(int fileIndex, float currentScrollY, int fbHeight) const noexcept
{
	if (maxScrollY <= 0.0f || cols <= 0 || rowStride <= 0.0f)
		return 0.0f;
	const int row = std::max(fileIndex, 0) / cols;
	const float rowTop = static_cast<float>(row) * rowStride;
	const float rowBottom = rowTop + rowStride;

	if (rowTop < currentScrollY)
	{
		return std::clamp(rowTop, 0.0f, maxScrollY);
	}
	if (rowBottom > currentScrollY + static_cast<float>(fbHeight))
	{
		return std::clamp(rowBottom - static_cast<float>(fbHeight), 0.0f, maxScrollY);
	}
	return std::clamp(currentScrollY, 0.0f, maxScrollY);
}

LayoutResult computeLayout(const LayoutInput & in)
{
	LayoutResult out;
	if (in.totalFiles <= 0 || in.fbWidth <= 0 || in.fbHeight <= 0)
	{
		return out;
	}

	const int active = std::clamp(in.activeIndex, 0, in.totalFiles - 1);
	const int gap = std::max(in.cellGapPx, 0);

	if (in.mode == ViewMode::Single)
	{
		out.cols = 1;
		out.rows = 1;
		out.totalRows = 1;
		out.pageSize = 1;
		out.cells.push_back(LayoutCell{
		    .fileIndex = active,
		    .rect = {0.0f, 0.0f, static_cast<float>(in.fbWidth), static_cast<float>(in.fbHeight)},
		    .isActive = true,
		});
		return out;
	}

	if (in.mode == ViewMode::Filmstrip)
	{
		out.cols = 3;
		out.rows = 1;
		out.totalRows = 1;
		out.pageSize = 3;
		const float cellW = static_cast<float>(std::max((in.fbWidth - gap * 2) / 3, 1));
		const float cellH = static_cast<float>(in.fbHeight);

		for (int i = 0; i < 3; ++i)
		{
			const int fidx = active + i - 1;
			out.cells.push_back(LayoutCell{
			    .fileIndex = (fidx >= 0 && fidx < in.totalFiles) ? fidx : -1,
			    .rect = {static_cast<float>(i) * (cellW + gap), 0.0f, cellW, cellH},
			    .isActive = (i == 1),
			});
		}
		return out;
	}

	// ViewMode::Browse — smoothly scrollable dynamic grid driven by logical tile size.
	const float physTile = std::max(static_cast<float>(in.browseTileSize) * std::max(in.dpr, 1.0f), 96.0f);
	out.cols = std::clamp(static_cast<int>(std::floor((in.fbWidth + gap) / (physTile + gap))), 1, 12);
	const float cellW = static_cast<float>(std::max((in.fbWidth - gap * (out.cols - 1)) / out.cols, 1));
	// Keep square-ish cells (4:3 friendly) so row stride stays predictable during vertical scrolling.
	const float cellH = std::max(std::round(cellW * 0.82f), 80.0f);

	out.rowStride = cellH + static_cast<float>(gap);
	out.rows = std::max(static_cast<int>(std::floor((in.fbHeight + gap) / out.rowStride)), 1);
	out.pageSize = out.cols * out.rows;
	out.totalRows = (in.totalFiles + out.cols - 1) / out.cols;
	out.contentHeight = std::max(out.totalRows * out.rowStride - static_cast<float>(gap), 0.0f);
	out.maxScrollY = std::max(out.contentHeight - static_cast<float>(in.fbHeight), 0.0f);

	const float scrollY = std::clamp(in.scrollY, 0.0f, out.maxScrollY);
	const int firstRow = std::max(static_cast<int>(std::floor(scrollY / out.rowStride)), 0);
	const int lastRow =
	    std::min(static_cast<int>(std::ceil((scrollY + in.fbHeight) / out.rowStride)), out.totalRows - 1);

	out.cells.reserve(static_cast<size_t>((lastRow - firstRow + 1) * out.cols));
	for (int r = firstRow; r <= lastRow; ++r)
	{
		const float y = static_cast<float>(r) * out.rowStride - scrollY;
		for (int c = 0; c < out.cols; ++c)
		{
			const int fidx = r * out.cols + c;
			if (fidx >= in.totalFiles)
				break;
			out.cells.push_back(LayoutCell{
			    .fileIndex = fidx,
			    .rect = {static_cast<float>(c) * (cellW + gap), y, cellW, cellH},
			    .isActive = (fidx == active),
			});
		}
	}
	return out;
}

} // namespace clona
