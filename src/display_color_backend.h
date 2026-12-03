#pragma once

#include "types.h"

#include <functional>

namespace clona
{

/// Display luminance reported by the platform compositor / windowing system.
struct DisplayLuminance
{
	float minNits = 0.0f;
	float maxNits = 203.0f;
	float referenceNits = 203.0f;

	[[nodiscard]] float headroomRatio() const noexcept
	{
		return (referenceNits > 1.0f && maxNits > referenceNits) ? (maxNits / referenceNits) : 1.0f;
	}
};

/// Platform-agnostic external event emitted when the display's HDR/color state changes
/// (e.g. toggling HDR in KDE/GNOME, adjusting SDR brightness, or moving the window across monitors).
struct DisplayColorEvent
{
	DisplayLuminance luminance{};
	SurfaceColorSpace activeSpace = SurfaceColorSpace::ScRgbLinear;
};

/// Abstract display color-management backend (Wayland wp_color_management_v1, future X11/DXGI/Cocoa/etc.).
/// Decouples VulkanRenderer and Canvas from compositor-specific APIs and event loops.
class DisplayColorBackend
{
public:
	using EventCallback = std::function<void(const DisplayColorEvent &)>;

	virtual ~DisplayColorBackend() = default;

	[[nodiscard]] virtual bool isAttached() const noexcept = 0;
	[[nodiscard]] virtual DisplayLuminance displayLuminance() const noexcept = 0;

	/// Registers a listener for external display color/HDR change events.
	virtual void setEventCallback(EventCallback cb) = 0;
};

} // namespace clona
