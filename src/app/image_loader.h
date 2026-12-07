#pragma once

#include "exif_reader.h"
#include "image_buffer.h"

#include <QString>
#include <QStringList>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace clona
{

/// A decoded document with what the application shows of it besides its pixels.
struct DecodedImage
{
	/// Without the gain map for previews, which show the SDR rendition.
	std::shared_ptr<const core::image_document> document;
	QString sourceColorSpace; ///< Human-readable name of the input color space for status display.
	ExifSummary summary;      ///< For the EXIF panel.
};

/// Asynchronous multithreaded image decode queue with a bounded LRU RAM cache and priority scheduling.
/// Guarantees the GUI thread never blocks on disk I/O or image decoding.
class ImageCache
{
public:
	using Callback =
	    std::function<void(const QString & path, int maxDimension, std::expected<DecodedImage, std::string> result)>;

	explicit ImageCache(size_t maxMemoryBytes = 512ULL * 1024 * 1024);
	~ImageCache();

	ImageCache(const ImageCache &) = delete;
	ImageCache & operator=(const ImageCache &) = delete;

	/// Non-blocking LRU cache lookup for (@p path, @p maxDimension).
	[[nodiscard]] std::optional<DecodedImage> get(const QString & path, int maxDimension = 0);

	/// Queues an asynchronous decode if not cached or already in-flight.
	void requestAsync(const QString & path, int maxDimension, int priority, Callback onReady);

	/// Removes @p path from the cache (e.g. after deleting a file).
	void invalidate(const QString & path);

	/// Drops all cached entries.
	void clear();

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

/// Expands CLI file/directory arguments into a deduplicated, naturally sorted image list + initial index.
[[nodiscard]] std::pair<std::vector<QString>, int> buildFileList(const QStringList & args);

/// Builds a QFileDialog filter string from the formats Clona reads.
[[nodiscard]] QString imageFileDialogFilter();

} // namespace clona
