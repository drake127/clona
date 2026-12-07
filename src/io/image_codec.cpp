#include "image_codec.h"
#include "codecs/codec_base.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <stdexcept>

namespace clona::io
{

using namespace core;

namespace
{

using codecs::FormatCodec;

/// Lowercase extension of @p path without the dot.
std::string lowerExtension(const std::filesystem::path & path)
{
	std::string ext = path.extension().string();
	if (!ext.empty())
		ext.erase(0, 1);
	std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return ext;
}

const FormatCodec * codecForBytes(std::span<const uint8_t> head, const std::filesystem::path & path)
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

	const std::string ext = lowerExtension(path);
	if (ext == "svg" || ext == "svgz")
		return &codecs::svgCodec();
	if (ext == "jxl")
		return &codecs::jxlCodec();
	if (ext == "jpg" || ext == "jpeg")
		return &codecs::jpegCodec();
	if (ext == "avif")
		return &codecs::avifCodec();
	if (ext == "heic" || ext == "heif" || ext == "hif")
		return &codecs::heifCodec();
	if (ext == "png")
		return &codecs::pngCodec();
	if (ext == "webp")
		return &codecs::webpCodec();
	return nullptr;
}

const FormatCodec * codecForExportFormat(ExportFormat format) noexcept
{
	switch (format)
	{
	case ExportFormat::Jxl:
		return &codecs::jxlCodec();
	case ExportFormat::Jpeg:
		return &codecs::jpegCodec();
	case ExportFormat::Avif:
		return &codecs::avifCodec();
	case ExportFormat::Heic:
		return &codecs::heifCodec();
	case ExportFormat::Png:
		return &codecs::pngCodec();
	case ExportFormat::Webp:
		return &codecs::webpCodec();
	case ExportFormat::SameAsSource:
		return nullptr;
	}
	return nullptr;
}

bool isSvgPath(const std::filesystem::path & path)
{
	const std::string ext = lowerExtension(path);
	return ext == "svg" || ext == "svgz";
}

/// Reduces @p doc to fit into @p region as displayed, its gain map to the size of the image at most.
void fitInto(ImageDocument & doc, const ImageRegion & region)
{
	const Size fit = FormatCodec::storedSize(region, doc.geometry.orientation);
	const int w = doc.primary.width;
	const int h = doc.primary.height;
	doc.primary = doc.primary.downscaleToFit(fit.width, fit.height);
	scaleCrop(doc.geometry, w, h, doc.primary.width, doc.primary.height);
	if (doc.gainMap)
		doc.gainMap->image = doc.gainMap->image.downscaleToFit(doc.primary.width, doc.primary.height);
}

ImageDocument decodeFile(const std::filesystem::path & path, const std::optional<ImageRegion> & region,
                         std::stop_token stop)
{
	if (region && (region->pixels.width <= 0 || region->pixels.height <= 0))
		throw std::invalid_argument("The region to decode is empty.");
	ImageDocument doc;
	if (isSvgPath(path))
	{
		doc = codecs::svgCodec().decode({}, path, region, stop);
	}
	else
	{
		const std::vector<uint8_t> bytes = FormatCodec::readWholeFile(path);
		codecs::throwIfStopped(stop);
		const FormatCodec * codec = codecForBytes(bytes, path);
		if (!codec)
			throw DecoderError("Unknown image format.");
		doc = codec->decode(bytes, path, region, stop);
	}
	if (doc.sourceSize == Size{})
		doc.sourceSize = Size{doc.primary.width, doc.primary.height};
	if (region)
		fitInto(doc, *region);
	return doc;
}

void encodeFile(const std::filesystem::path & dstPath, const ImageDocument & doc, ExportFormat format,
                const ExportSettings & settings, const EncodeMetadataOptions & metaOpts)
{
	if (doc.primary.isEmpty())
		throw EncoderError("Cannot encode an empty image.");
	// Not every format can store a crop, so every encoder gets just the presented region of the stored
	// pixels (rows are copied, nothing is resampled); the orientation is still written as metadata.
	if (doc.geometry.crop)
	{
		ImageDocument cropped = doc;
		cropped.primary = doc.primary.copyRect(*doc.geometry.crop);
		if (cropped.gainMap && !cropped.gainMap->image.isEmpty())
		{
			ImageGeometry gainGeometry = doc.geometry;
			scaleCrop(gainGeometry, doc.primary.width, doc.primary.height, doc.gainMap->image.width,
			          doc.gainMap->image.height);
			cropped.gainMap->image = doc.gainMap->image.copyRect(*gainGeometry.crop);
		}
		cropped.geometry.crop.reset();
		encodeFile(dstPath, cropped, format, settings, metaOpts);
		return;
	}
	const FormatCodec * codec = codecForExportFormat(format);
	if (!codec)
		throw EncoderError("Unsupported export format.");

	const bool stripGContainer = (format != ExportFormat::Jpeg);
	const codecs::PreparedMetadata meta = FormatCodec::prepareMetadata(metaOpts, doc.primary.width, doc.primary.height,
	                                                                   doc.geometry.orientation, stripGContainer);
	codec->encode(dstPath, doc, settings, meta);
}

} // namespace

