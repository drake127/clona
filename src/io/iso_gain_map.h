#pragma once

#include "image_buffer.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace clona::io
{

/// ISO/IEC 21496-1 binary metadata serialization (shared by JXL `jhgm`, JPEG `APP2`, and AVIF/HEIC `tmap`).
/// Fails if a parameter cannot be stored as a fraction (NaN, infinite, out of range or negative where unsigned).
[[nodiscard]] std::expected<std::vector<uint8_t>, std::string> serializeIso214961(const core::GainMapParams & params);

/// Serializes the minimal 4-byte ISO/IEC 21496-1 version header required in the primary JPEG's APP2 segment.
[[nodiscard]] std::vector<uint8_t> serializeIso214961VersionOnly();

/// Parses an ISO/IEC 21496-1 binary metadata blob into GainMapParams.
[[nodiscard]] std::optional<core::GainMapParams> parseIso214961(std::span<const uint8_t> data);

/// Builds a JPEG APP2 payload (including "urn:iso:std:iso:ts:21496:-1\0" prefix) for ISO 21496-1 metadata.
[[nodiscard]] std::vector<uint8_t> buildJpegIsoApp2Payload(std::span<const uint8_t> isoBlob);

/// Parses ISO/IEC 21496-1 metadata from an APP2 segment inside a JPEG byte stream (if present).
[[nodiscard]] std::optional<core::GainMapParams> parseJpegIsoApp2(std::span<const uint8_t> jpegBytes);

/// Parses a Multi-Picture Format (MPF) APP2 segment in a primary JPEG and returns a byte view of the
/// secondary image (Gain Map JPEG) appended after EOI, if present.
[[nodiscard]] std::optional<std::span<const uint8_t>> parseJpegMpfSecondary(std::span<const uint8_t> jpegBytes);

/// Inserts a JPEG APP2 segment (0xFF 0xE2 + 2-byte length + payload) right after SOI / APP0 / APP1 markers.
void injectJpegApp2Segment(std::vector<uint8_t> & jpegBytes, std::span<const uint8_t> payload);

/// Injects both the ISO 21496-1 version APP2 and a valid MPF APP2 directory into @p primaryJpeg
/// pointing to an appended secondary Gain Map JPEG of size @p gainMapSize bytes.
void injectJpegUltraHdrApp2(std::vector<uint8_t> & primaryJpeg, size_t gainMapSize);

/// Parsed views into a JPEG XL `jhgm` (Gain Map Bundle) box.
struct ParsedJhgmBox
{
	std::span<const uint8_t> isoMetadata;
	std::span<const uint8_t> gainMapCodestream;
};

/// Serializes ISO 21496-1 metadata + naked JXL gain map codestream into a standard `jhgm` box payload.
[[nodiscard]] std::vector<uint8_t> serializeJhgmBox(std::span<const uint8_t> isoMetadata,
                                                    std::span<const uint8_t> gainMapCodestream);

/// Parses a JPEG XL `jhgm` box payload into its ISO 21496-1 metadata and naked JXL codestream views.
[[nodiscard]] std::optional<ParsedJhgmBox> parseJhgmBox(std::span<const uint8_t> boxBytes);

} // namespace clona::io
