#pragma once

#include "device.h"

#include <libplacebo/cache.h>
#include <libplacebo/gpu.h>
#include <libplacebo/log.h>
#include <libplacebo/vulkan.h>

#include <filesystem>
#include <memory>
#include <type_traits>

namespace clona::render
{

/// Destroys a libplacebo object with its pl_*_destroy() function, which takes the handle by pointer.
template <typename Handle, void (*Destroy)(Handle *)> struct placebo_deleter
{
	void operator()(Handle handle) const noexcept { Destroy(&handle); }
};

/// Owns a libplacebo object.
template <typename Handle, void (*Destroy)(Handle *)>
using placebo_ptr = std::unique_ptr<std::remove_pointer_t<Handle>, placebo_deleter<Handle, Destroy>>;

struct device::impl
{
	impl() = default;
	impl(const impl &) = delete;
	impl & operator=(const impl &) = delete;
	/// Waits for the GPU and saves the cache.
	~impl();

	// Each object is destroyed before the ones declared above it, which it is built on.
	placebo_ptr<pl_log, pl_log_destroy> log;
	placebo_ptr<pl_vk_inst, pl_vk_inst_destroy> inst;
	placebo_ptr<pl_cache, pl_cache_destroy> cache;
	placebo_ptr<pl_vulkan, pl_vulkan_destroy> vk;
	std::filesystem::path cache_path; ///< Where the cache is kept, empty without a cache directory.
	pl_fmt frame_fmt = nullptr;       ///< The half-float format frames are composed in.
};

} // namespace clona::render
