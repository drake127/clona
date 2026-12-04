#pragma once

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

	/// List of lowercase file extensions supported by Clona's native decoders.
	[[nodiscard]] static const QStringList & supportedReadExtensions();

	/// QFileDialog filter string for opening supported image files.
	[[nodiscard]] static QString openFileDialogFilter();
};

} // namespace clona
