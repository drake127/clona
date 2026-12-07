#pragma once

#include "device.h"
#include "display.h"
#include "image_buffer.h"
#include "surface.h"
#include "tile.h"
#include "types.h"

#include <memory>
#include <optional>
#include <span>

namespace clona::render
{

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
	output_description output{}; ///< What the frame is encoded for.
	/// The surface rejected the description for its display, so the frame is encoded for the last one it accepted.
	bool output_rejected = false;
	bool changed = false;
};

/// How a frame is drawn besides its tiles.
struct frame_options
{
	render::downscaler downscaler = render::downscaler::hermite;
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
	/// Creates the Vulkan surface of @p target and a swapchain on it, presenting with @p dev, which it keeps.
	/// @p target must outlive the presenter. Throws render_error.
	presenter(device & dev, surface & target);
	~presenter();

	presenter(const presenter &) = delete;
	presenter & operator=(const presenter &) = delete;

	/// Presents one frame of @p tiles at the size of the surface, adapted and encoded for
	/// its display. Describes the output to the surface whenever it changes, before presenting the first frame
	/// encoded for it. Returns false when the frame could not be presented.
	bool render(std::span<const tile> tiles, const frame_options & options, frame_metrics & out_metrics);

	/// Renders the frame render() would present, at the size of the surface, into @p out up to @p stage instead.
	bool capture(std::span<const tile> tiles, capture_stage stage, core::image_buffer & out,
	             const frame_options & options = {});

private:
	struct impl;
	std::unique_ptr<impl> impl_;
};

} // namespace clona::render
