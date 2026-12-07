#pragma once

namespace clona::render
{

/// How an image is reduced (in linear light).
enum class downscaler
{
	hermite,
	mitchell,
};

/// How an image is magnified; nearest-neighbor shows the pixels of the image as blocks.
enum class upscaler
{
	auto_nearest,      ///< EWA LanczosSharp below 400 %, nearest-neighbor from 400 % on.
	ewa_lanczos_sharp, ///< Always smooth.
	nearest,           ///< Always nearest-neighbor.
};

} // namespace clona::render
