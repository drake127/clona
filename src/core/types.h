#pragma once

namespace clona
{

/// High-level presentation mode for the gallery canvas.
enum class ViewMode
{
	Single,    ///< Single photo filling the full physical canvas with zoom/pan/1:1 inspection.
	Filmstrip, ///< 3-photo centered comparison (prev | active | next) with synced zoom/pan.
	Browse,    ///< Gwenview-style dynamic grid (e.g. 3x2, 5x2, 6x3) driven by the tile-size slider.
};

/// Selectable libplacebo upscaling mode (supports raw pixel inspection via nearest-neighbor).
enum class Upscaler
{
	AutoNearest,     ///< EWA LanczosSharp below 400%, automatically switches to Nearest at >= 400%.
	EwaLanczosSharp, ///< Always smooth EWA LanczosSharp.
	Nearest,         ///< Always pixelized nearest-neighbor (1 texel = sharp crisp block).
};

/// Selectable libplacebo downscaling filter (always runs in linear light).
enum class Downscaler
{
	Hermite,
	Mitchell,
};

} // namespace clona
