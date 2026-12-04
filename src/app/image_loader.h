#pragma once

#include "image_buffer.h"

#include <QByteArray>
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

/// Decoded image kept in a native GPU-uploadable ImageBuffer alongside its raw source ICC profile.
/// Color conversion into the FP16 linear scRGB swapchain is performed on the GPU by libplacebo.
struct DecodedImage
{
	ImageBuffer image;                  ///< Native GPU-uploadable primary SDR/HDR buffer.
	std::optional<GainMapData> gainMap; ///< Optional Gain Map uploaded to GPU for real-time HDR shader.
	QByteArray iccProfile;              ///< Embedded ICC profile bytes (empty -> use primaries/linear).
	QString sourceColorSpace;           ///< Human-readable name of the input color space for status display.
	bool isLinear = false;              ///< True when pixels are in linear light.
	ColorPrimaries primaries = ColorPrimaries::Bt709; ///< Primaries hint when @c iccProfile is empty.
	float hdrPeakScale = 1.0f;                        ///< Peak luminance relative to SDR white (1.0 = SDR).
};

/// Stateless, thread-safe image decoder using Clona's native ImageCodec pipeline + lcms2 HDR reconstruction.
class ImageLoader
{
public:
	ImageLoader() = default;

	/// Decodes @p path (respecting EXIF orientation) into a GPU-uploadable ImageBuffer + raw ICC profile.
	/// When @p maxDimension > 0, requests fast codec-level downscaling for Browse previews.
	/// When @p applyUltraHdr is true (and @p maxDimension == 0), reconstructs linear FP16 HDR via lcms2.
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

/// Builds a QFileDialog filter string from Clona's native ImageCodec registry.
[[nodiscard]] QString imageFileDialogFilter();

} // namespace clona