ImageProbeInfo ImageCodec::probe(const std::filesystem::path & path)
{
	if (isSvgPath(path))
		return codecs::svgCodec().probe({}, path);
	const std::vector<uint8_t> bytes = FormatCodec::readWholeFile(path);
	const FormatCodec * codec = codecForBytes(bytes, path);
	if (!codec)
		throw DecoderError("Unknown image format.");
	return codec->probe(bytes, path);
}

Task ImageCodec::decode(ThreadPool & pool, std::filesystem::path path, std::optional<ImageRegion> region,
                        DecodeCallback onDone, int priority)
{
	return pool.run([path = std::move(path), region](std::stop_token stop)
	                { return decodeFile(path, region, std::move(stop)); }, std::move(onDone), priority);
}

Task ImageCodec::encode(ThreadPool & pool, std::filesystem::path dstPath, std::shared_ptr<const ImageDocument> doc,
                        ExportFormat format, ExportSettings settings, EncodeMetadataOptions metaOpts,
                        EncodeCallback onDone, int priority)
{
	return pool.run([dstPath = std::move(dstPath), doc = std::move(doc), format, settings = std::move(settings),
	                 metaOpts = std::move(metaOpts)](std::stop_token)
	                { encodeFile(dstPath, *doc, format, settings, metaOpts); },
	                std::move(onDone), priority);
}

bool ImageCodec::formatPreservesGainMap(ExportFormat format) noexcept
{
	const FormatCodec * codec = codecForExportFormat(format);
	return codec && codec->preservesGainMap();
}

bool ImageCodec::isFormatWritable(ExportFormat format) noexcept
{
	if (format == ExportFormat::SameAsSource)
		return true;
	const FormatCodec * codec = codecForExportFormat(format);
	return codec && codec->supportsEncode();
}

std::span<const ReadableFormat> ImageCodec::readableFormats() noexcept
{
	static constexpr std::array<std::string_view, 1> kJxl = {"jxl"};
	static constexpr std::array<std::string_view, 2> kJpeg = {"jpg", "jpeg"};
	static constexpr std::array<std::string_view, 1> kAvif = {"avif"};
	static constexpr std::array<std::string_view, 3> kHeif = {"heic", "heif", "hif"};
	static constexpr std::array<std::string_view, 1> kPng = {"png"};
	static constexpr std::array<std::string_view, 1> kWebp = {"webp"};
	static constexpr std::array<std::string_view, 2> kSvg = {"svg", "svgz"};
	static constexpr std::array<ReadableFormat, 7> kFormats = {{
	    {"JPEG XL", kJxl},
	    {"JPEG", kJpeg},
	    {"AVIF", kAvif},
	    {"HEIC", kHeif},
	    {"PNG", kPng},
	    {"WebP", kWebp},
	    {"SVG", kSvg},
	}};
	return kFormats;
}

} // namespace clona::io
