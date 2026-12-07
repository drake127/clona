#pragma once

#include "device.h"
#include "image_buffer.h"
#include "image_geometry.h"
#include "thread_pool.h"

#include <functional>
#include <memory>

namespace clona::render
{

/// A document in VRAM, drawn by tiles of any presenter on its device, which it keeps. Keeps what drawing needs
/// (its color, geometry and gain map parameters), not the pixels of the document.
class render_image
{
public:
	struct impl; ///< Defined inside the renderer.
	using prepare_callback = std::move_only_function<void(core::result<std::shared_ptr<const render_image>>)>;

	/// Uploads @p doc to @p dev on a worker of @p pool and passes the image, or the render_error it failed with,
	/// to @p on_done on that worker.
	[[nodiscard]] static core::task prepare(device & dev, core::thread_pool & pool,
	                                        std::shared_ptr<const core::image_document> doc, prepare_callback on_done,
	                                        int priority = 0);

	~render_image();
	render_image(const render_image &) = delete;
	render_image & operator=(const render_image &) = delete;

	/// The size of the stored pixels.
	[[nodiscard]] core::image_size stored_size() const noexcept;
	/// How the stored pixels are cropped and oriented for display.
	[[nodiscard]] const core::image_geometry & geometry() const noexcept;
	/// The size of the image in the file it was decoded from, in stored orientation.
	[[nodiscard]] core::image_size source_size() const noexcept;
	[[nodiscard]] bool has_gain_map() const noexcept;

private:
	friend const impl & internals(const render_image & image) noexcept { return *image.impl_; }

	render_image(std::shared_ptr<const device::impl> dev, const core::image_document & doc);

	std::unique_ptr<impl> impl_;
};

} // namespace clona::render
