#pragma once

#include <cmath>
#include <functional>

namespace clona::render
{

/// Luminance of SDR white in an HDR signal: the reference white of ITU-R BT.2408, which BT.2100 PQ and the
/// wp_color_management_v1 PQ defaults use. libplacebo's PL_COLOR_SDR_WHITE; the renderer asserts they match.
inline constexpr float sdr_white_nits = 203.0f;

/// Display luminance reported by the platform compositor / windowing system.
struct display_luminance
{
	float min_nits = 0.0f;
	float max_nits = sdr_white_nits;
	float reference_nits = sdr_white_nits;

	[[nodiscard]] float headroom_ratio() const noexcept
	{
		return (reference_nits > 1.0f && max_nits > reference_nits) ? (max_nits / reference_nits) : 1.0f;
	}
};

/// How Clona's output is encoded and described to the compositor.
enum class output_signal
{
	sdr, ///< BT.2020 primaries, Gamma 2.2, SDR white at the code value 1.0.
	pq,  ///< BT.2100 PQ: BT.2020 primaries, absolute luminance with SDR white at 203 nits.
};

/// The output for a display: Clona adapts the image to the display itself, so the compositor has nothing to clip
/// or tone-map, and describes an SDR display's output as SDR.
struct output_description
{
	output_signal signal = output_signal::sdr;
	float peak_nits = sdr_white_nits; ///< Brightest output, with SDR white at sdr_white_nits.

	bool operator==(const output_description &) const = default;
};

[[nodiscard]] inline output_description output_description_for(const display_luminance & display) noexcept
{
	const float headroom = display.headroom_ratio();
	if (headroom <= 1.01f)
		return {};
	return {output_signal::pq, std::round(sdr_white_nits * headroom)};
}

/// Platform-agnostic external event emitted when the display's HDR/color state changes
/// (e.g. toggling HDR in KDE/GNOME, adjusting SDR brightness, or moving the window across monitors).
struct display_color_event
{
	display_luminance luminance{};
};

/// Abstract display color-management backend (Wayland wp_color_management_v1, future X11/DXGI/Cocoa/etc.).
/// Decouples vulkan_renderer and Canvas from compositor-specific APIs and event loops.
class display_color_backend
{
public:
	using event_callback = std::function<void(const display_color_event &)>;

	virtual ~display_color_backend() = default;

	[[nodiscard]] virtual bool is_attached() const noexcept = 0;
	[[nodiscard]] virtual display_luminance luminance() const noexcept = 0;

	/// Registers a listener for external display color/HDR change events.
	virtual void set_event_callback(event_callback cb) = 0;
};

} // namespace clona::render
