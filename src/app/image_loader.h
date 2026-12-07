#pragma once

#include "exif_reader.h"
#include "image_buffer.h"
#include "thread_pool.h"

#include <QObject>
#include <QString>
#include <QStringList>

#include <cstddef>
#include <cstdint>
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
	std::shared_ptr<const core::image_document> document;
	QString sourceColorSpace; ///< Human-readable name of the input color space for status display.
	ExifSummary summary;      ///< For the EXIF panel.
};

/// A decoded image, or the exception its decoding failed with.
using DecodeResult = core::result<DecodedImage>;
/// What of an image to decode, without a region the whole image in full resolution.
using DecodeRegion = std::optional<core::image_region>;

/// Asynchronous multithreaded image decode queue with a bounded LRU RAM cache and priority scheduling.
/// Guarantees the GUI thread never blocks on disk I/O or image decoding.
class ImageCache : public QObject
{
	Q_OBJECT

public:
	/// Decodes on @p pool, which must outlive the cache.
	explicit ImageCache(core::thread_pool & pool, size_t maxMemoryBytes = 512ULL * 1024 * 1024,
	                    QObject * parent = nullptr);
	~ImageCache() override;

	ImageCache(const ImageCache &) = delete;
	ImageCache & operator=(const ImageCache &) = delete;

	/// Non-blocking LRU cache lookup for (@p path, @p region), which becomes the most recently used.
	[[nodiscard]] std::optional<DecodedImage> get(const QString & path, const DecodeRegion & region = {});

	/// Decodes (@p path, @p region) in the background unless it is cached or already being decoded, and
	/// emits decoded() when it is done. A cached entry becomes the most recently used.
	void request(const QString & path, const DecodeRegion & region, int priority);

	/// Removes @p path from the cache and stops decoding it (e.g. after deleting the file).
	void invalidate(const QString & path);

	/// Drops all cached entries.
	void clear();

signals:
	/// Emitted on a worker thread when a requested decoding is done, also when it failed.
	void decoded(const QString & path, const clona::DecodeRegion & region, const clona::DecodeResult & result);

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

/// Expands CLI file/directory arguments into a deduplicated, naturally sorted image list + initial index.
[[nodiscard]] std::pair<std::vector<QString>, int> buildFileList(const QStringList & args);

/// Builds a QFileDialog filter string from the formats Clona reads.
[[nodiscard]] QString imageFileDialogFilter();

} // namespace clona
