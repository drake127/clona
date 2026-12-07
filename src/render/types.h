#pragma once

namespace clona::render
{

/// Selectable libplacebo downscaling filter (always runs in linear light).
enum class downscaler
{
	hermite,
	mitchell,
};

} // namespace clona::render
