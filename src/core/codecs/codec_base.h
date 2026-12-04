#pragma once

#include "../image_codec.h"

#include <exiv2/exiv2.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace clona::codecs
{

/// Abstract base class for native format codecs (JXL, JPEG, AVIF, HEIF, PNG, WebP, SVG).
/// Centralizes common file I/O, ICC description, and Exiv2 metadata helpers.
class FormatCodec
{
public:
	virtual ~FormatCodec() = default;

	[[nodiscard]] virtual std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                                       const QString & path) const = 0;

	[[nodiscard]] virtual std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes,
	                                                                       const QString & path, int maxDimension,
	                                                                       bool decodeGainMap) const = 0;

	// --- Shared utilities for concrete codec implementations ---

	[[nodiscard]] static std::expected<std::vector<uint8_t>, std::string> readWholeFile(const QString & path);

	static void populateColorDescription(ColorInfo & color);

	/// Fast zero-Exiv2 EXIF Orientation (tag 0x0112) reader from JPEG APP1 segment.
	[[nodiscard]] static int readJpegExifOrientationFast(std::span<const uint8_t> bytes);

	[[nodiscard]] static std::optional<GainMapParams> parseHdrgmXmp(const Exiv2::XmpData & xmp);
	[[nodiscard]] static int64_t findGainMapLengthFromXmp(const Exiv2::XmpData & xmp);
};

// Concrete codec singletons
[[nodiscard]] const FormatCodec & jpegCodec();
[[nodiscard]] const FormatCodec & pngCodec();
[[nodiscard]] const FormatCodec & webpCodec();
[[nodiscard]] const FormatCodec & svgCodec();

} // namespace clona::codecs
