#include "render_image_impl.h"

#include <libplacebo/shaders/icc.h>
#include <libplacebo/utils/upload.h>

#include <utility>

namespace clona::render
{

using namespace core;

namespace
{

/// Uploads @p img into a new texture of @p gpu. Throws render_error.
image_texture upload(pl_gpu gpu, const image_buffer & img)
{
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
		num_comp = 1;
		break;
	case pixel_format::rgba8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 4;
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
	}
	for (int c = 0; c < 4; ++c)
	{
		data.component_size[c] = (c < num_comp) ? bits : 0;
		data.component_map[c] = (c < num_comp) ? c : -1;
	}

	// Without a callback, pl_upload_plane() has copied the pixels when it returns.
	image_texture out;
	pl_plane plane{};
	if (!pl_upload_plane(gpu, &plane, &out.tex, &data))
		throw render_error("Failed to upload the image to the GPU.");
	out.width = img.width();
	out.height = img.height();
	out.src_bits = bits;
	out.has_alpha = img.has_alpha();
	for (int c = 0; c < 4; ++c)
		out.component_map[c] = plane.component_mapping[c];
	return out;
}

uint64_t icc_signature(std::span<const uint8_t> icc) noexcept
{
	if (icc.empty())
		return 0;
	pl_icc_profile prof{icc.data(), icc.size(), 0};
	pl_icc_profile_compute_signature(&prof);
	return prof.signature;
}

} // namespace

render_image::render_image(std::shared_ptr<const device::impl> dev, const image_document & doc)
    : impl_(std::make_unique<impl>(std::move(dev)))
{
	if (doc.primary.is_empty())
		throw render_error("Cannot upload an empty image to the GPU.");
	impl_->primary = upload(impl_->gpu, doc.primary);
	if (doc.gain_map && !doc.gain_map->image.is_empty())
	{
		impl_->gain_map = upload(impl_->gpu, doc.gain_map->image);
		impl_->gain_map_params = doc.gain_map->params;
		// lcms2 parses an ICC profile for its primaries, which is why this is done on the worker too.
		impl_->gain_map_primaries = estimate_primaries(doc.color);
	}
	impl_->color = doc.color;
	impl_->icc_signature = icc_signature(icc_bytes(doc.color));
	impl_->geometry = doc.geometry;
	impl_->source_size = doc.source_size;
}

render_image::~render_image() = default;

task render_image::prepare(device & dev, thread_pool & pool, std::shared_ptr<const image_document> doc,
                           prepare_callback on_done, int priority)
{
	// The job keeps the device, which the caller may destroy before the job runs.
	return pool.run([dev = std::shared_ptr<const device::impl>(dev.impl_), doc = std::move(doc)](std::stop_token)
	                { return std::shared_ptr<const render_image>(new render_image(dev, *doc)); }, std::move(on_done),
	                priority);
}

image_size render_image::stored_size() const noexcept
{
	return {impl_->primary.width, impl_->primary.height};
}

const image_geometry & render_image::geometry() const noexcept
{
	return impl_->geometry;
}

image_size render_image::source_size() const noexcept
{
	return impl_->source_size;
}

bool render_image::has_gain_map() const noexcept
{
	return impl_->gain_map_params.has_value();
}

} // namespace clona::render
