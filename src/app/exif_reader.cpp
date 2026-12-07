#include "exif_reader.h"

#include <QFileInfo>
#include <QLocale>

#include <cmath>
#include <string>

namespace clona
{

using namespace core;

namespace
{

QString fromUtf8(const std::string & text)
{
	return QString::fromStdString(text).trimmed();
}

QString formatNumber(double value)
{
	return QString::number(value, 'g', 3);
}

QString formatCamera(const exif_info & exif)
{
	const QString make = fromUtf8(exif.make);
	const QString model = fromUtf8(exif.model);
	if (!make.isEmpty() && !model.isEmpty() && !model.startsWith(make, Qt::CaseInsensitive))
		return make + QLatin1Char(' ') + model;
	return !model.isEmpty() ? model : make;
}

QString formatFocalLength(const exif_info & exif)
{
	if (!exif.focal_length)
		return exif.focal_length_35mm ? QStringLiteral("%1 mm eq.").arg(*exif.focal_length_35mm) : QString();
	const QString focal = QStringLiteral("%1 mm").arg(formatNumber(*exif.focal_length));
	if (exif.focal_length_35mm && *exif.focal_length_35mm != std::lround(*exif.focal_length))
		return QStringLiteral("%1 (%2 mm eq.)").arg(focal).arg(*exif.focal_length_35mm);
	return focal;
}

QString formatExposureTime(const exif_info & exif)
{
	if (!exif.exposure_time || *exif.exposure_time <= 0.0)
		return {};
	const double seconds = *exif.exposure_time;
	// Short exposures are fractions of a second, e.g. 1/250 s; 0.8 s is not one.
	const double reciprocal = 1.0 / seconds;
	if (seconds < 1.0 && std::abs(reciprocal - std::round(reciprocal)) < 0.01 * reciprocal)
		return QStringLiteral("1/%1 s").arg(std::lround(reciprocal));
	return QStringLiteral("%1 s").arg(formatNumber(seconds));
}

QString formatExposureBias(const exif_info & exif)
{
	if (!exif.exposure_bias)
		return {};
	if (std::abs(*exif.exposure_bias) < 0.05f)
		return QStringLiteral("0 EV");
	return QString::asprintf("%+.1f EV", *exif.exposure_bias);
}

} // namespace

ExifSummary summarizeImage(const QString & path, const image_document & doc)
{
	ExifSummary out;
	const QFileInfo fi(path);
	out.fileName = fi.fileName();
	out.fileSize = QLocale().formattedDataSize(fi.size());

	// As displayed, for the size of the file rather than of a reduced decoding.
	const image_size source = doc.source_size;
	image_geometry geometry = doc.geometry;
	scale_crop(geometry, doc.primary.width(), doc.primary.height(), source.width, source.height);
	const int w = geometry.display_width(source.width, source.height);
	const int h = geometry.display_height(source.width, source.height);
	if (w > 0 && h > 0)
	{
		const double mp = (static_cast<double>(w) * h) / 1'000'000.0;
		out.dimensions = QStringLiteral("%1 × %2 (%3 MP)").arg(w).arg(h).arg(mp, 0, 'f', 1);
	}
	out.colorSpace = QString::fromStdString(describe_color(doc.color));
	if (doc.gain_map)
		out.hdrGainMap = describeGainMap(doc.gain_map->params);

	const exif_info & exif = doc.metadata.exif();
	out.camera = formatCamera(exif);
	out.lens = fromUtf8(exif.lens);
	out.focalLength = formatFocalLength(exif);
	if (exif.f_number)
		out.aperture = QStringLiteral("F%1").arg(formatNumber(*exif.f_number));
	out.shutterSpeed = formatExposureTime(exif);
	if (exif.iso)
		out.iso = QString::number(*exif.iso);
	out.exposureBias = formatExposureBias(exif);
	out.dateTaken = fromUtf8(exif.captured);
	out.software = fromUtf8(exif.software);
	return out;
}

QString describeGainMap(const gain_map_params & params)
{
	return QStringLiteral("Ultra HDR (+%1 EV Gain Map)").arg(params.hdr_capacity_max, 0, 'f', 1);
}

} // namespace clona
