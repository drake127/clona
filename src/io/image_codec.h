#pragma once

#include "codec_error.h"
#include "export_settings.h"
#include "image_buffer.h"
#include "thread_pool.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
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
/// Failures are FileError, DecoderError (a subclass of it per format) or EncoderError.
class ImageCodec
{
public:
	using DecodeCallback = std::move_only_function<void(core::Result<core::ImageDocument>)>;
	using EncodeCallback = std::move_only_function<void(core::Result<void>)>;

	/// Header-only probe for dimensions and Gain Map presence (JPEG Ultra HDR, JXL jhgm, AVIF tmap, HEIC aux).
	[[nodiscard]] static ImageProbeInfo probe(const std::filesystem::path & path);

	/// Decodes @p path on @p pool into an ImageDocument with its gain map, if it has one, and passes it to
	/// @p onDone on the worker.
	/// @param region  What to decode; std::nullopt decodes the whole image at its full resolution.
	[[nodiscard]] static core::Task decode(core::ThreadPool & pool, std::filesystem::path path,
	                                       std::optional<core::ImageRegion> region, DecodeCallback onDone,
	                                       int priority = 0);

	/// Encodes @p doc to @p dstPath on @p pool using the native encoder for @p format, and calls @p onDone on the
	/// worker. Preserves embedded ICC profiles, EXIF/XMP metadata, and (for JPEG, JXL, AVIF) ISO 21496-1 Gain Maps.
	/// Cancelling the task does not interrupt an encoding that has started.
	[[nodiscard]] static core::Task encode(core::ThreadPool & pool, std::filesystem::path dstPath,
	                                       std::shared_ptr<const core::ImageDocument> doc, ExportFormat format,
	                                       ExportSettings settings, EncodeMetadataOptions metaOpts,
	                                       EncodeCallback onDone, int priority = 0);

	/// Returns true when @p format preserves ISO 21496-1 Gain Maps natively (JPEG, JXL, AVIF).
	[[nodiscard]] static bool formatPreservesGainMap(ExportFormat format) noexcept;

	/// Returns true when Clona has a native encoder compiled in for @p format.
	[[nodiscard]] static bool isFormatWritable(ExportFormat format) noexcept;

	/// Formats supported by Clona's native decoders.
	[[nodiscard]] static std::span<const ReadableFormat> readableFormats() noexcept;
};

} // namespace clona::io
