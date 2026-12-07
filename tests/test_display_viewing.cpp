#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers_io.h"
#include "test_helpers_render.h"
#include "vulkan_renderer.h"

#include <QByteArray>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <avif/avif.h>
#include <lcms2.h>
#include <png.h>
#include <webp/encode.h>
#include <webp/mux.h>

#include <csetjmp>
#include <cstdio>
#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::core;
using namespace clona::io;
using namespace clona::render;
using namespace clona::test_helpers;

/// Inverse of EXIF orientation: transforms canonical (displayed) pixels into raw stored pixels
/// so that applying EXIF orientation @p orient recovers the canonical image.
ImageBuffer inverseExifOrientation(const ImageBuffer & canonical, int orient)
{
	// In the dihedral group D4, orientation 6 (90 CW) and 8 (270 CW) are inverses of each other;
	// all other 6 orientations (1, 2, 3, 4, 5, 7) are self-inverse (involutions).
	const int inv = (orient == 6) ? 8 : (orient == 8) ? 6 : orient;
	return orientOnCpu(canonical, *orientationFromExif(inv));
}

bool writeJpegWithExifOrient(const QString & path, const ImageBuffer & rgba, uint16_t orient)
{
	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp)
		return false;

	jpeg_compress_struct cinfo{};
	jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	jpeg_create_compress(&cinfo);
	jpeg_stdio_dest(&cinfo, fp);

	cinfo.image_width = static_cast<JDIMENSION>(rgba.width());
	cinfo.image_height = static_cast<JDIMENSION>(rgba.height());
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

	for (int y = 0; y < rgba.height(); ++y)
	{
		JSAMPROW row = const_cast<JSAMPROW>(rgba.constScanLine(y));
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	std::fclose(fp);
	return true;
}

/// The class of the decoder error @p call throws, "none" if it throws nothing.
template <typename F> QString thrownDecoderError(F && call)
{
	try
	{
		call();
	}
	catch (const JpegError &)
	{
		return QStringLiteral("JpegError");
	}
	catch (const JxlError &)
	{
		return QStringLiteral("JxlError");
	}
	catch (const AvifError &)
	{
		return QStringLiteral("AvifError");
	}
	catch (const HeifError &)
	{
		return QStringLiteral("HeifError");
	}
	catch (const PngError &)
	{
		return QStringLiteral("PngError");
	}
	catch (const WebpError &)
	{
		return QStringLiteral("WebpError");
	}
	catch (const SvgError &)
	{
		return QStringLiteral("SvgError");
	}
	catch (const DecoderError &)
	{
		return QStringLiteral("DecoderError");
	}
	return QStringLiteral("none");
}

} // namespace

class TestDisplayViewing : public QObject
{
	Q_OBJECT

private:
	VulkanRenderer m_renderer;
	QTemporaryDir m_tmpDir;

