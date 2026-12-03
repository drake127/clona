#pragma once

#include "image_buffer.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace clona
{

/// ISO/IEC 21496-1 binary metadata serialization (shared by JXL `jhgm`, JPEG `APP2`, and AVIF/HEIC `tmap`).
[[nodiscard]] std::vector<uint8_t> serializeIso214961(const GainMapParams & params);

/// Serializes the minimal 4-byte ISO/IEC 21496-1 version header required in the primary JPEG's APP2 segment.
[[nodiscard]] std::vector<uint8_t> serializeIso214961VersionOnly();

/// Parses an ISO/IEC 21496-1 binary metadata blob into GainMapParams.
[[nodiscard]] std::optional<GainMapParams> parseIso214961(std::span<const uint8_t> data);

} // namespace clona
