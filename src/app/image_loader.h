#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>
#include <QStringList>

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace clona
{

/// Decoded image kept in a zero-copy GPU-uploadable pixel format alongside its raw source ICC profile.
/// Color conversion into the FP16 linear scRGB swapchain is performed on the GPU by libplacebo.
struct DecodedImage
{
	QImage image;                      ///< Native GPU-uploadable format (or linear FP16 when Ultra HDR applied).
	QByteArray iccProfile;             ///< Embedded ICC profile bytes (empty -> use color space flags below).
	QString sourceColorSpace;          ///< Human-readable name of the input color space for status display.
	bool isLinear = false;             ///< True when pixels are already in linear light (e.g. reconstructed Ultra HDR).
	bool isDisplayP3Primaries = false; ///< Primaries hint when @c isLinear is true and @c iccProfile is empty.
	float hdrPeakScale = 1.0f;         ///< Peak luminance relative to SDR white (1.0 = SDR, e.g. 2.0 = +1 EV HDR).
};

/// Stateless, thread-safe image decoder preparing GPU-ready buffers (with optional Ultra HDR FP16 reconstruction).
class ImageLoader
{
public:
	ImageLoader();

	/// Decodes @p path (respecting EXIF orientation) into a GPU-uploadable QImage + raw ICC profile.
	/// When @p maxDimension > 0, requests fast codec-level downscaling for Browse previews.
	/// When @p applyUltraHdr is true (and @p maxDimension == 0), reconstructs linear FP16 HDR via UltraHdrParser.
	[[nodiscard]] static std::expected<DecodedImage, std::string> loadForGpu(const QString & path, int maxDimension = 0,
	                                                                         bool applyUltraHdr = false);
};

/// Asynchronous multithreaded image decode queue with a bounded LRU RAM cache and priority scheduling.
/// Guarantees the GUI thread never blocks on disk I/O or image decoding.
class ImageCache
{
public:
	using Callback = std::function<void(const QString & path, int maxDimension, bool applyUltraHdr,
	                                    std::expected<DecodedImage, std::string> result)>;

	explicit ImageCache(size_t maxMemoryBytes = 512ULL * 1024 * 1024);
	~ImageCache();

	ImageCache(const ImageCache &) = delete;
	ImageCache & operator=(const ImageCache &) = delete;

	/// Non-blocking LRU cache lookup for (@p path, @p maxDimension, @p applyUltraHdr).
	[[nodiscard]] std::optional<DecodedImage> get(const QString & path, int maxDimension = 0,
	                                              bool applyUltraHdr = false);

	/// Queues an asynchronous decode if not cached or already in-flight.
	void requestAsync(const QString & path, int maxDimension, bool applyUltraHdr, int priority, Callback onReady);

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

/// Builds a QFileDialog filter string dynamically from QImageReader::supportedImageFormats().
[[nodiscard]] QString imageFileDialogFilter();

} // namespace clona
