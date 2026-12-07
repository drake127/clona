#include "image_loader.h"
#include "image_codec.h"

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

/// What the application shows of the decoded @p doc of @p path. Logs what the document ignores or guesses.
DecodedImage describeDecoded(const QString & path, int maxDimension, std::shared_ptr<const image_document> doc)
{
	ExifSummary summary = summarizeImage(path, *doc);
	// The gain map stays with full-resolution views, where the GPU shader toggles HDR in <1 ms without decoding
	// again; previews show the SDR rendition. The copy shares the pixels.
	if (maxDimension != 0 && doc->gain_map)
	{
		auto preview = std::make_shared<image_document>(*doc);
		preview->gain_map.reset();
		doc = std::move(preview);
	}
	for (const std::string & feature : doc->ignored)
	{
		std::println(stderr, "clona: {}: ignoring {}", path.toStdString(), feature);
	}
	std::vector<std::string> guesses = doc->guesses;
	if (doc->gain_map && std::holds_alternative<icc_profile>(doc->color))
	{
		guesses.push_back("color space of the gain map (primaries estimated from the ICC profile)");
	}
	for (const std::string & guess : guesses)
	{
		std::println(stderr, "clona: error: {}: guessing the {}", path.toStdString(), guess);
	}
	QString csName = QString::fromStdString(describe_color(doc->color));
	return DecodedImage{std::move(doc), std::move(csName), std::move(summary)};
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

	Impl(ImageCache & owner, size_t maxBytes)
	    : owner(owner), maxMemoryBytes(maxBytes),
	      pool(static_cast<unsigned>(std::clamp(QThread::idealThreadCount() / 2, 2, 6)))
	{
	}

	/// Caches the result of decoding @p key and emits it, unless the key was invalidated meanwhile. Runs on a worker.
	void finish(const CacheKey & key, result<std::shared_ptr<const image_document>> decoded)
	{
		const DecodeResult result = describe(key, std::move(decoded));
		std::optional<task> done;
		{
			std::scoped_lock lock(mutex);
			auto it = inFlight.find(key);
			if (it == inFlight.end())
				return;
			done = std::move(it->second);
			inFlight.erase(it);
			if (result)
				insertLocked(key, *result);
		}
		emit owner.decoded(key.path, key.maxDim, result);
		// Destroys the task of this callback, which it may, outside the mutex its callback takes.
		done.reset();
	}

	static DecodeResult describe(const CacheKey & key, result<std::shared_ptr<const image_document>> decoded)
	{
		if (!decoded)
			return std::unexpected(decoded.error());
		// Describing allocates too; an OOM fails this image only.
		try
		{
			return describeDecoded(key.path, key.maxDim, std::move(*decoded));
		}
		catch (const std::bad_alloc &)
		{
			return std::unexpected(std::current_exception());
		}
	}

	void insertLocked(const CacheKey & key, const DecodedImage & img)
	{
		size_t bytes = img.document->primary.size_in_bytes();
		if (img.document->gain_map)
			bytes += img.document->gain_map->image.size_in_bytes();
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

	ImageCache & owner;
	size_t maxMemoryBytes = 0;
	size_t usedBytes = 0;
	std::mutex mutex;
	std::list<CacheEntry> lru;
	std::unordered_map<CacheKey, std::list<CacheEntry>::iterator, CacheKeyHash> index;
	/// Its tasks must not be destroyed under @c mutex, which their callbacks take.
	std::unordered_map<CacheKey, task, CacheKeyHash> inFlight;
	thread_pool pool; ///< Last, so that its workers stop before the cache they fill goes away.
};

ImageCache::ImageCache(size_t maxMemoryBytes, QObject * parent)
    : QObject(parent), m_impl(std::make_unique<Impl>(*this, maxMemoryBytes))
{
}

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

void ImageCache::request(const QString & path, int maxDimension, int priority)
{
	const Impl::CacheKey key{path, maxDimension};
	std::scoped_lock lock(m_impl->mutex);
	if (auto it = m_impl->index.find(key); it != m_impl->index.end())
	{
		m_impl->lru.splice(m_impl->lru.begin(), m_impl->lru, it->second);
		return;
	}
	if (m_impl->inFlight.contains(key))
		return;
	// Started under the lock, so that the decoding cannot finish before its task is stored.
	Impl * impl = m_impl.get();
	const std::optional<image_region> region =
	    maxDimension > 0 ? std::optional(image_region{image_size{maxDimension, maxDimension}}) : std::nullopt;
	m_impl->inFlight[key] = io::decode(
	    m_impl->pool, QFile::encodeName(path).toStdString(), region,
	    [impl, key](result<std::shared_ptr<const image_document>> decoded) { impl->finish(key, std::move(decoded)); },
	    priority);
}

void ImageCache::invalidate(const QString & path)
{
	std::vector<task> stopped;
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
		for (auto it = m_impl->inFlight.begin(); it != m_impl->inFlight.end();)
		{
			if (it->first.path == path)
			{
				stopped.push_back(std::move(it->second));
				it = m_impl->inFlight.erase(it);
			}
			else
			{
				++it;
			}
		}
	}
	// Destroying the tasks outside the mutex stops the decodings; a callback running now finishes first.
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
