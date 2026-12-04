#include "export_settings.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers.h"
#include "vulkan_renderer.h"

#include <QByteArray>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::test_helpers;

constexpr int kW = 32;
constexpr int kH = 16;

ImageDocument makeSolidRedDoc(bool displayP3Icc, bool withAlpha = false, uint8_t alpha = 255)
{
	ImageDocument doc;
	doc.primary.allocate(kW, kH, PixelFormat::Rgba8, withAlpha);
	for (int y = 0; y < kH; ++y)
	{
		uint8_t * row = doc.primary.scanLine(y);
		for (int x = 0; x < kW; ++x)
		{
			row[x * 4 + 0] = 255;
			row[x * 4 + 1] = 0;
			row[x * 4 + 2] = 0;
			row[x * 4 + 3] = withAlpha ? alpha : 255;
		}
	}
	if (displayP3Icc)
	{
		doc.color.iccProfile = createDisplayP3Icc();
		doc.color.primaries = ColorPrimaries::DisplayP3;
	}
	else
	{
		doc.color.primaries = ColorPrimaries::Bt709;
	}
	return doc;
}

ImageDocument makeUltraHdrRedDoc()
{
	ImageDocument doc = makeSolidRedDoc(/*displayP3Icc=*/true, false);
	GainMapData gm;
	gm.image.allocate(kW, kH, PixelFormat::Gray8, false);
	for (int y = 0; y < kH; ++y)
	{
		uint8_t * row = gm.image.scanLine(y);
		for (int x = 0; x < kW; ++x)
		{
			row[x] = 255;
		}
	}
	gm.params.gainMapMin = {0.0f, 0.0f, 0.0f};
	gm.params.gainMapMax = {2.0f, 2.0f, 2.0f};
	gm.params.gamma = {1.0f, 1.0f, 1.0f};
	gm.params.offsetSdr = {0.0f, 0.0f, 0.0f};
	gm.params.offsetHdr = {0.0f, 0.0f, 0.0f};
	gm.params.hdrCapacityMin = 0.0f;
	gm.params.hdrCapacityMax = 2.0f;
	gm.params.useBaseColorSpace = true;
	doc.gainMap = std::move(gm);
	return doc;
}

void renderAndCheckRed(VulkanRenderer & r, const ImageDocument & doc, bool expectDisplayP3, bool applyGainMap = false)
{
	ScopedGpuTex primTex{r, {}};
	QVERIFY(r.uploadTexture(doc.primary, primTex.tex));

	ScopedGpuTex gmTex{r, {}};
	if (applyGainMap && doc.gainMap)
	{
		QVERIFY(r.uploadTexture(doc.gainMap->image, gmTex.tex));
	}

	QByteArray iccQa(reinterpret_cast<const char *>(doc.color.iccProfile.data()),
	                 static_cast<qsizetype>(doc.color.iccProfile.size()));
	TileDraw tile{};
	tile.texture = &primTex.tex;
	tile.gainMapTex = (applyGainMap && doc.gainMap) ? &gmTex.tex : nullptr;
	tile.gainMapParams = (applyGainMap && doc.gainMap) ? &doc.gainMap->params : nullptr;
	tile.iccProfile = iccQa.isEmpty() ? nullptr : &iccQa;
	tile.iccSignature = VulkanRenderer::computeIccSignature(iccQa);
	tile.srcIsLinear = doc.color.isLinear;
	tile.srcPrimaries = doc.color.primaries;

	ImageBuffer scRgb;
	const float headroom = applyGainMap ? 4.0f : 1.0f;
	QVERIFY(r.renderToScRgbFp16(tile, scRgb, headroom));

	const auto px = readFp16Pixel(scRgb, kW / 2, kH / 2);
	const float gain = applyGainMap ? 4.0f : 1.0f;
	const float alphaScale = doc.primary.hasAlpha
	                             ? (static_cast<float>(doc.primary.constScanLine(kH / 2)[(kW / 2) * 4 + 3]) / 255.0f)
	                             : 1.0f;
	const float scale = gain * alphaScale;
	if (expectDisplayP3)
	{
		QVERIFY2(std::abs(px[0] - 1.22494f * scale) < 0.06f * scale && px[1] < -0.02f * scale,
		         qPrintable(QStringLiteral("Expected Display P3 scRGB red (R~%1, G<0), got (%2, %3, %4)")
		                        .arg(1.22494f * scale, 0, 'f', 3)
		                        .arg(px[0], 0, 'f', 3)
		                        .arg(px[1], 0, 'f', 3)
		                        .arg(px[2], 0, 'f', 3)));
	}
	else
	{
		QVERIFY2(std::abs(px[0] - 1.0f * scale) < 0.03f * scale && std::abs(px[1]) < 0.02f * scale &&
		             std::abs(px[2]) < 0.02f * scale,
		         qPrintable(QStringLiteral("Expected sRGB scRGB red (%1, 0, 0), got (%2, %3, %4)")
		                        .arg(scale, 0, 'f', 3)
		                        .arg(px[0], 0, 'f', 3)
		                        .arg(px[1], 0, 'f', 3)
		                        .arg(px[2], 0, 'f', 3)));
	}
}

} // namespace

