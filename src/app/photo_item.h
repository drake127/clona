#pragma once

#include "exif_reader.h"
#include "image_buffer.h"
#include "image_loader.h"
#include "presenter.h"
#include "render_image.h"
#include "thread_pool.h"
#include "view_layout.h"

#include <QString>
#include <QVector2D>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>

namespace clona
{

/// A photo shown in a cell of the layout: its latest decoded document, the image of it in VRAM, and what the
/// status bar and EXIF panel show of it. Computes its aspect-correct subpixel render::tile_draw inside any
/// CellRect provided by ViewLayout.
struct PhotoItem
{
	QString filePath;
	int maxDimBucket = 0; ///< 0 = full resolution, >0 = preview resolution bucket.
	/// Decoded and waiting for the device, which prepares it for the GPU.
	std::shared_ptr<const core::image_document> pendingDocument;
	std::shared_ptr<const core::image_document> preparingDocument; ///< Being uploaded by @c preparing.
	core::task preparing;
	/// Drawn, also while the document of another resolution bucket is prepared to replace it.
	std::shared_ptr<const render::render_image> image;
	std::optional<core::gain_map_params> gainMapParams;
	QString sourceCS;
	ExifSummary summary;
	bool loading = false;

	void applyDecoded(const DecodedImage & decoded)
	{
		loading = false;
		pendingDocument = decoded.document;
		gainMapParams = decoded.document->gain_map ? std::optional(decoded.document->gain_map->params) : std::nullopt;
		sourceCS = decoded.sourceColorSpace;
		summary = decoded.summary;
	}

	/// The size of the drawn image as displayed (after crop and orientation), 0 x 0 without one.
	[[nodiscard]] core::image_size displaySize() const noexcept
	{
		if (!image)
			return {};
		const core::image_size stored = image->stored_size();
		return {image->geometry().display_width(stored.width, stored.height),
		        image->geometry().display_height(stored.width, stored.height)};
	}

	[[nodiscard]] QString displayColorSpace(bool ultraHdrEnabled) const
	{
		if (ultraHdrEnabled && gainMapParams)
		{
			return QStringLiteral("%1 + %2").arg(sourceCS, describeGainMap(*gainMapParams));
		}
		return sourceCS;
	}

	/// Computes physical pixel scale (image px -> physical display px) inside @p rect.
	[[nodiscard]] float effectiveScale(const CellRect & rect, bool oneToOne, float zoom) const noexcept
	{
		const core::image_size shown = displaySize();
		if (shown.width <= 0 || shown.height <= 0 || rect.w <= 0.0f || rect.h <= 0.0f)
			return 1.0f;
		const float fit = std::min(rect.w / static_cast<float>(shown.width), rect.h / static_cast<float>(shown.height));
		return (oneToOne ? 1.0f : fit) * zoom;
	}

	/// Produces a clipped, subpixel-accurate render::tile_draw for render::presenter inside @p rect,
	/// clamped to the physical framebuffer bounds [0, fbWidth] x [0, fbHeight].
	[[nodiscard]] std::optional<render::tile_draw> buildTileDraw(const CellRect & rect, int fbWidth, int fbHeight,
	                                                             bool oneToOne, float zoom, QVector2D pan,
	                                                             bool nearestUpscale, float paddingPx = 0.0f,
	                                                             bool applyGainMap = false) const noexcept
	{
		const core::image_size shown = displaySize();
		if (shown.width <= 0 || shown.height <= 0)
			return std::nullopt;

		const CellRect inner{
		    rect.x + paddingPx,
		    rect.y + paddingPx,
		    std::max(rect.w - 2.0f * paddingPx, 1.0f),
		    std::max(rect.h - 2.0f * paddingPx, 1.0f),
		};

		const float w = static_cast<float>(shown.width);
		const float h = static_cast<float>(shown.height);
		const float scale = effectiveScale(inner, oneToOne, zoom);
		const float drawW = w * scale;
		const float drawH = h * scale;
		const float cx = inner.x + (0.5f + 0.5f * pan.x()) * inner.w;
		const float cy = inner.y + (0.5f - 0.5f * pan.y()) * inner.h;

		const float dx0 = cx - 0.5f * drawW;
		const float dx1 = cx + 0.5f * drawW;
		const float dy0 = cy - 0.5f * drawH;
		const float dy1 = cy + 0.5f * drawH;

		const float visX0 = std::max(inner.x, 0.0f);
		const float visX1 = std::min(inner.x + inner.w, static_cast<float>(fbWidth));
		const float visY0 = std::max(inner.y, 0.0f);
		const float visY1 = std::min(inner.y + inner.h, static_cast<float>(fbHeight));

		const float clipX0 = std::clamp(dx0, visX0, visX1);
		const float clipX1 = std::clamp(dx1, visX0, visX1);
		const float clipY0 = std::clamp(dy0, visY0, visY1);
		const float clipY1 = std::clamp(dy1, visY0, visY1);
		if (clipX1 <= clipX0 || clipY1 <= clipY0)
			return std::nullopt;

		const core::rect_f visible{((clipX0 - dx0) / drawW) * w, ((clipY0 - dy0) / drawH) * h,
		                           ((clipX1 - dx0) / drawW) * w, ((clipY1 - dy0) / drawH) * h};
		const core::image_size stored_size = image->stored_size();
		const core::stored_sampling stored =
		    core::map_display_rect_to_stored(image->geometry(), stored_size.width, stored_size.height, visible);
		return render::tile_draw{
		    .image = image.get(),
		    .apply_gain_map = applyGainMap,
		    .src_x0 = stored.crop.x0,
		    .src_y0 = stored.crop.y0,
		    .src_x1 = stored.crop.x1,
		    .src_y1 = stored.crop.y1,
		    .clockwise_turns = stored.clockwise_turns,
		    .dst_x0 = clipX0,
		    .dst_y0 = clipY0,
		    .dst_x1 = clipX1,
		    .dst_y1 = clipY1,
		    .nearest_upscale = nearestUpscale,
		};
	}
};

} // namespace clona
