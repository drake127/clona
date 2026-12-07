#pragma once

namespace clona::render
{

/// Selectable libplacebo downscaling filter (always runs in linear light).
enum class downscaler
{
	hermite,
	mitchell,
};

/// Selectable upscaling filter; nearest-neighbor shows the pixels of the image as blocks.
enum class upscaler
{
	auto_nearest,      ///< EWA LanczosSharp below 400 %, nearest-neighbor from 400 % on.
	ewa_lanczos_sharp, ///< Always smooth.
	nearest,           ///< Always nearest-neighbor.
};

} // namespace clona::render
