#pragma once

#include "display_color_backend.h"
#include "image_buffer.h"
#include "types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

struct wl_display;
struct wl_surface;

namespace clona::render
{

/// Opaque GPU texture handle managed by vulkan_renderer (zero Vulkan/libplacebo headers exposed).
struct gpu_texture
{
	void * tex = nullptr;
	int width = 0;
	int height = 0;
	int src_bits = 8;
	bool has_alpha = false;
	int component_map[4] = {0, 1, 2, 3};

	[[nodiscard]] explicit operator bool() const noexcept { return tex != nullptr; }
};

/// Describes one image tile to draw into the physical swapchain framebuffer.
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

/// Pure Vulkan + libplacebo + Wayland color-management renderer.
///
/// Owns all GPU resources (VkInstance, VkSurfaceKHR, pl_vulkan, pl_swapchain, pl_renderer,
/// disk-backed pl_cache, and wayland_color_manager). Knows nothing about Qt widgets, input, or files.
class vulkan_renderer
{
public:
	vulkan_renderer();
	~vulkan_renderer();

	vulkan_renderer(const vulkan_renderer &) = delete;
	vulkan_renderer & operator=(const vulkan_renderer &) = delete;

	/// Initializes Vulkan, libplacebo, and optional disk shader/LUT cache on @p wayland_display / @p wayland_surface.
	bool init(wl_display * wayland_display, wl_surface * wayland_surface, const std::string & cache_file_path);
	/// Initializes Vulkan + libplacebo like init(), but without a Wayland surface (offscreen rendering only).
	bool init_headless(const std::string & cache_file_path = {});
	/// Registers a platform-agnostic listener for external display color/HDR change events.
	void set_display_color_event_callback(display_color_backend::event_callback cb);
	[[nodiscard]] bool is_ready() const noexcept;
	[[nodiscard]] bool init_failed() const noexcept;
	/// Why init() failed, for the user (empty unless init_failed()).
	[[nodiscard]] std::string init_error() const;

	/// Computes a fast 64-bit signature for an ICC profile (used by libplacebo to cache GPU 3D LUTs).
	[[nodiscard]] static uint64_t compute_icc_signature(std::span<const uint8_t> icc) noexcept;

	/// Uploads a native image_buffer directly into a Vulkan texture (reusing @p in_out if compatible).
	bool upload_texture(const core::image_buffer & img, gpu_texture & in_out);

	/// Destroys a previously uploaded GPU texture and resets @p tex.
	void destroy_texture(gpu_texture & tex) noexcept;

	/// Presents one frame at physical pixel dimensions (@p req_w x @p req_h) with @p tiles.
	bool render_frame(int req_w, int req_h, downscaler downscaler, bool gamut_overlay, const highlight_rect & highlight,
	                  std::span<const tile_draw> tiles, frame_metrics & out_metrics);

	/// Renders @p tiles (rects in top-left pixels of a @p width x @p height frame) offscreen through the pipeline of
	/// render_frame() into @p out, as linear scRGB (1.0 = SDR white of 203 nits, negative outside sRGB) in 16-bit
	/// float. Without @p display, @p out is the scene, which does not depend on any display. With @p display, it is
	/// the scene adapted to it: gain maps weighted by its headroom and HDR images tone-mapped to its peak. With
	/// @p encode_output (which needs @p display), @p out is what the compositor receives for that display: 16-bit
	/// BT.2020 Gamma 2.2 for an SDR display, BT.2100 PQ for an HDR one (see output_description_for()).
	bool render_offscreen(std::span<const tile_draw> tiles, int width, int height, core::image_buffer & out,
	                      const std::optional<display_luminance> & display = std::nullopt, bool encode_output = false,
	                      downscaler downscaler = downscaler::hermite, bool gamut_overlay = false);

	/// Cleanly flushes GPU work, saves pl_cache to disk, and destroys all Vulkan objects.
	void shutdown() noexcept;

private:
	struct impl;
	std::unique_ptr<impl> impl_;
};

} // namespace clona::render
