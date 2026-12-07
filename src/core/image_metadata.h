#pragma once

#include "clona_error.h"
#include "image_geometry.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace clona::core
{

/// An unsigned fraction as EXIF stores it, e.g. an exposure time of 1/250 s.
struct Rational
{
	uint32_t numerator = 0;
	uint32_t denominator = 1;
	bool operator==(const Rational &) const = default;
};

/// What the EXIF data say about how a photo was taken. Where the standard has two tags for a value, the
/// one missing is derived from the other.
struct ExifInfo
{
	std::string make;
	std::string model;
	std::string lens;
	std::string software;
	std::string captured;                 ///< As written: "YYYY:MM:DD HH:MM:SS".
	std::optional<Rational> exposureTime; ///< Seconds.
	std::optional<float> fNumber;
	std::optional<float> focalLength;   ///< Millimetres.
	std::optional<int> focalLength35mm; ///< Millimetres, for 35 mm film.
	std::optional<uint32_t> iso;
	std::optional<float> exposureBias; ///< EV.
	/// How to present the stored pixels, for formats that keep it in EXIF (JPEG, PNG, WebP).
	std::optional<Orientation> orientation;
};

/// Metadata blocks that cannot be parsed.
class MetadataError : public ClonaError
{
public:
	explicit MetadataError(std::string message) : ClonaError(std::move(message)) {}
};

/// The EXIF, XMP and IPTC metadata of an image as blocks to write into another file, and what Clona reads
/// from them.
class ImageMetadata
{
public:
	ImageMetadata() = default;

	/// Takes TIFF-structured EXIF data, an XMP packet and IPTC datasets, each empty when there is none, and
	/// parses the EXIF data on the calling thread. Throws MetadataError when they cannot be parsed.
	ImageMetadata(std::vector<uint8_t> exif, std::string xmp, std::vector<uint8_t> iptc);

	[[nodiscard]] const ExifInfo & exif() const noexcept { return m_exif; }
	[[nodiscard]] std::span<const uint8_t> exifBytes() const noexcept { return m_exifBytes; }
	[[nodiscard]] std::string_view xmpPacket() const noexcept { return m_xmp; }
	[[nodiscard]] std::span<const uint8_t> iptcBytes() const noexcept { return m_iptc; }
	[[nodiscard]] bool empty() const noexcept { return m_exifBytes.empty() && m_xmp.empty() && m_iptc.empty(); }

private:
	std::vector<uint8_t> m_exifBytes;
	std::string m_xmp;
	std::vector<uint8_t> m_iptc;
	ExifInfo m_exif;
};

} // namespace clona::core
