#pragma once

#include <QString>

namespace clona
{

/// Structured EXIF + file metadata summary extracted asynchronously via exiv2.
struct ExifSummary
{
	QString fileName;
	QString fileSize;
	QString dimensions;
	QString colorSpace;
	QString hdrGainMap;
	QString camera;
	QString lens;
	QString focalLength;
	QString aperture;
	QString shutterSpeed;
	QString iso;
	QString exposureBias;
	QString dateTaken;
	QString software;
};

/// Thread-safe, exception-safe EXIF + basic image metadata reader (isolates <exiv2/exiv2.hpp>).
[[nodiscard]] ExifSummary readExifMetadata(const QString & path);

} // namespace clona
