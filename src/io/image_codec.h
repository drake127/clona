#pragma once

#include "export_settings.h"
#include "image_buffer.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace clona::io
{

/// Fast header-only probe result (dimensions + Gain Map presence without decoding pixels).
struct ImageProbeInfo
{
	int width = 0;
	int height = 0;
	std::optional<core::GainMapParams> gainMap;
	std::string formatName;
};

/// Optional metadata source used when encoding an edited image so EXIF/XMP/IPTC are preserved
/// without disturbing format-specific Gain Map boxes (JXL `jhgm`, JPEG MPF, AVIF `tmap`).
struct EncodeMetadataOptions
{
	std::filesystem::path sourcePath; ///< Original file path to copy EXIF/IPTC/XMP from (empty = none).
	bool stripExif = false;
};

/// A format Clona can read, for file dialogs and directory listings.
struct ReadableFormat
{
	std::string_view name;                        ///< e.g. "JPEG XL"
	std::span<const std::string_view> extensions; ///< Lowercase, without the dot.
};

/// Universal native image codec registry (libjxl, libjpeg, libavif, libheif, libpng, libwebp + SVG).
/// Operates directly on ImageBuffer / ImageDocument with zero QImage round-tripping.
class ImageCodec
{
public:
	/// Header-only probe for dimensions and Gain Map presence (JPEG Ultra HDR, JXL jhgm, AVIF tmap, HEIC aux).
	[[nodiscard]] static std::expected<ImageProbeInfo, std::string> probe(const std::filesystem::path & path);

	/// Decodes @p path into an ImageDocument (applying EXIF orientation automatically).
	/// @param maxDimension   When > 0, requests fast codec-level or box downscaling for Browse thumbnails.
	/// @param decodeGainMap  When true, also decodes any embedded Gain Map (JPEG/JXL/AVIF/HEIC).
	[[nodiscard]] static std::expected<core::ImageDocument, std::string>
	decode(const std::filesystem::path & path, int maxDimension = 0, bool decodeGainMap = false);

	/// Encodes @p doc to @p dstPath using the native encoder for @p format.
	/// Preserves embedded ICC profiles, EXIF/XMP metadata, and (for JPEG, JXL, AVIF) ISO 21496-1 Gain Maps.
	[[nodiscard]] static std::expected<void, std::string> encode(const std::filesystem::path & dstPath,
	                                                             const core::ImageDocument & doc, ExportFormat format,
	                                                             const ExportSettings & settings,
	                                                             const EncodeMetadataOptions & metaOpts = {});

	/// Returns true when @p format preserves ISO 21496-1 Gain Maps natively (JPEG, JXL, AVIF).
	[[nodiscard]] static bool formatPreservesGainMap(ExportFormat format) noexcept;

	/// Returns true when Clona has a native encoder compiled in for @p format.
	[[nodiscard]] static bool isFormatWritable(ExportFormat format) noexcept;

	/// Formats supported by Clona's native decoders.
	[[nodiscard]] static std::span<const ReadableFormat> readableFormats() noexcept;
};

} // namespace clona::io
