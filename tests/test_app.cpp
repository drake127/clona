#include "exif_reader.h"
#include "image_loader.h"
#include "test_helpers_exif.h"
#include "view_layout.h"

#include <QTemporaryFile>
#include <QtTest/QtTest>

using namespace clona;
using namespace clona::core;

/// Application code that needs no window: texts for the user and the layout of the canvas.
class test_app : public QObject
{
	Q_OBJECT

private slots:
	void test_describe_gain_map()
	{
		gain_map_params params;
		params.hdr_capacity_max = 2.34f;
		QCOMPARE(describeGainMap(params), QStringLiteral("Ultra HDR (+2.3 EV Gain Map)"));
	}

	/// The panel describes the file as displayed, also for a reduced decoding, and its photo from the EXIF data.
	void test_summarize_image()
	{
		QTemporaryFile file;
		QVERIFY(file.open());
		QCOMPARE(file.write(QByteArray(2048, 'x')), qint64{2048});
		file.close();

		image_document doc;
		doc.primary.allocate(8, 4, pixel_format::rgba8, false); // a quarter of the file
		doc.source_size = image_size{32, 16};
		doc.geometry.orientation = orientation::rotate90;
		doc.geometry.crop = pixel_rect{0, 0, 6, 4};
		doc.metadata = image_metadata(test_helpers::build_exif(false), {}, {});
		gain_map_params params;
		params.hdr_capacity_max = 2.3f;
		doc.gain_map = gain_map_data{params, {}};

		const ExifSummary s = summarizeImage(file.fileName(), doc);
		QCOMPARE(s.fileName, QFileInfo(file.fileName()).fileName());
		QCOMPARE(s.fileSize, QLocale().formattedDataSize(2048));
		QCOMPARE(s.dimensions, QStringLiteral("16 × 24 (0.0 MP)"));
		QCOMPARE(s.colorSpace, QString::fromStdString(describe_color(doc.color)));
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

	void test_image_file_dialog_filter()
	{
		QCOMPARE(imageFileDialogFilter(),
		         QStringLiteral("Images (*.jxl *.jpg *.jpeg *.avif *.heic *.heif *.hif *.png *.webp *.svg *.svgz);;"
		                        "JPEG XL (*.jxl);;JPEG (*.jpg *.jpeg);;AVIF (*.avif);;HEIC (*.heic *.heif *.hif);;"
		                        "PNG (*.png);;WebP (*.webp);;SVG (*.svg *.svgz);;All Files (*)"));
	}

	/// ViewLayout across Single, Filmstrip, and Browse modes at fractional HiDPI scales.
	void test_view_layout()
	{
		for (const float dpr : {1.0f, 1.25f, 1.5f, 2.0f})
		{
			LayoutInput single_in{};
			single_in.mode = ViewMode::Single;
			single_in.totalFiles = 10;
			single_in.activeIndex = 4;
			single_in.fbWidth = 2560;
			single_in.fbHeight = 1440;
			single_in.dpr = dpr;
			const LayoutResult single_out = computeLayout(single_in);
			QCOMPARE(single_out.cells.size(), size_t{1});
			QCOMPARE(single_out.cells[0].fileIndex, 4);
			QVERIFY(single_out.cells[0].isActive);
			QCOMPARE(single_out.cells[0].rect.w, 2560.0f);
			QCOMPARE(single_out.cells[0].rect.h, 1440.0f);

			LayoutInput strip_in = single_in;
			strip_in.mode = ViewMode::Filmstrip;
			const LayoutResult strip_out = computeLayout(strip_in);
			QCOMPARE(strip_out.cells.size(), size_t{3});
			QCOMPARE(strip_out.cells[0].fileIndex, 3);
			QCOMPARE(strip_out.cells[1].fileIndex, 4);
			QCOMPARE(strip_out.cells[2].fileIndex, 5);
			QVERIFY(strip_out.cells[1].isActive);

			LayoutInput browse_in = single_in;
			browse_in.mode = ViewMode::Browse;
			browse_in.totalFiles = 100;
			browse_in.activeIndex = 50;
			const LayoutResult browse_out = computeLayout(browse_in);
			QVERIFY(browse_out.cols >= 1);
			QVERIFY(browse_out.maxScrollY > 0.0f);
			const float target_y = browse_out.targetScrollForIndex(50, 0.0f, browse_in.fbHeight);
			QVERIFY(target_y >= 0.0f && target_y <= browse_out.maxScrollY);
		}
	}
};

QTEST_GUILESS_MAIN(test_app)
#include "test_app.moc"
