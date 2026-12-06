#pragma once

#include "image_buffer.h"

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

/// Human-readable summary of a gain map (e.g. "Ultra HDR (+2.3 EV Gain Map)").
[[nodiscard]] QString describeGainMap(const core::GainMapParams & params);

} // namespace clona
