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

QString formatCamera(const ExifInfo & exif)
{
	const QString make = fromUtf8(exif.make);
	const QString model = fromUtf8(exif.model);
	if (!make.isEmpty() && !model.isEmpty() && !model.startsWith(make, Qt::CaseInsensitive))
		return make + QLatin1Char(' ') + model;
	return !model.isEmpty() ? model : make;
}

QString formatFocalLength(const ExifInfo & exif)
{
	if (!exif.focalLength)
		return exif.focalLength35mm ? QStringLiteral("%1 mm eq.").arg(*exif.focalLength35mm) : QString();
	const QString focal = QStringLiteral("%1 mm").arg(formatNumber(*exif.focalLength));
	if (exif.focalLength35mm && *exif.focalLength35mm != std::lround(*exif.focalLength))
		return QStringLiteral("%1 (%2 mm eq.)").arg(focal).arg(*exif.focalLength35mm);
	return focal;
}

QString formatExposureTime(const ExifInfo & exif)
{
	if (!exif.exposureTime || *exif.exposureTime <= 0.0)
		return {};
	const double seconds = *exif.exposureTime;
	// Short exposures are fractions of a second, e.g. 1/250 s; 0.8 s is not one.
	const double reciprocal = 1.0 / seconds;
	if (seconds < 1.0 && std::abs(reciprocal - std::round(reciprocal)) < 0.01 * reciprocal)
		return QStringLiteral("1/%1 s").arg(std::lround(reciprocal));
	return QStringLiteral("%1 s").arg(formatNumber(seconds));
}

QString formatExposureBias(const ExifInfo & exif)
{
	if (!exif.exposureBias)
		return {};
	if (std::abs(*exif.exposureBias) < 0.05f)
		return QStringLiteral("0 EV");
	return QString::asprintf("%+.1f EV", *exif.exposureBias);
}

} // namespace

ExifSummary summarizeImage(const QString & path, const ImageDocument & doc)
{
	ExifSummary out;
	const QFileInfo fi(path);
	out.fileName = fi.fileName();
	out.fileSize = QLocale().formattedDataSize(fi.size());

	// As displayed, for the size of the file rather than of a reduced decoding.
	const Size source = doc.sourceSize;
	ImageGeometry geometry = doc.geometry;
	scaleCrop(geometry, doc.primary.width(), doc.primary.height(), source.width, source.height);
	const int w = geometry.displayWidth(source.width, source.height);
	const int h = geometry.displayHeight(source.width, source.height);
	if (w > 0 && h > 0)
	{
		const double mp = (static_cast<double>(w) * h) / 1'000'000.0;
		out.dimensions = QStringLiteral("%1 × %2 (%3 MP)").arg(w).arg(h).arg(mp, 0, 'f', 1);
	}
	out.colorSpace = QString::fromStdString(describeColor(doc.color));
	if (doc.gainMap)
		out.hdrGainMap = describeGainMap(doc.gainMap->params);

	const ExifInfo & exif = doc.metadata.exif();
	out.camera = formatCamera(exif);
	out.lens = fromUtf8(exif.lens);
	out.focalLength = formatFocalLength(exif);
	if (exif.fNumber)
		out.aperture = QStringLiteral("F%1").arg(formatNumber(*exif.fNumber));
	out.shutterSpeed = formatExposureTime(exif);
	if (exif.iso)
		out.iso = QString::number(*exif.iso);
	out.exposureBias = formatExposureBias(exif);
	out.dateTaken = fromUtf8(exif.captured);
	out.software = fromUtf8(exif.software);
	return out;
}

QString describeGainMap(const GainMapParams & params)
{
	return QStringLiteral("Ultra HDR (+%1 EV Gain Map)").arg(params.hdrCapacityMax, 0, 'f', 1);
}

} // namespace clona
