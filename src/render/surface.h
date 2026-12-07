#pragma once

#include "display.h"
#include "image_geometry.h"

#include <vulkan/vulkan_core.h>

namespace clona::render
{

/// Where frames are presented: a window of the platform or a surface of a test. The only place that knows the
/// native window system.
class surface
{
public:
	virtual ~surface() = default;

	/// Creates the Vulkan surface on @p instance, which has the instance extensions the platform asked for; the caller
	/// destroys it. Returns VK_NULL_HANDLE on failure.
	[[nodiscard]] virtual VkSurfaceKHR create_vk_surface(VkInstance instance) = 0;

	/// The size of the frames to present, in physical pixels.
	[[nodiscard]] virtual core::image_size size() const = 0;

	/// The display the surface is shown on.
	[[nodiscard]] virtual display_luminance display() const = 0;

	/// Describes the frames presented from the next one on as encoded for @p output. Returns false when the
	/// platform rejects the description, which leaves the previous one in place.
	[[nodiscard]] virtual bool describe(const output_description & output) = 0;

	/// Whether the Vulkan WSI must leave describing the frames to describe(), which it does only with
	/// VK_COLOR_SPACE_PASS_THROUGH_EXT. A WSI that describes the frames itself (Mesa's for Wayland) would conflict.
	[[nodiscard]] virtual bool requires_pass_through() const noexcept = 0;

protected:
	surface() = default;
	surface(const surface &) = default;
	surface & operator=(const surface &) = default;
};

} // namespace clona::render
