#include "image_loader.h"
#include "image_codec.h"
#include "vulkan_renderer.h"

#include <QCollator>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QThread>

#include <algorithm>
#include <list>
#include <mutex>
#include <new>
#include <print>
#include <unordered_map>
#include <vector>

namespace clona
{

using namespace core;
using namespace io;
using namespace render;

namespace
{

QSet<QString> supportedExtensions()
{
	QSet<QString> exts;
	for (const image_format & format : image_formats)
	{
		for (std::string_view ext : format.extensions)
		{
			exts.insert(QString::fromLatin1(ext));
		}
	}
	return exts;
}

/// Prepares the decoded @p doc of @p path for the GPU color pipeline and logs what it ignores or guesses.
DecodedImage prepareForGpu(const QString & path, int maxDimension, const image_document & doc)
{
	ExifSummary summary = summarizeImage(path, doc);
	// The gain map stays with full-resolution views, where the GPU shader toggles HDR in <1 ms without decoding
	// again; previews show the SDR rendition.
	std::optional<gain_map_data> gainMap = (maxDimension > 0) ? std::nullopt : doc.gain_map;
	for (const std::string & feature : doc.ignored)
	{
		std::println(stderr, "clona: {}: ignoring {}", path.toStdString(), feature);
	}
	std::vector<std::string> guesses = doc.guesses;
	if (gainMap && std::holds_alternative<icc_profile>(doc.color))
	{
		guesses.push_back("color space of the gain map (primaries estimated from the ICC profile)");
	}
	for (const std::string & guess : guesses)
	{
		std::println(stderr, "clona: error: {}: guessing the {}", path.toStdString(), guess);
	}
	// Derived here on the worker thread: lcms2 parses the ICC profile for its description and primaries.
	const color_primaries gainMapPrimaries = gainMap ? estimate_primaries(doc.color) : color_primaries::bt709;
	const uint64_t iccSignature = vulkan_renderer::compute_icc_signature(icc_bytes(doc.color));
	QString csName = QString::fromStdString(describe_color(doc.color));
	return DecodedImage{doc.primary,       std::move(gainMap), doc.color,    iccSignature,
	                    std::move(csName), gainMapPrimaries,   doc.geometry, std::move(summary)};
}

} // namespace

// -----------------------------------------------------------------------------
// ImageCache — async decoder + bounded LRU RAM cache
// -----------------------------------------------------------------------------

struct ImageCache::Impl
{
	struct CacheKey
	{
		QString path;
		int maxDim = 0;
		bool operator==(const CacheKey &) const = default;
	};

	struct CacheKeyHash
	{
		size_t operator()(const CacheKey & k) const noexcept { return qHashMulti(0, k.path, k.maxDim); }
	};

	struct CacheEntry
	{
		CacheKey key;
		DecodedImage img;
		size_t bytes = 0;
	};

	struct InFlight
	{
		std::vector<Callback> callbacks;
		core::task task;
	};

	explicit Impl(size_t maxBytes)
	    : maxMemoryBytes(maxBytes), pool(static_cast<unsigned>(std::clamp(QThread::idealThreadCount() / 2, 2, 6)))
	{
	}

	/// Caches the result of decoding @p key and passes it to the callbacks waiting for it. Runs on a worker.
	void finish(const CacheKey & key, result<std::shared_ptr<const image_document>> decoded)
	{
		// Decoding allocates buffers sized by untrusted input; an OOM fails this image only.
		std::expected<DecodedImage, std::string> result = std::unexpected(std::string{});
		try
		{
			if (!decoded)
				std::rethrow_exception(decoded.error());
			result = prepareForGpu(key.path, key.maxDim, **decoded);
		}
		catch (const clona_error & e)
		{
			result = std::unexpected(std::string(e.what()));
		}
		catch (const std::bad_alloc &)
		{
			result = std::unexpected(std::string("Out of memory while decoding."));
		}
		std::vector<Callback> callbacks;
		{
			std::scoped_lock lock(mutex);
			if (result)
			{
				insertLocked(key, *result);
			}
			if (auto it = inFlight.find(key); it != inFlight.end())
			{
				callbacks = std::move(it->second.callbacks);
				inFlight.erase(it); // Destroys the task of this callback, which it may.
			}
		}
		for (const Callback & cb : callbacks)
		{
			cb(key.path, key.maxDim, result);
		}
	}

