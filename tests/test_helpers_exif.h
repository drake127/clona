#pragma once

#include <exiv2/exiv2.hpp>

#include <cstdint>
#include <vector>

namespace clona::test_helpers
{

/// EXIF data of a photo, with @p apex giving aperture and exposure time only as APEX values.
[[nodiscard]] inline std::vector<uint8_t> build_exif(bool apex)
{
	Exiv2::ExifData exif;
	exif["Exif.Image.Make"] = "Clona";
	exif["Exif.Image.Model"] = "Test Camera";
	exif["Exif.Image.Software"] = "Clona Tests";
	exif["Exif.Photo.LensModel"] = "50mm F1.8";
	exif["Exif.Photo.DateTimeOriginal"] = "2026:12:07 10:20:30";
	if (apex)
	{
		exif["Exif.Photo.ApertureValue"] = Exiv2::URational(3, 1);    // f/2.83
		exif["Exif.Photo.ShutterSpeedValue"] = Exiv2::Rational(8, 1); // 1/256 s
	}
	else
	{
		exif["Exif.Photo.FNumber"] = Exiv2::URational(28, 10);
		exif["Exif.Photo.ExposureTime"] = Exiv2::URational(1, 250);
	}
	exif["Exif.Photo.FocalLength"] = Exiv2::URational(50, 1);
	exif["Exif.Photo.FocalLengthIn35mmFilm"] = uint16_t{75};
	exif["Exif.Photo.ISOSpeedRatings"] = uint16_t{400};
	exif["Exif.Photo.ExposureBiasValue"] = Exiv2::Rational(-1, 3);
	Exiv2::Blob blob;
	Exiv2::ExifParser::encode(blob, Exiv2::littleEndian, exif);
	return blob;
}

} // namespace clona::test_helpers
