#pragma once

#include "device_impl.h"
#include "render_image.h"

#include <libplacebo/gpu.h>

#include <memory>
#include <optional>
#include <utility>

namespace clona::render
{

/// A texture of a render_image and how its components are sampled.
struct image_texture
{
	pl_tex tex = nullptr;
	int width = 0;
	int height = 0;
	int src_bits = 8;
	bool has_alpha = false;
	int component_map[4] = {0, 1, 2, 3};
};

struct render_image::impl
{
	explicit impl(std::shared_ptr<const device::impl> dev) noexcept : dev(std::move(dev)), gpu(this->dev->vk->gpu) {}
	impl(const impl &) = delete;
	impl & operator=(const impl &) = delete;
	~impl()
	{
		pl_tex_destroy(gpu, &primary.tex);
		pl_tex_destroy(gpu, &gain_map.tex);
	}

	std::shared_ptr<const device::impl> dev; ///< Outlives the textures.
	pl_gpu gpu;
	image_texture primary;
	image_texture gain_map; ///< Without a texture when the document has no gain map.
	core::color_info color;
	uint64_t icc_signature = 0; ///< Of an ICC profile in @c color, for libplacebo to cache its 3D LUT.
	std::optional<core::gain_map_params> gain_map_params;
	/// Primaries the gain map is applied in (ISO 21496-1 defines them by the base or alternate image).
	core::color_primaries gain_map_primaries = core::color_primaries::bt709;
	core::image_geometry geometry;
	core::image_size source_size;
};

} // namespace clona::render
