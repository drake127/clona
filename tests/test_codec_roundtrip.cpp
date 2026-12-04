#include "export_settings.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers.h"
#include "vulkan_renderer.h"

#include <QByteArray>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <avif/avif.h>
#include <libheif/heif.h>
#include <libheif/heif_properties.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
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

/// Writes a gray AVIF that describes its colors only by the CICP code points @p cp and @p tc.
bool writeAvifWithCicp(const QString & path, int cp, int tc)
{
	std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(avifImageCreate(kW, kH, 8, AVIF_PIXEL_FORMAT_YUV444),
	                                                            avifImageDestroy);
	if (!img || avifImageAllocatePlanes(img.get(), AVIF_PLANES_YUV) != AVIF_RESULT_OK) return false;
	for (int c = 0; c < 3; ++c)
	{
		for (int y = 0; y < kH; ++y)
			std::memset(img->yuvPlanes[c] + static_cast<size_t>(y) * img->yuvRowBytes[c], 128, kW);
	}
	img->colorPrimaries = static_cast<avifColorPrimaries>(cp);
	img->transferCharacteristics = static_cast<avifTransferCharacteristics>(tc);
	std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> encoder(avifEncoderCreate(), avifEncoderDestroy);
	avifRWData out = AVIF_DATA_EMPTY;
	if (!encoder || avifEncoderWrite(encoder.get(), img.get(), &out) != AVIF_RESULT_OK) return false;
	const bool written = writeBytesFile(path, std::span<const uint8_t>(out.data, out.size));
	avifRWDataFree(&out);
	return written;
}

