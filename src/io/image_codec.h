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
struct image_format
{
	std::string_view name;
	std::span<const std::string_view> extensions; ///< Lowercase, without the dot.
	std::optional<export_format> export_as;
	bool stores_gain_map = false;
};

namespace detail
{

inline constexpr std::array<std::string_view, 1> jxl_extensions = {"jxl"};
inline constexpr std::array<std::string_view, 2> jpeg_extensions = {"jpg", "jpeg"};
inline constexpr std::array<std::string_view, 1> avif_extensions = {"avif"};
inline constexpr std::array<std::string_view, 3> heif_extensions = {"heic", "heif", "hif"};
inline constexpr std::array<std::string_view, 1> png_extensions = {"png"};
inline constexpr std::array<std::string_view, 1> webp_extensions = {"webp"};
inline constexpr std::array<std::string_view, 2> svg_extensions = {"svg", "svgz"};

[[nodiscard]] constexpr bool equals_ignoring_case(std::string_view text, std::string_view lowercase) noexcept
{
	return std::ranges::equal(text, lowercase, {},
	                          [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; });
}

} // namespace detail

/// The formats Clona reads, for file dialogs and directory listings.
inline constexpr std::array<image_format, 7> image_formats = {{
    {"JPEG XL", detail::jxl_extensions, export_format::jxl, true},
    {"JPEG", detail::jpeg_extensions, export_format::jpeg, true},
    {"AVIF", detail::avif_extensions, export_format::avif, true},
    {"HEIC", detail::heif_extensions, export_format::heic, false},
    {"PNG", detail::png_extensions, export_format::png, false},
    {"WebP", detail::webp_extensions, export_format::webp, false},
    {"SVG", detail::svg_extensions, std::nullopt, false},
}};

/// The format that @p format writes.
[[nodiscard]] constexpr const image_format & format_of(export_format format) noexcept
{
	return *std::ranges::find(image_formats, std::optional(format), &image_format::export_as);
}

/// The format Clona writes files with the extension @p extension (case-insensitive) in, if any.
[[nodiscard]] constexpr std::optional<export_format> format_from_extension(std::string_view extension) noexcept
{
	for (const image_format & format : image_formats)
	{
		for (const std::string_view candidate : format.extensions)
		{
			if (detail::equals_ignoring_case(extension, candidate))
				return format.export_as;
		}
	}
	return std::nullopt;
}

using decode_callback = std::move_only_function<void(core::result<std::shared_ptr<const core::image_document>>)>;
using encode_callback = std::move_only_function<void(core::result<void>)>;

/// Decodes @p path on @p pool into an image_document with its gain map, if it has one, and passes it to
/// @p on_done on the worker. The document is shared, so that it can be kept and encoded without a copy. Failures are
/// file_error or decode_error (a subclass of it per format).
/// @param region  What to decode; std::nullopt decodes the whole image at its full resolution.
[[nodiscard]] core::task decode(core::thread_pool & pool, std::filesystem::path path,
                                std::optional<core::image_region> region, decode_callback on_done, int priority = 0);

/// Encodes @p doc to @p dst_path on @p pool using the native encoder for @p format, and calls @p on_done on the
/// worker. Preserves embedded ICC profiles, the metadata of @p doc unless @p settings strip it, and the gain map
/// where format_of(@p format).stores_gain_map; otherwise it fails with an encode_error unless @p settings allow
/// dropping it. Failures are file_error or encode_error. Cancelling the task does not interrupt an encoding that
/// has started.
[[nodiscard]] core::task encode(core::thread_pool & pool, std::filesystem::path dst_path,
                                std::shared_ptr<const core::image_document> doc, export_format format,
                                export_settings settings, encode_callback on_done, int priority = 0);

} // namespace clona::io
