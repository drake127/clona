#include "display_color_backend.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers.h"
#include "view_layout.h"
#include "vulkan_renderer.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <avif/avif.h>
#include <jxl/encode.h>
#include <jxl/encode_cxx.h>
#include <lcms2.h>
#include <libplacebo/config.h>
#include <png.h>

#include <csetjmp>
#include <cstdio>
#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::test_helpers;
using TexGuard = ScopedGpuTex;

bool writePng16(const QString & path, int w, int h, const std::vector<uint16_t> & rgb16)
{
	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp)
		return false;
	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	png_infop info = png ? png_create_info_struct(png) : nullptr;
	if (!png || !info || setjmp(png_jmpbuf(png)))
	{
		if (png)
			png_destroy_write_struct(&png, &info);
		std::fclose(fp);
		return false;
	}
	png_init_io(png, fp);
	png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 16, PNG_COLOR_TYPE_RGB,
	             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info(png, info);

	std::vector<uint8_t> row(static_cast<size_t>(w) * 6);
	for (int y = 0; y < h; ++y)
	{
		for (int x = 0; x < w * 3; ++x)
		{
			const uint16_t v = rgb16[static_cast<size_t>(y) * w * 3 + x];
			row[x * 2 + 0] = static_cast<uint8_t>(v >> 8);
			row[x * 2 + 1] = static_cast<uint8_t>(v & 0xFF);
		}
		png_write_row(png, row.data());
	}
	png_write_end(png, info);
	png_destroy_write_struct(&png, &info);
	std::fclose(fp);
	return true;
}

/// Writes a lossless JPEG XL image with @p colorEncoding, sRGB without one.
bool writeJxlUint16(const QString & path, int w, int h, int bitDepth, const std::vector<uint16_t> & rgb16,
                    const JxlColorEncoding * colorEncoding = nullptr)
{
	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		return false;
	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(w);
	info.ysize = static_cast<uint32_t>(h);
	info.bits_per_sample = static_cast<uint32_t>(bitDepth);
	info.num_color_channels = 3;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
		return false;

	JxlColorEncoding ce{};
	JxlColorEncodingSetToSRGB(&ce, JXL_FALSE);
	if (JxlEncoderSetColorEncoding(enc.get(), colorEncoding ? colorEncoding : &ce) != JXL_ENC_SUCCESS)
		return false;

	JxlEncoderFrameSettings * opts = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
	JxlEncoderSetFrameLossless(opts, JXL_TRUE);
	JxlPixelFormat fmt{3, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0};
	if (JxlEncoderAddImageFrame(opts, &fmt, rgb16.data(), rgb16.size() * sizeof(uint16_t)) != JXL_ENC_SUCCESS)
	{
		return false;
	}
	JxlEncoderCloseInput(enc.get());
	std::vector<uint8_t> out(4096);
	uint8_t * nextOut = out.data();
	size_t avail = out.size();
	for (;;)
	{
		const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &nextOut, &avail);
		if (st == JXL_ENC_NEED_MORE_OUTPUT)
		{
			const size_t wr = static_cast<size_t>(nextOut - out.data());
			out.resize(out.size() * 2);
			nextOut = out.data() + wr;
			avail = out.size() - wr;
		}
		else if (st == JXL_ENC_SUCCESS)
		{
			out.resize(static_cast<size_t>(nextOut - out.data()));
			return writeBytesFile(path, out);
		}
		else
		{
			return false;
		}
	}
}

