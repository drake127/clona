#pragma once

#include <cmath>

namespace clona::render
{

/// Luminance of SDR white in an HDR signal: the reference white of ITU-R BT.2408, which BT.2100 PQ and the
/// wp_color_management_v1 PQ defaults use. libplacebo's PL_COLOR_SDR_WHITE; the renderer asserts they match.
inline constexpr float sdr_white_nits = 203.0f;

/// Luminance of the display a surface is shown on, as the platform reports it.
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

} // namespace clona::render
