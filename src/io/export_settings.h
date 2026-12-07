#pragma once

namespace clona::io
{

/// Supported output image formats for Save As / Export.
enum class export_format
{
	jxl,
	jpeg,
	png,
	heic,
	avif,
	webp,
};

/// Encoder and export options.
struct export_settings
{
	// Universal options
	bool strip_exif = false; ///< Writes no EXIF, XMP or IPTC metadata, only the orientation.
	bool strip_icc = false;
	/// Encodes an image with a gain map in a format that cannot store one (see image_format::stores_gain_map)
	/// without it, instead of failing.
	bool drop_gain_map = false;

	// JPEG XL
	int jxl_quality = 90; ///< 1..100 (100 = lossless or use jxl_lossless)
	int jxl_effort = 7;   ///< 1 (Lightning) .. 7 (Squirrel) .. 9 (Tortoise)
	bool jxl_lossless = false;

	// JPEG (compatibility)
	int jpeg_quality = 95; ///< 1..100
	bool jpeg_progressive = true;

	// HEIC
	int heic_quality = 90; ///< 1..100
	bool heic_lossless = false;

	// AVIF
	int avif_quality = 90; ///< 1..100
	bool avif_lossless = false;

	// WebP
	int webp_quality = 90; ///< 1..100
	bool webp_lossless = false;
};

} // namespace clona::io
