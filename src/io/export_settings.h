#pragma once

namespace clona::io
{

/// Supported output image formats for Save As / Export.
enum class ExportFormat
{
	Jxl,
	Jpeg,
	Png,
	Heic,
	Avif,
	Webp,
};

/// Encoder and export options.
struct ExportSettings
{
	// Universal options
	bool stripExif = false; ///< Writes no EXIF, XMP or IPTC metadata, only the orientation.
	bool stripIcc = false;
	/// Encodes an image with a gain map in a format that cannot store one (see ImageFormat::storesGainMap)
	/// without it, instead of failing.
	bool dropGainMap = false;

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

} // namespace clona::io
