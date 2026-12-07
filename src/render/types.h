#pragma once

namespace clona::render
{

/// Selectable libplacebo downscaling filter (always runs in linear light).
enum class Downscaler
{
	Hermite,
	Mitchell,
};

} // namespace clona::render
