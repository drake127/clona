#include "exif_reader.h"
#include "image_loader.h"

#include <QtTest/QtTest>

using namespace clona;

/// Application code that needs no window: texts for the user.
class TestApp : public QObject
{
	Q_OBJECT

private slots:
	void testDescribeGainMap()
	{
		GainMapParams params;
		params.hdrCapacityMax = 2.34f;
		QCOMPARE(describeGainMap(params), QStringLiteral("Ultra HDR (+2.3 EV Gain Map)"));
	}

	void testImageFileDialogFilter()
	{
		QCOMPARE(imageFileDialogFilter(),
		         QStringLiteral("Images (*.jxl *.jpg *.jpeg *.avif *.heic *.heif *.hif *.png *.webp *.svg *.svgz);;"
		                        "JPEG XL (*.jxl);;JPEG (*.jpg *.jpeg);;AVIF (*.avif);;HEIC (*.heic *.heif *.hif);;"
		                        "PNG (*.png);;WebP (*.webp);;SVG (*.svg *.svgz);;All Files (*)"));
	}
};

QTEST_GUILESS_MAIN(TestApp)
#include "test_app.moc"
