#include "exif_reader.h"
#include "image_loader.h"
#include "test_helpers_exif.h"
#include "view_layout.h"

#include <QTemporaryFile>
#include <QtTest/QtTest>

using namespace clona;
using namespace clona::core;

/// Application code that needs no window: texts for the user and the layout of the canvas.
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

	/// The panel describes the file as displayed, also for a reduced decoding, and its photo from the EXIF data.
	void testSummarizeImage()
	{
		QTemporaryFile file;
		QVERIFY(file.open());
		QCOMPARE(file.write(QByteArray(2048, 'x')), qint64{2048});
		file.close();

		ImageDocument doc;
		doc.primary.allocate(8, 4, PixelFormat::Rgba8, false); // a quarter of the file
		doc.sourceSize = Size{32, 16};
		doc.geometry.orientation = Orientation::Rotate90;
		doc.geometry.crop = PixelRect{0, 0, 6, 4};
		doc.metadata = ImageMetadata(test_helpers::buildExif(false), {}, {});
		GainMapParams params;
		params.hdrCapacityMax = 2.3f;
		doc.gainMap = GainMapData{params, {}, {}};

		const ExifSummary s = summarizeImage(file.fileName(), doc);
		QCOMPARE(s.fileName, QFileInfo(file.fileName()).fileName());
		QCOMPARE(s.fileSize, QLocale().formattedDataSize(2048));
		QCOMPARE(s.dimensions, QStringLiteral("16 × 24 (0.0 MP)"));
		QCOMPARE(s.colorSpace, QString::fromStdString(describeColor(doc.color)));
		QCOMPARE(s.hdrGainMap, QStringLiteral("Ultra HDR (+2.3 EV Gain Map)"));
		QCOMPARE(s.camera, QStringLiteral("Clona Test Camera"));
		QCOMPARE(s.lens, QStringLiteral("50mm F1.8"));
		QCOMPARE(s.focalLength, QStringLiteral("50 mm (75 mm eq.)"));
		QCOMPARE(s.aperture, QStringLiteral("F2.8"));
		QCOMPARE(s.shutterSpeed, QStringLiteral("1/250 s"));
		QCOMPARE(s.iso, QStringLiteral("400"));
		QCOMPARE(s.exposureBias, QStringLiteral("-0.3 EV"));
		QCOMPARE(s.dateTaken, QStringLiteral("2026:12:07 10:20:30"));
		QCOMPARE(s.software, QStringLiteral("Clona Tests"));
	}

	void testImageFileDialogFilter()
	{
		QCOMPARE(imageFileDialogFilter(),
		         QStringLiteral("Images (*.jxl *.jpg *.jpeg *.avif *.heic *.heif *.hif *.png *.webp *.svg *.svgz);;"
		                        "JPEG XL (*.jxl);;JPEG (*.jpg *.jpeg);;AVIF (*.avif);;HEIC (*.heic *.heif *.hif);;"
		                        "PNG (*.png);;WebP (*.webp);;SVG (*.svg *.svgz);;All Files (*)"));
	}

	/// ViewLayout across Single, Filmstrip, and Browse modes at fractional HiDPI scales.
	void testViewLayout()
	{
		for (const float dpr : {1.0f, 1.25f, 1.5f, 2.0f})
		{
			LayoutInput singleIn{};
			singleIn.mode = ViewMode::Single;
			singleIn.totalFiles = 10;
			singleIn.activeIndex = 4;
			singleIn.fbWidth = 2560;
			singleIn.fbHeight = 1440;
			singleIn.dpr = dpr;
			const LayoutResult singleOut = computeLayout(singleIn);
			QCOMPARE(singleOut.cells.size(), size_t{1});
			QCOMPARE(singleOut.cells[0].fileIndex, 4);
			QVERIFY(singleOut.cells[0].isActive);
			QCOMPARE(singleOut.cells[0].rect.w, 2560.0f);
			QCOMPARE(singleOut.cells[0].rect.h, 1440.0f);

			LayoutInput stripIn = singleIn;
			stripIn.mode = ViewMode::Filmstrip;
			const LayoutResult stripOut = computeLayout(stripIn);
			QCOMPARE(stripOut.cells.size(), size_t{3});
			QCOMPARE(stripOut.cells[0].fileIndex, 3);
			QCOMPARE(stripOut.cells[1].fileIndex, 4);
			QCOMPARE(stripOut.cells[2].fileIndex, 5);
			QVERIFY(stripOut.cells[1].isActive);

			LayoutInput browseIn = singleIn;
			browseIn.mode = ViewMode::Browse;
			browseIn.totalFiles = 100;
			browseIn.activeIndex = 50;
			const LayoutResult browseOut = computeLayout(browseIn);
			QVERIFY(browseOut.cols >= 1);
			QVERIFY(browseOut.maxScrollY > 0.0f);
			const float targetY = browseOut.targetScrollForIndex(50, 0.0f, browseIn.fbHeight);
			QVERIFY(targetY >= 0.0f && targetY <= browseOut.maxScrollY);
		}
	}
};

QTEST_GUILESS_MAIN(TestApp)
#include "test_app.moc"
