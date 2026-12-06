#pragma once

#include "image_buffer.h"
#include "test_helpers.h"
#include "vulkan_renderer.h"

#include <cmath>
#include <optional>
#include <span>

namespace clona::test_helpers
{

struct ScopedGpuTex
{
	render::VulkanRenderer & r;
	render::GpuTexture tex;
	~ScopedGpuTex() { r.destroyTexture(tex); }
};

/// The tile of @p texture with @p color, described as ImageLoader::loadForGpu() and PhotoItem do it.
inline render::TileDraw tileWithColor(const render::GpuTexture & texture, const core::ColorInfo & color)
{
	render::TileDraw tile{};
	tile.texture = &texture;
	tile.color = &color;
	tile.iccSignature = render::VulkanRenderer::computeIccSignature(core::iccBytes(color));
	tile.gainMapPrimaries = core::estimatePrimaries(color);
	return tile;
}

/// A display whose peak is @p headroom times its reference white of 203 nits.
inline render::DisplayLuminance displayWithHeadroom(float headroom)
{
	return {.minNits = 0.0f, .maxNits = render::kSdrWhiteNits * headroom, .referenceNits = render::kSdrWhiteNits};
}

/// Renders @p tile over the whole offscreen frame as Canvas places it, see VulkanRenderer::renderOffscreen(). The
/// frame is @p dstW x @p dstH, or the size of the tile's crop (turned by its rotation) when they are 0.
inline bool renderTile(render::VulkanRenderer & renderer, const render::TileDraw & tile, core::ImageBuffer & out,
                       const std::optional<render::DisplayLuminance> & display = std::nullopt,
                       bool encodeOutput = false, bool gamutOverlay = false, int dstW = 0, int dstH = 0,
                       render::Downscaler downscaler = render::Downscaler::Hermite)
{
	if (!tile.texture || !*tile.texture)
		return false;
	const bool hasCrop = tile.srcX0 != tile.srcX1 || tile.srcY0 != tile.srcY1;
	render::TileDraw placed = tile;
	if (!hasCrop)
	{
		placed.srcX1 = static_cast<float>(tile.texture->width);
		placed.srcY1 = static_cast<float>(tile.texture->height);
	}
	const int cropW = static_cast<int>(std::lround(std::abs(placed.srcX1 - placed.srcX0)));
	const int cropH = static_cast<int>(std::lround(std::abs(placed.srcY1 - placed.srcY0)));
	const bool swapped = (tile.clockwiseTurns % 2) != 0;
	const int w = (dstW > 0) ? dstW : (swapped ? cropH : cropW);
	const int h = (dstH > 0) ? dstH : (swapped ? cropW : cropH);
	placed.dstX0 = 0.0f;
	placed.dstY0 = 0.0f;
	placed.dstX1 = static_cast<float>(w);
	placed.dstY1 = static_cast<float>(h);
	return renderer.renderOffscreen(std::span<const render::TileDraw>(&placed, 1), w, h, out, display, encodeOutput,
	                                downscaler, gamutOverlay);
}

} // namespace clona::test_helpers