	void insertLocked(const CacheKey & key, const DecodedImage & img)
	{
		size_t bytes = img.image.size_in_bytes();
		if (img.gainMap)
			bytes += img.gainMap->image.size_in_bytes();
		if (bytes > maxMemoryBytes)
			return;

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
	/// Its tasks must not be destroyed under @c mutex, which their callbacks take.
	std::unordered_map<CacheKey, InFlight, CacheKeyHash> inFlight;
	thread_pool pool; ///< Last, so that its workers stop before the cache they fill goes away.
};

ImageCache::ImageCache(size_t maxMemoryBytes) : m_impl(std::make_unique<Impl>(maxMemoryBytes)) {}

ImageCache::~ImageCache() = default;

std::optional<DecodedImage> ImageCache::get(const QString & path, int maxDimension)
{
	const Impl::CacheKey key{path, maxDimension};
	std::scoped_lock lock(m_impl->mutex);
	auto it = m_impl->index.find(key);
	if (it == m_impl->index.end())
		return std::nullopt;
	m_impl->lru.splice(m_impl->lru.begin(), m_impl->lru, it->second);
	return it->second->img;
}

void ImageCache::requestAsync(const QString & path, int maxDimension, int priority, Callback onReady)
{
	const Impl::CacheKey key{path, maxDimension};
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
			if (onReady)
				it->second.callbacks.push_back(std::move(onReady));
			return;
		}
		else
		{
			// Started under the lock, so that the decoding cannot finish before its task is stored.
			Impl::InFlight & entry = m_impl->inFlight[key];
			if (onReady)
				entry.callbacks.push_back(std::move(onReady));
			Impl * impl = m_impl.get();
			const std::optional<image_region> region =
			    maxDimension > 0 ? std::optional(image_region{image_size{maxDimension, maxDimension}}) : std::nullopt;
			entry.task = io::decode(
			    m_impl->pool, QFile::encodeName(path).toStdString(), region,
			    [impl, key](result<std::shared_ptr<const image_document>> decoded)
			    { impl->finish(key, std::move(decoded)); }, priority);
			return;
		}
	}

	if (onReady)
		onReady(path, maxDimension, std::move(*immediateHit));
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

	if (args.size() == 1)
	{
		const QFileInfo fi(args.first());
		if (fi.isFile())
		{
			const QString target = fi.absoluteFilePath();
			collectDir(fi.dir());
			if (!seen.contains(target))
			{
				addFile(target);
			}
			for (size_t i = 0; i < files.size(); ++i)
			{
				if (files[i] == target)
				{
					startIndex = static_cast<int>(i);
					break;
				}
			}
			return {std::move(files), startIndex};
		}
		if (fi.isDir())
		{
			collectDir(QDir(fi.absoluteFilePath()));
			return {std::move(files), 0};
		}
	}

	for (const QString & arg : args)
	{
		const QFileInfo fi(arg);
		if (fi.isFile())
		{
			addFile(fi.absoluteFilePath());
		}
		else if (fi.isDir())
		{
			collectDir(QDir(fi.absoluteFilePath()));
		}
	}
	return {std::move(files), startIndex};
}

QString imageFileDialogFilter()
{
	QStringList all;
	QStringList perFormat;
	for (const image_format & format : image_formats)
	{
		QStringList patterns;
		for (std::string_view ext : format.extensions)
		{
			patterns << QStringLiteral("*.") + QString::fromLatin1(ext);
		}
		all << patterns;
		perFormat << QStringLiteral("%1 (%2)").arg(QString::fromLatin1(format.name), patterns.join(u' '));
	}
	return QStringLiteral("Images (%1);;%2;;All Files (*)").arg(all.join(u' '), perFormat.join(QStringLiteral(";;")));
}

} // namespace clona
