#include "image_loader.h"
#include "ultrahdr_parser.h"

#include <QCollator>
#include <QColorSpace>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QRunnable>
#include <QSet>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <list>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace clona
{

namespace
{

/// Converts only exotic formats (indexed, grayscale, premultiplied, 24-bit RGB) to a 4-channel
/// GPU-uploadable format; keeps RGB32/ARGB32/RGBA8888/RGBA64/FP16/FP32 completely zero-copy.
QImage normalizeForGpuUpload(const QImage & raw)
{
	switch (raw.format())
	{
	case QImage::Format_RGB32:
	case QImage::Format_ARGB32:
	case QImage::Format_RGBA8888:
	case QImage::Format_RGBX8888:
	case QImage::Format_RGBA64:
	case QImage::Format_RGBX64:
	case QImage::Format_RGBA16FPx4:
	case QImage::Format_RGBX16FPx4:
	case QImage::Format_RGBA32FPx4:
	case QImage::Format_RGBX32FPx4:
		return raw; // Zero-copy fast path!
	case QImage::Format_RGBA16FPx4_Premultiplied:
		return raw.convertToFormat(QImage::Format_RGBA16FPx4);
	case QImage::Format_RGBA32FPx4_Premultiplied:
		return raw.convertToFormat(QImage::Format_RGBA32FPx4);
	case QImage::Format_RGBA64_Premultiplied:
	case QImage::Format_Grayscale16:
		return raw.convertToFormat(QImage::Format_RGBA64);
	default:
		return raw.convertToFormat(QImage::Format_RGBA8888);
	}
}

QSet<QString> supportedExtensions()
{
	QSet<QString> exts;
	for (const QByteArray & fmt : QImageReader::supportedImageFormats())
	{
		exts.insert(QString::fromLatin1(fmt).toLower());
	}
	return exts;
}

} // namespace

// -----------------------------------------------------------------------------
// ImageLoader — stateless, thread-safe zero-copy decode for GPU color pipeline
// -----------------------------------------------------------------------------

ImageLoader::ImageLoader()
{
	// Disable Qt's 256 MB allocation cap so high-megapixel 16-bit/FP images load cleanly.
	QImageReader::setAllocationLimit(0);
}

std::expected<DecodedImage, std::string> ImageLoader::loadForGpu(const QString & path, int maxDimension,
                                                                 bool applyUltraHdr)
{
	QImageReader reader(path);
	reader.setAutoTransform(true); // Apply EXIF orientation on decode.

	const QByteArray fmt = reader.format().toLower();
	const bool isSvg = (fmt == "svg" || fmt == "svgz");
	if (const QSize orig = reader.size(); orig.isValid())
	{
		const int longest = std::max(orig.width(), orig.height());
		if (maxDimension > 0 && longest > maxDimension)
		{
			reader.setScaledSize(orig.scaled(maxDimension, maxDimension, Qt::KeepAspectRatio));
		}
		else if (isSvg)
		{
			constexpr int kMinSvgSize = 256;
			const int target = (maxDimension > 0) ? std::min(maxDimension, kMinSvgSize) : kMinSvgSize;
			if (longest < target)
			{
				reader.setScaledSize(orig.scaled(target, target, Qt::KeepAspectRatio));
			}
		}
	}

	const QImage raw = reader.read();
	if (raw.isNull())
	{
		return std::unexpected(reader.errorString().toStdString());
	}

	QString csName = isSvg ? QStringLiteral("sRGB (SVG)") : QStringLiteral("sRGB (assumed)");
	QByteArray icc;
	bool isP3 = false;
	if (const QColorSpace cs = raw.colorSpace(); cs.isValid())
	{
		if (!cs.description().isEmpty())
		{
			csName = cs.description();
		}
		icc = cs.iccProfile();
		isP3 = (cs.primaries() == QColorSpace::Primaries::DciP3D65) ||
		       csName.contains(QStringLiteral("P3"), Qt::CaseInsensitive);
	}

	// Reconstruct unbounded linear FP16 HDR when Ultra HDR Gain Map is enabled on full-res views.
	if (applyUltraHdr && maxDimension == 0)
	{
		if (auto uhdr = UltraHdrParser::loadGainMap(path))
		{
			QImage hdrFp16 = UltraHdrParser::reconstructHdrFp16(raw, *uhdr, uhdr->params.hdrCapacityMax);
			if (!hdrFp16.isNull())
			{
				const float peakScale = std::exp2(std::max(uhdr->params.hdrCapacityMax, 0.0f));
				csName = QStringLiteral("%1 + %2").arg(csName, uhdr->params.description());
				return DecodedImage{std::move(hdrFp16), {}, std::move(csName), /*isLinear=*/true, isP3, peakScale};
			}
		}
	}

	return DecodedImage{normalizeForGpuUpload(raw), std::move(icc), std::move(csName), false, isP3, 1.0f};
}

// -----------------------------------------------------------------------------
// ImageCache — async QThreadPool decoder + bounded LRU RAM cache
// -----------------------------------------------------------------------------

struct ImageCache::Impl
{
	struct CacheKey
	{
		QString path;
		int maxDim = 0;
		bool ultraHdr = false;
		bool operator==(const CacheKey &) const = default;
	};

	struct CacheKeyHash
	{
		size_t operator()(const CacheKey & k) const noexcept { return qHashMulti(0, k.path, k.maxDim, k.ultraHdr); }
	};

	struct CacheEntry
	{
		CacheKey key;
		DecodedImage img;
		size_t bytes = 0;
	};

	explicit Impl(size_t maxBytes) : maxMemoryBytes(maxBytes)
	{
		// Run up to half the CPU threads (min 2, max 6) for parallel libjpeg/libjxl/libpng decoding.
		const int maxWorkers = std::clamp(QThread::idealThreadCount() / 2, 2, 6);
		pool.setMaxThreadCount(maxWorkers);
	}

	void insertLocked(const CacheKey & key, const DecodedImage & img)
	{
		const size_t bytes = static_cast<size_t>(img.image.sizeInBytes());
		if (bytes > maxMemoryBytes) return;

		if (auto it = index.find(key); it != index.end())
		{
			usedBytes -= it->second->bytes;
			lru.erase(it->second);
			index.erase(it);
		}
		while (usedBytes + bytes > maxMemoryBytes && !lru.empty())
		{
			usedBytes -= lru.back().bytes;
			index.erase(lru.back().key);
			lru.pop_back();
		}
		lru.push_front(CacheEntry{key, img, bytes});
		index.emplace(key, lru.begin());
		usedBytes += bytes;
	}

	size_t maxMemoryBytes = 0;
	size_t usedBytes = 0;
	std::mutex mutex;
	std::list<CacheEntry> lru;
	std::unordered_map<CacheKey, std::list<CacheEntry>::iterator, CacheKeyHash> index;
	std::unordered_map<CacheKey, std::vector<Callback>, CacheKeyHash> inFlight;
	QThreadPool pool;
};

ImageCache::ImageCache(size_t maxMemoryBytes) : m_impl(std::make_unique<Impl>(maxMemoryBytes))
{
	ImageLoader(); // Ensure QImageReader allocation limit is disabled before any worker starts.
}

ImageCache::~ImageCache()
{
	if (!m_impl) return;
	m_impl->pool.clear();
	m_impl->pool.waitForDone();
}

std::optional<DecodedImage> ImageCache::get(const QString & path, int maxDimension, bool applyUltraHdr)
{
	const Impl::CacheKey key{path, maxDimension, applyUltraHdr};
	std::scoped_lock lock(m_impl->mutex);
	auto it = m_impl->index.find(key);
	if (it == m_impl->index.end()) return std::nullopt;
	// Move to front (most recently used).
	m_impl->lru.splice(m_impl->lru.begin(), m_impl->lru, it->second);
	return it->second->img;
}

void ImageCache::requestAsync(const QString & path, int maxDimension, bool applyUltraHdr, int priority,
                              Callback onReady)
{
	const Impl::CacheKey key{path, maxDimension, applyUltraHdr};
	std::optional<DecodedImage> immediateHit;
	{
		std::scoped_lock lock(m_impl->mutex);
		if (auto it = m_impl->index.find(key); it != m_impl->index.end())
		{
			m_impl->lru.splice(m_impl->lru.begin(), m_impl->lru, it->second);
			immediateHit = it->second->img;
		}
		else if (auto it = m_impl->inFlight.find(key); it != m_impl->inFlight.end())
		{
			if (onReady) it->second.push_back(std::move(onReady));
			return;
		}
		else
		{
			auto & cbs = m_impl->inFlight[key];
			if (onReady) cbs.push_back(std::move(onReady));
		}
	}

	// Invoke immediate cache-hit callback outside the mutex to prevent re-entrant deadlocks.
	if (immediateHit)
	{
		if (onReady) onReady(path, maxDimension, applyUltraHdr, std::move(*immediateHit));
		return;
	}

	Impl * impl = m_impl.get();
	auto * task = QRunnable::create(
	    [impl, key]
	    {
		    auto result = ImageLoader::loadForGpu(key.path, key.maxDim, key.ultraHdr);
		    std::vector<Callback> callbacks;
		    {
			    std::scoped_lock lock(impl->mutex);
			    if (result)
			    {
				    impl->insertLocked(key, *result);
			    }
			    if (auto it = impl->inFlight.find(key); it != impl->inFlight.end())
			    {
				    callbacks = std::move(it->second);
				    impl->inFlight.erase(it);
			    }
		    }
		    for (const Callback & cb : callbacks)
		    {
			    cb(key.path, key.maxDim, key.ultraHdr, result);
		    }
	    });
	m_impl->pool.start(task, priority);
}

void ImageCache::invalidate(const QString & path)
{
	std::scoped_lock lock(m_impl->mutex);
	for (auto it = m_impl->lru.begin(); it != m_impl->lru.end();)
	{
		if (it->key.path == path)
		{
			m_impl->usedBytes -= it->bytes;
			m_impl->index.erase(it->key);
			it = m_impl->lru.erase(it);
		}
		else
		{
			++it;
		}
	}
}

void ImageCache::clear()
{
	std::scoped_lock lock(m_impl->mutex);
	m_impl->lru.clear();
	m_impl->index.clear();
	m_impl->usedBytes = 0;
}

// -----------------------------------------------------------------------------
// Directory / CLI file list expansion
// -----------------------------------------------------------------------------

std::pair<std::vector<QString>, int> buildFileList(const QStringList & args)
{
	const QSet<QString> exts = supportedExtensions();
	QSet<QString> seen;
	std::vector<QString> files;
	int startIndex = 0;

	auto addFile = [&](const QString & absPath)
	{
		if (!seen.contains(absPath))
		{
			seen.insert(absPath);
			files.push_back(absPath);
		}
	};

	auto collectDir = [&](const QDir & dir)
	{
		// Pre-extract (fileName, absPath) once to avoid repeated QFileInfo allocations during sort.
		std::vector<std::pair<QString, QString>> entries;
		for (const QFileInfo & fi : dir.entryInfoList(QDir::Files | QDir::Readable, QDir::NoSort))
		{
			if (exts.contains(fi.suffix().toLower()))
			{
				entries.emplace_back(fi.fileName(), fi.absoluteFilePath());
			}
		}
		QCollator collator;
		collator.setNumericMode(true);
		std::ranges::sort(entries,
		                  [&](const auto & a, const auto & b) { return collator.compare(a.first, b.first) < 0; });
		for (const auto & [name, absPath] : entries)
		{
			addFile(absPath);
		}
	};

	// Single file argument opens its entire parent directory and positions the cursor on that file.
	if (args.size() == 1)
	{
		const QFileInfo fi(args.first());
		if (fi.isDir())
		{
			collectDir(QDir(fi.absoluteFilePath()));
		}
		else if (fi.exists())
		{
			const QString target = fi.absoluteFilePath();
			collectDir(fi.absoluteDir());
			if (auto it = std::ranges::find(files, target); it != files.end())
			{
				startIndex = static_cast<int>(std::distance(files.begin(), it));
			}
			else
			{
				addFile(target);
				startIndex = static_cast<int>(files.size()) - 1;
			}
		}
	}
	else
	{
		for (const QString & arg : args)
		{
			const QFileInfo fi(arg);
			if (fi.isDir())
			{
				collectDir(QDir(fi.absoluteFilePath()));
			}
			else if (fi.exists())
			{
				addFile(fi.absoluteFilePath());
			}
		}
	}

	return {std::move(files), startIndex};
}

QString imageFileDialogFilter()
{
	QStringList patterns;
	for (const QByteArray & fmt : QImageReader::supportedImageFormats())
	{
		patterns.push_back(QStringLiteral("*.%1").arg(QString::fromLatin1(fmt).toLower()));
	}
	patterns.removeDuplicates();
	patterns.sort();
	return QStringLiteral("Images (%1);;All Files (*)").arg(patterns.join(QLatin1Char(' ')));
}

} // namespace clona
