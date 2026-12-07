#include "device_impl.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <system_error>
#include <vector>

namespace clona::render
{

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

/// The physical device with the DRM node @p node, or VK_NULL_HANDLE.
VkPhysicalDevice find_drm_device(VkInstance instance, const drm_device & node)
{
	uint32_t count = 0;
	if (vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	std::vector<VkPhysicalDevice> devices(count);
	if (vkEnumeratePhysicalDevices(instance, &count, devices.data()) != VK_SUCCESS)
		return VK_NULL_HANDLE;
	for (VkPhysicalDevice phys_device : devices)
	{
		uint32_t ext_count = 0;
		if (vkEnumerateDeviceExtensionProperties(phys_device, nullptr, &ext_count, nullptr) != VK_SUCCESS)
			continue;
		std::vector<VkExtensionProperties> exts(ext_count);
		if (vkEnumerateDeviceExtensionProperties(phys_device, nullptr, &ext_count, exts.data()) != VK_SUCCESS)
			continue;
		// Only devices with the extension may be asked for their DRM properties.
		if (std::ranges::none_of(
		        exts, [](const VkExtensionProperties & e)
		        { return std::strcmp(e.extensionName, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) == 0; }))
		{
			continue;
		}
		VkPhysicalDeviceDrmPropertiesEXT drm{};
		drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
		VkPhysicalDeviceProperties2 props{};
		props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		props.pNext = &drm;
		vkGetPhysicalDeviceProperties2(phys_device, &props);
		if ((drm.hasRender && drm.renderMajor == node.major && drm.renderMinor == node.minor) ||
		    (drm.hasPrimary && drm.primaryMajor == node.major && drm.primaryMinor == node.minor))
		{
			return phys_device;
		}
	}
	return VK_NULL_HANDLE;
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

device::device(std::span<const char * const> surface_extensions, const std::optional<drm_device> & primary)
    : impl_(std::make_shared<impl>())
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
	if (primary)
	{
		vk_params.device = find_drm_device(impl_->inst->instance, *primary);
		if (!vk_params.device)
			std::println(stderr, "clona: no Vulkan device has the DRM node {}:{} of the compositor", primary->major,
			             primary->minor);
	}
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

device::impl::~impl()
{
	if (!vk)
		return; // Creating the device failed.
	pl_gpu_finish(vk->gpu);
	if (cache && !cache_path.empty())
	{
		std::error_code ec;
		std::filesystem::create_directories(cache_path.parent_path(), ec);
		if (FILE * f = std::fopen(cache_path.c_str(), "wb"))
		{
			pl_cache_save_file(cache.get(), f);
			std::fclose(f);
		}
	}
}

device::~device() = default;

} // namespace clona::render
