#pragma once

#include "image_buffer.h"
#include "test_helpers.h"
#include "vulkan_renderer.h"

#include <cmath>
#include <optional>
#include <span>

namespace clona::test_helpers
{

struct scoped_gpu_tex
{
	render::vulkan_renderer & r;
	render::gpu_texture tex;
	~scoped_gpu_tex() { r.destroy_texture(tex); }
};

/// The tile of @p texture with @p color, described as ImageCache and PhotoItem do it.
inline render::tile_draw tile_with_color(const render::gpu_texture & texture, const core::color_info & color)
{
	render::tile_draw tile{};
	tile.texture = &texture;
	tile.color = &color;
	tile.icc_signature = render::vulkan_renderer::compute_icc_signature(core::icc_bytes(color));
	tile.gain_map_primaries = core::estimate_primaries(color);
	return tile;
}

/// A display whose peak is @p headroom times its reference white of 203 nits.
inline render::display_luminance display_with_headroom(float headroom)
{
	return {.min_nits = 0.0f, .max_nits = render::sdr_white_nits * headroom, .reference_nits = render::sdr_white_nits};
}

/// Renders @p tile over the whole offscreen frame as Canvas places it, see vulkan_renderer::render_offscreen(). The
/// frame is @p dst_w x @p dst_h, or the size of the tile's crop (turned by its rotation) when they are 0.
inline bool render_tile(render::vulkan_renderer & renderer, const render::tile_draw & tile, core::image_buffer & out,
                        const std::optional<render::display_luminance> & display = std::nullopt,
                        bool encode_output = false, bool gamut_overlay = false, int dst_w = 0, int dst_h = 0,
                        render::downscaler downscaler = render::downscaler::hermite)
{
	if (!tile.texture || !*tile.texture)
		return false;
	const bool has_crop = tile.src_x0 != tile.src_x1 || tile.src_y0 != tile.src_y1;
	render::tile_draw placed = tile;
	if (!has_crop)
	{
		placed.src_x1 = static_cast<float>(tile.texture->width);
		placed.src_y1 = static_cast<float>(tile.texture->height);
	}
	const int crop_w = static_cast<int>(std::lround(std::abs(placed.src_x1 - placed.src_x0)));
	const int crop_h = static_cast<int>(std::lround(std::abs(placed.src_y1 - placed.src_y0)));
	const bool swapped = (tile.clockwise_turns % 2) != 0;
	const int w = (dst_w > 0) ? dst_w : (swapped ? crop_h : crop_w);
	const int h = (dst_h > 0) ? dst_h : (swapped ? crop_w : crop_h);
	placed.dst_x0 = 0.0f;
	placed.dst_y0 = 0.0f;
	placed.dst_x1 = static_cast<float>(w);
	placed.dst_y1 = static_cast<float>(h);
	return renderer.render_offscreen(std::span<const render::tile_draw>(&placed, 1), w, h, out, display, encode_output,
	                                 downscaler, gamut_overlay);
}

} // namespace clona::test_helpers