class TestCodecRoundtrip : public QObject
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
			CLONA_SKIP_WITHOUT_VULKAN("No Vulkan device available for headless codec round-trip tests");
		}
	}

	void cleanupTestCase() { m_renderer.shutdown(); }

	void testExportSettingsDefaultsAndExtensions()
	{
		const ExportSettings def{};
		QCOMPARE(def.defaultFormat, ExportFormat::SameAsSource);
		QCOMPARE(def.colorSpace, ExportColorSpace::KeepOriginal);
		QCOMPARE(extensionForFormat(ExportFormat::Jxl), QStringLiteral("jxl"));
		QCOMPARE(extensionForFormat(ExportFormat::Jpeg), QStringLiteral("jpg"));
		QCOMPARE(extensionForFormat(ExportFormat::Png), QStringLiteral("png"));
		QCOMPARE(extensionForFormat(ExportFormat::Heic), QStringLiteral("heic"));
		QCOMPARE(extensionForFormat(ExportFormat::Avif), QStringLiteral("avif"));
		QCOMPARE(extensionForFormat(ExportFormat::Webp), QStringLiteral("webp"));
		QCOMPARE(formatFromExtension(QStringLiteral("JPEG")), ExportFormat::Jpeg);
		QCOMPARE(formatFromExtension(QStringLiteral("heif")), ExportFormat::Heic);
		QCOMPARE(formatFromExtension(QStringLiteral("unknown")), ExportFormat::SameAsSource);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::SameAsSource));
	}

	void testEncodeRejectsEmptyImage()
	{
		ImageDocument emptyDoc;
		const QString outPath = m_tmpDir.filePath(QStringLiteral("empty.jpg"));
		const auto res = ImageCodec::encode(outPath, emptyDoc, ExportFormat::Jpeg, ExportSettings{});
		QVERIFY(!res.has_value());
	}

	void testGeometryRoundTrip_data()
	{
		QTest::addColumn<int>("format");
		QTest::addColumn<int>("orientation");
		const std::pair<const char *, ExportFormat> formats[] = {
		    {"JPEG", ExportFormat::Jpeg},
		    {"JXL", ExportFormat::Jxl},
		};
		for (const auto & [name, fmt] : formats)
		{
			for (int o = 1; o <= 8; ++o)
			{
				QTest::newRow(qPrintable(QStringLiteral("%1_orient_%2").arg(QLatin1StringView(name)).arg(o)))
				    << static_cast<int>(fmt) << o;
			}
		}
	}

	/// Encoding writes the geometry in the format's own way and decoding returns it unchanged,
	/// together with the stored (not re-oriented) pixels.
	void testGeometryRoundTrip()
	{
		QFETCH(int, format);
		QFETCH(int, orientation);
		const auto fmt = static_cast<ExportFormat>(format);

		ImageDocument src;
		src.primary = makeQuadrantRgba8(32, 16);
		src.geometry.orientation = *orientationFromExif(orientation);

		const QString path =
		    m_tmpDir.filePath(QStringLiteral("geometry_%1.%2").arg(QTest::currentDataTag(), extensionForFormat(fmt)));
		ExportSettings cfg{};
		cfg.jpegQuality = 100;
		const auto enc = ImageCodec::encode(path, src, fmt, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(static_cast<int>(dec->geometry.orientation), orientation);
		QVERIFY(!dec->geometry.crop.has_value());
		QCOMPARE(dec->primary.width, src.primary.width);
		QCOMPARE(dec->primary.height, src.primary.height);

		const ImageBuffer got = dec->primary.convertToRgba8();
		for (const auto [x, y] : {std::pair{8, 4}, std::pair{24, 4}, std::pair{8, 12}, std::pair{24, 12}})
		{
			for (int c = 0; c < 3; ++c)
			{
				const int expected = src.primary.constScanLine(y)[x * 4 + c];
				const int actual = got.constScanLine(y)[x * 4 + c];
				QVERIFY2(std::abs(actual - expected) <= 16,
				         qPrintable(QStringLiteral("(%1,%2) channel %3: got %4, expected %5")
				                        .arg(x)
				                        .arg(y)
				                        .arg(c)
				                        .arg(actual)
				                        .arg(expected)));
			}
		}
	}

	void testJpegColorSpaceRoundTrip_data()
	{
		QTest::addColumn<bool>("displayP3");
		QTest::newRow("JPEG_sRGB") << false;
		QTest::newRow("JPEG_DisplayP3") << true;
	}

	void testJpegColorSpaceRoundTrip()
	{
		QFETCH(bool, displayP3);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::Jpeg));
		QVERIFY(ImageCodec::formatPreservesGainMap(ExportFormat::Jpeg));

		const ImageDocument src = makeSolidRedDoc(displayP3);
		const QString path = m_tmpDir.filePath(QStringLiteral("%1.jpg").arg(QTest::currentDataTag()));
		ExportSettings cfg{};
		cfg.jpegQuality = 100;
		cfg.jpegProgressive = false;

		const auto enc = ImageCodec::encode(path, src, ExportFormat::Jpeg, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->color.primaries, displayP3 ? ColorPrimaries::DisplayP3 : ColorPrimaries::Bt709);
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}

	void testJpegUltraHdrGainMapRoundTrip()
	{
		const ImageDocument src = makeUltraHdrRedDoc();
		const QString path = m_tmpDir.filePath(QStringLiteral("uhdr_roundtrip.jpg"));
		ExportSettings cfg{};
		cfg.jpegQuality = 100;

		const auto enc = ImageCodec::encode(path, src, ExportFormat::Jpeg, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto probe = ImageCodec::probe(path);
		QVERIFY2(probe.has_value(), probe.has_value() ? "" : probe.error().c_str());
		QVERIFY(probe->gainMap.has_value());

		const auto dec = ImageCodec::decode(path, 0, true);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gainMap.has_value());
		QCOMPARE(dec->color.primaries, ColorPrimaries::DisplayP3);
		renderAndCheckRed(m_renderer, *dec, /*expectDisplayP3=*/true, /*applyGainMap=*/true);
	}

	void testPngColorSpaceRoundTrip_data()
	{
		QTest::addColumn<bool>("displayP3");
		QTest::addColumn<bool>("use16Bit");
		QTest::addColumn<bool>("withAlpha");
		QTest::newRow("PNG_8b_sRGB_Alpha") << false << false << true;
		QTest::newRow("PNG_16b_DisplayP3") << true << true << false;
	}

	void testPngColorSpaceRoundTrip()
	{
		QFETCH(bool, displayP3);
		QFETCH(bool, use16Bit);
		QFETCH(bool, withAlpha);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::Png));

		ImageDocument src = makeSolidRedDoc(displayP3, withAlpha, 128);
		if (use16Bit) src.primary = src.primary.convertToRgba16();

		const QString path = m_tmpDir.filePath(QStringLiteral("%1.png").arg(QTest::currentDataTag()));
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Png, ExportSettings{});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.format, use16Bit ? PixelFormat::Rgba16 : PixelFormat::Rgba8);
		QCOMPARE(dec->primary.hasAlpha, withAlpha);
		QCOMPARE(dec->color.primaries, displayP3 ? ColorPrimaries::DisplayP3 : ColorPrimaries::Bt709);
		if (withAlpha)
		{
			QCOMPARE(dec->primary.constScanLine(kH / 2)[(kW / 2) * 4 + 3], static_cast<uint8_t>(128));
		}
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}

	void testWebpColorSpaceRoundTrip_data()
	{
		QTest::addColumn<bool>("displayP3");
		QTest::addColumn<bool>("withAlpha");
		QTest::newRow("WebP_Lossless_sRGB_Alpha") << false << true;
		QTest::newRow("WebP_Lossless_DisplayP3") << true << false;
	}

	void testWebpColorSpaceRoundTrip()
	{
		QFETCH(bool, displayP3);
		QFETCH(bool, withAlpha);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::Webp));

		const ImageDocument src = makeSolidRedDoc(displayP3, withAlpha, 128);
		const QString path = m_tmpDir.filePath(QStringLiteral("%1.webp").arg(QTest::currentDataTag()));
		ExportSettings cfg{};
		cfg.webpLossless = true;

		const auto enc = ImageCodec::encode(path, src, ExportFormat::Webp, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->color.primaries, displayP3 ? ColorPrimaries::DisplayP3 : ColorPrimaries::Bt709);
		const uint8_t * px = dec->primary.constScanLine(kH / 2) + (kW / 2) * 4;
		QCOMPARE(px[0], static_cast<uint8_t>(255));
		QCOMPARE(px[1], static_cast<uint8_t>(0));
		QCOMPARE(px[2], static_cast<uint8_t>(0));
		QCOMPARE(px[3], static_cast<uint8_t>(withAlpha ? 128 : 255));
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}

	void testJxlColorSpaceRoundTrip_data()
	{
		QTest::addColumn<bool>("displayP3");
		QTest::addColumn<bool>("use16Bit");
		QTest::newRow("JXL_Lossless_8b_sRGB") << false << false;
		QTest::newRow("JXL_Lossless_16b_DisplayP3") << true << true;
	}

	void testJxlColorSpaceRoundTrip()
	{
		QFETCH(bool, displayP3);
		QFETCH(bool, use16Bit);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::Jxl));
		QVERIFY(ImageCodec::formatPreservesGainMap(ExportFormat::Jxl));

		ImageDocument src = makeSolidRedDoc(displayP3);
		if (use16Bit) src.primary = src.primary.convertToRgba16();

		const QString path = m_tmpDir.filePath(QStringLiteral("%1.jxl").arg(QTest::currentDataTag()));
		ExportSettings cfg{};
		cfg.jxlLossless = true;
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Jxl, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->color.primaries, displayP3 ? ColorPrimaries::DisplayP3 : ColorPrimaries::Bt709);
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}

	void testJxlLinearFp16HdrRoundTrip()
	{
		// Linear Display P3 HDR red (3.0, 0, 0) must survive a lossy FP16 encode without ICC.
		ImageDocument src;
		src.primary.allocate(kW, kH, PixelFormat::Rgba16F, false);
		const float rowFlt[4] = {3.0f, 0.0f, 0.0f, 1.0f};
		for (int y = 0; y < kH; ++y)
		{
			auto * row = reinterpret_cast<qfloat16 *>(src.primary.scanLine(y));
			for (int x = 0; x < kW; ++x)
			{
				qFloatToFloat16(row + x * 4, rowFlt, 4);
			}
		}
		src.color.primaries = ColorPrimaries::DisplayP3;
		src.color.isLinear = true;

		const QString path = m_tmpDir.filePath(QStringLiteral("hdr_fp16.jxl"));
		ExportSettings cfg{};
		cfg.jxlLossless = false;
		cfg.jxlQuality = 100;
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Jxl, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.format, PixelFormat::Rgba16F);
		QCOMPARE(dec->color.primaries, ColorPrimaries::DisplayP3);
		QVERIFY(dec->color.isLinear);

		ScopedGpuTex tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(dec->primary, tex.tex));
		TileDraw tile{};
		tile.texture = &tex.tex;
		tile.srcIsLinear = true;
		tile.srcPrimaries = dec->color.primaries;
		tile.hdrPeakScale = 4.0f;

		ImageBuffer scRgb;
		QVERIFY(m_renderer.renderToScRgbFp16(tile, scRgb, 4.0f));
		const auto px = readFp16Pixel(scRgb, kW / 2, kH / 2);
		QVERIFY2(std::abs(px[0] - 3.0f * 1.22494f) < 0.1f && px[1] < -0.1f,
		         "Linear FP16 Display P3 HDR red did not survive JXL round-trip into unbounded scRGB");
	}

	void testJxlGainMapRoundTrip()
	{
		const ImageDocument src = makeUltraHdrRedDoc();
		const QString path = m_tmpDir.filePath(QStringLiteral("gainmap_roundtrip.jxl"));
		ExportSettings cfg{};
		cfg.jxlLossless = true;
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Jxl, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto probe = ImageCodec::probe(path);
		QVERIFY2(probe.has_value(), probe.has_value() ? "" : probe.error().c_str());
		QVERIFY(probe->gainMap.has_value());

		const auto dec = ImageCodec::decode(path, 0, true);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gainMap.has_value());
		QCOMPARE(dec->color.primaries, ColorPrimaries::DisplayP3);
		renderAndCheckRed(m_renderer, *dec, /*expectDisplayP3=*/true, /*applyGainMap=*/true);
	}

	void testAvifColorSpaceRoundTrip_data()
	{
		QTest::addColumn<bool>("displayP3");
		QTest::newRow("AVIF_Lossless_8b_sRGB") << false;
		QTest::newRow("AVIF_Lossless_8b_DisplayP3") << true;
	}

	void testAvifColorSpaceRoundTrip()
	{
		QFETCH(bool, displayP3);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::Avif));
		QVERIFY(ImageCodec::formatPreservesGainMap(ExportFormat::Avif));

		const ImageDocument src = makeSolidRedDoc(displayP3);
		const QString path = m_tmpDir.filePath(QStringLiteral("%1.avif").arg(QTest::currentDataTag()));
		ExportSettings cfg{};
		cfg.avifLossless = true;
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Avif, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->color.primaries, displayP3 ? ColorPrimaries::DisplayP3 : ColorPrimaries::Bt709);
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}

	void testAvifGainMapRoundTrip()
	{
		const ImageDocument src = makeUltraHdrRedDoc();
		const QString path = m_tmpDir.filePath(QStringLiteral("gainmap_roundtrip.avif"));
		ExportSettings cfg{};
		cfg.avifLossless = true;
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Avif, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto probe = ImageCodec::probe(path);
		QVERIFY2(probe.has_value(), probe.has_value() ? "" : probe.error().c_str());
		QVERIFY(probe->gainMap.has_value());

		const auto dec = ImageCodec::decode(path, 0, true);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gainMap.has_value());
		QCOMPARE(dec->color.primaries, ColorPrimaries::DisplayP3);
		renderAndCheckRed(m_renderer, *dec, /*expectDisplayP3=*/true, /*applyGainMap=*/true);
	}

	void testHeicColorSpaceRoundTrip_data()
	{
		QTest::addColumn<bool>("displayP3");
		QTest::newRow("HEIC_Lossless_8b_sRGB") << false;
		QTest::newRow("HEIC_Lossless_8b_DisplayP3") << true;
	}

	void testHeicColorSpaceRoundTrip()
	{
		QFETCH(bool, displayP3);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::Heic));

		const ImageDocument src = makeSolidRedDoc(displayP3);
		const QString path = m_tmpDir.filePath(QStringLiteral("%1.heic").arg(QTest::currentDataTag()));
		ExportSettings cfg{};
		cfg.heicLossless = true;
		const auto enc = ImageCodec::encode(path, src, ExportFormat::Heic, cfg);
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
		{
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		}
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->color.primaries, displayP3 ? ColorPrimaries::DisplayP3 : ColorPrimaries::Bt709);
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}
};

QTEST_GUILESS_MAIN(TestCodecRoundtrip)
#include "test_codec_roundtrip.moc"
