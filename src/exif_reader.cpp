#include "exif_reader.h"
#include "ultrahdr_parser.h"

#include <QColorSpace>
#include <QFileInfo>
#include <QImageReader>
#include <QLocale>

#include <exiv2/exiv2.hpp>

#include <string>

namespace clona
{

namespace
{

QString findExifKey(const Exiv2::ExifData & exif, const char * key)
{
	if (auto it = exif.findKey(Exiv2::ExifKey(key)); it != exif.end())
	{
		return QString::fromStdString(it->print(&exif)).trimmed();
	}
	return {};
}

QString firstNonEmpty(const Exiv2::ExifData & exif, std::initializer_list<const char *> keys)
{
	for (const char * k : keys)
	{
		if (QString val = findExifKey(exif, k); !val.isEmpty()) return val;
	}
	return {};
}

} // namespace

ExifSummary readExifMetadata(const QString & path)
{
	ExifSummary out;
	if (path.isEmpty()) return out;

	const QFileInfo fi(path);
	out.fileName = fi.fileName();
	out.fileSize = QLocale().formattedDataSize(fi.size());

	// Fast header-only size check via QImageReader (does not decode pixel data).
	QImageReader reader(path);
	reader.setAutoTransform(true);
	if (const QSize sz = reader.size(); sz.isValid())
	{
		const double mp = (static_cast<double>(sz.width()) * sz.height()) / 1'000'000.0;
		out.dimensions = QStringLiteral("%1 × %2 (%3 MP)").arg(sz.width()).arg(sz.height()).arg(mp, 0, 'f', 1);
	}

	try
	{
		auto img = Exiv2::ImageFactory::open(path.toStdString());
		if (img)
		{
			img->readMetadata();
			if (out.dimensions.isEmpty() && img->pixelWidth() > 0 && img->pixelHeight() > 0)
			{
				const double mp = (static_cast<double>(img->pixelWidth()) * img->pixelHeight()) / 1'000'000.0;
				out.dimensions =
				    QStringLiteral("%1 × %2 (%3 MP)").arg(img->pixelWidth()).arg(img->pixelHeight()).arg(mp, 0, 'f', 1);
			}

			if (img->iccProfileDefined())
			{
				const auto & icc = img->iccProfile();
				const QColorSpace cs = QColorSpace::fromIccProfile(
				    QByteArray(reinterpret_cast<const char *>(icc.c_data()), static_cast<qsizetype>(icc.size())));
				if (cs.isValid() && !cs.description().isEmpty())
				{
					out.colorSpace = cs.description();
				}
			}

			const Exiv2::ExifData & exif = img->exifData();
			if (!exif.empty())
			{
				const QString make = findExifKey(exif, "Exif.Image.Make");
				const QString model = findExifKey(exif, "Exif.Image.Model");
				if (!make.isEmpty() && !model.isEmpty() && !model.startsWith(make, Qt::CaseInsensitive))
				{
					out.camera = make + QLatin1Char(' ') + model;
				}
				else
				{
					out.camera = !model.isEmpty() ? model : make;
				}

				out.lens = firstNonEmpty(exif, {"Exif.Photo.LensModel", "Exif.Photo.LensSpecification"});
				out.focalLength = firstNonEmpty(exif, {"Exif.Photo.FocalLengthIn35mmFilm", "Exif.Photo.FocalLength"});
				if (const QString fl = findExifKey(exif, "Exif.Photo.FocalLength");
				    !fl.isEmpty() && !out.focalLength.isEmpty() && fl != out.focalLength)
				{
					out.focalLength = QStringLiteral("%1 (%2 eq.)").arg(fl, out.focalLength);
				}

				out.aperture = firstNonEmpty(exif, {"Exif.Photo.FNumber", "Exif.Photo.ApertureValue"});
				out.shutterSpeed = firstNonEmpty(exif, {"Exif.Photo.ExposureTime", "Exif.Photo.ShutterSpeedValue"});
				out.iso = firstNonEmpty(exif, {"Exif.Photo.ISOSpeedRatings", "Exif.Photo.PhotographicSensitivity"});
				out.exposureBias = findExifKey(exif, "Exif.Photo.ExposureBiasValue");
				out.dateTaken = firstNonEmpty(exif, {"Exif.Photo.DateTimeOriginal", "Exif.Image.DateTime"});
				out.software = findExifKey(exif, "Exif.Image.Software");

				if (out.colorSpace.isEmpty())
				{
					out.colorSpace = findExifKey(exif, "Exif.Photo.ColorSpace");
				}
			}
		}
	}
	catch (const Exiv2::Error &)
	{
		// Unsupported or corrupted metadata container — keep basic QFileInfo/QImageReader fields.
	}

	if (out.colorSpace.isEmpty())
	{
		out.colorSpace = QStringLiteral("sRGB (assumed)");
	}
	if (auto gm = UltraHdrParser::probe(path))
	{
		out.hdrGainMap = gm->description();
	}
	return out;
}

} // namespace clona
