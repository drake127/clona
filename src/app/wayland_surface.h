#pragma once

#include "device.h"
#include "surface.h"

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

struct wl_display;
struct wl_surface;

namespace clona
{

/// The Wayland surface of a window, presented to with wp_color_management_v1. Works across compositors supporting
/// the standard protocol (KWin, GNOME Mutter, wlroots, etc.). Keeping protocol objects behind Pimpl isolates the
/// generated Wayland C headers from the rest of the app. Destroy it before the wl_surface, whose color management
/// objects it owns.
class WaylandSurface final : public render::surface
{
public:
	/// Binds wp_color_manager_v1 on @p display and, if it supports everything Clona describes (see missingSupport()),
	/// follows the preferred description of @p surface, which gives display(). Waits for the first one.
	WaylandSurface(wl_display * display, wl_surface * surface);
	~WaylandSurface() override;

	WaylandSurface(const WaylandSurface &) = delete;
	WaylandSurface & operator=(const WaylandSurface &) = delete;

	/// The Vulkan instance extensions create_vk_surface() needs.
	[[nodiscard]] static std::span<const char * const> vulkanExtensions() noexcept;

	/// The DRM node of the GPU the compositor composes on (the main device of its default dmabuf feedback), if it
	/// tells.
	[[nodiscard]] std::optional<render::drm_device> primaryDevice() const noexcept;

	/// The capabilities that describing any output_description needs but the compositor does not advertise
	/// (comma-separated, empty if all are supported). Nothing is described without them.
	[[nodiscard]] const std::string & missingSupport() const noexcept;

	/// Sets the size of the frames to present, in physical pixels.
	void setSize(core::image_size size) noexcept;

	/// Calls @p callback when the compositor prefers another description for the surface (HDR toggle, SDR
	/// brightness, another monitor), on the thread that dispatches the default Wayland queue (Qt's GUI thread).
	void setDisplayChangedCallback(std::function<void()> callback);

	[[nodiscard]] VkSurfaceKHR create_vk_surface(VkInstance instance) override;
	[[nodiscard]] core::image_size size() const override;
	[[nodiscard]] render::display_luminance display() const override;
	/// Describes the content as @p output (Relative Colorimetric intent) from the next commit.
	[[nodiscard]] bool describe(const render::output_description & output) override;
	/// Mesa's WSI would otherwise create a second wp_color_management_surface_v1 for the wl_surface.
	[[nodiscard]] bool requires_pass_through() const noexcept override { return true; }

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace clona
