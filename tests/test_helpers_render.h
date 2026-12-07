#pragma once

#include "device.h"
#include "image_buffer.h"
#include "presenter.h"
#include "render_image.h"
#include "surface.h"
#include "test_helpers.h"

#include <vulkan/vulkan.h>

#include <cmath>
#include <exception>
#include <future>
#include <memory>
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
	core::thread_pool pool{1}; ///< Uploads to the device.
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

/// A document of @p primary with @p color and an optional @p gain_map in the same stored coordinates.
inline core::image_document document_of(core::image_buffer primary, core::color_info color = {},
                                        std::optional<core::gain_map_data> gain_map = std::nullopt)
{
	core::image_document doc;
	doc.source_size = {primary.width(), primary.height()};
	doc.primary = std::move(primary);
	doc.color = std::move(color);
	doc.gain_map = std::move(gain_map);
	return doc;
}

/// Uploads @p doc to the device of @p gpu like the app does, and waits for it. Throws what the upload throws.
inline std::shared_ptr<const render::render_image> prepare_now(test_gpu & gpu, core::image_document doc)
{
	std::promise<core::result<std::shared_ptr<const render::render_image>>> done;
	std::future<core::result<std::shared_ptr<const render::render_image>>> prepared = done.get_future();
	const core::task task = render::render_image::prepare(
	    gpu.device, gpu.pool, std::make_shared<const core::image_document>(std::move(doc)),
	    [&done](core::result<std::shared_ptr<const render::render_image>> image) { done.set_value(std::move(image)); });
	core::result<std::shared_ptr<const render::render_image>> image = prepared.get();
	if (!image)
		std::rethrow_exception(image.error());
	return *image;
}

/// The tile of @p image, with its gain map applied when it has one.
inline render::tile_draw tile_of(const render::render_image & image)
{
	return {.image = &image, .apply_gain_map = true};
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

/// Renders the image of @p tile over the whole captured frame, see capture_tiles(). The frame is @p dst_w x @p dst_h,
/// or the displayed size of the image when they are 0.
inline bool render_tile(test_gpu & gpu, const render::tile_draw & tile, core::image_buffer & out,
                        const std::optional<render::display_luminance> & display = std::nullopt,
                        bool encode_output = false, bool gamut_overlay = false, int dst_w = 0, int dst_h = 0,
                        render::downscaler downscaler = render::downscaler::hermite)
{
	if (!tile.image)
		return false;
	// The whole image, presented with its geometry as PhotoItem does it.
	const core::image_size stored = tile.image->stored_size();
	const core::image_geometry & geometry = tile.image->geometry();
	const int shown_w = geometry.display_width(stored.width, stored.height);
	const int shown_h = geometry.display_height(stored.width, stored.height);
	const core::stored_sampling sampling = core::map_display_rect_to_stored(
	    geometry, stored.width, stored.height, {0.0f, 0.0f, static_cast<float>(shown_w), static_cast<float>(shown_h)});
	render::tile_draw placed = tile;
	placed.src_x0 = sampling.crop.x0;
	placed.src_y0 = sampling.crop.y0;
	placed.src_x1 = sampling.crop.x1;
	placed.src_y1 = sampling.crop.y1;
	placed.clockwise_turns = sampling.clockwise_turns;
	const int w = (dst_w > 0) ? dst_w : shown_w;
	const int h = (dst_h > 0) ? dst_h : shown_h;
	placed.dst_x0 = 0.0f;
	placed.dst_y0 = 0.0f;
	placed.dst_x1 = static_cast<float>(w);
	placed.dst_y1 = static_cast<float>(h);
	return capture_tiles(gpu, std::span<const render::tile_draw>(&placed, 1), w, h, out, display, encode_output,
	                     {.downscaler = downscaler, .gamut_overlay = gamut_overlay});
}

} // namespace clona::test_helpers
