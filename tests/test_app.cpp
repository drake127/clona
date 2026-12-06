#include "exif_reader.h"
#include "image_loader.h"
#include "view_layout.h"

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
