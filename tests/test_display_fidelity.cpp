#include "image_buffer.h"
#include "test_helpers.h"
#include "vulkan_renderer.h"

#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <cmath>
#include <cstdint>

namespace
{

using namespace clona;
using namespace clona::test_helpers;
using TexGuard = ScopedGpuTex;

} // namespace

Q_DECLARE_METATYPE(clona::Downscaler)

class TestDisplayFidelity : public QObject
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
			QSKIP("No Vulkan device available for headless display fidelity tests");
		}
	}

	void cleanupTestCase() { m_renderer.shutdown(); }

	/// Eric Brasseur linear-light resampling test:
	/// Downscaling a 1x1 black/white (or red/green) sRGB checkerboard by 2x in linear light must produce
	/// 0.50 linear intensity (NOT 0.214 from naive gamma-space averaging!).
	void testLinearLightDownscaling_data()
	{
		QTest::addColumn<clona::Downscaler>("downscaler");
		QTest::addColumn<bool>("redGreen");

		QTest::newRow("Hermite_BlackWhite") << Downscaler::Hermite << false;
		QTest::newRow("Mitchell_BlackWhite") << Downscaler::Mitchell << false;
		QTest::newRow("Hermite_RedGreen") << Downscaler::Hermite << true;
		QTest::newRow("Mitchell_RedGreen") << Downscaler::Mitchell << true;
	}

	void testLinearLightDownscaling()
	{
		QFETCH(clona::Downscaler, downscaler);
		QFETCH(bool, redGreen);

		constexpr int kW = 64;
		constexpr int kH = 64;
		ImageBuffer img;
		img.allocate(kW, kH, PixelFormat::Rgba8, false);
		for (int y = 0; y < kH; ++y)
		{
			uint8_t * row = img.scanLine(y);
			for (int x = 0; x < kW; ++x)
			{
				const bool odd = ((x + y) & 1) != 0;
				if (redGreen)
				{
					row[x * 4 + 0] = odd ? 255 : 0;
					row[x * 4 + 1] = odd ? 0 : 255;
					row[x * 4 + 2] = 0;
				}
				else
				{
					const uint8_t v = odd ? 255 : 0;
					row[x * 4 + 0] = v;
					row[x * 4 + 1] = v;
					row[x * 4 + 2] = v;
				}
				row[x * 4 + 3] = 255;
			}
		}

		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(img, tex.tex));
		TileDraw tile{};
		tile.texture = &tex.tex;
		tile.srcPrimaries = ColorPrimaries::Bt709;

		ImageBuffer down;
		QVERIFY(m_renderer.renderToScRgbFp16(tile, down, 1.0f, false, kW / 2, kH / 2, downscaler));
		QCOMPARE(down.width, kW / 2);
		QCOMPARE(down.height, kH / 2);

		// Sample interior away from border clamping; linear average of 0.0 and 1.0 must be ~0.50 (gamma-space would be
		// ~0.214!).
		const auto px = readFp16Pixel(down, kW / 4, kH / 4);
		QVERIFY2(std::abs(px[0] - 0.50f) < 0.03f, "R channel was not downscaled in linear light (~0.50)");
		QVERIFY2(std::abs(px[1] - 0.50f) < 0.03f, "G channel was not downscaled in linear light (~0.50)");
		const float expB = redGreen ? 0.0f : 0.50f;
		QVERIFY2(std::abs(px[2] - expB) < 0.03f, "B channel mismatch after linear-light downscale");
	}
};

QTEST_GUILESS_MAIN(TestDisplayFidelity)
#include "test_display_fidelity.moc"
