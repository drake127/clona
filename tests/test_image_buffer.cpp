#include "image_buffer.h"

#include <QtTest/QtTest>

#include <cstdint>

namespace
{

using namespace clona;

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
};

QTEST_GUILESS_MAIN(TestImageBuffer)
#include "test_image_buffer.moc"
