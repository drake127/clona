#pragma once

#include "../image_codec.h"

#include <exiv2/exiv2.hpp>

#include <array>
#include <charconv>
#include <concepts>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace clona::io::codecs
{

/// Formats a number for machine-readable metadata (e.g. XMP) independently of the C locale. Floats use the
/// shortest representation that round-trips, in fixed notation.
template <typename T>
    requires std::integral<T> || std::same_as<T, float>
[[nodiscard]] std::string format_number(T value)
{
	std::array<char, 64> buf{};
	std::to_chars_result r;
	if constexpr (std::same_as<T, float>)
		r = std::to_chars(buf.data(), buf.data() + buf.size(), value, std::chars_format::fixed);
	else
		r = std::to_chars(buf.data(), buf.data() + buf.size(), value);
	return {buf.data(), r.ptr};
}

/// Parses a whole string as a number independently of the C locale; trailing characters are an error.
template <typename T> [[nodiscard]] std::optional<T> parse_number(std::string_view s)
{
	T value{};
	const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
	if (ec != std::errc{} || ptr != s.data() + s.size())
		return std::nullopt;
	return value;
}

/// Thrown when an operation stops because its task was cancelled; its callback does not run, so nobody sees it.
class stopped : public std::exception
{
};

inline void throw_if_stopped(const std::stop_token & stop)
{
	if (stop.stop_requested())
		throw stopped();
}

/// Prepared EXIF/IPTC/XMP metadata ready for embedding into any output format.
struct prepared_metadata
{
	Exiv2::ExifData exif;
	Exiv2::IptcData iptc;
	Exiv2::XmpData xmp;
	bool valid = false;

	[[nodiscard]] std::vector<uint8_t> encode_exif_blob() const;
	[[nodiscard]] std::vector<uint8_t> encode_xmp_blob() const;
};

/// Abstract base class for native format codecs (JXL, JPEG, AVIF, HEIF, PNG, WebP, SVG).
/// Centralizes common file I/O, alpha stripping, ICC description, and Exiv2 metadata helpers.
class format_codec
{
public:
	virtual ~format_codec() = default;

	/// Decodes the image and its gain map, if it has one. Throws Stopped once @p stop is requested.
	/// A decoder may reduce the image towards @p region where its library does so faster than decoding it whole;
	/// decode() fits the result into the region.
	/// @p metadata of the file is read before, for the formats that keep the orientation in EXIF.
	[[nodiscard]] virtual core::image_document decode(std::span<const uint8_t> bytes,
	                                                  const core::image_metadata & metadata,
	                                                  const std::optional<core::image_region> & region,
	                                                  std::stop_token stop) const = 0;

	virtual void encode(const std::filesystem::path & /*dstPath*/, const core::image_document & /*doc*/,
	                    const export_settings & /*settings*/, const prepared_metadata & /*meta*/) const
	{
		throw encode_error("Encoding is not supported for this format.");
	}

	// --- Shared utilities for concrete codec implementations ---

	[[nodiscard]] static std::vector<uint8_t> read_whole_file(const std::filesystem::path & path);
	static void write_whole_file(const std::filesystem::path & path, std::span<const uint8_t> data);

	/// The size of @p region in the orientation of stored pixels displayed with @p orientation.
	[[nodiscard]] static core::image_size stored_size(const core::image_region & region,
	                                                  core::orientation orientation) noexcept;

	/// Strips alpha from Rgba8 -> tight RGB8 buffer (3 bytes/px).
	[[nodiscard]] static std::vector<uint8_t> strip_alpha_to_rgb8(const core::image_buffer & rgba8);

	/// Strips alpha from 16-bit 4-channel (Rgba16 or Rgba16F) -> tight 3-channel buffer (6 bytes/px).
	[[nodiscard]] static std::vector<uint8_t> strip_alpha_to_rgb16(const core::image_buffer & rgba16);

	/// The color a file describes by CICP code points (ITU-T H.273) instead of an ICC profile. Code points Clona
	/// cannot display are recorded in @p ignored and shown as sRGB, as are unspecified ones (without a record).
	/// Records in @p doc.guesses when its HDR range has no known peak luminance: a PQ image without metadata, which
	/// libplacebo tone-maps as 10000 nits, or linear floating-point values, which are clipped to the display.
	static void record_unknown_hdr_peak(core::image_document & doc);

	[[nodiscard]] static core::parametric_color color_from_cicp(int primaries, int transfer,
	                                                            std::vector<std::string> & ignored);

	/// The EXIF, XMP and IPTC metadata of the file @p bytes, read with Exiv2. What cannot be read is recorded in
	/// @p ignored.
	[[nodiscard]] static core::image_metadata read_metadata(std::span<const uint8_t> bytes,
	                                                        std::vector<std::string> & ignored);

	/// Copies the source's metadata (unless stripped) and records @p orientation, which is always written
	/// when it is not Normal because the pixels are encoded as stored.
	[[nodiscard]] static prepared_metadata prepare_metadata(const core::image_metadata & source, bool strip, int out_w,
	                                                        int out_h, core::orientation orientation,
	                                                        bool strip_g_container);
	static void write_exiv2_metadata_to_file(const std::filesystem::path & path, const prepared_metadata & meta);
	/// Sets @p xmp as the XMP of @p image, throwing when Exiv2 cannot encode it.
	static void set_xmp(Exiv2::Image & image, const Exiv2::XmpData & xmp);

	[[nodiscard]] static std::optional<core::gain_map_params> parse_hdrgm_xmp(const Exiv2::XmpData & xmp);
	[[nodiscard]] static int64_t find_gain_map_length_from_xmp(const Exiv2::XmpData & xmp);
};

// Concrete codec singletons
[[nodiscard]] const format_codec & jxl_codec();
[[nodiscard]] const format_codec & jpeg_codec();
[[nodiscard]] const format_codec & avif_codec();
[[nodiscard]] const format_codec & heif_codec();
[[nodiscard]] const format_codec & png_codec();
[[nodiscard]] const format_codec & webp_codec();
[[nodiscard]] const format_codec & svg_codec();

} // namespace clona::io::codecs
