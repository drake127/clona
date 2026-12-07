#pragma once

#include "clona_error.h"

#include <memory>
#include <span>
#include <string>
#include <utility>

namespace clona::render
{

/// Thrown when the renderer cannot create a device, present to a surface or upload an image.
class render_error : public core::clona_error
{
public:
	explicit render_error(std::string message) : clona_error(std::move(message)) {}
};

/// A Vulkan device with libplacebo, which presenters share. Keeps the shaders and 3D LUTs it compiles in
/// $XDG_CACHE_HOME/clona/placebo.cache.
class device
{
public:
	/// Creates a Vulkan instance with the instance extensions @p surface_extensions that the surfaces to present to
	/// need, and a device on it. Which device is used is up to the Vulkan loader and libplacebo's ranking, which
	/// prefers hardware GPUs over software ones such as lavapipe. Throws render_error.
	explicit device(std::span<const char * const> surface_extensions);
	/// The GPU stays until the presenters and images on the device are gone too; then it saves the cache.
	~device();

	device(const device &) = delete;
	device & operator=(const device &) = delete;

private:
	friend class presenter;
	friend class render_image;
	struct impl;
	std::shared_ptr<impl> impl_; ///< Shared with the presenters and images on the device.
};

} // namespace clona::render
