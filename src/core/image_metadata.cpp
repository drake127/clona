#include "image_metadata.h"

#include <exiv2/exiv2.hpp>

#include <cmath>
#include <format>

namespace clona::core
{

namespace
{

const Exiv2::Exifdatum * find(const Exiv2::ExifData & exif, const char * key)
{
	const auto it = exif.findKey(Exiv2::ExifKey(key));
	return (it != exif.end() && it->count() > 0) ? &*it : nullptr;
}

std::string text(const Exiv2::ExifData & exif, const char * key)
{
	const Exiv2::Exifdatum * datum = find(exif, key);
	if (!datum)
		return {};
	std::string value = datum->toString();
	// ASCII tags are padded with NULs or spaces.
	const auto end = value.find_last_not_of(std::string_view(" \0", 2));
	value.erase(end == std::string::npos ? 0 : end + 1);
	return value;
}

std::optional<double> number(const Exiv2::ExifData & exif, const char * key)
{
	const Exiv2::Exifdatum * datum = find(exif, key);
	if (!datum)
		return std::nullopt;
	const Exiv2::Rational r = datum->toRational();
	if (datum->typeId() == Exiv2::unsignedRational || datum->typeId() == Exiv2::signedRational)
	{
		if (r.second == 0)
			return std::nullopt;
		return static_cast<double>(r.first) / r.second;
	}
	return static_cast<double>(datum->toInt64());
}

exif_info parse(const Exiv2::ExifData & exif)
{
	exif_info info;
	info.make = text(exif, "Exif.Image.Make");
	info.model = text(exif, "Exif.Image.Model");
	info.software = text(exif, "Exif.Image.Software");
	info.lens = text(exif, "Exif.Photo.LensModel");
	if (info.lens.empty())
	{
		if (const Exiv2::Exifdatum * spec = find(exif, "Exif.Photo.LensSpecification"))
			info.lens = spec->print(&exif);
	}
	info.captured = text(exif, "Exif.Photo.DateTimeOriginal");
	if (info.captured.empty())
		info.captured = text(exif, "Exif.Image.DateTime");

	if (const std::optional<double> seconds = number(exif, "Exif.Photo.ExposureTime"); seconds && *seconds > 0.0)
		info.exposure_time = *seconds;
	else if (const std::optional<double> apex = number(exif, "Exif.Photo.ShutterSpeedValue"))
		info.exposure_time = std::exp2(-*apex);

	if (const std::optional<double> f = number(exif, "Exif.Photo.FNumber"); f && *f > 0.0)
		info.f_number = static_cast<float>(*f);
	else if (const std::optional<double> apex = number(exif, "Exif.Photo.ApertureValue"))
		info.f_number = static_cast<float>(std::exp2(*apex / 2.0));

	if (const std::optional<double> mm = number(exif, "Exif.Photo.FocalLength"); mm && *mm > 0.0)
		info.focal_length = static_cast<float>(*mm);
	if (const std::optional<double> mm = number(exif, "Exif.Photo.FocalLengthIn35mmFilm"); mm && *mm > 0.0)
		info.focal_length_35mm = static_cast<int>(*mm);
	if (const std::optional<double> iso = number(exif, "Exif.Photo.ISOSpeedRatings"); iso && *iso > 0.0)
		info.iso = static_cast<uint32_t>(*iso);
	if (const std::optional<double> ev = number(exif, "Exif.Photo.ExposureBiasValue"))
		info.exposure_bias = static_cast<float>(*ev);
	if (const Exiv2::Exifdatum * datum = find(exif, "Exif.Image.Orientation"))
		info.orientation = orientation_from_exif(static_cast<int>(datum->toInt64()));
	return info;
}

} // namespace

image_metadata::image_metadata(std::vector<uint8_t> exif, std::string xmp, std::vector<uint8_t> iptc)
    : exif_bytes_(std::move(exif)), xmp_(std::move(xmp)), iptc_(std::move(iptc))
{
	if (exif_bytes_.empty())
		return;
	try
	{
		Exiv2::ExifData data;
		if (Exiv2::ExifParser::decode(data, exif_bytes_.data(), exif_bytes_.size()) == Exiv2::invalidByteOrder)
			throw metadata_error("The EXIF data have no TIFF header.");
		exif_ = parse(data);
	}
	catch (const Exiv2::Error & e)
	{
		throw metadata_error(std::format("Exiv2 cannot parse the EXIF data: {}", e.what()));
	}
}

} // namespace clona::core
