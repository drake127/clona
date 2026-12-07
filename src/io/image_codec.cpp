#include "image_codec.h"
#include "codecs/codec_base.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <optional>
#include <stdexcept>

namespace clona::io
{

using namespace core;

namespace
{

using codecs::FormatCodec;

/// The encoder of @p format.
const FormatCodec & codecFor(ExportFormat format) noexcept
{
	switch (format)
	{
	case ExportFormat::Jxl:
		return codecs::jxlCodec();
	case ExportFormat::Jpeg:
		return codecs::jpegCodec();
	case ExportFormat::Avif:
		return codecs::avifCodec();
	case ExportFormat::Heic:
		return codecs::heifCodec();
	case ExportFormat::Png:
		return codecs::pngCodec();
	case ExportFormat::Webp:
		return codecs::webpCodec();
	}
	return codecs::jpegCodec();
}

/// SVG has no signature to recognize it by, only its extension.
bool isSvgPath(const std::filesystem::path & path)
{
	std::string ext = path.extension().string();
	if (!ext.empty())
		ext.erase(0, 1);
	return std::ranges::any_of(detail::kSvgExtensions,
	                           [&ext](std::string_view svg) { return detail::equalsIgnoringCase(ext, svg); });
}

/// The decoder for the file starting with @p head, recognized by its signature.
const FormatCodec * codecForBytes(std::span<const uint8_t> head)
{
	if (head.size() >= 12)
	{
		static constexpr uint8_t kJxlContainer[12] = {0x00, 0x00, 0x00, 0x0C, 0x4A, 0x58,
		                                              0x4C, 0x20, 0x0D, 0x0A, 0x87, 0x0A};
		if (std::memcmp(head.data(), kJxlContainer, 12) == 0)
			return &codecs::jxlCodec();

		static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
		if (std::memcmp(head.data(), kPngSig, 8) == 0)
			return &codecs::pngCodec();

		if (std::memcmp(head.data(), "RIFF", 4) == 0 && std::memcmp(head.data() + 8, "WEBP", 4) == 0)
		{
			return &codecs::webpCodec();
		}

		if (std::memcmp(head.data() + 4, "ftyp", 4) == 0)
		{
			const char * brand = reinterpret_cast<const char *>(head.data() + 8);
			if (std::memcmp(brand, "avif", 4) == 0 || std::memcmp(brand, "avis", 4) == 0)
				return &codecs::avifCodec();
			if (std::memcmp(brand, "heic", 4) == 0 || std::memcmp(brand, "heix", 4) == 0 ||
			    std::memcmp(brand, "hevc", 4) == 0 || std::memcmp(brand, "hevx", 4) == 0 ||
			    std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0)
			{
				if (std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0)
				{
					const size_t scanEnd = std::min<size_t>(head.size(), 64);
					for (size_t off = 16; off + 4 <= scanEnd; off += 4)
					{
						if (std::memcmp(head.data() + off, "avif", 4) == 0)
							return &codecs::avifCodec();
					}
				}
				return &codecs::heifCodec();
			}
		}
	}
	if (head.size() >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF)
		return &codecs::jpegCodec();
	if (head.size() >= 2 && head[0] == 0xFF && head[1] == 0x0A)
		return &codecs::jxlCodec();

	return nullptr;
}

/// Reduces @p doc to fit into @p region as displayed, its gain map to the size of the image at most.
void fitInto(ImageDocument & doc, const ImageRegion & region)
{
	const Size fit = FormatCodec::storedSize(region, doc.geometry.orientation);
	const int w = doc.primary.width();
	const int h = doc.primary.height();
	doc.primary = doc.primary.downscaleToFit(fit.width, fit.height);
	scaleCrop(doc.geometry, w, h, doc.primary.width(), doc.primary.height());
	if (doc.gainMap)
		doc.gainMap->image = doc.gainMap->image.downscaleToFit(doc.primary.width(), doc.primary.height());
}

ImageDocument decodeFile(const std::filesystem::path & path, const std::optional<ImageRegion> & region,
                         std::stop_token stop)
{
	if (region && (region->pixels.width <= 0 || region->pixels.height <= 0))
		throw std::invalid_argument("The region to decode is empty.");
	ImageDocument doc;
	if (isSvgPath(path))
	{
		doc = codecs::svgCodec().decode({}, path, {}, region, stop);
	}
	else
	{
		const std::vector<uint8_t> bytes = FormatCodec::readWholeFile(path);
		codecs::throwIfStopped(stop);
		const FormatCodec * codec = codecForBytes(bytes);
		if (!codec)
			throw DecoderError("Unknown image format.");
		std::vector<std::string> ignored;
		ImageMetadata metadata = FormatCodec::readMetadata(bytes, ignored);
		doc = codec->decode(bytes, path, metadata, region, stop);
		doc.metadata = std::move(metadata);
		doc.ignored.insert(doc.ignored.begin(), ignored.begin(), ignored.end());
	}
	if (doc.sourceSize == Size{})
		doc.sourceSize = Size{doc.primary.width(), doc.primary.height()};
	if (region)
		fitInto(doc, *region);
	return doc;
}

void encodeFile(const std::filesystem::path & dstPath, const ImageDocument & doc, ExportFormat format,
                const ExportSettings & settings)
{
	if (doc.primary.isEmpty())
		throw EncoderError("Cannot encode an empty image.");
	const ImageFormat & target = formatOf(format);
	if (doc.gainMap && !target.storesGainMap && !settings.dropGainMap)
		throw EncoderError(std::format("{} cannot store the gain map of the image.", target.name));
	// Not every format can store a crop, so every encoder gets just the presented region of the stored
	// pixels (rows are copied, nothing is resampled); the orientation is still written as metadata.
	if (doc.geometry.crop)
	{
		ImageDocument cropped = doc;
		cropped.primary = doc.primary.copyRect(*doc.geometry.crop);
		if (cropped.gainMap && !cropped.gainMap->image.isEmpty())
		{
			ImageGeometry gainGeometry = doc.geometry;
			scaleCrop(gainGeometry, doc.primary.width(), doc.primary.height(), doc.gainMap->image.width(),
			          doc.gainMap->image.height());
			cropped.gainMap->image = doc.gainMap->image.copyRect(*gainGeometry.crop);
		}
		cropped.geometry.crop.reset();
		encodeFile(dstPath, cropped, format, settings);
		return;
	}
	const FormatCodec & codec = codecFor(format);

	const bool stripGContainer = (format != ExportFormat::Jpeg);
	const codecs::PreparedMetadata meta =
	    FormatCodec::prepareMetadata(doc.metadata, settings.stripExif, doc.primary.width(), doc.primary.height(),
		                             doc.geometry.orientation, stripGContainer);
	codec.encode(dstPath, doc, settings, meta);
}

} // namespace

Task decode(ThreadPool & pool, std::filesystem::path path, std::optional<ImageRegion> region, DecodeCallback onDone,
            int priority)
{
	return pool.run([path = std::move(path), region](std::stop_token stop)
	                { return std::make_shared<const ImageDocument>(decodeFile(path, region, std::move(stop))); },
	                std::move(onDone), priority);
}

Task encode(ThreadPool & pool, std::filesystem::path dstPath, std::shared_ptr<const ImageDocument> doc,
            ExportFormat format, ExportSettings settings, EncodeCallback onDone, int priority)
{
	return pool.run([dstPath = std::move(dstPath), doc = std::move(doc), format,
	                 settings = std::move(settings)](std::stop_token) { encodeFile(dstPath, *doc, format, settings); },
	                std::move(onDone), priority);
}

} // namespace clona::io
