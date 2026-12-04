#include "image_buffer.h"
#include "image_geometry.h"
#include "test_helpers.h"

#include <QFloat16>
#include <QtTest/QtTest>

#include <lcms2.h>

#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace
{

using namespace clona;

struct CmsProfileDeleter
{
	void operator()(cmsHPROFILE p) const noexcept
	{
		if (p) cmsCloseProfile(p);
	}
};

using UniqueProfile = std::unique_ptr<void, CmsProfileDeleter>;

std::vector<uint8_t> buildRgbIcc(const cmsCIExyYTRIPLE & primaries, const char * description)
{
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	const cmsFloat64Number srgbParams[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	cmsToneCurve * trc = cmsBuildParametricToneCurve(nullptr, 4, srgbParams);
	cmsToneCurve * curves[3] = {trc, trc, trc};
	UniqueProfile prof(cmsCreateRGBProfile(&kD65, &primaries, curves));
	cmsFreeToneCurve(trc);

	if (description && *description)
	{
		cmsMLU * mlu = cmsMLUalloc(nullptr, 1);
		cmsMLUsetASCII(mlu, "en", "US", description);
		cmsWriteTag(prof.get(), cmsSigProfileDescriptionTag, mlu);
		cmsMLUfree(mlu);
	}

	cmsUInt32Number bytesNeeded = 0;
	cmsSaveProfileToMem(prof.get(), nullptr, &bytesNeeded);
	std::vector<uint8_t> icc(bytesNeeded);
	cmsSaveProfileToMem(prof.get(), icc.data(), &bytesNeeded);
	return icc;
}

ImageBuffer make2x3Rgba8Pattern()
{
	// 2x3 image with 6 distinct pixels:
	// (0,0)=R=10  (1,0)=R=20
	// (0,1)=R=30  (1,1)=R=40
	// (0,2)=R=50  (1,2)=R=60
	ImageBuffer buf;
	buf.allocate(2, 3, PixelFormat::Rgba8, true);
	for (int y = 0; y < 3; ++y)
	{
		uint8_t * row = buf.scanLine(y);
		for (int x = 0; x < 2; ++x)
		{
			const uint8_t tag = static_cast<uint8_t>((y * 2 + x + 1) * 10);
			row[x * 4 + 0] = tag;
			row[x * 4 + 1] = static_cast<uint8_t>(x * 100);
			row[x * 4 + 2] = static_cast<uint8_t>(y * 80);
			row[x * 4 + 3] = 200;
		}
	}
	return buf;
}

uint8_t pxRed(const ImageBuffer & buf, int x, int y)
{
	return buf.constScanLine(y)[x * 4 + 0];
}

/// Stored pixel coordinates that a display point samples, following libplacebo's semantics:
/// the (possibly mirrored) crop is rotated clockwise by @c clockwiseTurns onto @p displayRect.
std::pair<float, float> sampleStored(const StoredSampling & s, RectF displayRect, float px, float py)
{
	float u = (px - displayRect.x0) / (displayRect.x1 - displayRect.x0);
	float v = (py - displayRect.y0) / (displayRect.y1 - displayRect.y0);
	for (int i = 0; i < s.clockwiseTurns; ++i)
	{
		// A clockwise turn maps normalized (u, v) to (1 - v, u); undo it.
		const float prevU = v;
		const float prevV = 1.0f - u;
		u = prevU;
		v = prevV;
	}
	return {s.crop.x0 + u * (s.crop.x1 - s.crop.x0), s.crop.y0 + v * (s.crop.y1 - s.crop.y0)};
}

/// Red value of the stored pixel that the center of display pixel (@p x, @p y) samples.
int sampledRed(const ImageBuffer & stored, const StoredSampling & s, RectF displayRect, int x, int y)
{
	const auto [sx, sy] = sampleStored(s, displayRect, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
	return pxRed(stored, static_cast<int>(std::floor(sx)), static_cast<int>(std::floor(sy)));
}

} // namespace

class TestImageBuffer : public QObject
{
	Q_OBJECT

private slots:
	void testAllocateAndDetachCopyOnWrite()
	{
		ImageBuffer a;
		QVERIFY(a.isEmpty());
		a.allocate(4, 3, PixelFormat::Rgba16F, true);
		QVERIFY(!a.isEmpty());
		QCOMPARE(a.channels(), 4);
		QCOMPARE(a.bits(), 16);
		QCOMPARE(a.bpp(), 8);
		QVERIFY(a.isFloat());
		QCOMPARE(a.strideBytes, size_t{32});
		QCOMPARE(a.sizeInBytes(), size_t{96});

		a.scanLine(0)[0] = 42;
		ImageBuffer b = a; // shallow copy shares data
		QCOMPARE(a.rawData(), b.rawData());
		b.detach();
		QVERIFY(a.rawData() != b.rawData());
		b.scanLine(0)[0] = 99;
		QCOMPARE(a.constScanLine(0)[0], uint8_t{42});
		QCOMPARE(b.constScanLine(0)[0], uint8_t{99});
	}

	void testExifOrientations_data()
	{
		QTest::addColumn<int>("orientation");
		QTest::addColumn<int>("expW");
		QTest::addColumn<int>("expH");
		QTest::addColumn<int>("expTopLeft");
		QTest::addColumn<int>("expTopRight");
		QTest::addColumn<int>("expBotLeft");

		QTest::newRow("1_identity") << 1 << 2 << 3 << 10 << 20 << 50;
		QTest::newRow("2_flip_h") << 2 << 2 << 3 << 20 << 10 << 60;
		QTest::newRow("3_rot_180") << 3 << 2 << 3 << 60 << 50 << 20;
		QTest::newRow("4_flip_v") << 4 << 2 << 3 << 50 << 60 << 10;
		QTest::newRow("5_transpose") << 5 << 3 << 2 << 10 << 50 << 20;
		QTest::newRow("6_rot_90_cw") << 6 << 3 << 2 << 50 << 10 << 60;
		QTest::newRow("7_transverse") << 7 << 3 << 2 << 60 << 20 << 50;
		QTest::newRow("8_rot_270_cw") << 8 << 3 << 2 << 20 << 60 << 10;
	}

	void testExifOrientations()
	{
		QFETCH(int, orientation);
		QFETCH(int, expW);
		QFETCH(int, expH);
		QFETCH(int, expTopLeft);
		QFETCH(int, expTopRight);
		QFETCH(int, expBotLeft);

		const ImageBuffer out = test_helpers::orientOnCpu(make2x3Rgba8Pattern(), *orientationFromExif(orientation));
		QCOMPARE(out.width, expW);
		QCOMPARE(out.height, expH);
		QCOMPARE(static_cast<int>(pxRed(out, 0, 0)), expTopLeft);
		QCOMPARE(static_cast<int>(pxRed(out, expW - 1, 0)), expTopRight);
		QCOMPARE(static_cast<int>(pxRed(out, 0, expH - 1)), expBotLeft);
	}

	void testGeometryMatchesExifOrientation_data()
	{
		QTest::addColumn<int>("orientation");
		for (int o = 1; o <= 8; ++o)
			QTest::newRow(qPrintable(QStringLiteral("orientation_%1").arg(o))) << o;
	}

	void testGeometryMatchesExifOrientation()
	{
		QFETCH(int, orientation);

		const ImageBuffer stored = make2x3Rgba8Pattern();
		const ImageBuffer reference = test_helpers::orientOnCpu(stored, *orientationFromExif(orientation));
		const ImageGeometry geometry{*orientationFromExif(orientation), std::nullopt};

		const int dw = geometry.displayWidth(stored.width, stored.height);
		const int dh = geometry.displayHeight(stored.width, stored.height);
		QCOMPARE(dw, reference.width);
		QCOMPARE(dh, reference.height);

		// The whole image and a single-pixel view (as when zoomed in) must sample the same pixels.
		const RectF whole{0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh)};
		const StoredSampling all = mapDisplayRectToStored(geometry, stored.width, stored.height, whole);
		for (int y = 0; y < dh; ++y)
		{
			for (int x = 0; x < dw; ++x)
			{
				QCOMPARE(sampledRed(stored, all, whole, x, y), static_cast<int>(pxRed(reference, x, y)));

				const RectF pixel{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + 1),
				                  static_cast<float>(y + 1)};
				const StoredSampling one = mapDisplayRectToStored(geometry, stored.width, stored.height, pixel);
				QCOMPARE(sampledRed(stored, one, pixel, x, y), static_cast<int>(pxRed(reference, x, y)));
			}
		}
	}

	void testGeometryCropBeforeOrientation()
	{
		// Crop the right column (20, 40, 60 top to bottom), then rotate it 90° clockwise into a row.
		const ImageBuffer stored = make2x3Rgba8Pattern();
		const ImageGeometry geometry{Orientation::Rotate90, PixelRect{1, 0, 1, 3}};
		QCOMPARE(geometry.displayWidth(stored.width, stored.height), 3);
		QCOMPARE(geometry.displayHeight(stored.width, stored.height), 1);

		const RectF whole{0.0f, 0.0f, 3.0f, 1.0f};
		const StoredSampling s = mapDisplayRectToStored(geometry, stored.width, stored.height, whole);
		QCOMPARE(sampledRed(stored, s, whole, 0, 0), 60);
		QCOMPARE(sampledRed(stored, s, whole, 1, 0), 40);
		QCOMPARE(sampledRed(stored, s, whole, 2, 0), 20);
	}

	void testComposeOrientations()
	{
		const ImageBuffer pattern = make2x3Rgba8Pattern();
		for (int first = 1; first <= 8; ++first)
		{
			for (int second = 1; second <= 8; ++second)
			{
				const ImageBuffer twice = test_helpers::orientOnCpu(
				    test_helpers::orientOnCpu(pattern, *orientationFromExif(first)), *orientationFromExif(second));
				const Orientation composed =
				    composeOrientations(*orientationFromExif(first), *orientationFromExif(second));
				const ImageBuffer once = test_helpers::orientOnCpu(pattern, composed);
				QCOMPARE(once.width, twice.width);
				QCOMPARE(once.height, twice.height);
				for (int y = 0; y < once.height; ++y)
				{
					for (int x = 0; x < once.width; ++x)
					{
						QVERIFY2(pxRed(once, x, y) == pxRed(twice, x, y),
						         qPrintable(QStringLiteral("%1 then %2").arg(first).arg(second)));
					}
				}
			}
		}
	}

	void testCropDisplayedAfterRotation()
	{
		// Rotated 90° clockwise, the 2x3 pattern displays as 3x2; keep its right two display columns.
		const ImageBuffer stored = make2x3Rgba8Pattern();
		ImageGeometry geometry{Orientation::Rotate90, std::nullopt};
		cropDisplayed(geometry, stored.width, stored.height, PixelRect{1, 0, 2, 2});
		QCOMPARE(geometry.displayWidth(stored.width, stored.height), 2);
		QCOMPARE(geometry.displayHeight(stored.width, stored.height), 2);

		const ImageBuffer oriented = test_helpers::orientOnCpu(stored, Orientation::Rotate90);
		const RectF whole{0.0f, 0.0f, 2.0f, 2.0f};
		const StoredSampling s = mapDisplayRectToStored(geometry, stored.width, stored.height, whole);
		for (int y = 0; y < 2; ++y)
		{
			for (int x = 0; x < 2; ++x)
			{
				QCOMPARE(sampledRed(stored, s, whole, x, y), static_cast<int>(pxRed(oriented, x + 1, y)));
			}
		}
	}

	void testScaleCrop()
	{
		ImageGeometry geometry{Orientation::Normal, PixelRect{8, 4, 100, 50}};
		scaleCrop(geometry, 400, 200, 200, 100);
		QCOMPARE(geometry.crop->x, 4);
		QCOMPARE(geometry.crop->y, 2);
		QCOMPARE(geometry.crop->width, 50);
		QCOMPARE(geometry.crop->height, 25);
	}

	void testOrientationFromExif()
	{
		QVERIFY(!orientationFromExif(0).has_value());
		QVERIFY(!orientationFromExif(9).has_value());
		QCOMPARE(*orientationFromExif(6), Orientation::Rotate90);
	}

	void testFormatConversions()
	{
		ImageBuffer src;
		src.allocate(2, 1, PixelFormat::Rgba8, true);
		src.scanLine(0)[0] = 255;
		src.scanLine(0)[1] = 0;
		src.scanLine(0)[2] = 128;
		src.scanLine(0)[3] = 200;
		src.scanLine(0)[4] = 100;
		src.scanLine(0)[5] = 100;
		src.scanLine(0)[6] = 100;
		src.scanLine(0)[7] = 255;

		const ImageBuffer f16 = src.convertToRgba16F();
		QCOMPARE(f16.format, PixelFormat::Rgba16F);
		float unpacked[4]{};
		qFloatFromFloat16(unpacked, reinterpret_cast<const qfloat16 *>(f16.constScanLine(0)), 4);
		QVERIFY(std::abs(unpacked[0] - 1.0f) < 1e-3f);
		QVERIFY(std::abs(unpacked[1] - 0.0f) < 1e-3f);
		QVERIFY(std::abs(unpacked[2] - (128.0f / 255.0f)) < 2e-3f);

		const ImageBuffer u16 = f16.convertToRgba16();
		QCOMPARE(u16.format, PixelFormat::Rgba16);
		const ImageBuffer back8 = u16.convertToRgba8();
		QCOMPARE(back8.format, PixelFormat::Rgba8);
		QCOMPARE(back8.constScanLine(0)[0], uint8_t{255});
		QCOMPARE(back8.constScanLine(0)[2], uint8_t{128});

		const ImageBuffer gray = src.convertToGray8();
		QCOMPARE(gray.format, PixelFormat::Gray8);
		QCOMPARE(gray.constScanLine(0)[1], uint8_t{100});
	}

	void testDownscaleToMaxDim()
	{
		ImageBuffer big;
		big.allocate(16, 8, PixelFormat::Rgba8, false);
		for (int y = 0; y < 8; ++y)
		{
			uint8_t * row = big.scanLine(y);
			for (int x = 0; x < 16; ++x)
			{
				row[x * 4 + 0] = 100;
				row[x * 4 + 1] = 150;
				row[x * 4 + 2] = 200;
				row[x * 4 + 3] = 255;
			}
		}
		const ImageBuffer small = big.downscaleToMaxDim(4);
		QCOMPARE(small.width, 4);
		QCOMPARE(small.height, 2);
		QCOMPARE(small.format, PixelFormat::Rgba8);
		QCOMPARE(small.constScanLine(0)[0], uint8_t{100});
		QCOMPARE(small.constScanLine(0)[1], uint8_t{150});
		QCOMPARE(small.constScanLine(0)[2], uint8_t{200});
	}

	void testIccHelpersAndSrgbConversion()
	{
		constexpr cmsCIExyYTRIPLE kP3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
		constexpr cmsCIExyYTRIPLE kBt2020 = {{0.708, 0.292, 1.0}, {0.170, 0.797, 1.0}, {0.131, 0.046, 1.0}};
		constexpr cmsCIExyYTRIPLE kBt709 = {{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};

		const auto p3Desc = buildRgbIcc(kP3, "Display P3");
		QCOMPARE(QString::fromStdString(describeIccProfile(p3Desc)), QStringLiteral("Display P3"));
		QCOMPARE(detectPrimariesFromIcc(p3Desc), ColorPrimaries::DisplayP3);

		// Generic description still classifies gamut via chromaticity transform.
		const auto bt2020Generic = buildRgbIcc(kBt2020, "Generic");
		QCOMPARE(detectPrimariesFromIcc(bt2020Generic), ColorPrimaries::Bt2020);
		QCOMPARE(detectPrimariesFromIcc(buildRgbIcc(kBt709, "Generic")), ColorPrimaries::Bt709);

		ImageBuffer img;
		img.allocate(1, 1, PixelFormat::Rgba8, false);
		img.scanLine(0)[0] = 0;
		img.scanLine(0)[1] = 255;
		img.scanLine(0)[2] = 0;
		img.scanLine(0)[3] = 255;

		ColorInfo color;
		color.iccProfile = p3Desc;
		color.primaries = ColorPrimaries::DisplayP3;
		QVERIFY(convertBufferToSrgb(img, color));
		QVERIFY(color.iccProfile.empty());
		QCOMPARE(color.primaries, ColorPrimaries::Bt709);
		QCOMPARE(QString::fromStdString(color.description), QStringLiteral("sRGB"));
		// Display P3 pure green converted to sRGB clips/saturates G=255.
		QCOMPARE(img.constScanLine(0)[1], uint8_t{255});
	}

	void testGainMapParamsDescription()
	{
		GainMapParams params;
		params.hdrCapacityMax = 2.34f;
		QCOMPARE(params.description(), QStringLiteral("Ultra HDR (+2.3 EV Gain Map)"));

		ImageDocument doc;
		doc.primary.allocate(2, 2, PixelFormat::Rgba8, false);
		doc.gainMap = GainMapData{params, {}, {}};
		QVERIFY(doc.gainMap.has_value());
		QCOMPARE(doc.gainMap->params.hdrCapacityMax, 2.34f);
	}
};

QTEST_GUILESS_MAIN(TestImageBuffer)
#include "test_image_buffer.moc"
