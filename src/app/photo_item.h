#pragma once

#include "exif_reader.h"
#include "image_buffer.h"
#include "image_loader.h"
#include "view_layout.h"
#include "vulkan_renderer.h"

#include <QString>
#include <QVector2D>

#include <algorithm>
#include <cstdint>
#include <optional>

namespace clona
{

/// Self-contained photo entity decoupled from where or how it is arranged on screen.
/// Owns its decoded metadata, ICC profile, and GPU texture handle, and computes its own
/// aspect-correct subpixel TileDraw inside any CellRect provided by ViewLayout.
struct PhotoItem
{
	QString filePath;
	int maxDimBucket = 0; ///< 0 = full resolution, >0 = preview resolution bucket.
	core::ColorInfo color;
	uint64_t iccSignature = 0;
	core::ColorPrimaries gainMapPrimaries = core::ColorPrimaries::Bt709;
	int imgWidth = 0;  ///< Width as displayed (after crop and orientation).
	int imgHeight = 0; ///< Height as displayed (after crop and orientation).
	int storedWidth = 0;
	int storedHeight = 0;
	core::ImageGeometry geometry;
	core::ImageBuffer pendingImage;   ///< Cleared immediately once uploaded to Vulkan VRAM.
	core::ImageBuffer pendingGainMap; ///< Optional tiny 8-bit Gain Map uploaded to VRAM.
	std::optional<core::GainMapParams> gainMapParams;
	QString sourceCS;
	ExifSummary summary;
	render::GpuTexture gpuTex;
	render::GpuTexture gainMapTex;
	bool loading = false;
	bool texDirty = false;
	bool gainMapTexDirty = false;

	void applyDecoded(const DecodedImage & decoded)
	{
		loading = false;
		color = decoded.color;
		iccSignature = decoded.iccSignature;
		gainMapPrimaries = decoded.gainMapPrimaries;
		storedWidth = decoded.image.width;
		storedHeight = decoded.image.height;
		geometry = decoded.geometry;
		imgWidth = geometry.displayWidth(storedWidth, storedHeight);
		imgHeight = geometry.displayHeight(storedWidth, storedHeight);
		pendingImage = decoded.image;
		if (decoded.gainMap && !decoded.gainMap->image.isEmpty())
		{
			pendingGainMap = decoded.gainMap->image;
			gainMapParams = decoded.gainMap->params;
			gainMapTexDirty = true;
		}
		else
		{
			pendingGainMap = {};
			gainMapParams.reset();
			gainMapTexDirty = false;
		}
		sourceCS = decoded.sourceColorSpace;
		summary = decoded.summary;
		texDirty = true;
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
		if (imgWidth <= 0 || imgHeight <= 0 || rect.w <= 0.0f || rect.h <= 0.0f)
			return 1.0f;
		const float fit = std::min(rect.w / static_cast<float>(imgWidth), rect.h / static_cast<float>(imgHeight));
		return (oneToOne ? 1.0f : fit) * zoom;
	}

	/// Produces a clipped, subpixel-accurate TileDraw for VulkanRenderer inside @p rect,
	/// clamped to the physical framebuffer bounds [0, fbWidth] x [0, fbHeight].
	[[nodiscard]] std::optional<render::TileDraw> buildTileDraw(const CellRect & rect, int fbWidth, int fbHeight,
	                                                            bool oneToOne, float zoom, QVector2D pan,
	                                                            bool nearestUpscale, bool isActiveTile,
	                                                            float paddingPx = 0.0f,
	                                                            bool applyGainMap = false) const noexcept
	{
		if (!gpuTex || imgWidth <= 0 || imgHeight <= 0)
			return std::nullopt;

		const CellRect inner{
		    rect.x + paddingPx,
		    rect.y + paddingPx,
		    std::max(rect.w - 2.0f * paddingPx, 1.0f),
		    std::max(rect.h - 2.0f * paddingPx, 1.0f),
		};

		const float w = static_cast<float>(imgWidth);
		const float h = static_cast<float>(imgHeight);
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

		const bool useGm = applyGainMap && gainMapParams.has_value() && static_cast<bool>(gainMapTex);
		const core::RectF visible{((clipX0 - dx0) / drawW) * w, ((clipY0 - dy0) / drawH) * h,
		                          ((clipX1 - dx0) / drawW) * w, ((clipY1 - dy0) / drawH) * h};
		const core::StoredSampling stored = core::mapDisplayRectToStored(geometry, storedWidth, storedHeight, visible);
		return render::TileDraw{
		    .texture = &gpuTex,
		    .gainMapTex = useGm ? &gainMapTex : nullptr,
		    .gainMapParams = useGm ? &*gainMapParams : nullptr,
		    .color = &color,
		    .iccSignature = iccSignature,
		    .gainMapPrimaries = gainMapPrimaries,
		    .srcX0 = stored.crop.x0,
		    .srcY0 = stored.crop.y0,
		    .srcX1 = stored.crop.x1,
		    .srcY1 = stored.crop.y1,
		    .clockwiseTurns = stored.clockwiseTurns,
		    .dstX0 = clipX0,
		    .dstY0 = clipY0,
		    .dstX1 = clipX1,
		    .dstY1 = clipY1,
		    .nearestUpscale = nearestUpscale,
		    .isActiveTile = isActiveTile,
		};
	}
};

} // namespace clona
