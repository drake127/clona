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
[[nodiscard]] std::expected<std::vector<uint8_t>, std::string>
serialize_iso214961(const core::gain_map_params & params);

/// Parses an ISO/IEC 21496-1 binary metadata blob into gain_map_params.
[[nodiscard]] std::optional<core::gain_map_params> parse_iso214961(std::span<const uint8_t> data);

/// Builds a JPEG APP2 payload (including "urn:iso:std:iso:ts:21496:-1\0" prefix) for ISO 21496-1 metadata.
[[nodiscard]] std::vector<uint8_t> build_jpeg_iso_app2_payload(std::span<const uint8_t> iso_blob);

/// Parses ISO/IEC 21496-1 metadata from an APP2 segment inside a JPEG byte stream (if present).
[[nodiscard]] std::optional<core::gain_map_params> parse_jpeg_iso_app2(std::span<const uint8_t> jpeg_bytes);

/// Parses a Multi-Picture Format (MPF) APP2 segment in a primary JPEG and returns a byte view of the
/// secondary image (Gain Map JPEG) appended after EOI, if present.
[[nodiscard]] std::optional<std::span<const uint8_t>> parse_jpeg_mpf_secondary(std::span<const uint8_t> jpeg_bytes);

/// Inserts a JPEG APP2 segment (0xFF 0xE2 + 2-byte length + payload) right after SOI / APP0 / APP1 markers.
void inject_jpeg_app2_segment(std::vector<uint8_t> & jpeg_bytes, std::span<const uint8_t> payload);

/// Injects both the ISO 21496-1 version APP2 and a valid MPF APP2 directory into @p primary_jpeg
/// pointing to an appended secondary Gain Map JPEG of size @p gain_map_size bytes.
void inject_jpeg_ultra_hdr_app2(std::vector<uint8_t> & primary_jpeg, size_t gain_map_size);

/// Parsed views into a JPEG XL `jhgm` (Gain Map Bundle) box.
struct parsed_jhgm_box
{
	std::span<const uint8_t> iso_metadata;
	std::span<const uint8_t> gain_map_codestream;
};

/// Serializes ISO 21496-1 metadata + naked JXL gain map codestream into a standard `jhgm` box payload.
[[nodiscard]] std::vector<uint8_t> serialize_jhgm_box(std::span<const uint8_t> iso_metadata,
                                                      std::span<const uint8_t> gain_map_codestream);

/// Parses a JPEG XL `jhgm` box payload into its ISO 21496-1 metadata and naked JXL codestream views.
[[nodiscard]] std::optional<parsed_jhgm_box> parse_jhgm_box(std::span<const uint8_t> box_bytes);

} // namespace clona::io