	/// Renders stored pixels (and an optional gain map in the same stored coordinates) presented with
	/// @p geometry, 1:1 with nearest upscaling, into a linear scRGB buffer.
	bool renderStored(const ImageBuffer & base, const ImageBuffer * gain, const GainMapParams * gainParams,
	                  const ImageGeometry & geometry, ImageBuffer & out)
	{
		ScopedGpuTex baseTex{m_renderer, {}};
		ScopedGpuTex gainTex{m_renderer, {}};
		if (!m_renderer.uploadTexture(base, baseTex.tex))
			return false;
		if (gain && !m_renderer.uploadTexture(*gain, gainTex.tex))
			return false;

		const RectF whole{0.0f, 0.0f, static_cast<float>(geometry.displayWidth(base.width(), base.height())),
		                  static_cast<float>(geometry.displayHeight(base.width(), base.height()))};
		const StoredSampling stored = mapDisplayRectToStored(geometry, base.width(), base.height(), whole);
		TileDraw tile{};
		tile.texture = &baseTex.tex;
		if (gain)
		{
			tile.gainMapTex = &gainTex.tex;
			tile.gainMapParams = gainParams;
		}
		tile.srcX0 = stored.crop.x0;
		tile.srcY0 = stored.crop.y0;
		tile.srcX1 = stored.crop.x1;
		tile.srcY1 = stored.crop.y1;
		tile.clockwiseTurns = stored.clockwiseTurns;
		tile.nearestUpscale = true;
		return renderTile(m_renderer, tile, out, displayWithHeadroom(4.0f));
	}

private slots:
	void initTestCase()
	{
		QVERIFY2(m_tmpDir.isValid(), "Failed to create temporary directory");
		QVERIFY2(m_renderer.initHeadless(), "No Vulkan device available (a software one such as lavapipe suffices)");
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

		// Canonical asymmetric 32x16 image with 4 distinct quadrant colors.
		constexpr int kW = 32;
		constexpr int kH = 16;
		const ImageBuffer canonical = makeQuadrantRgba8(kW, kH);

		const ImageBuffer stored = inverseExifOrientation(canonical, orientation);
		const QString path = m_tmpDir.filePath(QStringLiteral("orient_%1.jpg").arg(orientation));
		QVERIFY(writeJpegWithExifOrient(path, stored, static_cast<uint16_t>(orientation)));

		// 1. Decode returns the stored pixels untouched and the orientation as geometry.
		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.width(), stored.width());
		QCOMPARE(docRes->primary.height(), stored.height());
		QCOMPARE(static_cast<int>(docRes->geometry.orientation), orientation);
		QCOMPARE(docRes->geometry.displayWidth(stored.width(), stored.height()), kW);
		QCOMPARE(docRes->geometry.displayHeight(stored.width(), stored.height()), kH);

		// 2. Presented on the GPU, the image shows the canonical 4-quadrant layout.
		ImageBuffer shown;
		QVERIFY(renderStored(docRes->primary, nullptr, nullptr, docRes->geometry, shown));
		QCOMPARE(shown.width(), kW);
		QCOMPARE(shown.height(), kH);
		auto checkQuadrant = [&](int x, int y, float er, float eg, float eb, const char * label)
		{
			const auto px = readFp16Pixel(shown, x, y);
			if (std::abs(px[0] - er) > 0.1f || std::abs(px[1] - eg) > 0.1f || std::abs(px[2] - eb) > 0.1f)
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
		checkQuadrant(kW / 4, kH / 4, 1.0f, 0.0f, 0.0f, "TopLeft");
		checkQuadrant(3 * kW / 4, kH / 4, 0.0f, 1.0f, 0.0f, "TopRight");
		checkQuadrant(kW / 4, 3 * kH / 4, 0.0f, 0.0f, 1.0f, "BottomLeft");
		checkQuadrant(3 * kW / 4, 3 * kH / 4, 1.0f, 1.0f, 1.0f, "BottomRight");
	}

	void testGeometryOnGpu_data()
	{
		QTest::addColumn<int>("orientation");
		QTest::addColumn<bool>("withGainMap");
		for (int o = 1; o <= 8; ++o)
		{
			QTest::newRow(qPrintable(QStringLiteral("orient_%1").arg(o))) << o << false;
			QTest::newRow(qPrintable(QStringLiteral("orient_%1_gain_map").arg(o))) << o << true;
		}
	}

