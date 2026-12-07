#include "device_impl.h"

#include <libplacebo/shaders/icc.h>
#include <libplacebo/utils/upload.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <format>
#include <print>
#include <string>
#include <system_error>
#include <vector>

namespace clona::render
{

using namespace core;

namespace
{

/// Describes a Vulkan device for the log as "name (driver, driver info), device type".
std::string describe_device(VkPhysicalDevice phys_device)
{
	VkPhysicalDeviceDriverProperties driver{};
	driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
	VkPhysicalDeviceProperties2 props{};
	props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	props.pNext = &driver;
	vkGetPhysicalDeviceProperties2(phys_device, &props);

	const char * type = "other";
	switch (props.properties.deviceType)
	{
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
		type = "discrete GPU";
		break;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
		type = "integrated GPU";
		break;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
		type = "virtual GPU";
		break;
	case VK_PHYSICAL_DEVICE_TYPE_CPU:
		type = "software";
		break;
	default:
		break;
	}
	return std::format("{} ({}, {}), {}", static_cast<const char *>(props.properties.deviceName),
	                   static_cast<const char *>(driver.driverName), static_cast<const char *>(driver.driverInfo),
	                   type);
}

/// $XDG_CACHE_HOME/clona/placebo.cache, by default in ~/.cache; empty when there is no home either.
std::filesystem::path cache_file()
{
	// The XDG Base Directory Specification ignores relative paths.
	if (const char * xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] == '/')
		return std::filesystem::path(xdg) / "clona" / "placebo.cache";
	if (const char * home = std::getenv("HOME"); home && home[0] == '/')
		return std::filesystem::path(home) / ".cache" / "clona" / "placebo.cache";
	return {};
}

} // namespace

device::device(std::span<const char * const> surface_extensions) : impl_(std::make_unique<impl>())
{
	pl_log_params log_params = pl_log_default_params;
	log_params.log_cb = pl_log_color;
	log_params.log_level = PL_LOG_WARN;
	impl_->log.reset(pl_log_create(PL_API_VER, &log_params));

	// VK_EXT_swapchain_colorspace exposes VK_COLOR_SPACE_PASS_THROUGH_EXT (see surface::requires_pass_through()).
	std::vector<const char *> extensions;
	if (!surface_extensions.empty())
	{
		extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
		extensions.insert(extensions.end(), surface_extensions.begin(), surface_extensions.end());
	}
	static constexpr const char * optional_extensions[] = {
	    VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
	};
	pl_vk_inst_params inst_params = pl_vk_inst_default_params;
	inst_params.extensions = extensions.data();
	inst_params.num_extensions = static_cast<int>(extensions.size());
	if (!surface_extensions.empty())
	{
		inst_params.opt_extensions = optional_extensions;
		inst_params.num_opt_extensions = static_cast<int>(std::size(optional_extensions));
	}
	impl_->inst.reset(pl_vk_inst_create(impl_->log.get(), &inst_params));
	if (!impl_->inst)
		throw render_error("Failed to create a Vulkan instance.");

	pl_vulkan_params vk_params = pl_vulkan_default_params;
	vk_params.instance = impl_->inst->instance;
	vk_params.get_proc_addr = impl_->inst->get_proc_addr;
	vk_params.allow_software = true;
	impl_->vk.reset(pl_vulkan_create(impl_->log.get(), &vk_params));
	if (!impl_->vk)
		throw render_error("Failed to create a Vulkan device.");
	std::println(stderr, "clona: Vulkan device {}", describe_device(impl_->vk->phys_device));

	// Persistent disk cache for compiled SPIR-V shaders and 65^3 GPU ICC 3D LUTs.
	pl_cache_params cache_params = pl_cache_default_params;
	cache_params.log = impl_->log.get();
	impl_->cache.reset(pl_cache_create(&cache_params));
	if (impl_->cache)
	{
		impl_->cache_path = cache_file();
		if (!impl_->cache_path.empty())
		{
			if (FILE * f = std::fopen(impl_->cache_path.c_str(), "rb"))
			{
				pl_cache_load_file(impl_->cache.get(), f);
				std::fclose(f);
			}
		}
		pl_gpu_set_cache(impl_->vk->gpu, impl_->cache.get());
	}

	impl_->frame_fmt = pl_find_fmt(impl_->vk->gpu, PL_FMT_FLOAT, 4, 16, 16,
	                               static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE |
	                                                        PL_FMT_CAP_BLENDABLE | PL_FMT_CAP_BLITTABLE));
	if (!impl_->frame_fmt)
		throw render_error("The Vulkan device cannot compose frames in a half-float texture.");
}

device::~device()
{
	pl_gpu_finish(impl_->vk->gpu);
	if (impl_->cache && !impl_->cache_path.empty())
	{
		std::error_code ec;
		std::filesystem::create_directories(impl_->cache_path.parent_path(), ec);
		if (FILE * f = std::fopen(impl_->cache_path.c_str(), "wb"))
		{
			pl_cache_save_file(impl_->cache.get(), f);
			std::fclose(f);
		}
	}
}

uint64_t device::compute_icc_signature(std::span<const uint8_t> icc) noexcept
{
	if (icc.empty())
		return 0;
	pl_icc_profile prof{icc.data(), icc.size(), 0};
	pl_icc_profile_compute_signature(&prof);
	return prof.signature;
}

bool device::upload_texture(const image_buffer & img, gpu_texture & in_out)
{
	if (img.is_empty())
		return false;

	pl_plane_data data{};
	data.width = img.width();
	data.height = img.height();
	data.row_stride = img.stride_bytes();
	data.pixels = img.raw_data();

	int bits = 8;
	int num_comp = 4;
	switch (img.format())
	{
	case pixel_format::gray8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 1;
		bits = 8;
		num_comp = 1;
		break;
	case pixel_format::rgba8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 4;
		bits = 8;
		break;
	case pixel_format::rgba16:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 8;
		bits = 16;
		break;
	case pixel_format::rgba16f:
		data.type = PL_FMT_FLOAT;
		data.pixel_stride = 8;
		bits = 16;
		break;
	default:
		std::println(stderr, "clona: unsupported pixel format {}", static_cast<int>(img.format()));
		return false;
	}

	for (int c = 0; c < 4; ++c)
	{
		data.component_size[c] = (c < num_comp) ? bits : 0;
		data.component_map[c] = (c < num_comp) ? c : -1;
	}

	pl_tex tex = static_cast<pl_tex>(in_out.tex);
	pl_plane plane{};
	if (!pl_upload_plane(impl_->vk->gpu, &plane, &tex, &data))
	{
		std::println(stderr, "clona: pl_upload_plane failed");
		return false;
	}

	in_out.tex = const_cast<void *>(static_cast<const void *>(tex));
	in_out.width = img.width();
	in_out.height = img.height();
	in_out.src_bits = bits;
	in_out.has_alpha = img.has_alpha();
	for (int c = 0; c < 4; ++c)
		in_out.component_map[c] = plane.component_mapping[c];
	return true;
}

void device::destroy_texture(gpu_texture & tex) noexcept
{
	if (tex.tex)
	{
		pl_tex t = static_cast<pl_tex>(tex.tex);
		pl_tex_destroy(impl_->vk->gpu, &t);
	}
	tex = {};
}

} // namespace clona::render
