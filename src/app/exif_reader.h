#pragma once

#include "image_buffer.h"

#include <QString>

namespace clona
{

/// File and EXIF details of an image, formatted for the EXIF panel.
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

/// Summarizes the decoded @p doc of the file @p path. Reads the size of the file, so call it off the GUI thread.
[[nodiscard]] ExifSummary summarizeImage(const QString & path, const core::image_document & doc);

/// Human-readable summary of a gain map (e.g. "Ultra HDR (+2.3 EV Gain Map)").
[[nodiscard]] QString describeGainMap(const core::gain_map_params & params);

} // namespace clona
