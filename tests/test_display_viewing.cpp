#include "image_buffer.h"
#include "image_codec.h"
#include "vulkan_renderer.h"

#include <QByteArray>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <csetjmp>
#include <cstdio>
#include <jpeglib.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace
{

using namespace clona;

/// Builds a minimal little-endian TIFF EXIF APP1 payload carrying only Tag 0x0112 (Orientation).
std::vector<uint8_t> buildExifOrientationApp1(uint16_t orientation)
{
	// "Exif\0\0" (6) + TIFF header (8) + IFD count (2) + 1 entry (12) + next IFD (4) = 32 bytes
	std::vector<uint8_t> buf = {
	    'E',
	    'x',
	    'i',
	    'f',
	    0x00,
	    0x00, // Exif signature
	    'I',
	    'I',
	    0x2A,
	    0x00, // Little-endian TIFF magic 42
	    0x08,
	    0x00,
	    0x00,
	    0x00, // Offset to IFD0 = 8
	    0x01,
	    0x00, // 1 IFD entry
	    0x12,
	    0x01, // Tag 0x0112 = Orientation
	    0x03,
	    0x00, // Type 3 = SHORT
	    0x01,
	    0x00,
	    0x00,
	    0x00, // Count = 1
	    static_cast<uint8_t>(orientation & 0xFF),
	    static_cast<uint8_t>(orientation >> 8),
	    0x00,
	    0x00,
	    0x00,
	    0x00,
	    0x00,
	    0x00, // Next IFD = 0
	};
	return buf;
}

/// Inverse of EXIF orientation: transforms canonical (displayed) pixels into raw stored pixels
/// so that applying EXIF orientation @p orient recovers the canonical image.
ImageBuffer inverseExifOrientation(const ImageBuffer & canonical, int orient)
{
	// In the dihedral group D4, orientation 6 (90 CW) and 8 (270 CW) are inverses of each other;
	// all other 6 orientations (1, 2, 3, 4, 5, 7) are self-inverse (involutions).
	const int inv = (orient == 6) ? 8 : (orient == 8) ? 6 : orient;
	return canonical.applyExifOrientation(inv);
}

bool writeJpegWithExifOrient(const QString & path, const ImageBuffer & rgba, uint16_t orient)
{
	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp) return false;

	jpeg_compress_struct cinfo{};
	jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	jpeg_create_compress(&cinfo);
	jpeg_stdio_dest(&cinfo, fp);

	cinfo.image_width = static_cast<JDIMENSION>(rgba.width);
	cinfo.image_height = static_cast<JDIMENSION>(rgba.height);
	cinfo.input_components = 4;
	cinfo.in_color_space = JCS_EXT_RGBX;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, 100, TRUE);
	cinfo.comp_info[0].h_samp_factor = 1;
	cinfo.comp_info[0].v_samp_factor = 1;
	cinfo.comp_info[1].h_samp_factor = 1;
	cinfo.comp_info[1].v_samp_factor = 1;
	cinfo.comp_info[2].h_samp_factor = 1;
	cinfo.comp_info[2].v_samp_factor = 1;

	jpeg_start_compress(&cinfo, TRUE);
	const std::vector<uint8_t> exifApp1 = buildExifOrientationApp1(orient);
	jpeg_write_marker(&cinfo, JPEG_APP0 + 1, exifApp1.data(), static_cast<unsigned int>(exifApp1.size()));

	for (int y = 0; y < rgba.height; ++y)
	{
		JSAMPROW row = const_cast<JSAMPROW>(rgba.constScanLine(y));
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	std::fclose(fp);
	return true;
}

} // namespace

class TestDisplayViewing : public QObject
{
	Q_OBJECT

private:
	VulkanRenderer m_renderer;
	QTemporaryDir m_tmpDir;

private slots:
	void initTestCase()
	{
		QVERIFY2(m_tmpDir.isValid(), "Failed to create temporary directory");
		if (!m_renderer.initHeadless())
		{
			QSKIP("No Vulkan device available for headless display tests");
		}
	}

