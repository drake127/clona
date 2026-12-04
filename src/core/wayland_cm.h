#pragma once

#include "display_color_backend.h"

#include <memory>
#include <string>

struct wl_display;
struct wl_surface;

namespace clona
{

/// Wayland wp_color_management_v1 implementation of DisplayColorBackend.
/// Works across Wayland compositors supporting the standard protocol (KWin, GNOME Mutter, wlroots, etc.).
/// Keeping protocol objects behind Pimpl isolates generated Wayland C headers from the rest of the app.
class WaylandColorManager final : public DisplayColorBackend
{
public:
	WaylandColorManager();
	~WaylandColorManager() override;

	WaylandColorManager(const WaylandColorManager &) = delete;
	WaylandColorManager & operator=(const WaylandColorManager &) = delete;
	WaylandColorManager(WaylandColorManager &&) noexcept;
	WaylandColorManager & operator=(WaylandColorManager &&) noexcept;

	[[nodiscard]] bool isAttached() const noexcept override;
	[[nodiscard]] DisplayLuminance displayLuminance() const noexcept override;
	void setEventCallback(EventCallback cb) override;

	/// Binds wp_color_manager_v1 (once) and lists the capabilities that tagging a surface with @p cs needs but the
	/// compositor does not advertise (comma-separated, empty if all are supported).
	[[nodiscard]] std::string missingSupport(wl_display * display, SurfaceColorSpace cs);

	/// Binds wp_color_manager_v1 (once) and tags @p surface with @p cs (Relative Colorimetric intent).
	/// Sends no request the compositor does not support. Returns true if it accepted the image description.
	bool attach(wl_display * display, wl_surface * surface, SurfaceColorSpace cs);

	/// Destroys all protocol objects and forgets the event callback. Call before the tagged wl_surface is
	/// destroyed; a later attach() binds again.
	void reset() noexcept;

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace clona
