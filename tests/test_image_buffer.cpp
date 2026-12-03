#include "image_buffer.h"

#include <QtTest/QtTest>

#include <cstdint>

namespace
{

using namespace clona;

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
		QCOMPARE(a.strideBytes, 32);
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

		const ImageBuffer out = make2x3Rgba8Pattern().applyExifOrientation(orientation);
		QCOMPARE(out.width, expW);
		QCOMPARE(out.height, expH);
		QCOMPARE(static_cast<int>(pxRed(out, 0, 0)), expTopLeft);
		QCOMPARE(static_cast<int>(pxRed(out, expW - 1, 0)), expTopRight);
		QCOMPARE(static_cast<int>(pxRed(out, 0, expH - 1)), expBotLeft);
	}
};

QTEST_GUILESS_MAIN(TestImageBuffer)
#include "test_image_buffer.moc"