bool writeJpegSolid(const QString & path, int w, int h, uint8_t r, uint8_t g, uint8_t b)
{
	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp)
		return false;
	jpeg_compress_struct cinfo{};
	jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	jpeg_create_compress(&cinfo);
	jpeg_stdio_dest(&cinfo, fp);
	cinfo.image_width = static_cast<JDIMENSION>(w);
	cinfo.image_height = static_cast<JDIMENSION>(h);
	cinfo.input_components = 3;
	cinfo.in_color_space = JCS_RGB;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, 100, TRUE);
	jpeg_start_compress(&cinfo, TRUE);
	std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
	for (int x = 0; x < w; ++x)
	{
		row[x * 3 + 0] = r;
		row[x * 3 + 1] = g;
		row[x * 3 + 2] = b;
	}
	for (int y = 0; y < h; ++y)
	{
		JSAMPROW ptr = row.data();
		jpeg_write_scanlines(&cinfo, &ptr, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	std::fclose(fp);
	return true;
}

/// The BT.2100 PQ code value (0..1) of @p nits.
float pqCode(float nits)
{
	constexpr float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
	constexpr float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
	const float y = std::pow(nits / 10000.0f, m1);
	return std::pow((c1 + c2 * y) / (1.0f + c3 * y), m2);
}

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
		QVERIFY2(m_renderer.initHeadless(), "No Vulkan device available (a software one such as lavapipe suffices)");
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

		ImageBuffer down;
		QVERIFY(renderTile(m_renderer, tile, down, std::nullopt, false, false, kW / 2, kH / 2, downscaler));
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

	/// Verifies that a translucent image blends with the background in linear light.
	void testAlphaBlendsInLinearLight()
	{
		// A transparent patch (showing the background) and a half-transparent white one.
		constexpr int kPS = 8;
		ImageBuffer img;
		img.allocate(kPS * 2, kPS, PixelFormat::Rgba8, true);
		for (int y = 0; y < kPS; ++y)
		{
			uint8_t * row = img.scanLine(y);
			for (int x = 0; x < kPS * 2; ++x)
			{
				row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 255;
				row[x * 4 + 3] = (x < kPS) ? 0 : 128;
			}
		}
		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(img, tex.tex));
		TileDraw tile{};
		tile.texture = &tex.tex;

		ImageBuffer scene;
		QVERIFY(renderTile(m_renderer, tile, scene));
		const float background = readFp16Pixel(scene, kPS / 2, kPS / 2)[1];
		const float blended = readFp16Pixel(scene, kPS + kPS / 2, kPS / 2)[1];
		const float alpha = 128.0f / 255.0f;
		const float expected = alpha + (1.0f - alpha) * background;
		QVERIFY2(background > 0.0f && background < 0.05f, qPrintable(QStringLiteral("Background %1").arg(background)));
		// Blending in Gamma 2.2 would give about 0.27.
		QVERIFY2(std::abs(blended - expected) < 0.005f,
		         qPrintable(
		             QStringLiteral("Half-transparent white blended as %1 instead of %2").arg(blended).arg(expected)));
	}

	/// Verifies that an HDR tile is tone-mapped for an SDR display on its own, leaving the SDR tile next to it as it is
	/// in the scene.
	void testToneMappingPerTile()
	{
		// An SDR mid-gray tile and a linear HDR tile at 3.0x SDR white, mastered at 4.0x, side by side.
		constexpr int kPS = 8;
		ImageBuffer sdrImg;
		sdrImg.allocate(kPS, kPS, PixelFormat::Rgba8, false);
		for (int y = 0; y < kPS; ++y)
			std::memset(sdrImg.scanLine(y), 128, static_cast<size_t>(kPS) * 4);
		ImageBuffer hdrImg;
		hdrImg.allocate(kPS, kPS, PixelFormat::Rgba16F, false);
		for (int y = 0; y < kPS; ++y)
		{
			auto * row = reinterpret_cast<qfloat16 *>(hdrImg.scanLine(y));
			for (int x = 0; x < kPS * 4; ++x)
				row[x] = qfloat16((x % 4 == 3) ? 1.0f : 3.0f);
		}
		TexGuard sdrTex{m_renderer, {}};
		TexGuard hdrTex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(sdrImg, sdrTex.tex));
		QVERIFY(m_renderer.uploadTexture(hdrImg, hdrTex.tex));
		const ColorInfo linearHdr = ParametricColor{
		    ColorPrimaries::Bt709, TransferFunction::Linear, {.masteringMaxNits = 4.0f * kSdrWhiteNits}};
		std::array<TileDraw, 2> tiles{};
		tiles[0].texture = &sdrTex.tex;
		tiles[1] = tileWithColor(hdrTex.tex, linearHdr);
		for (int i = 0; i < 2; ++i)
		{
			tiles[i].srcX1 = tiles[i].srcY1 = static_cast<float>(kPS);
			tiles[i].dstX0 = static_cast<float>(i * kPS);
			tiles[i].dstX1 = static_cast<float>((i + 1) * kPS);
			tiles[i].dstY1 = static_cast<float>(kPS);
		}

		ImageBuffer scene;
		QVERIFY(m_renderer.renderOffscreen(tiles, kPS * 2, kPS, scene));
		ImageBuffer shown;
		QVERIFY(m_renderer.renderOffscreen(tiles, kPS * 2, kPS, shown, displayWithHeadroom(1.0f)));
		for (int y = 0; y < kPS; ++y)
			QVERIFY2(std::memcmp(shown.constScanLine(y), scene.constScanLine(y), static_cast<size_t>(kPS) * 8) == 0,
			         "The SDR tile changed with the tone mapping of the HDR tile next to it");
		const float hdr = readFp16Pixel(shown, kPS + kPS / 2, kPS / 2)[1];
		QVERIFY2(hdr <= 1.01f && hdr > 0.5f, qPrintable(QStringLiteral("HDR tile shown as %1").arg(hdr)));
	}

	/// Verifies that >8-bit inputs (16b PNG, 10b JXL, 10b AVIF) preserve sub-8-bit tonal steps all the way
	/// into FP16 linear scRGB with zero silent 8-bit quantization / banding.
	void testHighBitDepthPrecision_data()
	{
		QTest::addColumn<QString>("format");
		QTest::newRow("PNG_16b") << QStringLiteral("png");
		QTest::newRow("JXL_10b") << QStringLiteral("jxl");
		QTest::newRow("AVIF_10b") << QStringLiteral("avif");
	}

	void testHighBitDepthPrecision()
	{
		QFETCH(QString, format);

		// 64 consecutive 10-bit levels [320..383] out of 1023 -> spans only 16 8-bit codes!
		// A pipeline that silently truncates to 8-bit can produce at most ~17 unique values.
		constexpr int kW = 64;
		constexpr int kH = 4;
		std::vector<uint16_t> rgb16(static_cast<size_t>(kW) * kH * 3);
		for (int y = 0; y < kH; ++y)
		{
			for (int x = 0; x < kW; ++x)
			{
				const float norm = static_cast<float>(320 + x) / 1023.0f;
				const uint16_t v = static_cast<uint16_t>(std::lround(norm * 65535.0f));
				const size_t idx = (static_cast<size_t>(y) * kW + x) * 3;
				rgb16[idx + 0] = v;
				rgb16[idx + 1] = v;
				rgb16[idx + 2] = v;
			}
		}

		const QString path = m_tmpDir.filePath(QStringLiteral("ramp_%1.%2").arg(QTest::currentDataTag(), format));
		if (format == QStringLiteral("png"))
			QVERIFY(writePng16(path, kW, kH, rgb16));
		else if (format == QStringLiteral("jxl"))
			QVERIFY(writeJxlUint16(path, kW, kH, 10, rgb16));
		else
			QVERIFY(
			    writeAvifCicp(path, kW, kH, 10, AVIF_COLOR_PRIMARIES_BT709, AVIF_TRANSFER_CHARACTERISTICS_SRGB, rgb16));

		const auto docRes = ImageCodec::decode(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.format, PixelFormat::Rgba16);

		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(docRes->primary, tex.tex));
		const TileDraw tile = tileWithColor(tex.tex, docRes->color);

		ImageBuffer out;
		QVERIFY(renderTile(m_renderer, tile, out));

		std::set<uint16_t> uniqueFp16Bits;
		float prev = -1.0f;
		for (int x = 0; x < kW; ++x)
		{
			const auto px = readFp16Pixel(out, x, kH / 2);
			QVERIFY2(px[0] >= prev - 1e-4f, "High-bit-depth ramp is not monotonic");
			prev = px[0];
			uint16_t bits = 0;
			std::memcpy(&bits, out.constScanLine(kH / 2) + static_cast<size_t>(x) * 8, 2);
			uniqueFp16Bits.insert(bits);
		}
		QVERIFY2(uniqueFp16Bits.size() >= 50,
		         qPrintable(QStringLiteral("Expected >=50 unique FP16 levels (10-bit precision), got %1")
		                        .arg(uniqueFp16Bits.size())));
	}

	/// Verifies native linear FP16 HDR JXL (no Gain Map) preserves >1.0 HDR peaks and wide-gamut primaries.
	/// Verifies JPEG XL images are described by their encoded color, which carries HDR, and not by the ICC profile
	/// libjxl synthesizes from it.
	void testJxlEncodedColor_data()
	{
		QTest::addColumn<int>("jxlPrimaries");
		QTest::addColumn<int>("jxlWhitePoint");
		QTest::addColumn<int>("jxlTransfer");
		QTest::addColumn<double>("jxlGamma");
		QTest::addColumn<bool>("expectIcc");
		QTest::addColumn<int>("expectedPrimaries");
		QTest::addColumn<int>("expectedTransfer");
		QTest::addColumn<QStringList>("expectedIgnored");

		const auto row = [](const char * name, JxlPrimaries prim, JxlWhitePoint wp, JxlTransferFunction tf,
		                    double gamma, ColorPrimaries expPrim, TransferFunction expTf)
		{
			QTest::newRow(name) << static_cast<int>(prim) << static_cast<int>(wp) << static_cast<int>(tf) << gamma
			                    << false << static_cast<int>(expPrim) << static_cast<int>(expTf) << QStringList{};
		};
		row("P3_PQ", JXL_PRIMARIES_P3, JXL_WHITE_POINT_D65, JXL_TRANSFER_FUNCTION_PQ, 0.0, ColorPrimaries::DisplayP3,
		    TransferFunction::Pq);
		row("BT2020_HLG", JXL_PRIMARIES_2100, JXL_WHITE_POINT_D65, JXL_TRANSFER_FUNCTION_HLG, 0.0,
		    ColorPrimaries::Bt2020, TransferFunction::Hlg);
		row("DCI_PQ", JXL_PRIMARIES_P3, JXL_WHITE_POINT_DCI, JXL_TRANSFER_FUNCTION_PQ, 0.0, ColorPrimaries::Dci,
		    TransferFunction::Pq);
		row("sRGB_gamma22", JXL_PRIMARIES_SRGB, JXL_WHITE_POINT_D65, JXL_TRANSFER_FUNCTION_GAMMA, 1.0 / 2.2,
		    ColorPrimaries::Bt709, TransferFunction::Gamma22);
		QTest::newRow("custom_PQ") << static_cast<int>(JXL_PRIMARIES_CUSTOM) << static_cast<int>(JXL_WHITE_POINT_D65)
		                           << static_cast<int>(JXL_TRANSFER_FUNCTION_PQ) << 0.0 << true << 0 << 0
		                           << QStringList{QStringLiteral(
		                                  "HDR range of the color encoding (shown as SDR through its ICC profile)")};
	}

	void testJxlEncodedColor()
	{
		QFETCH(int, jxlPrimaries);
		QFETCH(int, jxlWhitePoint);
		QFETCH(int, jxlTransfer);
		QFETCH(double, jxlGamma);
		QFETCH(bool, expectIcc);
		QFETCH(int, expectedPrimaries);
		QFETCH(int, expectedTransfer);
		QFETCH(QStringList, expectedIgnored);

		JxlColorEncoding ce{};
		JxlColorEncodingSetToSRGB(&ce, JXL_FALSE);
		ce.primaries = static_cast<JxlPrimaries>(jxlPrimaries);
		ce.white_point = static_cast<JxlWhitePoint>(jxlWhitePoint);
		ce.transfer_function = static_cast<JxlTransferFunction>(jxlTransfer);
		ce.gamma = jxlGamma;
		if (ce.primaries == JXL_PRIMARIES_CUSTOM)
		{
			// Adobe RGB (1998).
			ce.primaries_red_xy[0] = 0.64;
			ce.primaries_red_xy[1] = 0.33;
			ce.primaries_green_xy[0] = 0.21;
			ce.primaries_green_xy[1] = 0.71;
			ce.primaries_blue_xy[0] = 0.15;
			ce.primaries_blue_xy[1] = 0.06;
		}

		constexpr int kPS = 8;
		const std::vector<uint16_t> gray(static_cast<size_t>(kPS) * kPS * 3, 0x8000);
		const QString path = m_tmpDir.filePath(QStringLiteral("%1.jxl").arg(QTest::currentDataTag()));
		QVERIFY(writeJxlUint16(path, kPS, kPS, 16, gray, &ce));

		const auto docRes = ImageCodec::decode(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		if (expectIcc)
		{
			QVERIFY(std::holds_alternative<IccProfile>(docRes->color));
		}
		else
		{
			const auto * parametric = std::get_if<ParametricColor>(&docRes->color);
			QVERIFY(parametric);
			QCOMPARE(static_cast<int>(parametric->primaries), expectedPrimaries);
			QCOMPARE(static_cast<int>(parametric->transfer), expectedTransfer);
		}
		QStringList ignored;
		for (const std::string & feature : docRes->ignored)
			ignored << QString::fromStdString(feature);
		QCOMPARE(ignored, expectedIgnored);
	}

	void testNativeLinearFp16HdrJxl()
	{
		constexpr int kPS = 8;
		constexpr int kW = kPS * 4;
		constexpr int kH = kPS;
		// 4 linear Display P3 HDR patches: 0.5 gray, 1.0 SDR white, 3.5 HDR white, (3.0, 0.0, 0.0) P3 HDR red.
		constexpr std::array<std::array<float, 3>, 4> kHdrP3 = {{
		    {0.5f, 0.5f, 0.5f},
		    {1.0f, 1.0f, 1.0f},
		    {3.5f, 3.5f, 3.5f},
		    {3.0f, 0.0f, 0.0f},
		}};

		std::vector<float> rgbF32(static_cast<size_t>(kW) * kH * 3);
		for (int y = 0; y < kH; ++y)
		{
			for (int p = 0; p < 4; ++p)
			{
				for (int x = 0; x < kPS; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * kW + p * kPS + x) * 3;
					rgbF32[idx + 0] = kHdrP3[p][0];
					rgbF32[idx + 1] = kHdrP3[p][1];
					rgbF32[idx + 2] = kHdrP3[p][2];
				}
			}
		}

		auto enc = JxlEncoderMake(nullptr);
		QVERIFY(enc != nullptr);
		JxlBasicInfo info{};
		JxlEncoderInitBasicInfo(&info);
		info.xsize = kW;
		info.ysize = kH;
		info.bits_per_sample = 16;
		info.exponent_bits_per_sample = 5;
		info.num_color_channels = 3;
		info.uses_original_profile = JXL_TRUE;
		QCOMPARE(JxlEncoderSetBasicInfo(enc.get(), &info), JXL_ENC_SUCCESS);

		JxlColorEncoding ce{};
		ce.color_space = JXL_COLOR_SPACE_RGB;
		ce.white_point = JXL_WHITE_POINT_D65;
		ce.primaries = JXL_PRIMARIES_P3;
		ce.transfer_function = JXL_TRANSFER_FUNCTION_LINEAR;
		ce.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;
		QCOMPARE(JxlEncoderSetColorEncoding(enc.get(), &ce), JXL_ENC_SUCCESS);

		JxlEncoderFrameSettings * opts = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
		JxlEncoderSetFrameDistance(opts, 0.0f);
		JxlPixelFormat fmt{3, JXL_TYPE_FLOAT, JXL_NATIVE_ENDIAN, 0};
		QCOMPARE(JxlEncoderAddImageFrame(opts, &fmt, rgbF32.data(), rgbF32.size() * sizeof(float)), JXL_ENC_SUCCESS);
		JxlEncoderCloseInput(enc.get());

		std::vector<uint8_t> jxlBytes(4096);
		uint8_t * nextOut = jxlBytes.data();
		size_t avail = jxlBytes.size();
		for (;;)
		{
			const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &nextOut, &avail);
			if (st == JXL_ENC_NEED_MORE_OUTPUT)
			{
				const size_t wr = static_cast<size_t>(nextOut - jxlBytes.data());
				jxlBytes.resize(jxlBytes.size() * 2);
				nextOut = jxlBytes.data() + wr;
				avail = jxlBytes.size() - wr;
			}
			else
			{
				QCOMPARE(st, JXL_ENC_SUCCESS);
				jxlBytes.resize(static_cast<size_t>(nextOut - jxlBytes.data()));
				break;
			}
		}

		const QString path = m_tmpDir.filePath(QStringLiteral("native_hdr_fp16.jxl"));
		QVERIFY(writeBytesFile(path, jxlBytes));

		const auto docRes = ImageCodec::decode(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.format, PixelFormat::Rgba16F);
		const ColorInfo linearP3 = ParametricColor{ColorPrimaries::DisplayP3, TransferFunction::Linear, {}};
		QCOMPARE(docRes->color, linearP3);

		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(docRes->primary, tex.tex));
		// The file has no peak luminance; describe it as mastered at 4.0x SDR white.
		const ColorInfo linearP3Hdr = ParametricColor{
		    ColorPrimaries::DisplayP3, TransferFunction::Linear, {.masteringMaxNits = 4.0f * kSdrWhiteNits}};
		const TileDraw tile = tileWithColor(tex.tex, linearP3Hdr);

		// HDR display (4.0x headroom): exact passthrough of >1.0 peaks and unbounded P3 red.
		ImageBuffer hdrOut;
		QVERIFY(renderTile(m_renderer, tile, hdrOut, displayWithHeadroom(4.0f)));
		const auto p2 = readFp16Pixel(hdrOut, 2 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(std::abs(p2[0] - 3.5f) < 0.05f && std::abs(p2[1] - 3.5f) < 0.05f,
		         "Native FP16 HDR white 3.5 did not pass through intact");
		const auto p3 = readFp16Pixel(hdrOut, 3 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(std::abs(p3[0] - 3.0f * 1.22494f) < 0.06f && p3[1] < -0.10f,
		         "Native FP16 Display P3 HDR red did not map to unbounded scRGB (~3.675, -0.126)");

		// SDR display (1.0x headroom): spline tone-mapping compresses 3.5 -> <= 1.05.
		ImageBuffer sdrOut;
		QVERIFY(renderTile(m_renderer, tile, sdrOut, displayWithHeadroom(1.0f)));
		const auto tm2 = readFp16Pixel(sdrOut, 2 * kPS + kPS / 2, kPS / 2);
		QVERIFY2(tm2[0] > 0.75f && tm2[0] <= 1.05f, "Native FP16 HDR white not tone-mapped into SDR [0.75, 1.05]");
	}

	/// Verifies CICP-only files (no embedded ICC blob) map wide-gamut primaries accurately into scRGB.
	void testCicpWithoutIcc_data()
	{
		QTest::addColumn<int>("avifPrim");
		QTest::addColumn<int>("expectedPrim");
		QTest::addColumn<float>("expectedRedR");
		QTest::addColumn<float>("expectedRedG");

		QTest::newRow("AVIF_CICP_DisplayP3") << static_cast<int>(AVIF_COLOR_PRIMARIES_SMPTE432)
		                                     << static_cast<int>(ColorPrimaries::DisplayP3) << 1.22494f << -0.04206f;
		QTest::newRow("AVIF_CICP_BT2020") << static_cast<int>(AVIF_COLOR_PRIMARIES_BT2020)
		                                  << static_cast<int>(ColorPrimaries::Bt2020) << 1.66049f << -0.12455f;
	}

	void testCicpWithoutIcc()
	{
		QFETCH(int, avifPrim);
		QFETCH(int, expectedPrim);
		QFETCH(float, expectedRedR);
		QFETCH(float, expectedRedG);

		constexpr int kW = 16;
		constexpr int kH = 16;
		std::vector<uint16_t> rgb16(static_cast<size_t>(kW) * kH * 3, 0);
		for (int i = 0; i < kW * kH; ++i)
			rgb16[i * 3 + 0] = 65535;

		const QString path = m_tmpDir.filePath(QStringLiteral("%1.avif").arg(QTest::currentDataTag()));
		QVERIFY(writeAvifCicp(path, kW, kH, 10, static_cast<avifColorPrimaries>(avifPrim),
		                      AVIF_TRANSFER_CHARACTERISTICS_SRGB, rgb16));

		const auto docRes = ImageCodec::decode(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		const auto * parametric = std::get_if<ParametricColor>(&docRes->color);
		QVERIFY2(parametric, "Expected CICP-only AVIF without ICC profile");
		QCOMPARE(static_cast<int>(parametric->primaries), expectedPrim);

		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(docRes->primary, tex.tex));
		const TileDraw tile = tileWithColor(tex.tex, docRes->color);

		ImageBuffer out;
		QVERIFY(renderTile(m_renderer, tile, out));
		const auto px = readFp16Pixel(out, kW / 2, kH / 2);
		QVERIFY2(std::abs(px[0] - expectedRedR) < 0.015f && std::abs(px[1] - expectedRedG) < 0.015f,
		         "CICP-only AVIF red did not map to exact unbounded linear scRGB");
	}

	void testPqPeakLuminance_data()
	{
		QTest::addColumn<int>("maxCll");
		QTest::addColumn<QStringList>("expectedGuesses");
		QTest::newRow("clli_1000") << 1000 << QStringList{};
		QTest::newRow("no_metadata") << 0
		                             << QStringList{QStringLiteral(
		                                    "peak luminance of the PQ image (tone-mapped as 10000 nits)")};
	}

	/// Verifies the peak luminance of a PQ image comes from its metadata, and that a missing one is reported.
	void testPqPeakLuminance()
	{
		QFETCH(int, maxCll);
		QFETCH(QStringList, expectedGuesses);

		// BT.2100 PQ code value of SDR white (203 nits): 0.58069.
		constexpr int kPS = 8;
		const std::vector<uint16_t> white(static_cast<size_t>(kPS) * kPS * 3, 38055);
		const QString path = m_tmpDir.filePath(QStringLiteral("pq_%1.avif").arg(QTest::currentDataTag()));
		QVERIFY(writeAvifCicp(path, kPS, kPS, 10, AVIF_COLOR_PRIMARIES_BT2020, AVIF_TRANSFER_CHARACTERISTICS_PQ, white,
		                      static_cast<uint16_t>(maxCll)));

		const auto docRes = ImageCodec::decode(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QStringList guesses;
		for (const std::string & guess : docRes->guesses)
			guesses << QString::fromStdString(guess);
		QCOMPARE(guesses, expectedGuesses);
		if (maxCll == 0)
			return;

		// The display shows the whole range of the image, so nothing is tone-mapped and SDR white stays 1.0.
		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(docRes->primary, tex.tex));
		const TileDraw tile = tileWithColor(tex.tex, docRes->color);
		ImageBuffer out;
		QVERIFY(renderTile(m_renderer, tile, out, displayWithHeadroom(static_cast<float>(maxCll) / kSdrWhiteNits)));
		const auto px = readFp16Pixel(out, kPS / 2, kPS / 2);
#if PL_API_VER < 364
		QEXPECT_FAIL("clli_1000", "libplacebo before 7.387 takes the peak only from the mastering display", Abort);
#endif
		QVERIFY2(std::abs(px[0] - 1.0f) < 0.02f && std::abs(px[1] - 1.0f) < 0.02f,
		         qPrintable(QStringLiteral("PQ SDR white rendered as %1").arg(px[0])));
	}

	void testPqOnDisplay_data()
	{
		QTest::addColumn<float>("headroom");
		QTest::newRow("sdr") << 1.0f;
		QTest::newRow("hdr_capped") << 2.0f;
		QTest::newRow("hdr_uncapped") << 10.0f;
	}

	/// Verifies that a PQ image mastered at 1000 nits keeps its absolute luminance in the scene, and is tone-mapped
	/// only for displays whose peak is below its own.
	void testPqOnDisplay()
	{
		QFETCH(float, headroom);

		// SDR white (203 nits) and the mastering peak (1000 nits) in BT.2100 PQ.
		constexpr int kPS = 8;
		const std::array<float, 2> kNits = {kSdrWhiteNits, 1000.0f};
		ImageBuffer img;
		img.allocate(kPS * 2, kPS, PixelFormat::Rgba16, false);
		for (int y = 0; y < kPS; ++y)
		{
			auto * row = reinterpret_cast<uint16_t *>(img.scanLine(y));
			for (int x = 0; x < kPS * 2; ++x)
			{
				const auto code = static_cast<uint16_t>(std::lround(pqCode(kNits[x / kPS]) * 65535.0f));
				row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = code;
				row[x * 4 + 3] = 65535;
			}
		}
		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(img, tex.tex));
		const ColorInfo pq1000 =
		    ParametricColor{ColorPrimaries::Bt2020, TransferFunction::Pq, {.masteringMaxNits = 1000.0f}};
		const TileDraw tile = tileWithColor(tex.tex, pq1000);

		ImageBuffer scene;
		QVERIFY(renderTile(m_renderer, tile, scene));
		const float sceneWhite = readFp16Pixel(scene, kPS / 2, kPS / 2)[1];
		const float scenePeak = readFp16Pixel(scene, kPS + kPS / 2, kPS / 2)[1];
		QVERIFY2(std::abs(sceneWhite - 1.0f) < 0.01f && std::abs(scenePeak - 1000.0f / kSdrWhiteNits) < 0.03f,
		         qPrintable(QStringLiteral("Scene: white %1, peak %2").arg(sceneWhite).arg(scenePeak)));

		ImageBuffer shown;
		QVERIFY(renderTile(m_renderer, tile, shown, displayWithHeadroom(headroom)));
		const float white = readFp16Pixel(shown, kPS / 2, kPS / 2)[1];
		const float peak = readFp16Pixel(shown, kPS + kPS / 2, kPS / 2)[1];
		const QString values = QStringLiteral("white %1, peak %2").arg(white).arg(peak);
		if (headroom >= 1000.0f / kSdrWhiteNits)
		{
			// The display shows the whole image: nothing is tone-mapped.
			QVERIFY2(std::abs(white - sceneWhite) < 0.005f && std::abs(peak - scenePeak) < 0.02f, qPrintable(values));
			return;
		}
		// The peak fits the display, SDR white is not brightened, and the highlight stays brighter than white.
		// libplacebo's tone curve darkens SDR white too (to about 0.41 on an SDR display).
		QVERIFY2(peak <= headroom * 1.01f && peak > 0.9f * headroom, qPrintable(values));
		QVERIFY2(white <= 1.0f + 0.005f && white > 0.25f && peak > white, qPrintable(values));
	}

	void testOutputDescription_data()
	{
		QTest::addColumn<float>("maxNits");
		QTest::addColumn<float>("referenceNits");
		QTest::addColumn<int>("expectedSignal");
		QTest::addColumn<float>("expectedPeakNits");
		QTest::newRow("sdr") << kSdrWhiteNits << kSdrWhiteNits << static_cast<int>(OutputSignal::Sdr) << kSdrWhiteNits;
		QTest::newRow("sdr_rounding") << 204.0f << kSdrWhiteNits << static_cast<int>(OutputSignal::Sdr)
		                              << kSdrWhiteNits;
		QTest::newRow("hdr_kwin") << 1200.0f << 400.0f << static_cast<int>(OutputSignal::Pq) << 609.0f;
		QTest::newRow("hdr_1000") << 1000.0f << kSdrWhiteNits << static_cast<int>(OutputSignal::Pq) << 1000.0f;
	}

	/// Verifies the output is SDR for an SDR display and PQ peaking at the display's headroom for an HDR one.
	void testOutputDescription()
	{
		QFETCH(float, maxNits);
		QFETCH(float, referenceNits);
		QFETCH(int, expectedSignal);
		QFETCH(float, expectedPeakNits);
		const OutputDescription output = outputDescriptionFor({0.0f, maxNits, referenceNits});
		QCOMPARE(static_cast<int>(output.signal), expectedSignal);
		QCOMPARE(output.peakNits, expectedPeakNits);
	}

	void testOutputEncoding_data()
	{
		QTest::addColumn<float>("headroom");
		QTest::newRow("sdr") << 1.0f;
		QTest::newRow("hdr") << 4.0f;
	}

	/// Verifies what the compositor receives: BT.2020 in Gamma 2.2 for an SDR display, and BT.2100 PQ with SDR
	/// white at 203 nits for an HDR one, so the display's headroom never darkens SDR images.
	void testOutputEncoding()
	{
		QFETCH(float, headroom);

		// sRGB mid-gray, red and white, and the same in linear BT.2020.
		constexpr int kPS = 8;
		constexpr std::array<std::array<uint8_t, 3>, 3> kSrgb = {{{128, 128, 128}, {255, 0, 0}, {255, 255, 255}}};
		constexpr float kGray = 0.21586f;
		const std::array<std::array<float, 3>, 3> kBt2020 = {
		    {{kGray, kGray, kGray}, {0.62740f, 0.06910f, 0.01639f}, {1.0f, 1.0f, 1.0f}}};
		ImageBuffer img;
		img.allocate(kPS * 3, kPS, PixelFormat::Rgba8, false);
		for (int y = 0; y < kPS; ++y)
		{
			uint8_t * row = img.scanLine(y);
			for (int x = 0; x < kPS * 3; ++x)
			{
				for (int c = 0; c < 3; ++c)
					row[x * 4 + c] = kSrgb[x / kPS][c];
				row[x * 4 + 3] = 255;
			}
		}
		TexGuard tex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(img, tex.tex));
		TileDraw tile{};
		tile.texture = &tex.tex;

		ImageBuffer out;
		QVERIFY(renderTile(m_renderer, tile, out, displayWithHeadroom(headroom), true));
		QCOMPARE(out.format, PixelFormat::Rgba16);
		for (int p = 0; p < 3; ++p)
		{
			const auto * px = reinterpret_cast<const uint16_t *>(out.constScanLine(kPS / 2)) + (p * kPS + kPS / 2) * 4;
			for (int c = 0; c < 3; ++c)
			{
				const float linear = kBt2020[p][c];
				const float expected =
				    (headroom > 1.0f) ? pqCode(kSdrWhiteNits * linear) : std::pow(linear, 1.0f / 2.2f);
				const float actual = static_cast<float>(px[c]) / 65535.0f;
				QVERIFY2(std::abs(actual - expected) < 0.003f,
				         qPrintable(QStringLiteral("Patch %1 ch=%2 encoded as %3 instead of %4")
				                        .arg(p)
				                        .arg(c)
				                        .arg(actual, 0, 'f', 4)
				                        .arg(expected, 0, 'f', 4)));
			}
		}
	}

	/// Verifies Browse-mode maxDimension thumbnail downscaling preserves aspect ratio and color.
	void testThumbnailDownscaleMaxDimension_data()
	{
		QTest::addColumn<QString>("format");
		QTest::newRow("JPG") << QStringLiteral("jpg");
		QTest::newRow("PNG") << QStringLiteral("png");
		QTest::newRow("JXL") << QStringLiteral("jxl");
	}

	void testThumbnailDownscaleMaxDimension()
	{
		QFETCH(QString, format);

		constexpr int kW = 256;
		constexpr int kH = 128;
		const QString path = m_tmpDir.filePath(QStringLiteral("thumb_%1.%2").arg(QTest::currentDataTag(), format));
		if (format == QStringLiteral("jpg"))
		{
			QVERIFY(writeJpegSolid(path, kW, kH, 64, 192, 128));
		}
		else
		{
			std::vector<uint16_t> rgb16(static_cast<size_t>(kW) * kH * 3);
			for (int i = 0; i < kW * kH; ++i)
			{
				rgb16[i * 3 + 0] = static_cast<uint16_t>(64 * 257);
				rgb16[i * 3 + 1] = static_cast<uint16_t>(192 * 257);
				rgb16[i * 3 + 2] = static_cast<uint16_t>(128 * 257);
			}
			if (format == QStringLiteral("png"))
				QVERIFY(writePng16(path, kW, kH, rgb16));
			else
				QVERIFY(writeJxlUint16(path, kW, kH, 16, rgb16));
		}

		const auto docRes = ImageCodec::decode(fsPath(path), 64, false);
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->primary.width, 64);
		QCOMPARE(docRes->primary.height, 32);

		const ImageBuffer rgba8 = docRes->primary.convertToRgba8();
		const uint8_t * px = rgba8.constScanLine(16) + 32 * 4;
		QVERIFY(std::abs(static_cast<int>(px[0]) - 64) <= 3);
		QVERIFY(std::abs(static_cast<int>(px[1]) - 192) <= 3);
		QVERIFY(std::abs(static_cast<int>(px[2]) - 128) <= 3);
	}

	/// Pure CPU unit tests for DisplayLuminance::headroomRatio() and ViewLayout::computeLayout().
	void testDisplayLuminanceAndViewLayout()
	{
		// 1. DisplayLuminance headroom calculations
		const DisplayLuminance sdr{0.0f, kSdrWhiteNits, kSdrWhiteNits};
		QCOMPARE(sdr.headroomRatio(), 1.0f);

		const DisplayLuminance hdr1000{0.0005f, 1000.0f, kSdrWhiteNits};
		QVERIFY(std::abs(hdr1000.headroomRatio() - (1000.0f / kSdrWhiteNits)) < 1e-4f);

		const DisplayLuminance invalidZero{0.0f, 0.0f, 0.0f};
		QCOMPARE(invalidZero.headroomRatio(), 1.0f);

		const DisplayLuminance inverted{0.0f, 80.0f, 200.0f};
		QCOMPARE(inverted.headroomRatio(), 1.0f);

		// 2. ViewLayout across Single, Filmstrip, and Browse modes at fractional HiDPI scales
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

QTEST_GUILESS_MAIN(TestDisplayFidelity)
#include "test_display_fidelity.moc"
