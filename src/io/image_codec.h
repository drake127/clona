#pragma once

#include "codec_error.h"
#include "export_settings.h"
#include "image_buffer.h"
#include "thread_pool.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace clona::io
{

/// A format Clona reads: its name for file dialogs, its extensions (the first is the one it is written with),
/// the export format that writes it, if Clona writes it, and whether that stores a gain map.
struct ImageFormat
{
	std::string_view name;
	std::span<const std::string_view> extensions; ///< Lowercase, without the dot.
	std::optional<ExportFormat> exportFormat;
	bool storesGainMap = false;
};

namespace detail
{

inline constexpr std::array<std::string_view, 1> kJxlExtensions = {"jxl"};
inline constexpr std::array<std::string_view, 2> kJpegExtensions = {"jpg", "jpeg"};
inline constexpr std::array<std::string_view, 1> kAvifExtensions = {"avif"};
inline constexpr std::array<std::string_view, 3> kHeifExtensions = {"heic", "heif", "hif"};
inline constexpr std::array<std::string_view, 1> kPngExtensions = {"png"};
inline constexpr std::array<std::string_view, 1> kWebpExtensions = {"webp"};
inline constexpr std::array<std::string_view, 2> kSvgExtensions = {"svg", "svgz"};

[[nodiscard]] constexpr bool equalsIgnoringCase(std::string_view text, std::string_view lowercase) noexcept
{
	return std::ranges::equal(text, lowercase, {},
	                          [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; });
}

} // namespace detail

/// The formats Clona reads, for file dialogs and directory listings.
inline constexpr std::array<ImageFormat, 7> imageFormats = {{
    {"JPEG XL", detail::kJxlExtensions, ExportFormat::Jxl, true},
    {"JPEG", detail::kJpegExtensions, ExportFormat::Jpeg, true},
    {"AVIF", detail::kAvifExtensions, ExportFormat::Avif, true},
    {"HEIC", detail::kHeifExtensions, ExportFormat::Heic, false},
    {"PNG", detail::kPngExtensions, ExportFormat::Png, false},
    {"WebP", detail::kWebpExtensions, ExportFormat::Webp, false},
    {"SVG", detail::kSvgExtensions, std::nullopt, false},
}};

/// The format that @p format writes.
[[nodiscard]] constexpr const ImageFormat & formatOf(ExportFormat format) noexcept
{
	return *std::ranges::find(imageFormats, std::optional(format), &ImageFormat::exportFormat);
}

/// The format Clona writes files with the extension @p extension (case-insensitive) in, if any.
[[nodiscard]] constexpr std::optional<ExportFormat> formatFromExtension(std::string_view extension) noexcept
{
	for (const ImageFormat & format : imageFormats)
	{
		for (const std::string_view candidate : format.extensions)
		{
			if (detail::equalsIgnoringCase(extension, candidate))
				return format.exportFormat;
		}
	}
	return std::nullopt;
}

using DecodeCallback = std::move_only_function<void(core::Result<std::shared_ptr<const core::ImageDocument>>)>;
using EncodeCallback = std::move_only_function<void(core::Result<void>)>;

/// Decodes @p path on @p pool into an ImageDocument with its gain map, if it has one, and passes it to
/// @p onDone on the worker. The document is shared, so that it can be kept and encoded without a copy. Failures are
/// FileError or DecoderError (a subclass of it per format).
/// @param region  What to decode; std::nullopt decodes the whole image at its full resolution.
[[nodiscard]] core::Task decode(core::ThreadPool & pool, std::filesystem::path path,
                                std::optional<core::ImageRegion> region, DecodeCallback onDone, int priority = 0);

/// Encodes @p doc to @p dstPath on @p pool using the native encoder for @p format, and calls @p onDone on the
/// worker. Preserves embedded ICC profiles, the metadata of @p doc unless @p settings strip it, and the gain map
/// where formatOf(@p format).storesGainMap; otherwise it fails with an EncoderError unless @p settings allow
/// dropping it. Failures are FileError or EncoderError. Cancelling the task does not interrupt an encoding that
/// has started.
[[nodiscard]] core::Task encode(core::ThreadPool & pool, std::filesystem::path dstPath,
                                std::shared_ptr<const core::ImageDocument> doc, ExportFormat format,
                                ExportSettings settings, EncodeCallback onDone, int priority = 0);

} // namespace clona::io
