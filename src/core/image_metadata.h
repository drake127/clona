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

/// What the EXIF data say about how a photo was taken. Where the standard has two tags for a value, the
/// one missing is derived from the other.
struct exif_info
{
	std::string make;
	std::string model;
	std::string lens;
	std::string software;
	std::string captured;                ///< As written: "YYYY:MM:DD HH:MM:SS".
	std::optional<double> exposure_time; ///< Seconds.
	std::optional<float> f_number;
	std::optional<float> focal_length;    ///< Millimetres.
	std::optional<int> focal_length_35mm; ///< Millimetres, for 35 mm film.
	std::optional<uint32_t> iso;
	std::optional<float> exposure_bias; ///< EV.
	/// How to present the stored pixels, for formats that keep it in EXIF (JPEG, PNG, WebP).
	std::optional<core::orientation> orientation;
};

/// Metadata blocks that cannot be parsed.
class metadata_error : public clona_error
{
public:
	explicit metadata_error(std::string message) : clona_error(std::move(message)) {}
};

/// The EXIF, XMP and IPTC metadata of an image as blocks to write into another file, and what Clona reads
/// from them.
class image_metadata
{
public:
	image_metadata() = default;

	/// Takes TIFF-structured EXIF data, an XMP packet and IPTC datasets, each empty when there is none, and
	/// parses the EXIF data on the calling thread. Throws metadata_error when they cannot be parsed.
	image_metadata(std::vector<uint8_t> exif, std::string xmp, std::vector<uint8_t> iptc);

	[[nodiscard]] const exif_info & exif() const noexcept { return exif_; }
	[[nodiscard]] std::span<const uint8_t> exif_bytes() const noexcept { return exif_bytes_; }
	[[nodiscard]] std::string_view xmp_packet() const noexcept { return xmp_; }
	[[nodiscard]] std::span<const uint8_t> iptc_bytes() const noexcept { return iptc_; }
	[[nodiscard]] bool empty() const noexcept { return exif_bytes_.empty() && xmp_.empty() && iptc_.empty(); }

private:
	std::vector<uint8_t> exif_bytes_;
	std::string xmp_;
	std::vector<uint8_t> iptc_;
	exif_info exif_;
};

} // namespace clona::core
