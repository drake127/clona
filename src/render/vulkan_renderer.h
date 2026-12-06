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

/// Opaque GPU texture handle managed by VulkanRenderer (zero Vulkan/libplacebo headers exposed).
struct GpuTexture
{
	void * tex = nullptr;
	int width = 0;
	int height = 0;
	int srcBits = 8;
	bool hasAlpha = false;
	int componentMap[4] = {0, 1, 2, 3};

	[[nodiscard]] explicit operator bool() const noexcept { return tex != nullptr; }
};

/// Describes one image tile to draw into the physical swapchain framebuffer.
struct TileDraw
{
	const GpuTexture * texture = nullptr;
	const GpuTexture * gainMapTex = nullptr;             ///< Optional 8-bit Gray8/Rgba8 Gain Map texture.
	const core::GainMapParams * gainMapParams = nullptr; ///< Non-null when GPU Gain Map reconstruction is active.
	const core::ColorInfo * color = nullptr;             ///< Color of the texture; null means sRGB.
	uint64_t iccSignature = 0;                           ///< computeIccSignature() of an ICC profile in @c color.
	/// Primaries the gain map is applied in (ISO 21496-1 defines them by the base or alternate image).
	core::ColorPrimaries gainMapPrimaries = core::ColorPrimaries::Bt709;
	/// Subpixel crop in stored image pixels (x0 > x1 mirrors), rotated by @c clockwiseTurns onto the dst rect.
	/// All zero means the whole texture.
	float srcX0 = 0.0f, srcY0 = 0.0f, srcX1 = 0.0f, srcY1 = 0.0f;
	int clockwiseTurns = 0;
	float dstX0 = 0.0f, dstY0 = 0.0f, dstX1 = 0.0f, dstY1 = 0.0f; ///< Clipped rect in top-left physical pixels.
	bool nearestUpscale = false;
	bool isActiveTile = false;
};

/// Physical highlight rectangle drawn behind the active tile in multi-image layouts.
struct HighlightRect
{
	bool enabled = false;
	float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

/// Result of presenting a frame, used by Canvas to keep UI status metrics in sync.
struct FrameMetrics
{
	int fbWidth = 1;
	int fbHeight = 1;
	int outBits = 16;
	OutputDescription output{};
	bool changed = false;
};

/// Pure Vulkan + libplacebo + Wayland color-management renderer.
///
/// Owns all GPU resources (VkInstance, VkSurfaceKHR, pl_vulkan, pl_swapchain, pl_renderer,
/// disk-backed pl_cache, and WaylandColorManager). Knows nothing about Qt widgets, input, or files.
class VulkanRenderer
{
public:
	VulkanRenderer();
	~VulkanRenderer();

	VulkanRenderer(const VulkanRenderer &) = delete;
	VulkanRenderer & operator=(const VulkanRenderer &) = delete;

	/// Initializes Vulkan, libplacebo, and optional disk shader/LUT cache on @p wlDisplay / @p wlSurface.
	bool init(wl_display * wlDisplay, wl_surface * wlSurface, const std::string & cacheFilePath);
	/// Initializes Vulkan + libplacebo like init(), but without a Wayland surface (offscreen rendering only).
	bool initHeadless(const std::string & cacheFilePath = {});
	/// Registers a platform-agnostic listener for external display color/HDR change events.
	void setDisplayColorEventCallback(DisplayColorBackend::EventCallback cb);
	[[nodiscard]] bool isReady() const noexcept;
	[[nodiscard]] bool initFailed() const noexcept;
	/// Why init() failed, for the user (empty unless initFailed()).
	[[nodiscard]] std::string initError() const;

	/// Computes a fast 64-bit signature for an ICC profile (used by libplacebo to cache GPU 3D LUTs).
	[[nodiscard]] static uint64_t computeIccSignature(std::span<const uint8_t> icc) noexcept;

	/// Returns the compiled libplacebo version string (e.g. "v7.387.0").
	[[nodiscard]] static const char * libplaceboVersion() noexcept;

	/// Uploads a native ImageBuffer directly into a Vulkan texture (reusing @p inOut if compatible).
	bool uploadTexture(const core::ImageBuffer & img, GpuTexture & inOut);

	/// Destroys a previously uploaded GPU texture and resets @p tex.
	void destroyTexture(GpuTexture & tex) noexcept;

	/// Presents one frame at physical pixel dimensions (@p reqW x @p reqH) with @p tiles.
	bool renderFrame(int reqW, int reqH, Downscaler downscaler, bool gamutOverlay, const HighlightRect & highlight,
	                 std::span<const TileDraw> tiles, FrameMetrics & outMetrics);

	/// Renders @p tiles (rects in top-left pixels of a @p width x @p height frame) offscreen through the pipeline of
	/// renderFrame() into @p out, as linear scRGB (1.0 = SDR white of 203 nits, negative outside sRGB) in 16-bit
	/// float. Without @p display, @p out is the scene, which does not depend on any display. With @p display, it is
	/// the scene adapted to it: gain maps weighted by its headroom and HDR images tone-mapped to its peak. With
	/// @p encodeOutput (which needs @p display), @p out is what the compositor receives for that display: 16-bit
	/// BT.2020 Gamma 2.2 for an SDR display, BT.2100 PQ for an HDR one (see outputDescriptionFor()).
	bool renderOffscreen(std::span<const TileDraw> tiles, int width, int height, core::ImageBuffer & out,
	                     const std::optional<DisplayLuminance> & display = std::nullopt, bool encodeOutput = false,
	                     Downscaler downscaler = Downscaler::Hermite, bool gamutOverlay = false);

	/// Cleanly flushes GPU work, saves pl_cache to disk, and destroys all Vulkan objects.
	void shutdown() noexcept;

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace clona::render
