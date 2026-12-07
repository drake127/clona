#pragma once

#include "device.h"
#include "image_buffer.h"
#include "presenter.h"
#include "surface.h"
#include "test_helpers.h"

#include <vulkan/vulkan.h>

#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace clona::test_helpers
{

/// A surface without a window (VK_EXT_headless_surface), shown on a display the test chooses.
class headless_surface final : public render::surface
{
public:
	[[nodiscard]] static std::span<const char * const> vulkan_extensions() noexcept
	{
		static constexpr const char * extensions[] = {VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
		return extensions;
	}

	void resize(core::image_size size) noexcept { size_ = size; }
	void show_on(const render::display_luminance & display) noexcept { display_ = display; }
	/// The outputs describe() was called with, in order.
	[[nodiscard]] const std::vector<render::output_description> & descriptions() const noexcept
	{
		return descriptions_;
	}

	[[nodiscard]] VkSurfaceKHR create_vk_surface(VkInstance instance) override
	{
		VkHeadlessSurfaceCreateInfoEXT info{};
		info.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
		VkSurfaceKHR vk_surface = VK_NULL_HANDLE;
		if (vkCreateHeadlessSurfaceEXT(instance, &info, nullptr, &vk_surface) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		return vk_surface;
	}
	[[nodiscard]] core::image_size size() const override { return size_; }
	[[nodiscard]] render::display_luminance display() const override { return display_; }
	void describe(const render::output_description & output) override { descriptions_.push_back(output); }
	/// Nothing but the test reads the description.
	[[nodiscard]] bool requires_pass_through() const noexcept override { return false; }

private:
	core::image_size size_{1, 1};
	render::display_luminance display_{};
	std::vector<render::output_description> descriptions_;
};

/// A device presenting to a headless surface.
struct test_gpu
{
	render::device device{headless_surface::vulkan_extensions()};
	headless_surface surface;
	render::presenter presenter{device, surface};
};

/// Creates @p gpu, or returns why it cannot be created.
[[nodiscard]] inline std::string start_gpu(std::optional<test_gpu> & gpu)
{
	try
	{
		gpu.emplace();
		return {};
	}
	catch (const render::render_error & e)
	{
		return e.what();
	}
}

struct scoped_gpu_tex
{
	render::device & device;
	render::gpu_texture tex;
	~scoped_gpu_tex() { device.destroy_texture(tex); }
};

/// The tile of @p texture with @p color, described as ImageCache and PhotoItem do it.
inline render::tile_draw tile_with_color(const render::gpu_texture & texture, const core::color_info & color)
{
	render::tile_draw tile{};
	tile.texture = &texture;
	tile.color = &color;
	tile.icc_signature = render::device::compute_icc_signature(core::icc_bytes(color));
	tile.gain_map_primaries = core::estimate_primaries(color);
	return tile;
}

/// A display whose peak is @p headroom times its reference white of 203 nits.
inline render::display_luminance display_with_headroom(float headroom)
{
	return {.min_nits = 0.0f, .max_nits = render::sdr_white_nits * headroom, .reference_nits = render::sdr_white_nits};
}

/// Captures @p tiles in a @p width x @p height frame: the scene without @p display, else the scene adapted to it, or
/// with @p encode_output what the compositor receives for it.
inline bool capture_tiles(test_gpu & gpu, std::span<const render::tile_draw> tiles, int width, int height,
                          core::image_buffer & out,
                          const std::optional<render::display_luminance> & display = std::nullopt,
                          bool encode_output = false, const render::frame_options & options = {})
{
	gpu.surface.resize({width, height});
	if (display)
		gpu.surface.show_on(*display);
	const render::capture_stage stage = !display        ? render::capture_stage::scene
	                                    : encode_output ? render::capture_stage::encoded
	                                                    : render::capture_stage::adapted;
	return gpu.presenter.capture(tiles, stage, out, options);
}

/// Renders @p tile over the whole captured frame as Canvas places it, see capture_tiles(). The frame is
/// @p dst_w x @p dst_h, or the size of the tile's crop (turned by its rotation) when they are 0.
inline bool render_tile(test_gpu & gpu, const render::tile_draw & tile, core::image_buffer & out,
                        const std::optional<render::display_luminance> & display = std::nullopt,
                        bool encode_output = false, bool gamut_overlay = false, int dst_w = 0, int dst_h = 0,
                        render::downscaler downscaler = render::downscaler::hermite)
{
	if (!tile.texture || !*tile.texture)
		return false;
	const bool has_crop = tile.src_x0 != tile.src_x1 || tile.src_y0 != tile.src_y1;
	render::tile_draw placed = tile;
	if (!has_crop)
	{
		placed.src_x1 = static_cast<float>(tile.texture->width);
		placed.src_y1 = static_cast<float>(tile.texture->height);
	}
	const int crop_w = static_cast<int>(std::lround(std::abs(placed.src_x1 - placed.src_x0)));
	const int crop_h = static_cast<int>(std::lround(std::abs(placed.src_y1 - placed.src_y0)));
	const bool swapped = (tile.clockwise_turns % 2) != 0;
	const int w = (dst_w > 0) ? dst_w : (swapped ? crop_h : crop_w);
	const int h = (dst_h > 0) ? dst_h : (swapped ? crop_w : crop_h);
	placed.dst_x0 = 0.0f;
	placed.dst_y0 = 0.0f;
	placed.dst_x1 = static_cast<float>(w);
	placed.dst_y1 = static_cast<float>(h);
	return capture_tiles(gpu, std::span<const render::tile_draw>(&placed, 1), w, h, out, display, encode_output,
	                     {.downscaler = downscaler, .gamut_overlay = gamut_overlay});
}

} // namespace clona::test_helpers
