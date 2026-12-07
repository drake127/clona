#pragma once

#include "display_color_backend.h"

#include <memory>
#include <string>

struct wl_display;
struct wl_surface;

namespace clona::render
{

/// Wayland wp_color_management_v1 implementation of display_color_backend.
/// Works across Wayland compositors supporting the standard protocol (KWin, GNOME Mutter, wlroots, etc.).
/// Keeping protocol objects behind Pimpl isolates generated Wayland C headers from the rest of the app.
class wayland_color_manager final : public display_color_backend
{
public:
	wayland_color_manager();
	~wayland_color_manager() override;

	wayland_color_manager(const wayland_color_manager &) = delete;
	wayland_color_manager & operator=(const wayland_color_manager &) = delete;
	wayland_color_manager(wayland_color_manager &&) noexcept;
	wayland_color_manager & operator=(wayland_color_manager &&) noexcept;

	[[nodiscard]] bool is_attached() const noexcept override;
	[[nodiscard]] display_luminance luminance() const noexcept override;
	void set_event_callback(event_callback cb) override;

	/// Binds wp_color_manager_v1 (once) and lists the capabilities that describing any output_description needs but
	/// the compositor does not advertise (comma-separated, empty if all are supported).
	[[nodiscard]] std::string missing_support(wl_display * display);

	/// Binds wp_color_manager_v1 (once) and follows the preferred description of @p surface, which gives
	/// luminance(). Waits for the first one.
	void track_surface(wl_display * display, wl_surface * surface);

	/// Describes the content of @p surface as @p output (Relative Colorimetric intent) from its next commit.
	/// Sends no request the compositor does not support. Returns true if it accepted the image description.
	bool attach(wl_display * display, wl_surface * surface, const output_description & output);

	/// Destroys all protocol objects and forgets the event callback. Call before the tagged wl_surface is
	/// destroyed; a later attach() binds again.
	void reset() noexcept;

private:
	struct impl;
	std::unique_ptr<impl> impl_;
};

} // namespace clona::render