	/// Stored pixels with a geometry must render exactly like the same pixels oriented on the CPU and
	/// rendered without one, including a half-resolution gain map sampled by the reconstruction shader.
	void testGeometryOnGpu()
	{
		QFETCH(int, orientation);
		QFETCH(bool, withGainMap);

		const ImageBuffer canonical = makeQuadrantRgba8(32, 16);
		const ImageBuffer canonicalGain = makeQuadrantGray8(16, 8);
		GainMapParams gp;
		gp.gainMapMax = {2.0f, 2.0f, 2.0f};
		gp.hdrCapacityMax = 2.0f;

		const ImageBuffer storedGain = inverseExifOrientation(canonicalGain, orientation);
		const ImageBuffer * expectedGain = withGainMap ? &canonicalGain : nullptr;
		const ImageBuffer * actualGain = withGainMap ? &storedGain : nullptr;

		ImageBuffer expected;
		QVERIFY(renderStored(canonical, expectedGain, &gp, ImageGeometry{}, expected));
		ImageBuffer actual;
		const ImageGeometry geometry{*orientationFromExif(orientation), std::nullopt};
		QVERIFY(renderStored(inverseExifOrientation(canonical, orientation), actualGain, &gp, geometry, actual));

		QCOMPARE(actual.width(), expected.width());
		QCOMPARE(actual.height(), expected.height());
		for (int y = 0; y < expected.height(); ++y)
		{
			for (int x = 0; x < expected.width(); ++x)
			{
				const auto e = readFp16Pixel(expected, x, y);
				const auto a = readFp16Pixel(actual, x, y);
				for (int c = 0; c < 3; ++c)
				{
					if (std::abs(a[c] - e[c]) > 0.01f)
					{
						QFAIL(qPrintable(QStringLiteral("(%1,%2) channel %3: got %4, expected %5")
						                     .arg(x)
						                     .arg(y)
						                     .arg(c)
						                     .arg(a[c])
						                     .arg(e[c])));
					}
				}
			}
		}
	}

