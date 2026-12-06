#pragma once

namespace clona::render
{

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

} // namespace clona::render
