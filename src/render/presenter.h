#pragma once

#include "device.h"
#include "display.h"
#include "image_buffer.h"
#include "surface.h"
#include "types.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace clona::render
{

/// Describes one image tile to draw into a frame.
struct tile_draw
{
	const gpu_texture * texture = nullptr;
	const gpu_texture * gain_map_tex = nullptr;              ///< Optional 8-bit Gray8/Rgba8 Gain Map texture.
	const core::gain_map_params * gain_map_params = nullptr; ///< Non-null when GPU Gain Map reconstruction is active.
	const core::color_info * color = nullptr;                ///< Color of the texture; null means sRGB.
	uint64_t icc_signature = 0;                              ///< compute_icc_signature() of an ICC profile in @c color.
	/// Primaries the gain map is applied in (ISO 21496-1 defines them by the base or alternate image).
	core::color_primaries gain_map_primaries = core::color_primaries::bt709;
	/// Subpixel crop in stored image pixels (x0 > x1 mirrors), rotated by @c clockwise_turns onto the dst rect.
	/// All zero means the whole texture.
	float src_x0 = 0.0f, src_y0 = 0.0f, src_x1 = 0.0f, src_y1 = 0.0f;
	int clockwise_turns = 0;
	float dst_x0 = 0.0f, dst_y0 = 0.0f, dst_x1 = 0.0f, dst_y1 = 0.0f; ///< Clipped rect in top-left physical pixels.
	bool nearest_upscale = false;
};

/// Physical highlight rectangle drawn behind the active tile in multi-image layouts.
struct highlight_rect
{
	bool enabled = false;
	float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

/// Result of presenting a frame, used by Canvas to keep UI status metrics in sync.
struct frame_metrics
{
	int fb_width = 1;
	int fb_height = 1;
	int out_bits = 16;
	output_description output{};
	bool changed = false;
};

/// How a frame is drawn besides its tiles.
struct frame_options
{
	render::downscaler downscaler = render::downscaler::hermite;
	bool gamut_overlay = false;
	highlight_rect highlight{};
};

/// What capture() returns of a frame: each stage is the previous one processed further.
enum class capture_stage
{
	/// The scene, which does not depend on any display: linear scRGB (1.0 = SDR white of 203 nits, negative outside
	/// sRGB) in 16-bit float.
	scene,
	/// The scene adapted to the display of the surface: gain maps weighted by its headroom and HDR images tone-mapped
	/// to its peak, in the encoding of the scene.
	adapted,
	/// What the compositor receives for that display: 16-bit BT.2020 Gamma 2.2 for an SDR display, BT.2100 PQ for
	/// an HDR one (see output_description_for()).
	encoded,
};

/// Presents frames of tiles to a surface through a swapchain. Owns the swapchain, the Vulkan surface and the
/// libplacebo renderer composing the frames, which must stay on one thread.
class presenter
{
public:
	/// Creates the Vulkan surface of @p target and a swapchain on it. Both @p dev and @p target must outlive the
	/// presenter. Throws render_error.
	presenter(device & dev, surface & target);
	~presenter();

	presenter(const presenter &) = delete;
	presenter & operator=(const presenter &) = delete;

	/// Presents one frame of @p tiles (rects in top-left pixels) at the size of the surface, adapted and encoded for
	/// its display. Describes the output to the surface whenever it changes, before presenting the first frame
	/// encoded for it. Returns false when the frame could not be presented.
	bool render(std::span<const tile_draw> tiles, const frame_options & options, frame_metrics & out_metrics);

	/// Renders the frame render() would present, at the size of the surface, into @p out up to @p stage instead.
	bool capture(std::span<const tile_draw> tiles, capture_stage stage, core::image_buffer & out,
	             const frame_options & options = {});

private:
	struct impl;
	std::unique_ptr<impl> impl_;
};

} // namespace clona::render