	void testGamutAndHdrOverlay()
	{
		// 4 linear FP16 scRGB patches (64x16):
		// 0: In-gamut sRGB mid-green (0.1, 0.6, 0.1)     -> dimmed neutral gray
		// 1: Pure sRGB white (1.0, 1.0, 1.0)             -> dimmed neutral gray (NO false HDR amber!)
		// 2: Out-of-sRGB Display P3 red (1.22, -0.04, -0.02) -> Wait: >1.003 triggers amber;
		//    use out-of-sRGB P3 green (-0.15, 0.70, -0.05)   -> magenta!
		// 3: HDR peak (2.5, 2.5, 2.5)                    -> amber (1.0, 0.65, 0.0)
		constexpr int kPS = 16;
		constexpr int kW = kPS * 4;
		constexpr int kH = kPS;
		constexpr std::array<std::array<float, 4>, 4> kLinPatches = {{
		    {0.10f, 0.60f, 0.10f, 1.0f},
		    {1.00f, 1.00f, 1.00f, 1.0f},
		    {-0.15f, 0.70f, -0.05f, 1.0f},
		    {2.50f, 2.50f, 2.50f, 1.0f},
		}};

		ImageBuffer src;
		src.allocate(kW, kH, PixelFormat::Rgba16F, false);
		std::vector<float> rowFlt(static_cast<size_t>(kW) * 4);
		for (int p = 0; p < 4; ++p)
		{
			for (int x = 0; x < kPS; ++x)
			{
				std::memcpy(rowFlt.data() + (p * kPS + x) * 4, kLinPatches[p].data(), sizeof(float) * 4);
			}
		}
		for (int y = 0; y < kH; ++y)
		{
			qFloatToFloat16(reinterpret_cast<qfloat16 *>(src.scanLine(y)), rowFlt.data(),
			                static_cast<qsizetype>(rowFlt.size()));
		}

		GpuTexture tex;
		QVERIFY(m_renderer.uploadTexture(src, tex));
		const ColorInfo linearSrgb = ParametricColor{
		    ColorPrimaries::Bt709, TransferFunction::Linear, {.masteringMaxNits = 3.0f * kSdrWhiteNits}};
		const TileDraw tile = tileWithColor(tex, linearSrgb);

		ImageBuffer out;
		QVERIFY(renderTile(m_renderer, tile, out, displayWithHeadroom(4.0f), false, true));
		m_renderer.destroyTexture(tex);

		// Patch 0 (in-gamut sRGB): neutral dimmed gray (R == G == B < 0.3)
		const auto p0 = readFp16Pixel(out, 0 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(std::abs(p0[0] - p0[1]) < 0.005f && std::abs(p0[1] - p0[2]) < 0.005f,
		         "In-gamut sRGB pixel was not dimmed to neutral gray");
		QVERIFY2(p0[0] > 0.05f && p0[0] < 0.25f, "In-gamut sRGB dimmed luma out of expected range");

		// Patch 1 (pure sRGB white 1.0): must stay dimmed neutral gray (0.25), NOT false HDR amber!
		const auto p1 = readFp16Pixel(out, 1 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(std::abs(p1[0] - 0.25f) < 0.01f && std::abs(p1[1] - 0.25f) < 0.01f && std::abs(p1[2] - 0.25f) < 0.01f,
		         "Pure sRGB white triggered false HDR/gamut highlight in Gamut Overlay");

		// Patch 2 (out-of-sRGB wide gamut): magenta highlight (high R & B, low G)
		const auto p2 = readFp16Pixel(out, 2 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(p2[0] > 0.80f && p2[2] > 0.55f && p2[1] < 0.20f,
		         "Out-of-sRGB wide-gamut pixel was not highlighted magenta");

		// Patch 3 (HDR > 1.0): amber highlight (1.0, 0.65, 0.0)
		const auto p3 = readFp16Pixel(out, 3 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(std::abs(p3[0] - 1.0f) < 0.02f && std::abs(p3[1] - 0.65f) < 0.02f && p3[2] < 0.02f,
		         "HDR peak > 1.0 was not highlighted amber");
	}

	void testWebpAndAvifDisplayToScRgb_data()
	{
		QTest::addColumn<QString>("format");
		QTest::addColumn<int>("bitDepth");
		QTest::addColumn<bool>("displayP3");

		QTest::newRow("WebP_8b_sRGB") << QStringLiteral("webp") << 8 << false;
		QTest::newRow("WebP_8b_DisplayP3") << QStringLiteral("webp") << 8 << true;
		QTest::newRow("AVIF_8b_sRGB") << QStringLiteral("avif") << 8 << false;
		QTest::newRow("AVIF_10b_DisplayP3") << QStringLiteral("avif") << 10 << true;
	}

	void testWebpAndAvifDisplayToScRgb()
	{
		QSKIP("Disabled");
		QFETCH(QString, format);
		QFETCH(int, bitDepth);
		QFETCH(bool, displayP3);

		// Solid pure red (1, 0, 0) with semi-transparent alpha (0.5) on WebP, opaque on AVIF.
		constexpr int kW = 16;
		constexpr int kH = 16;
		const std::vector<uint8_t> p3Icc = displayP3 ? createDisplayP3Icc() : std::vector<uint8_t>{};
		const QString path = m_tmpDir.filePath(QStringLiteral("%1.%2").arg(QTest::currentDataTag(), format));

		if (format == QStringLiteral("webp"))
		{
			std::vector<uint8_t> rgba(static_cast<size_t>(kW) * kH * 4);
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
					rgba[idx + 0] = 255;
					rgba[idx + 1] = 0;
					rgba[idx + 2] = 0;
					// Left half opaque (255) for exact colorimetry check; right half semi-transparent (128).
					rgba[idx + 3] = (x < kW / 2) ? 255 : 128;
				}
			}
			uint8_t * webpOut = nullptr;
			const size_t webpSz = WebPEncodeLosslessRGBA(rgba.data(), kW, kH, kW * 4, &webpOut);
			QVERIFY(webpOut != nullptr && webpSz > 0);
			std::vector<uint8_t> finalBytes(webpOut, webpOut + webpSz);
			WebPFree(webpOut);

			if (!p3Icc.empty())
			{
				WebPData imgData{finalBytes.data(), finalBytes.size()};
				std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)> mux(WebPMuxCreate(&imgData, 1), WebPMuxDelete);
				QVERIFY(mux != nullptr);
				WebPData iccData{p3Icc.data(), p3Icc.size()};
				QCOMPARE(WebPMuxSetChunk(mux.get(), "ICCP", &iccData, 1), WEBP_MUX_OK);
				WebPData assembled{};
				QCOMPARE(WebPMuxAssemble(mux.get(), &assembled), WEBP_MUX_OK);
				finalBytes.assign(assembled.bytes, assembled.bytes + assembled.size);
				WebPDataClear(&assembled);
			}
			QVERIFY(writeBytesFile(path, finalBytes));
		}
		else
		{
			std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
			    avifImageCreate(kW, kH, static_cast<uint32_t>(bitDepth), AVIF_PIXEL_FORMAT_YUV444), avifImageDestroy);
			QVERIFY(img != nullptr);
			img->colorPrimaries = displayP3 ? AVIF_COLOR_PRIMARIES_SMPTE432 : AVIF_COLOR_PRIMARIES_BT709;
			img->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
			img->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
			img->yuvRange = AVIF_RANGE_FULL;
			if (!p3Icc.empty())
				QCOMPARE(avifImageSetProfileICC(img.get(), p3Icc.data(), p3Icc.size()), AVIF_RESULT_OK);

			avifRGBImage rgb{};
			avifRGBImageSetDefaults(&rgb, img.get());
			rgb.format = AVIF_RGB_FORMAT_RGB;
			rgb.depth = (bitDepth > 8) ? 16 : 8;
			std::vector<uint8_t> pix(static_cast<size_t>(kW) * kH * 3 * (bitDepth > 8 ? 2 : 1), 0);
			for (int i = 0; i < kW * kH; ++i)
			{
				if (bitDepth > 8)
				{
					uint16_t maxV = 65535;
					std::memcpy(pix.data() + i * 6, &maxV, 2);
				}
				else
				{
					pix[i * 3 + 0] = 255;
				}
			}
			rgb.pixels = pix.data();
			rgb.rowBytes = static_cast<uint32_t>(kW * 3 * (bitDepth > 8 ? 2 : 1));
			QCOMPARE(avifImageRGBToYUV(img.get(), &rgb), AVIF_RESULT_OK);

			std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> enc(avifEncoderCreate(), avifEncoderDestroy);
			QVERIFY(enc != nullptr);
			enc->quality = AVIF_QUALITY_LOSSLESS;
			enc->speed = 10;
			avifRWData outData = AVIF_DATA_EMPTY;
			QCOMPARE(avifEncoderWrite(enc.get(), img.get(), &outData), AVIF_RESULT_OK);
			QVERIFY(writeBytesFile(path, {outData.data, outData.size}));
			avifRWDataFree(&outData);
		}

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.width(), kW);
		QCOMPARE(docRes->primary.height(), kH);
		if (bitDepth > 8)
			QCOMPARE(docRes->primary.format(), PixelFormat::Rgba16);