/// Writes a gray HEIC with an 'nclx' color description of the code points @p cp and @p tc. Returns an error
/// message, which is "No HEVC encoder" when libheif has none.
std::string writeHeicWithNclx(const QString & path, int cp, int tc)
{
	std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
	heif_encoder * encoder = nullptr;
	if (heif_context_get_encoder_for_format(ctx.get(), heif_compression_HEVC, &encoder).code != heif_error_Ok)
	{
		return "No HEVC encoder";
	}
	std::unique_ptr<heif_encoder, decltype(&heif_encoder_release)> encoderGuard(encoder, heif_encoder_release);
	heif_image * img = nullptr;
	if (heif_image_create(kW, kH, heif_colorspace_RGB, heif_chroma_interleaved_RGB, &img).code != heif_error_Ok)
	{
		return "heif_image_create failed";
	}
	std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(img, heif_image_release);
	if (heif_image_add_plane(img, heif_channel_interleaved, kW, kH, 8).code != heif_error_Ok)
	{
		return "heif_image_add_plane failed";
	}
	size_t stride = 0;
	uint8_t * plane = heif_image_get_plane2(img, heif_channel_interleaved, &stride);
	for (int y = 0; y < kH; ++y)
		std::memset(plane + static_cast<size_t>(y) * stride, 128, static_cast<size_t>(kW) * 3);
	heif_color_profile_nclx * nclx = heif_nclx_color_profile_alloc();
	nclx->color_primaries = static_cast<heif_color_primaries>(cp);
	nclx->transfer_characteristics = static_cast<heif_transfer_characteristics>(tc);
	const heif_error set = heif_image_set_nclx_color_profile(img, nclx);
	heif_nclx_color_profile_free(nclx);
	if (set.code != heif_error_Ok) return "heif_image_set_nclx_color_profile failed";
	// libheif writes the image's nclx only when given options.
	std::unique_ptr<heif_encoding_options, decltype(&heif_encoding_options_free)> options(heif_encoding_options_alloc(),
	                                                                                      heif_encoding_options_free);
	if (heif_context_encode_image(ctx.get(), img, encoder, options.get(), nullptr).code != heif_error_Ok)
	{
		return "heif_context_encode_image failed";
	}
	if (heif_context_write_to_file(ctx.get(), path.toLocal8Bit().constData()).code != heif_error_Ok)
	{
		return "heif_context_write_to_file failed";
	}
	return {};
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
		QVERIFY2(m_renderer.initHeadless(), "No Vulkan device available (a software one such as lavapipe suffices)");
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
		    {"JPEG", ExportFormat::Jpeg}, {"JXL", ExportFormat::Jxl}, {"HEIC", ExportFormat::Heic},
		    {"AVIF", ExportFormat::Avif}, {"PNG", ExportFormat::Png}, {"WebP", ExportFormat::Webp},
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
		cfg.heicLossless = true;
		cfg.avifLossless = true;
		const auto enc = ImageCodec::encode(path, src, fmt, cfg);
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
		{
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		}
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(static_cast<int>(dec->geometry.orientation), orientation);
		// Some formats pad the stored pixels and crop them back (HEVC aligns HEIC to its block size), so
		// compare what is presented: the orientation, the cropped size and the pixels inside the crop.
		const PixelRect shown = dec->geometry.crop.value_or(PixelRect{0, 0, dec->primary.width, dec->primary.height});
		QCOMPARE(shown.width, src.primary.width);
		QCOMPARE(shown.height, src.primary.height);

		const ImageBuffer got = dec->primary.convertToRgba8();
		for (const auto [x, y] : {std::pair{8, 4}, std::pair{24, 4}, std::pair{8, 12}, std::pair{24, 12}})
		{
			for (int c = 0; c < 3; ++c)
			{
				const int expected = src.primary.constScanLine(y)[x * 4 + c];
				const int actual = got.constScanLine(shown.y + y)[(shown.x + x) * 4 + c];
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

	void testHeifGeometryMatchesLibheif_data()
	{
		QTest::addColumn<int>("orientation");
		for (int o = 1; o <= 8; ++o)
			QTest::newRow(qPrintable(QStringLiteral("orient_%1").arg(o))) << o;
	}

	/// libheif writes the orientation as 'irot'/'imir' and pads the image to the HEVC block size with a
	/// 'clap'. The stored pixels presented with the decoded geometry must equal libheif's own transformed
	/// decode, and exporting to a format without crop support writes just the presented region.
	void testHeifGeometryMatchesLibheif()
	{
		QFETCH(int, orientation);

		ImageDocument src;
		src.primary = makeQuadrantRgba8(32, 16);
		src.geometry.orientation = *orientationFromExif(orientation);
		const QString path = m_tmpDir.filePath(QStringLiteral("libheif_%1.heic").arg(orientation));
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
		QVERIFY2(dec->geometry.crop.has_value(), "Expected the encoder's padding 'clap'");
		const ImageBuffer presented = presentOnCpu(dec->primary.convertToRgba8(), dec->geometry);

		// Reference: libheif applying the transformations itself.
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		QVERIFY(heif_context_read_from_file(ctx.get(), path.toLocal8Bit().constData(), nullptr).code == heif_error_Ok);
		heif_image_handle * handle = nullptr;
		QVERIFY(heif_context_get_primary_image_handle(ctx.get(), &handle).code == heif_error_Ok);
		std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> handleGuard(handle,
		                                                                                     heif_image_handle_release);
		heif_image * img = nullptr;
		QVERIFY(heif_decode_image(handle, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGBA, nullptr).code ==
		        heif_error_Ok);
		std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(img, heif_image_release);
		int stride = 0;
		const uint8_t * plane = heif_image_get_plane_readonly(img, heif_channel_interleaved, &stride);
		QCOMPARE(presented.width, heif_image_get_width(img, heif_channel_interleaved));
		QCOMPARE(presented.height, heif_image_get_height(img, heif_channel_interleaved));
		for (int y = 0; y < presented.height; ++y)
		{
			QVERIFY2(std::memcmp(presented.constScanLine(y), plane + static_cast<size_t>(y) * stride,
			                     static_cast<size_t>(presented.width) * 4) == 0,
			         qPrintable(QStringLiteral("Row %1 differs from libheif's transformed decode").arg(y)));
		}

		// JPEG cannot store a crop: exporting writes the presented region and keeps the orientation.
		const QString jpegPath = m_tmpDir.filePath(QStringLiteral("libheif_%1.jpg").arg(orientation));
		ExportSettings jpegCfg{};
		jpegCfg.jpegQuality = 100;
		const auto reenc = ImageCodec::encode(jpegPath, *dec, ExportFormat::Jpeg, jpegCfg);
		QVERIFY2(reenc.has_value(), reenc.has_value() ? "" : reenc.error().c_str());
		const auto jpeg = ImageCodec::decode(jpegPath);
		QVERIFY2(jpeg.has_value(), jpeg.has_value() ? "" : jpeg.error().c_str());
		QCOMPARE(jpeg->primary.width, dec->geometry.crop->width);
		QCOMPARE(jpeg->primary.height, dec->geometry.crop->height);
		QVERIFY(!jpeg->geometry.crop.has_value());
		QCOMPARE(static_cast<int>(jpeg->geometry.orientation), orientation);
	}

	/// AVIF transformations apply in the order MIAF requires: 'clap' on the stored pixels, then 'irot', then
	/// 'imir'.
	void testAvifCropAndOrientation()
	{
		const ImageBuffer stored = makeQuadrantRgba8(32, 16);
		std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
		    avifImageCreate(32, 16, 8, AVIF_PIXEL_FORMAT_YUV444), avifImageDestroy);
		QVERIFY(img);
		avifRGBImage rgb{};
		avifRGBImageSetDefaults(&rgb, img.get());
		rgb.format = AVIF_RGB_FORMAT_RGBA;
		rgb.pixels = const_cast<uint8_t *>(stored.rawData());
		rgb.rowBytes = static_cast<uint32_t>(stored.strideBytes);
		QCOMPARE(avifImageRGBToYUV(img.get(), &rgb), AVIF_RESULT_OK);

		const avifCropRect rect{8, 4, 16, 8};
		avifDiagnostics diag{};
		QVERIFY(avifCleanApertureBoxFromCropRect(&img->clap, &rect, 32, 16, &diag));
		img->irot.angle = 1; // 90° anti-clockwise
		img->imir.axis = 1;  // then exchange left and right
		img->transformFlags = AVIF_TRANSFORM_CLAP | AVIF_TRANSFORM_IROT | AVIF_TRANSFORM_IMIR;

		std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> encoder(avifEncoderCreate(), avifEncoderDestroy);
		QVERIFY(encoder);
		encoder->quality = AVIF_QUALITY_LOSSLESS;
		avifRWData out = AVIF_DATA_EMPTY;
		QCOMPARE(avifEncoderWrite(encoder.get(), img.get(), &out), AVIF_RESULT_OK);
		const QString path = m_tmpDir.filePath(QStringLiteral("clap_irot_imir.avif"));
		const bool written = writeBytesFile(path, std::span<const uint8_t>(out.data, out.size));
		avifRWDataFree(&out);
		QVERIFY(written);

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.width, 32);
		QCOMPARE(dec->primary.height, 16);
		QVERIFY(dec->geometry.crop.has_value());
		QCOMPARE(dec->geometry.crop->x, 8);
		QCOMPARE(dec->geometry.crop->y, 4);
		QCOMPARE(dec->geometry.crop->width, 16);
		QCOMPARE(dec->geometry.crop->height, 8);
		// Rotating 90° anti-clockwise moves the top-left corner to the bottom left, mirroring left-right then to
		// the bottom right: the top-left and bottom-right corners swap, a transverse.
		QCOMPARE(static_cast<int>(dec->geometry.orientation), static_cast<int>(Orientation::Transverse));

		const auto probe = ImageCodec::probe(path);
		QVERIFY2(probe.has_value(), probe.has_value() ? "" : probe.error().c_str());
		QCOMPARE(probe->width, 8);
		QCOMPARE(probe->height, 16);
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
		QVERIFY(dec->ignored.empty());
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
		QVERIFY(dec->ignored.empty());
		renderAndCheckRed(m_renderer, *dec, displayP3);
	}

	void testUnappliedCicpReported_data()
	{
		QTest::addColumn<bool>("heic");
		QTest::addColumn<int>("primaries");
		QTest::addColumn<int>("transfer");
		QTest::addColumn<QStringList>("expected");
		for (const bool heic : {false, true})
		{
			const char * fmt = heic ? "HEIC" : "AVIF";
			QTest::newRow(qPrintable(QStringLiteral("%1_sRGB").arg(QLatin1StringView(fmt))))
			    << heic << 1 << 13 << QStringList{};
			QTest::newRow(qPrintable(QStringLiteral("%1_P3_linear").arg(QLatin1StringView(fmt))))
			    << heic << 12 << 8 << QStringList{};
			QTest::newRow(qPrintable(QStringLiteral("%1_BT2020_PQ").arg(QLatin1StringView(fmt))))
			    << heic << 9 << 16 << QStringList{QStringLiteral("transfer function PQ (shown as sRGB)")};
			QTest::newRow(qPrintable(QStringLiteral("%1_DCI_HLG").arg(QLatin1StringView(fmt))))
			    << heic << 11 << 18
			    << QStringList{QStringLiteral("color primaries DCI-P3 (shown as sRGB)"),
			                   QStringLiteral("transfer function HLG (shown as sRGB)")};
		}
	}

	/// A color description by CICP code points that Clona does not apply is reported, not dropped silently.
	void testUnappliedCicpReported()
	{
		QFETCH(bool, heic);
		QFETCH(int, primaries);
		QFETCH(int, transfer);
		QFETCH(QStringList, expected);

		const QString path = m_tmpDir.filePath(
		    QStringLiteral("cicp_%1.%2")
		        .arg(QTest::currentDataTag(), heic ? QStringLiteral("heic") : QStringLiteral("avif")));
		if (heic)
		{
			const std::string err = writeHeicWithNclx(path, primaries, transfer);
			if (err == "No HEVC encoder") QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
			QVERIFY2(err.empty(), err.c_str());
		}
		else
		{
			QVERIFY(writeAvifWithCicp(path, primaries, transfer));
		}

		const auto dec = ImageCodec::decode(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->color.iccProfile.empty());
		QStringList ignored;
		for (const std::string & feature : dec->ignored)
			ignored << QString::fromStdString(feature);
		QCOMPARE(ignored, expected);
		QCOMPARE(dec->color.isLinear, transfer == 8);
	}
};

QTEST_GUILESS_MAIN(TestCodecRoundtrip)
#include "test_codec_roundtrip.moc"
