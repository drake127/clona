#pragma once

#include "export_settings.h"
#include "image_buffer.h"

#include <QString>
#include <QStringList>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace clona
{

/// Fast header-only probe result (dimensions + Gain Map presence without decoding pixels).
struct ImageProbeInfo
{
	int width = 0;
	int height = 0;
	std::optional<GainMapParams> gainMap;
	std::string formatName;
};

/// Optional metadata source used when encoding an edited image so EXIF/XMP/IPTC are preserved
/// without disturbing format-specific Gain Map boxes (JXL `jhgm`, JPEG MPF, AVIF `tmap`).
struct EncodeMetadataOptions
{
	QString sourcePath; ///< Original file path to copy EXIF/IPTC/XMP from (empty = none).
	bool stripExif = false;
};

/// Universal native image codec registry (libjxl, libjpeg, libavif, libheif, libpng, libwebp + SVG).
/// Operates directly on ImageBuffer / ImageDocument with zero QImage round-tripping.
class ImageCodec
{
public:
	/// Header-only probe for dimensions and Gain Map presence (JPEG Ultra HDR, JXL jhgm, AVIF tmap, HEIC aux).
	[[nodiscard]] static std::expected<ImageProbeInfo, std::string> probe(const QString & path);

	/// Decodes @p path into an ImageDocument (applying EXIF orientation automatically).
	/// @param maxDimension   When > 0, requests fast codec-level or box downscaling for Browse thumbnails.
	/// @param decodeGainMap  When true, also decodes any embedded Gain Map (JPEG/JXL/AVIF/HEIC).
	[[nodiscard]] static std::expected<ImageDocument, std::string> decode(const QString & path, int maxDimension = 0,
	                                                                      bool decodeGainMap = false);

	/// Encodes @p doc to @p dstPath using the native encoder for @p format.
	/// Preserves embedded ICC profiles, EXIF/XMP metadata, and (for JPEG, JXL, AVIF) ISO 21496-1 Gain Maps.
	[[nodiscard]] static std::expected<void, std::string> encode(const QString & dstPath, const ImageDocument & doc,
	                                                             ExportFormat format, const ExportSettings & settings,
	                                                             const EncodeMetadataOptions & metaOpts = {});

	/// Returns true when @p format preserves ISO 21496-1 Gain Maps natively (JPEG, JXL, AVIF).
	[[nodiscard]] static bool formatPreservesGainMap(ExportFormat format) noexcept;

	/// Returns true when Clona has a native encoder compiled in for @p format.
	[[nodiscard]] static bool isFormatWritable(ExportFormat format) noexcept;

	/// List of lowercase file extensions supported by Clona's native decoders.
	[[nodiscard]] static const QStringList & supportedReadExtensions();

	/// QFileDialog filter string for opening supported image files.
	[[nodiscard]] static QString openFileDialogFilter();

	/// QFileDialog filter string for saving supported image files.
	[[nodiscard]] static QString saveFileDialogFilter();
};

} // namespace clona