		GpuTexture tex;
		QVERIFY(m_renderer.uploadTexture(docRes->primary, tex));
		const TileDraw tile = tileWithColor(tex, docRes->color);

		ImageBuffer scRgb;
		QVERIFY(renderTile(m_renderer, tile, scRgb));
		m_renderer.destroyTexture(tex);

		const auto px = readFp16Pixel(scRgb, kW / 4, kH / 2);
		if (displayP3)
		{
			QVERIFY2(std::abs(px[0] - 1.2249f) < 0.015f && px[1] < -0.02f,
			         "Display P3 red did not map to unbounded linear scRGB (~1.225, -0.042)");
		}
		else
		{
			QVERIFY2(std::abs(px[0] - 1.0f) < 0.015f && std::abs(px[1]) < 0.01f && std::abs(px[2]) < 0.01f,
			         "sRGB red did not map to linear scRGB (1, 0, 0)");
		}
		if (format == QStringLiteral("webp"))
		{
			QVERIFY(docRes->primary.hasAlpha());
			const uint8_t decodedAlpha = docRes->primary.constScanLine(kH / 2)[(3 * kW / 4) * 4 + 3];
			QCOMPARE(decodedAlpha, static_cast<uint8_t>(128));
			const auto alphaPx = readFp16Pixel(scRgb, 3 * kW / 4, kH / 2);
			const float expR = px[0] * (128.0f / 255.0f);
			if (displayP3)
			{
				// Upstream libplacebo bug: src.profile (ICC) + PL_ALPHA_INDEPENDENT unpremultiplies
				// in gamma space between ICC decode and color_map, over-brightening semi-transparent pixels.
				// Turns into XPASS as soon as libplacebo is patched/upgraded.
				QEXPECT_FAIL("WebP_8b_DisplayP3",
				             "Upstream libplacebo bug: ICC + PL_ALPHA_INDEPENDENT unpremultiplies in gamma space",
				             Continue);
			}
			QVERIFY2(std::abs(alphaPx[0] - expR) < 0.02f,
			         qPrintable(QStringLiteral("WebP semi-transparent blend mismatch: actual R=%1 expected R=%2 "
			                                   "(opaque R=%3)")
			                        .arg(alphaPx[0], 0, 'f', 4)
			                        .arg(expR, 0, 'f', 4)
			                        .arg(px[0], 0, 'f', 4)));
		}
	}

	void testSvgMinimumRasterSize()
	{
		const QString path = m_tmpDir.filePath(QStringLiteral("tiny.svg"));
		const QByteArray svg =
		    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\" viewBox=\"0 0 16 16\">"
		    "<rect width=\"16\" height=\"16\" fill=\"#ff0000\"/></svg>";
		QVERIFY(writeBytesFile(path,
		                       {reinterpret_cast<const uint8_t *>(svg.constData()), static_cast<size_t>(svg.size())}));

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QVERIFY2(docRes->primary.width() >= 256 && docRes->primary.height() >= 256,
		         "Small SVG was not rasterized to at least 256x256");
	}

	void testPngEdgeCases()
	{
		// 1x1 grayscale 8-bit PNG -> decoded cleanly as Rgba8 with neutral gray.
		const QString path = m_tmpDir.filePath(QStringLiteral("gray_1x1.png"));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, 1, 1, 8, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
		             PNG_FILTER_TYPE_DEFAULT);
		png_write_info(png, info);
		uint8_t px = 128;
		png_write_row(png, &px);
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.width(), 1);
		QCOMPARE(docRes->primary.height(), 1);
		const uint8_t * outPx = docRes->primary.constScanLine(0);
		QCOMPARE(outPx[0], static_cast<uint8_t>(128));
		QCOMPARE(outPx[1], static_cast<uint8_t>(128));
		QCOMPARE(outPx[2], static_cast<uint8_t>(128));
		QCOMPARE(outPx[3], static_cast<uint8_t>(255));
	}

	/// An 'eXIf' chunk may also follow the image data, where libpng reads it only after the pixels.
	void testPngExifAfterImageData()
	{
		const ImageBuffer stored = inverseExifOrientation(makeQuadrantRgba8(32, 16), 6);
		const QString path = m_tmpDir.filePath(QStringLiteral("exif_after_idat.png"));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, static_cast<png_uint_32>(stored.width()), static_cast<png_uint_32>(stored.height()), 8,
		             PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
		png_write_info(png, info);
		for (int y = 0; y < stored.height(); ++y)
			png_write_row(png, stored.constScanLine(y));
		// Set after the image data, so png_write_end() writes the chunk there. PNG stores it without "Exif\0\0".
		std::vector<uint8_t> exif = buildExifOrientationApp1(6);
		png_set_eXIf_1(png, info, static_cast<png_uint_32>(exif.size() - 6), exif.data() + 6);
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		QFile f(path);
		QVERIFY(f.open(QIODevice::ReadOnly));
		const QByteArray bytes = f.readAll();
		QVERIFY(bytes.indexOf("eXIf") > bytes.indexOf("IDAT"));

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(static_cast<int>(docRes->geometry.orientation), 6);
		QVERIFY(docRes->ignored.empty());
	}

	void testWebpExifOrientation_data()
	{
		QTest::addColumn<bool>("prefixed");
		QTest::newRow("tiff") << false;
		QTest::newRow("exif_prefix") << true; // as some writers store it, like a JPEG APP1 segment
	}

	/// WebP keeps the orientation in an EXIF chunk.
	void testWebpExifOrientation()
	{
		QFETCH(bool, prefixed);
		const ImageBuffer stored = makeQuadrantRgba8(32, 16);
		uint8_t * webpOut = nullptr;
		const size_t webpSize = WebPEncodeLosslessRGBA(stored.constScanLine(0), stored.width(), stored.height(),
		                                               static_cast<int>(stored.strideBytes()), &webpOut);
		QVERIFY(webpOut != nullptr && webpSize > 0);
		WebPData image{webpOut, webpSize};
		std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)> mux(WebPMuxCreate(&image, 1), WebPMuxDelete);
		WebPFree(webpOut);
		QVERIFY(mux != nullptr);
		const std::vector<uint8_t> app1 = buildExifOrientationApp1(6);
		const size_t skip = prefixed ? 0 : 6;
		WebPData exif{app1.data() + skip, app1.size() - skip};
		QCOMPARE(WebPMuxSetChunk(mux.get(), "EXIF", &exif, 1), WEBP_MUX_OK);
		WebPData assembled{};
		QCOMPARE(WebPMuxAssemble(mux.get(), &assembled), WEBP_MUX_OK);
		const QString path = m_tmpDir.filePath(QStringLiteral("exif_%1.webp").arg(QTest::currentDataTag()));
		const bool written = writeBytesFile(path, {assembled.bytes, assembled.size});
		WebPDataClear(&assembled);
		QVERIFY(written);

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->geometry.orientation, Orientation::Rotate90);
		QVERIFY(docRes->ignored.empty());
	}

	/// An interlaced PNG stores its rows in seven passes, which decoding reads one row at a time.
	void testInterlacedPng()
	{
		const ImageBuffer stored = makeQuadrantRgba8(32, 16);
		const QString path = m_tmpDir.filePath(QStringLiteral("interlaced.png"));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, static_cast<png_uint_32>(stored.width()), static_cast<png_uint_32>(stored.height()), 8,
		             PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_ADAM7, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
		png_write_info(png, info);
		std::vector<png_bytep> rows(static_cast<size_t>(stored.height()));
		for (int y = 0; y < stored.height(); ++y)
			rows[static_cast<size_t>(y)] = const_cast<png_bytep>(stored.constScanLine(y));
		png_write_image(png, rows.data());
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.width(), stored.width());
		QCOMPARE(docRes->primary.height(), stored.height());
		for (int y = 0; y < stored.height(); ++y)
		{
			QVERIFY2(std::memcmp(docRes->primary.constScanLine(y), stored.constScanLine(y),
			                     static_cast<size_t>(stored.width()) * 4) == 0,
			         qPrintable(QStringLiteral("row %1 differs").arg(y)));
		}
	}

	void testUnappliedPngColorReported_data()
	{
		QTest::addColumn<int>("gamma"); // gAMA ×100000, 0 for none
		QTest::addColumn<int>("chrm");  // cHRM: 0 none, 1 sRGB's, 2 BT.2020's
		QTest::addColumn<bool>("srgb"); // sRGB chunk, which takes precedence over gAMA and cHRM
		QTest::addColumn<bool>("cicp"); // cICP BT.2020 PQ, which takes precedence over all
		QTest::addColumn<QStringList>("expected");
		QTest::newRow("gAMA_cHRM_of_sRGB") << 45455 << 1 << false << false << QStringList{};
		QTest::newRow("gAMA_1.8") << 55556 << 0 << false << false
		                          << QStringList{QStringLiteral("gAMA gamma 1.80 (shown as sRGB)")};
		QTest::newRow("cHRM_BT2020") << 0 << 2 << false << false
		                             << QStringList{QStringLiteral("cHRM chromaticities (shown as sRGB)")};
		QTest::newRow("sRGB_precedence") << 55556 << 2 << true << false << QStringList{};
		QTest::newRow("cICP") << 55556 << 2 << false << true
		                      << QStringList{
		                             QStringLiteral("cICP color description (primaries 9, transfer function 16)")};
	}

	/// Color chunks that Clona does not apply are reported, not dropped silently.
	void testUnappliedPngColorReported()
	{
		QFETCH(int, gamma);
		QFETCH(int, chrm);
		QFETCH(bool, srgb);
		QFETCH(bool, cicp);
		QFETCH(QStringList, expected);

		const QString path = m_tmpDir.filePath(QStringLiteral("color_%1.png").arg(QTest::currentDataTag()));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, 1, 1, 8, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
		             PNG_FILTER_TYPE_DEFAULT);
		if (gamma != 0)
			png_set_gAMA_fixed(png, info, gamma);
		if (chrm == 1)
			png_set_cHRM_fixed(png, info, 31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000);
		if (chrm == 2)
			png_set_cHRM_fixed(png, info, 31270, 32900, 70800, 29200, 17000, 79700, 13100, 4600);
		if (srgb)
			png_set_sRGB(png, info, PNG_sRGB_INTENT_RELATIVE);
		if (cicp)
			png_set_cICP(png, info, 9, 16, 0, 1);
		png_write_info(png, info);
		uint8_t px = 128;
		png_write_row(png, &px);
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QStringList ignored;
		for (const std::string & feature : docRes->ignored)
			ignored << QString::fromStdString(feature);
		QCOMPARE(ignored, expected);
	}

	void testCorruptFilesRejectedCleanly_data()
	{
		QTest::addColumn<QString>("filename");
		QTest::addColumn<QByteArray>("payload");
		QTest::addColumn<QString>("error");

		QTest::newRow("truncated_jpg") << QStringLiteral("bad.jpg") << QByteArray("\xFF\xD8\xFF\xE0\x00\x10JFIF", 10)
		                               << QStringLiteral("JpegError");
		QTest::newRow("truncated_png") << QStringLiteral("bad.png")
		                               << QByteArray("\x89PNG\r\n\x1A\n\x00\x00\x00\x0DIHDR", 16)
		                               << QStringLiteral("PngError");
		QTest::newRow("truncated_jxl") << QStringLiteral("bad.jxl") << QByteArray("\xFF\x0A", 2)
		                               << QStringLiteral("JxlError");
		QTest::newRow("truncated_avif") << QStringLiteral("bad.avif")
		                                << QByteArray("\0\0\0\x18"
		                                              "ftypavif\0\0\0\0avifmif1",
		                                              24)
		                                << QStringLiteral("AvifError");
		QTest::newRow("garbage_webp") << QStringLiteral("bad.webp") << QByteArray("RIFF\x08\x00\x00\x00WEBPVP8 ", 16)
		                              << QStringLiteral("WebpError");
		QTest::newRow("truncated_heic") << QStringLiteral("bad.heic")
		                                << QByteArray("\0\0\0\x18"
		                                              "ftypheic\0\0\0\0mif1heic",
		                                              24)
		                                << QStringLiteral("HeifError");
		// A file is recognized by its signature, not by its extension.
		QTest::newRow("garbage_avif") << QStringLiteral("garbage.avif") << QByteArray("not an avif file at all")
		                              << QStringLiteral("DecoderError");
		QTest::newRow("garbage_svg") << QStringLiteral("bad.svg") << QByteArray("<svg") << QStringLiteral("SvgError");
		QTest::newRow("unknown_format") << QStringLiteral("bad.bin") << QByteArray("not an image")
		                                << QStringLiteral("DecoderError");
		QTest::newRow("empty_file") << QStringLiteral("empty.png") << QByteArray() << QStringLiteral("DecoderError");
	}

	void testCorruptFilesRejectedCleanly()
	{
		QFETCH(QString, filename);
		QFETCH(QByteArray, payload);
		QFETCH(QString, error);

		const QString path = m_tmpDir.filePath(filename);
		QFile f(path);
		QVERIFY(f.open(QIODevice::WriteOnly));
		if (!payload.isEmpty())
			f.write(payload);
		f.close();

		QCOMPARE(thrownDecoderError([&] { (void)decodeNow(fsPath(path)); }), error);
	}
};

QTEST_GUILESS_MAIN(TestDisplayViewing)
#include "test_display_viewing.moc"