	void cleanupTestCase() { m_renderer.shutdown(); }

	void testExifOrientations_data()
	{
		QTest::addColumn<int>("orientation");
		for (int o = 1; o <= 8; ++o)
		{
			const QByteArray name = QByteArray("EXIF_Orient_") + QByteArray::number(o);
			QTest::newRow(name.constData()) << o;
		}
	}

	void testExifOrientations()
	{
		QFETCH(int, orientation);

		// Canonical asymmetric 32x16 image with 4 distinct quadrant colors:
		// TL = Red (255,0,0), TR = Green (0,255,0), BL = Blue (0,0,255), BR = White (255,255,255).
		constexpr int kW = 32;
		constexpr int kH = 16;
		ImageBuffer canonical;
		canonical.allocate(kW, kH, PixelFormat::Rgba8, false);
		for (int y = 0; y < kH; ++y)
		{
			uint8_t * row = canonical.scanLine(y);
			for (int x = 0; x < kW; ++x)
			{
				const bool right = (x >= kW / 2);
				const bool bottom = (y >= kH / 2);
				uint8_t r = 0, g = 0, b = 0;
				if (!right && !bottom)
				{
					r = 255;
				}
				else if (right && !bottom)
				{
					g = 255;
				}
				else if (!right && bottom)
				{
					b = 255;
				}
				else
				{
					r = g = b = 255;
				}
				row[x * 4 + 0] = r;
				row[x * 4 + 1] = g;
				row[x * 4 + 2] = b;
				row[x * 4 + 3] = 255;
			}
		}

		const ImageBuffer stored = inverseExifOrientation(canonical, orientation);
		const QString path = m_tmpDir.filePath(QStringLiteral("orient_%1.jpg").arg(orientation));
		QVERIFY(writeJpegWithExifOrient(path, stored, static_cast<uint16_t>(orientation)));

		// 1. Header-only probe must report canonical (oriented) dimensions.
		const auto probeRes = ImageCodec::probe(path);
		QVERIFY2(probeRes.has_value(), probeRes.has_value() ? "" : probeRes.error().c_str());
		QCOMPARE(probeRes->width, kW);
		QCOMPARE(probeRes->height, kH);

		// 2. Decode must orient pixels back to the canonical 4-quadrant layout.
		const auto docRes = ImageCodec::decode(path);
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.width, kW);
		QCOMPARE(docRes->primary.height, kH);

		auto checkQuadrant = [&](int x, int y, uint8_t er, uint8_t eg, uint8_t eb, const char * label)
		{
			const uint8_t * px = docRes->primary.constScanLine(y) + x * 4;
			const int dr = std::abs(static_cast<int>(px[0]) - er);
			const int dg = std::abs(static_cast<int>(px[1]) - eg);
			const int db = std::abs(static_cast<int>(px[2]) - eb);
			if (dr > 10 || dg > 10 || db > 10)
			{
				QFAIL(qPrintable(QStringLiteral("Orient %1 %2 mismatch: got (%3,%4,%5) expected (%6,%7,%8)")
				                     .arg(orientation)
				                     .arg(label)
				                     .arg(px[0])
				                     .arg(px[1])
				                     .arg(px[2])
				                     .arg(er)
				                     .arg(eg)
				                     .arg(eb)));
			}
		};
		checkQuadrant(kW / 4, kH / 4, 255, 0, 0, "TopLeft");
		checkQuadrant(3 * kW / 4, kH / 4, 0, 255, 0, "TopRight");
		checkQuadrant(kW / 4, 3 * kH / 4, 0, 0, 255, "BottomLeft");
		checkQuadrant(3 * kW / 4, 3 * kH / 4, 255, 255, 255, "BottomRight");
	}
};

QTEST_GUILESS_MAIN(TestDisplayViewing)
#include "test_display_viewing.moc"
