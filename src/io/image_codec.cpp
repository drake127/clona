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

using codecs::format_codec;

/// The encoder of @p format.
const format_codec & codec_for(export_format format) noexcept
{
	switch (format)
	{
	case export_format::jxl:
		return codecs::jxl_codec();
	case export_format::jpeg:
		return codecs::jpeg_codec();
	case export_format::avif:
		return codecs::avif_codec();
	case export_format::heic:
		return codecs::heif_codec();
	case export_format::png:
		return codecs::png_codec();
	case export_format::webp:
		return codecs::webp_codec();
	}
	return codecs::jpeg_codec();
}

/// SVG has no signature to recognize it by, only its extension.
bool is_svg_path(const std::filesystem::path & path)
{
	std::string ext = path.extension().string();
	if (!ext.empty())
		ext.erase(0, 1);
	return std::ranges::any_of(detail::svg_extensions,
	                           [&ext](std::string_view svg) { return detail::equals_ignoring_case(ext, svg); });
}

/// The decoder for the file starting with @p head, recognized by its signature.
const format_codec * codec_for_bytes(std::span<const uint8_t> head)
{
	if (head.size() >= 12)
	{
		static constexpr uint8_t jxl_container[12] = {0x00, 0x00, 0x00, 0x0C, 0x4A, 0x58,
		                                              0x4C, 0x20, 0x0D, 0x0A, 0x87, 0x0A};
		if (std::memcmp(head.data(), jxl_container, 12) == 0)
			return &codecs::jxl_codec();

		static constexpr uint8_t png_sig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
		if (std::memcmp(head.data(), png_sig, 8) == 0)
			return &codecs::png_codec();

		if (std::memcmp(head.data(), "RIFF", 4) == 0 && std::memcmp(head.data() + 8, "WEBP", 4) == 0)
		{
			return &codecs::webp_codec();
		}

		if (std::memcmp(head.data() + 4, "ftyp", 4) == 0)
		{
			const char * brand = reinterpret_cast<const char *>(head.data() + 8);
			if (std::memcmp(brand, "avif", 4) == 0 || std::memcmp(brand, "avis", 4) == 0)
				return &codecs::avif_codec();
			if (std::memcmp(brand, "heic", 4) == 0 || std::memcmp(brand, "heix", 4) == 0 ||
			    std::memcmp(brand, "hevc", 4) == 0 || std::memcmp(brand, "hevx", 4) == 0 ||
			    std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0)
			{
				if (std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0)
				{
					const size_t scan_end = std::min<size_t>(head.size(), 64);
					for (size_t off = 16; off + 4 <= scan_end; off += 4)
					{
						if (std::memcmp(head.data() + off, "avif", 4) == 0)
							return &codecs::avif_codec();
					}
				}
				return &codecs::heif_codec();
			}
		}
	}
	if (head.size() >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF)
		return &codecs::jpeg_codec();
	if (head.size() >= 2 && head[0] == 0xFF && head[1] == 0x0A)
		return &codecs::jxl_codec();

	return nullptr;
}

/// Reduces @p doc to fit into @p region as displayed, its gain map to the size of the image at most.
void fit_into(image_document & doc, const image_region & region)
{
	const image_size fit = format_codec::stored_size(region, doc.geometry.orientation);
	const int w = doc.primary.width();
	const int h = doc.primary.height();
	doc.primary = doc.primary.downscale_to_fit(fit.width, fit.height);
	scale_crop(doc.geometry, w, h, doc.primary.width(), doc.primary.height());
	if (doc.gain_map)
		doc.gain_map->image = doc.gain_map->image.downscale_to_fit(doc.primary.width(), doc.primary.height());
}

image_document decode_file(const std::filesystem::path & path, const std::optional<image_region> & region,
                           std::stop_token stop)
{
	if (region && (region->pixels.width <= 0 || region->pixels.height <= 0))
		throw std::invalid_argument("The region to decode is empty.");
	const std::vector<uint8_t> bytes = format_codec::read_whole_file(path);
	codecs::throw_if_stopped(stop);
	image_document doc;
	if (is_svg_path(path))
	{
		doc = codecs::svg_codec().decode(bytes, {}, region, stop);
	}
	else
	{
		const format_codec * codec = codec_for_bytes(bytes);
		if (!codec)
			throw decode_error("Unknown image format.");
		std::vector<std::string> ignored;
		image_metadata metadata = format_codec::read_metadata(bytes, ignored);
		doc = codec->decode(bytes, metadata, region, stop);
		doc.metadata = std::move(metadata);
		doc.ignored.insert(doc.ignored.begin(), ignored.begin(), ignored.end());
	}
	if (doc.source_size == image_size{})
		doc.source_size = image_size{doc.primary.width(), doc.primary.height()};
	if (region)
		fit_into(doc, *region);
	return doc;
}

void encode_file(const std::filesystem::path & dst_path, const image_document & doc, export_format format,
                 const export_settings & settings)
{
	if (doc.primary.is_empty())
		throw encode_error("Cannot encode an empty image.");
	const image_format & target = format_of(format);
	if (doc.gain_map && !target.stores_gain_map && !settings.drop_gain_map)
		throw encode_error(std::format("{} cannot store the gain map of the image.", target.name));
	// Not every format can store a crop, so every encoder gets just the presented region of the stored
	// pixels (rows are copied, nothing is resampled); the orientation is still written as metadata.
	if (doc.geometry.crop)
	{
		image_document cropped = doc;
		cropped.primary = doc.primary.copy_rect(*doc.geometry.crop);
		if (cropped.gain_map && !cropped.gain_map->image.is_empty())
		{
			image_geometry gain_geometry = doc.geometry;
			scale_crop(gain_geometry, doc.primary.width(), doc.primary.height(), doc.gain_map->image.width(),
			           doc.gain_map->image.height());
			cropped.gain_map->image = doc.gain_map->image.copy_rect(*gain_geometry.crop);
		}
		cropped.geometry.crop.reset();
		encode_file(dst_path, cropped, format, settings);
		return;
	}
	const format_codec & codec = codec_for(format);

	const bool strip_g_container = (format != export_format::jpeg);
	try
	{
		const codecs::prepared_metadata meta =
		    format_codec::prepare_metadata(doc.metadata, settings.strip_exif, doc.primary.width(), doc.primary.height(),
			                               doc.geometry.orientation, strip_g_container);
		codec.encode(dst_path, doc, settings, meta);
	}
	catch (const Exiv2::Error & e) // Exiv2 is used only for the metadata.
	{
		throw encode_error(std::format("Exiv2 cannot write the metadata ({}).", e.what()));
	}
}

} // namespace

task decode(thread_pool & pool, std::filesystem::path path, std::optional<image_region> region, decode_callback on_done,
            int priority)
{
	return pool.run([path = std::move(path), region](std::stop_token stop)
	                { return std::make_shared<const image_document>(decode_file(path, region, std::move(stop))); },
	                std::move(on_done), priority);
}

task encode(thread_pool & pool, std::filesystem::path dst_path, std::shared_ptr<const image_document> doc,
            export_format format, export_settings settings, encode_callback on_done, int priority)
{
	return pool.run(
	    [dst_path = std::move(dst_path), doc = std::move(doc), format, settings = std::move(settings)](std::stop_token)
	    { encode_file(dst_path, *doc, format, settings); }, std::move(on_done), priority);
}

} // namespace clona::io
