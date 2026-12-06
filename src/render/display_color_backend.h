#pragma once

#include <cmath>
#include <functional>

namespace clona::render
{

/// Luminance of SDR white in an HDR signal: the reference white of ITU-R BT.2408, which BT.2100 PQ and the
/// wp_color_management_v1 PQ defaults use. libplacebo's PL_COLOR_SDR_WHITE; the renderer asserts they match.
inline constexpr float kSdrWhiteNits = 203.0f;

/// Display luminance reported by the platform compositor / windowing system.
struct DisplayLuminance
{
	float minNits = 0.0f;
	float maxNits = kSdrWhiteNits;
	float referenceNits = kSdrWhiteNits;

	[[nodiscard]] float headroomRatio() const noexcept
	{
		return (referenceNits > 1.0f && maxNits > referenceNits) ? (maxNits / referenceNits) : 1.0f;
	}
};

/// How Clona's output is encoded and described to the compositor.
enum class OutputSignal
{
	Sdr, ///< BT.2020 primaries, Gamma 2.2, SDR white at the code value 1.0.
	Pq,  ///< BT.2100 PQ: BT.2020 primaries, absolute luminance with SDR white at 203 nits.
};

/// The output for a display: Clona adapts the image to the display itself, so the compositor has nothing to clip
/// or tone-map, and describes an SDR display's output as SDR.
struct OutputDescription
{
	OutputSignal signal = OutputSignal::Sdr;
	float peakNits = kSdrWhiteNits; ///< Brightest output, with SDR white at kSdrWhiteNits.

	bool operator==(const OutputDescription &) const = default;
};

[[nodiscard]] inline OutputDescription outputDescriptionFor(const DisplayLuminance & display) noexcept
{
	const float headroom = display.headroomRatio();
	if (headroom <= 1.01f)
		return {};
	return {OutputSignal::Pq, std::round(kSdrWhiteNits * headroom)};
}

/// Platform-agnostic external event emitted when the display's HDR/color state changes
/// (e.g. toggling HDR in KDE/GNOME, adjusting SDR brightness, or moving the window across monitors).
struct DisplayColorEvent
{
	DisplayLuminance luminance{};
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

} // namespace clona::render
