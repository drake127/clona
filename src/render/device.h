#pragma once

#include "clona_error.h"
#include "image_buffer.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>

namespace clona::render
{

/// Thrown when the renderer cannot create a device or present to a surface.
class render_error : public core::clona_error
{
public:
	explicit render_error(std::string message) : clona_error(std::move(message)) {}
};

/// Opaque GPU texture handle managed by device (zero Vulkan/libplacebo headers exposed).
struct gpu_texture
{
	void * tex = nullptr;
	int width = 0;
	int height = 0;
	int src_bits = 8;
	bool has_alpha = false;
	int component_map[4] = {0, 1, 2, 3};

	[[nodiscard]] explicit operator bool() const noexcept { return tex != nullptr; }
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
	/// Waits for the GPU and saves the cache. Textures and presenters must be destroyed before.
	~device();

	device(const device &) = delete;
	device & operator=(const device &) = delete;

	/// Computes a fast 64-bit signature for an ICC profile (used by libplacebo to cache GPU 3D LUTs).
	[[nodiscard]] static uint64_t compute_icc_signature(std::span<const uint8_t> icc) noexcept;

	/// Uploads a native image_buffer directly into a Vulkan texture (reusing @p in_out if compatible).
	bool upload_texture(const core::image_buffer & img, gpu_texture & in_out);

	/// Destroys a previously uploaded GPU texture and resets @p tex.
	void destroy_texture(gpu_texture & tex) noexcept;

private:
	friend class presenter;
	struct impl;
	std::unique_ptr<impl> impl_;
};

} // namespace clona::render
