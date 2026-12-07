#pragma once

#include "exif_reader.h"
#include "image_buffer.h"
#include "image_loader.h"
#include "render_image.h"
#include "thread_pool.h"

#include <QString>

#include <cstdint>
#include <memory>
#include <optional>

namespace clona
{

/// A photo shown in a cell of the layout: its latest decoded document, the image of it in VRAM, and what the
/// status bar and EXIF panel show of it.
struct PhotoItem
{
	QString filePath;
	int maxDimBucket = 0; ///< 0 = full resolution, >0 = preview resolution bucket.
	/// Decoded and waiting for the device, which prepares it for the GPU.
	std::shared_ptr<const core::image_document> pendingDocument;
	std::shared_ptr<const core::image_document> preparingDocument; ///< Being uploaded by @c preparing.
	core::task preparing;
	/// Drawn, also while the document of another resolution bucket is prepared to replace it.
	std::shared_ptr<const render::render_image> image;
	std::optional<core::gain_map_params> gainMapParams;
	QString sourceCS;
	ExifSummary summary;
	bool loading = false;

	void applyDecoded(const DecodedImage & decoded)
	{
		loading = false;
		pendingDocument = decoded.document;
		gainMapParams = decoded.document->gain_map ? std::optional(decoded.document->gain_map->params) : std::nullopt;
		sourceCS = decoded.sourceColorSpace;
		summary = decoded.summary;
	}

	/// The size of the drawn image as displayed (after crop and orientation), 0 x 0 without one.
	[[nodiscard]] core::image_size displaySize() const noexcept
	{
		if (!image)
			return {};
		const core::image_size stored = image->stored_size();
		return {image->geometry().display_width(stored.width, stored.height),
		        image->geometry().display_height(stored.width, stored.height)};
	}

	[[nodiscard]] QString displayColorSpace(bool ultraHdrEnabled) const
	{
		if (ultraHdrEnabled && gainMapParams)
		{
			return QStringLiteral("%1 + %2").arg(sourceCS, describeGainMap(*gainMapParams));
		}
		return sourceCS;
	}
};

} // namespace clona
