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
[[nodiscard]] std::string formatNumber(T value)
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
template <typename T> [[nodiscard]] std::optional<T> parseNumber(std::string_view s)
{
	T value{};
	const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
	if (ec != std::errc{} || ptr != s.data() + s.size())
		return std::nullopt;
	return value;
}

/// Thrown when an operation stops because its task was cancelled; its callback does not run, so nobody sees it.
class Stopped : public std::exception
{
};

inline void throwIfStopped(const std::stop_token & stop)
{
	if (stop.stop_requested())
		throw Stopped();
}

/// Prepared EXIF/IPTC/XMP metadata ready for embedding into any output format.
struct PreparedMetadata
{
	Exiv2::ExifData exif;
	Exiv2::IptcData iptc;
	Exiv2::XmpData xmp;
	bool valid = false;

	[[nodiscard]] std::vector<uint8_t> encodeExifBlob() const;
	[[nodiscard]] std::vector<uint8_t> encodeXmpBlob() const;
};

/// Abstract base class for native format codecs (JXL, JPEG, AVIF, HEIF, PNG, WebP, SVG).
/// Centralizes common file I/O, alpha stripping, ICC description, and Exiv2 metadata helpers.
class FormatCodec
{
public:
	virtual ~FormatCodec() = default;

	[[nodiscard]] virtual bool supportsEncode() const noexcept { return false; }
	[[nodiscard]] virtual bool preservesGainMap() const noexcept { return false; }

	[[nodiscard]] virtual ImageProbeInfo probe(std::span<const uint8_t> bytes,
	                                           const std::filesystem::path & path) const = 0;

	/// Decodes the image and its gain map, if it has one. Throws Stopped once @p stop is requested.
	/// A decoder may reduce the image towards @p region where its library does so faster than decoding it whole;
	/// ImageCodec fits the result into the region.
	[[nodiscard]] virtual core::ImageDocument decode(std::span<const uint8_t> bytes, const std::filesystem::path & path,
	                                                 const std::optional<core::ImageRegion> & region,
	                                                 std::stop_token stop) const = 0;

	virtual void encode(const std::filesystem::path & /*dstPath*/, const core::ImageDocument & /*doc*/,
	                    const ExportSettings & /*settings*/, const PreparedMetadata & /*meta*/) const
	{
		throw EncoderError("Encoding is not supported for this format.");
	}

	// --- Shared utilities for concrete codec implementations ---

	[[nodiscard]] static std::vector<uint8_t> readWholeFile(const std::filesystem::path & path);
	static void writeWholeFile(const std::filesystem::path & path, std::span<const uint8_t> data);

	/// The size of @p region in the orientation of stored pixels displayed with @p orientation.
	[[nodiscard]] static core::Size storedSize(const core::ImageRegion & region,
	                                           core::Orientation orientation) noexcept;

	/// Strips alpha from Rgba8 -> tight RGB8 buffer (3 bytes/px).
	[[nodiscard]] static std::vector<uint8_t> stripAlphaToRgb8(const core::ImageBuffer & rgba8);

	/// Strips alpha from 16-bit 4-channel (Rgba16 or Rgba16F) -> tight 3-channel buffer (6 bytes/px).
	[[nodiscard]] static std::vector<uint8_t> stripAlphaToRgb16(const core::ImageBuffer & rgba16);

	/// The color a file describes by CICP code points (ITU-T H.273) instead of an ICC profile. Code points Clona
	/// cannot display are recorded in @p ignored and shown as sRGB, as are unspecified ones (without a record).
	/// Records in @p doc.guesses when its HDR range has no known peak luminance: a PQ image without metadata, which
	/// libplacebo tone-maps as 10000 nits, or linear floating-point values, which are clipped to the display.
	static void recordUnknownHdrPeak(core::ImageDocument & doc);

	[[nodiscard]] static core::ParametricColor colorFromCicp(int primaries, int transfer,
	                                                         std::vector<std::string> & ignored);

	/// The EXIF, XMP and IPTC metadata of the file @p bytes, read with Exiv2. What cannot be read is recorded in
	/// @p ignored.
	[[nodiscard]] static core::ImageMetadata readMetadata(std::span<const uint8_t> bytes,
	                                                      std::vector<std::string> & ignored);

	/// Copies the source's metadata (unless stripped) and records @p orientation, which is always written
	/// when it is not Normal because the pixels are encoded as stored.
	[[nodiscard]] static PreparedMetadata prepareMetadata(const core::ImageMetadata & source, bool strip, int outW,
	                                                      int outH, core::Orientation orientation,
	                                                      bool stripGContainer);
	static void writeExiv2MetadataToFile(const std::filesystem::path & path, const PreparedMetadata & meta);

	/// Fast zero-Exiv2 EXIF Orientation (tag 0x0112) reader from JPEG APP1 segment.
	[[nodiscard]] static int readJpegExifOrientationFast(std::span<const uint8_t> bytes);
	/// EXIF Orientation (tag 0x0112) from TIFF-structured Exif data, optionally prefixed with "Exif\0\0"
	/// (as some writers do in a WebP EXIF chunk). Returns 1 when there is none or it is invalid.
	[[nodiscard]] static int readExifOrientation(std::span<const uint8_t> exif);

	[[nodiscard]] static std::optional<core::GainMapParams> parseHdrgmXmp(const Exiv2::XmpData & xmp);
	[[nodiscard]] static int64_t findGainMapLengthFromXmp(const Exiv2::XmpData & xmp);
};

// Concrete codec singletons
[[nodiscard]] const FormatCodec & jxlCodec();
[[nodiscard]] const FormatCodec & jpegCodec();
[[nodiscard]] const FormatCodec & avifCodec();
[[nodiscard]] const FormatCodec & heifCodec();
[[nodiscard]] const FormatCodec & pngCodec();
[[nodiscard]] const FormatCodec & webpCodec();
[[nodiscard]] const FormatCodec & svgCodec();

} // namespace clona::io::codecs
