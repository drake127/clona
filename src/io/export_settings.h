#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace clona::io
{

/// Supported output image formats for Save As / Export.
enum class ExportFormat
{
	SameAsSource,
	Jxl,
	Jpeg,
	Png,
	Heic,
	Avif,
	Webp,
};

/// Color space handling applied during export across all output formats.
enum class ExportColorSpace
{
	KeepOriginal,
	ConvertToSrgb,
};

/// Encoder and export options.
struct ExportSettings
{
	ExportFormat defaultFormat = ExportFormat::SameAsSource;
	std::string filenameSuffix = "_edited";

	// Universal options
	ExportColorSpace colorSpace = ExportColorSpace::KeepOriginal;
	bool stripExif = false; ///< Writes no EXIF, XMP or IPTC metadata, only the orientation.
	bool stripIcc = false;

	// JPEG XL
	int jxlQuality = 90; ///< 1..100 (100 = lossless or use jxlLossless)
	int jxlEffort = 7;   ///< 1 (Lightning) .. 7 (Squirrel) .. 9 (Tortoise)
	bool jxlLossless = false;

	// JPEG (compatibility)
	int jpegQuality = 95; ///< 1..100
	bool jpegProgressive = true;

	// HEIC
	int heicQuality = 90; ///< 1..100
	bool heicLossless = false;

	// AVIF
	int avifQuality = 90; ///< 1..100
	bool avifLossless = false;

	// WebP
	int webpQuality = 90; ///< 1..100
	bool webpLossless = false;
};

/// Returns canonical lowercase file extension for a concrete ExportFormat.
[[nodiscard]] constexpr std::string_view extensionForFormat(ExportFormat fmt) noexcept
{
	switch (fmt)
	{
	case ExportFormat::Jxl:
		return "jxl";
	case ExportFormat::Jpeg:
		return "jpg";
	case ExportFormat::Png:
		return "png";
	case ExportFormat::Heic:
		return "heic";
	case ExportFormat::Avif:
		return "avif";
	case ExportFormat::Webp:
		return "webp";
	case ExportFormat::SameAsSource:
		return {};
	}
	return {};
}

/// Maps a file suffix (e.g. "jpg", "jxl", "heif", case-insensitive) to an ExportFormat, or SameAsSource if
/// unrecognized.
[[nodiscard]] inline ExportFormat formatFromExtension(std::string_view suffix)
{
	std::string ext(suffix);
	std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (ext == "jxl")
		return ExportFormat::Jxl;
	if (ext == "jpg" || ext == "jpeg")
		return ExportFormat::Jpeg;
	if (ext == "png")
		return ExportFormat::Png;
	if (ext == "heic" || ext == "heif")
		return ExportFormat::Heic;
	if (ext == "avif")
		return ExportFormat::Avif;
	if (ext == "webp")
		return ExportFormat::Webp;
	return ExportFormat::SameAsSource;
}

} // namespace clona::io
