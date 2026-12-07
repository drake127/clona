#include "display_color_backend.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers_io.h"
#include "test_helpers_render.h"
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
using namespace clona::core;
using namespace clona::io;
using namespace clona::render;
using namespace clona::test_helpers;
using tex_guard = scoped_gpu_tex;

bool write_png16(const QString & path, int w, int h, const std::vector<uint16_t> & rgb16)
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

/// Writes a lossless JPEG XL image with @p color_encoding, sRGB without one.
bool write_jxl_uint16(const QString & path, int w, int h, int bit_depth, const std::vector<uint16_t> & rgb16,
                      const JxlColorEncoding * color_encoding = nullptr)
{
	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		return false;
	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(w);
	info.ysize = static_cast<uint32_t>(h);
	info.bits_per_sample = static_cast<uint32_t>(bit_depth);
	info.num_color_channels = 3;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
		return false;

	JxlColorEncoding ce{};
	JxlColorEncodingSetToSRGB(&ce, JXL_FALSE);
	if (JxlEncoderSetColorEncoding(enc.get(), color_encoding ? color_encoding : &ce) != JXL_ENC_SUCCESS)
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
	uint8_t * next_out = out.data();
	size_t avail = out.size();
	for (;;)
	{
		const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &next_out, &avail);
		if (st == JXL_ENC_NEED_MORE_OUTPUT)
		{
			const size_t wr = static_cast<size_t>(next_out - out.data());
			out.resize(out.size() * 2);
			next_out = out.data() + wr;
			avail = out.size() - wr;
		}
		else if (st == JXL_ENC_SUCCESS)
		{
			out.resize(static_cast<size_t>(next_out - out.data()));
			return write_bytes_file(path, out);
		}
		else
		{
			return false;
		}
	}
}

bool write_jpeg_solid(const QString & path, int w, int h, uint8_t r, uint8_t g, uint8_t b)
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
float pq_code(float nits)
{
	constexpr float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
	constexpr float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
	const float y = std::pow(nits / 10000.0f, m1);
	return std::pow((c1 + c2 * y) / (1.0f + c3 * y), m2);
}

} // namespace

Q_DECLARE_METATYPE(clona::render::downscaler)

class test_display_fidelity : public QObject
{
	Q_OBJECT

private:
	vulkan_renderer renderer_;
	QTemporaryDir tmp_dir_;

private slots:
	void initTestCase()
	{
		QVERIFY2(tmp_dir_.isValid(), "Failed to create temporary directory");
		QVERIFY2(renderer_.init_headless(), "No Vulkan device available (a software one such as lavapipe suffices)");
	}

	void cleanupTestCase() { renderer_.shutdown(); }

	/// Eric Brasseur linear-light resampling test:
	/// Downscaling a 1x1 black/white (or red/green) sRGB checkerboard by 2x in linear light must produce
	/// 0.50 linear intensity (NOT 0.214 from naive gamma-space averaging!).
	void test_linear_light_downscaling_data()
	{
		QTest::addColumn<clona::render::downscaler>("downscaler");
		QTest::addColumn<bool>("red_green");

		QTest::newRow("Hermite_BlackWhite") << downscaler::hermite << false;
		QTest::newRow("Mitchell_BlackWhite") << downscaler::mitchell << false;
		QTest::newRow("Hermite_RedGreen") << downscaler::hermite << true;
		QTest::newRow("Mitchell_RedGreen") << downscaler::mitchell << true;
	}

	void test_linear_light_downscaling()
	{
		QFETCH(clona::render::downscaler, downscaler);
		QFETCH(bool, red_green);

		constexpr int test_width = 64;
		constexpr int test_height = 64;
		image_buffer img;
		img.allocate(test_width, test_height, pixel_format::rgba8, false);
		for (int y = 0; y < test_height; ++y)
		{
			uint8_t * row = img.scan_line(y);
			for (int x = 0; x < test_width; ++x)
			{
				const bool odd = ((x + y) & 1) != 0;
				if (red_green)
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

		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(img, tex.tex));
		tile_draw tile{};
		tile.texture = &tex.tex;

		image_buffer down;
		QVERIFY(render_tile(renderer_, tile, down, std::nullopt, false, false, test_width / 2, test_height / 2,
		                    downscaler));
		QCOMPARE(down.width(), test_width / 2);
		QCOMPARE(down.height(), test_height / 2);

		// Sample interior away from border clamping; linear average of 0.0 and 1.0 must be ~0.50 (gamma-space would be
		// ~0.214!).
		const auto px = read_fp16_pixel(down, test_width / 4, test_height / 4);
		QVERIFY2(std::abs(px[0] - 0.50f) < 0.03f, "R channel was not downscaled in linear light (~0.50)");
		QVERIFY2(std::abs(px[1] - 0.50f) < 0.03f, "G channel was not downscaled in linear light (~0.50)");
		const float exp_b = red_green ? 0.0f : 0.50f;
		QVERIFY2(std::abs(px[2] - exp_b) < 0.03f, "B channel mismatch after linear-light downscale");
	}

	/// Verifies that a translucent image blends with the background in linear light.
	void test_alpha_blends_in_linear_light()
	{
		// A transparent patch (showing the background) and a half-transparent white one.
		constexpr int patch_px = 8;
		image_buffer img;
		img.allocate(patch_px * 2, patch_px, pixel_format::rgba8, true);
		for (int y = 0; y < patch_px; ++y)
		{
			uint8_t * row = img.scan_line(y);
			for (int x = 0; x < patch_px * 2; ++x)
			{
				row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = 255;
				row[x * 4 + 3] = (x < patch_px) ? 0 : 128;
			}
		}
		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(img, tex.tex));
		tile_draw tile{};
		tile.texture = &tex.tex;

		image_buffer scene;
		QVERIFY(render_tile(renderer_, tile, scene));
		const float background = read_fp16_pixel(scene, patch_px / 2, patch_px / 2)[1];
		const float blended = read_fp16_pixel(scene, patch_px + patch_px / 2, patch_px / 2)[1];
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
	void test_tone_mapping_per_tile()
	{
		// An SDR mid-gray tile and a linear HDR tile at 3.0x SDR white, mastered at 4.0x, side by side.
		constexpr int patch_px = 8;
		image_buffer sdr_img;
		sdr_img.allocate(patch_px, patch_px, pixel_format::rgba8, false);
		for (int y = 0; y < patch_px; ++y)
			std::memset(sdr_img.scan_line(y), 128, static_cast<size_t>(patch_px) * 4);
		image_buffer hdr_img;
		hdr_img.allocate(patch_px, patch_px, pixel_format::rgba16f, false);
		for (int y = 0; y < patch_px; ++y)
		{
			auto * row = reinterpret_cast<qfloat16 *>(hdr_img.scan_line(y));
			for (int x = 0; x < patch_px * 4; ++x)
				row[x] = qfloat16((x % 4 == 3) ? 1.0f : 3.0f);
		}
		tex_guard sdr_tex{renderer_, {}};
		tex_guard hdr_tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(sdr_img, sdr_tex.tex));
		QVERIFY(renderer_.upload_texture(hdr_img, hdr_tex.tex));
		const color_info linear_hdr = parametric_color{
		    color_primaries::bt709, transfer_function::linear, {.mastering_max_nits = 4.0f * sdr_white_nits}};
		std::array<tile_draw, 2> tiles{};
		tiles[0].texture = &sdr_tex.tex;
		tiles[1] = tile_with_color(hdr_tex.tex, linear_hdr);
		for (int i = 0; i < 2; ++i)
		{
			tiles[i].src_x1 = tiles[i].src_y1 = static_cast<float>(patch_px);
			tiles[i].dst_x0 = static_cast<float>(i * patch_px);
			tiles[i].dst_x1 = static_cast<float>((i + 1) * patch_px);
			tiles[i].dst_y1 = static_cast<float>(patch_px);
		}

		image_buffer scene;
		QVERIFY(renderer_.render_offscreen(tiles, patch_px * 2, patch_px, scene));
		image_buffer shown;
		QVERIFY(renderer_.render_offscreen(tiles, patch_px * 2, patch_px, shown, display_with_headroom(1.0f)));
		for (int y = 0; y < patch_px; ++y)
			QVERIFY2(
			    std::memcmp(shown.const_scan_line(y), scene.const_scan_line(y), static_cast<size_t>(patch_px) * 8) == 0,
			    "The SDR tile changed with the tone mapping of the HDR tile next to it");
		const float hdr = read_fp16_pixel(shown, patch_px + patch_px / 2, patch_px / 2)[1];
		QVERIFY2(hdr <= 1.01f && hdr > 0.5f, qPrintable(QStringLiteral("HDR tile shown as %1").arg(hdr)));
	}

	/// Verifies that >8-bit inputs (16b PNG, 10b JXL, 10b AVIF) preserve sub-8-bit tonal steps all the way
	/// into FP16 linear scRGB with zero silent 8-bit quantization / banding.
	void test_high_bit_depth_precision_data()
	{
		QTest::addColumn<QString>("format");
		QTest::newRow("PNG_16b") << QStringLiteral("png");
		QTest::newRow("JXL_10b") << QStringLiteral("jxl");
		QTest::newRow("AVIF_10b") << QStringLiteral("avif");
	}

	void test_high_bit_depth_precision()
	{
		QFETCH(QString, format);

		// 64 consecutive 10-bit levels [320..383] out of 1023 -> spans only 16 8-bit codes!
		// A pipeline that silently truncates to 8-bit can produce at most ~17 unique values.
		constexpr int test_width = 64;
		constexpr int test_height = 4;
		std::vector<uint16_t> rgb16(static_cast<size_t>(test_width) * test_height * 3);
		for (int y = 0; y < test_height; ++y)
		{
			for (int x = 0; x < test_width; ++x)
			{
				const float norm = static_cast<float>(320 + x) / 1023.0f;
				const uint16_t v = static_cast<uint16_t>(std::lround(norm * 65535.0f));
				const size_t idx = (static_cast<size_t>(y) * test_width + x) * 3;
				rgb16[idx + 0] = v;
				rgb16[idx + 1] = v;
				rgb16[idx + 2] = v;
			}
		}

		const QString path = tmp_dir_.filePath(QStringLiteral("ramp_%1.%2").arg(QTest::currentDataTag(), format));
		if (format == QStringLiteral("png"))
			QVERIFY(write_png16(path, test_width, test_height, rgb16));
		else if (format == QStringLiteral("jxl"))
			QVERIFY(write_jxl_uint16(path, test_width, test_height, 10, rgb16));
		else
			QVERIFY(write_avif_cicp(path, test_width, test_height, 10, AVIF_COLOR_PRIMARIES_BT709,
			                        AVIF_TRANSFER_CHARACTERISTICS_SRGB, rgb16));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.format(), pixel_format::rgba16);

		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(doc_res->primary, tex.tex));
		const tile_draw tile = tile_with_color(tex.tex, doc_res->color);

		image_buffer out;
		QVERIFY(render_tile(renderer_, tile, out));

		std::set<uint16_t> unique_fp16_bits;
		float prev = -1.0f;
		for (int x = 0; x < test_width; ++x)
		{
			const auto px = read_fp16_pixel(out, x, test_height / 2);
			QVERIFY2(px[0] >= prev - 1e-4f, "High-bit-depth ramp is not monotonic");
			prev = px[0];
			uint16_t bits = 0;
			std::memcpy(&bits, out.const_scan_line(test_height / 2) + static_cast<size_t>(x) * 8, 2);
			unique_fp16_bits.insert(bits);
		}
		QVERIFY2(unique_fp16_bits.size() >= 50,
		         qPrintable(QStringLiteral("Expected >=50 unique FP16 levels (10-bit precision), got %1")
		                        .arg(unique_fp16_bits.size())));
	}

	/// Verifies native linear FP16 HDR JXL (no Gain Map) preserves >1.0 HDR peaks and wide-gamut primaries.
	/// Verifies JPEG XL images are described by their encoded color, which carries HDR, and not by the ICC profile
	/// libjxl synthesizes from it.
	void test_jxl_encoded_color_data()
	{
		QTest::addColumn<int>("jxl_primaries");
		QTest::addColumn<int>("jxl_white_point");
		QTest::addColumn<int>("jxl_transfer");
		QTest::addColumn<double>("jxl_gamma");
		QTest::addColumn<bool>("expect_icc");
		QTest::addColumn<int>("expected_primaries");
		QTest::addColumn<int>("expected_transfer");
		QTest::addColumn<QStringList>("expected_ignored");

		const auto row = [](const char * name, JxlPrimaries prim, JxlWhitePoint wp, JxlTransferFunction tf,
		                    double gamma, color_primaries exp_prim, transfer_function exp_tf)
		{
			QTest::newRow(name) << static_cast<int>(prim) << static_cast<int>(wp) << static_cast<int>(tf) << gamma
			                    << false << static_cast<int>(exp_prim) << static_cast<int>(exp_tf) << QStringList{};
		};
		row("P3_PQ", JXL_PRIMARIES_P3, JXL_WHITE_POINT_D65, JXL_TRANSFER_FUNCTION_PQ, 0.0, color_primaries::display_p3,
		    transfer_function::pq);
		row("BT2020_HLG", JXL_PRIMARIES_2100, JXL_WHITE_POINT_D65, JXL_TRANSFER_FUNCTION_HLG, 0.0,
		    color_primaries::bt2020, transfer_function::hlg);
		row("DCI_PQ", JXL_PRIMARIES_P3, JXL_WHITE_POINT_DCI, JXL_TRANSFER_FUNCTION_PQ, 0.0, color_primaries::dci,
		    transfer_function::pq);
		row("sRGB_gamma22", JXL_PRIMARIES_SRGB, JXL_WHITE_POINT_D65, JXL_TRANSFER_FUNCTION_GAMMA, 1.0 / 2.2,
		    color_primaries::bt709, transfer_function::gamma22);
		QTest::newRow("custom_PQ") << static_cast<int>(JXL_PRIMARIES_CUSTOM) << static_cast<int>(JXL_WHITE_POINT_D65)
		                           << static_cast<int>(JXL_TRANSFER_FUNCTION_PQ) << 0.0 << true << 0 << 0
		                           << QStringList{QStringLiteral(
		                                  "HDR range of the color encoding (shown as SDR through its ICC profile)")};
	}

	void test_jxl_encoded_color()
	{
		QFETCH(int, jxl_primaries);
		QFETCH(int, jxl_white_point);
		QFETCH(int, jxl_transfer);
		QFETCH(double, jxl_gamma);
		QFETCH(bool, expect_icc);
		QFETCH(int, expected_primaries);
		QFETCH(int, expected_transfer);
		QFETCH(QStringList, expected_ignored);

		JxlColorEncoding ce{};
		JxlColorEncodingSetToSRGB(&ce, JXL_FALSE);
		ce.primaries = static_cast<JxlPrimaries>(jxl_primaries);
		ce.white_point = static_cast<JxlWhitePoint>(jxl_white_point);
		ce.transfer_function = static_cast<JxlTransferFunction>(jxl_transfer);
		ce.gamma = jxl_gamma;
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

		constexpr int patch_px = 8;
		const std::vector<uint16_t> gray(static_cast<size_t>(patch_px) * patch_px * 3, 0x8000);
		const QString path = tmp_dir_.filePath(QStringLiteral("%1.jxl").arg(QTest::currentDataTag()));
		QVERIFY(write_jxl_uint16(path, patch_px, patch_px, 16, gray, &ce));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		if (expect_icc)
		{
			QVERIFY(std::holds_alternative<icc_profile>(doc_res->color));
		}
		else
		{
			const auto * parametric = std::get_if<parametric_color>(&doc_res->color);
			QVERIFY(parametric);
			QCOMPARE(static_cast<int>(parametric->primaries), expected_primaries);
			QCOMPARE(static_cast<int>(parametric->transfer), expected_transfer);
		}
		QStringList ignored;
		for (const std::string & feature : doc_res->ignored)
			ignored << QString::fromStdString(feature);
		QCOMPARE(ignored, expected_ignored);
	}

	void test_native_linear_fp16_hdr_jxl()
	{
		constexpr int patch_px = 8;
		constexpr int test_width = patch_px * 4;
		constexpr int test_height = patch_px;
		// 4 linear Display P3 HDR patches: 0.5 gray, 1.0 SDR white, 3.5 HDR white, (3.0, 0.0, 0.0) P3 HDR red.
		constexpr std::array<std::array<float, 3>, 4> hdr_p3 = {{
		    {0.5f, 0.5f, 0.5f},
		    {1.0f, 1.0f, 1.0f},
		    {3.5f, 3.5f, 3.5f},
		    {3.0f, 0.0f, 0.0f},
		}};

		std::vector<float> rgb_f32(static_cast<size_t>(test_width) * test_height * 3);
		for (int y = 0; y < test_height; ++y)
		{
			for (int p = 0; p < 4; ++p)
			{
				for (int x = 0; x < patch_px; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * test_width + p * patch_px + x) * 3;
					rgb_f32[idx + 0] = hdr_p3[p][0];
					rgb_f32[idx + 1] = hdr_p3[p][1];
					rgb_f32[idx + 2] = hdr_p3[p][2];
				}
			}
		}

		auto enc = JxlEncoderMake(nullptr);
		QVERIFY(enc != nullptr);
		JxlBasicInfo info{};
		JxlEncoderInitBasicInfo(&info);
		info.xsize = test_width;
		info.ysize = test_height;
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
		QCOMPARE(JxlEncoderAddImageFrame(opts, &fmt, rgb_f32.data(), rgb_f32.size() * sizeof(float)), JXL_ENC_SUCCESS);
		JxlEncoderCloseInput(enc.get());

		std::vector<uint8_t> jxl_bytes(4096);
		uint8_t * next_out = jxl_bytes.data();
		size_t avail = jxl_bytes.size();
		for (;;)
		{
			const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &next_out, &avail);
			if (st == JXL_ENC_NEED_MORE_OUTPUT)
			{
				const size_t wr = static_cast<size_t>(next_out - jxl_bytes.data());
				jxl_bytes.resize(jxl_bytes.size() * 2);
				next_out = jxl_bytes.data() + wr;
				avail = jxl_bytes.size() - wr;
			}
			else
			{
				QCOMPARE(st, JXL_ENC_SUCCESS);
				jxl_bytes.resize(static_cast<size_t>(next_out - jxl_bytes.data()));
				break;
			}
		}

		const QString path = tmp_dir_.filePath(QStringLiteral("native_hdr_fp16.jxl"));
		QVERIFY(write_bytes_file(path, jxl_bytes));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.format(), pixel_format::rgba16f);
		const color_info linear_p3 = parametric_color{color_primaries::display_p3, transfer_function::linear, {}};
		QCOMPARE(doc_res->color, linear_p3);

		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(doc_res->primary, tex.tex));
		// The file has no peak luminance; describe it as mastered at 4.0x SDR white.
		const color_info linear_p3_hdr = parametric_color{
		    color_primaries::display_p3, transfer_function::linear, {.mastering_max_nits = 4.0f * sdr_white_nits}};
		const tile_draw tile = tile_with_color(tex.tex, linear_p3_hdr);

		// HDR display (4.0x headroom): exact passthrough of >1.0 peaks and unbounded P3 red.
		image_buffer hdr_out;
		QVERIFY(render_tile(renderer_, tile, hdr_out, display_with_headroom(4.0f)));
		const auto p2 = read_fp16_pixel(hdr_out, 2 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(std::abs(p2[0] - 3.5f) < 0.05f && std::abs(p2[1] - 3.5f) < 0.05f,
		         "Native FP16 HDR white 3.5 did not pass through intact");
		const auto p3 = read_fp16_pixel(hdr_out, 3 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(std::abs(p3[0] - 3.0f * 1.22494f) < 0.06f && p3[1] < -0.10f,
		         "Native FP16 Display P3 HDR red did not map to unbounded scRGB (~3.675, -0.126)");

		// SDR display (1.0x headroom): spline tone-mapping compresses 3.5 -> <= 1.05.
		image_buffer sdr_out;
		QVERIFY(render_tile(renderer_, tile, sdr_out, display_with_headroom(1.0f)));
		const auto tm2 = read_fp16_pixel(sdr_out, 2 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(tm2[0] > 0.75f && tm2[0] <= 1.05f, "Native FP16 HDR white not tone-mapped into SDR [0.75, 1.05]");
	}

	/// Verifies CICP-only files (no embedded ICC blob) map wide-gamut primaries accurately into scRGB.
	void test_cicp_without_icc_data()
	{
		QTest::addColumn<int>("avif_prim");
		QTest::addColumn<int>("expected_prim");
		QTest::addColumn<float>("expected_red_r");
		QTest::addColumn<float>("expected_red_g");

		QTest::newRow("AVIF_CICP_DisplayP3") << static_cast<int>(AVIF_COLOR_PRIMARIES_SMPTE432)
		                                     << static_cast<int>(color_primaries::display_p3) << 1.22494f << -0.04206f;
		QTest::newRow("AVIF_CICP_BT2020") << static_cast<int>(AVIF_COLOR_PRIMARIES_BT2020)
		                                  << static_cast<int>(color_primaries::bt2020) << 1.66049f << -0.12455f;
	}

	void test_cicp_without_icc()
	{
		QFETCH(int, avif_prim);
		QFETCH(int, expected_prim);
		QFETCH(float, expected_red_r);
		QFETCH(float, expected_red_g);

		constexpr int test_width = 16;
		constexpr int test_height = 16;
		std::vector<uint16_t> rgb16(static_cast<size_t>(test_width) * test_height * 3, 0);
		for (int i = 0; i < test_width * test_height; ++i)
			rgb16[i * 3 + 0] = 65535;

		const QString path = tmp_dir_.filePath(QStringLiteral("%1.avif").arg(QTest::currentDataTag()));
		QVERIFY(write_avif_cicp(path, test_width, test_height, 10, static_cast<avifColorPrimaries>(avif_prim),
		                        AVIF_TRANSFER_CHARACTERISTICS_SRGB, rgb16));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		const auto * parametric = std::get_if<parametric_color>(&doc_res->color);
		QVERIFY2(parametric, "Expected CICP-only AVIF without ICC profile");
		QCOMPARE(static_cast<int>(parametric->primaries), expected_prim);

		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(doc_res->primary, tex.tex));
		const tile_draw tile = tile_with_color(tex.tex, doc_res->color);

		image_buffer out;
		QVERIFY(render_tile(renderer_, tile, out));
		const auto px = read_fp16_pixel(out, test_width / 2, test_height / 2);
		QVERIFY2(std::abs(px[0] - expected_red_r) < 0.015f && std::abs(px[1] - expected_red_g) < 0.015f,
		         "CICP-only AVIF red did not map to exact unbounded linear scRGB");
	}

	void test_pq_peak_luminance_data()
	{
		QTest::addColumn<int>("max_cll");
		QTest::addColumn<QStringList>("expected_guesses");
		QTest::newRow("clli_1000") << 1000 << QStringList{};
		QTest::newRow("no_metadata") << 0
		                             << QStringList{QStringLiteral(
		                                    "peak luminance of the PQ image (tone-mapped as 10000 nits)")};
	}

	/// Verifies the peak luminance of a PQ image comes from its metadata, and that a missing one is reported.
	void test_pq_peak_luminance()
	{
		QFETCH(int, max_cll);
		QFETCH(QStringList, expected_guesses);

		// BT.2100 PQ code value of SDR white (203 nits): 0.58069.
		constexpr int patch_px = 8;
		const std::vector<uint16_t> white(static_cast<size_t>(patch_px) * patch_px * 3, 38055);
		const QString path = tmp_dir_.filePath(QStringLiteral("pq_%1.avif").arg(QTest::currentDataTag()));
		QVERIFY(write_avif_cicp(path, patch_px, patch_px, 10, AVIF_COLOR_PRIMARIES_BT2020,
		                        AVIF_TRANSFER_CHARACTERISTICS_PQ, white, static_cast<uint16_t>(max_cll)));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QStringList guesses;
		for (const std::string & guess : doc_res->guesses)
			guesses << QString::fromStdString(guess);
		QCOMPARE(guesses, expected_guesses);
		if (max_cll == 0)
			return;

		// The display shows the whole range of the image, so nothing is tone-mapped and SDR white stays 1.0.
		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(doc_res->primary, tex.tex));
		const tile_draw tile = tile_with_color(tex.tex, doc_res->color);
		image_buffer out;
		QVERIFY(render_tile(renderer_, tile, out, display_with_headroom(static_cast<float>(max_cll) / sdr_white_nits)));
		const auto px = read_fp16_pixel(out, patch_px / 2, patch_px / 2);
#if PL_API_VER < 364
		QEXPECT_FAIL("clli_1000", "libplacebo before 7.387 takes the peak only from the mastering display", Abort);
#endif
		QVERIFY2(std::abs(px[0] - 1.0f) < 0.02f && std::abs(px[1] - 1.0f) < 0.02f,
		         qPrintable(QStringLiteral("PQ SDR white rendered as %1").arg(px[0])));
	}

	void test_pq_on_display_data()
	{
		QTest::addColumn<float>("headroom");
		QTest::newRow("sdr") << 1.0f;
		QTest::newRow("hdr_capped") << 2.0f;
		QTest::newRow("hdr_uncapped") << 10.0f;
	}

	/// Verifies that a PQ image mastered at 1000 nits keeps its absolute luminance in the scene, and is tone-mapped
	/// only for displays whose peak is below its own.
	void test_pq_on_display()
	{
		QFETCH(float, headroom);

		// SDR white (203 nits) and the mastering peak (1000 nits) in BT.2100 PQ.
		constexpr int patch_px = 8;
		const std::array<float, 2> nits = {sdr_white_nits, 1000.0f};
		image_buffer img;
		img.allocate(patch_px * 2, patch_px, pixel_format::rgba16, false);
		for (int y = 0; y < patch_px; ++y)
		{
			auto * row = reinterpret_cast<uint16_t *>(img.scan_line(y));
			for (int x = 0; x < patch_px * 2; ++x)
			{
				const auto code = static_cast<uint16_t>(std::lround(pq_code(nits[x / patch_px]) * 65535.0f));
				row[x * 4 + 0] = row[x * 4 + 1] = row[x * 4 + 2] = code;
				row[x * 4 + 3] = 65535;
			}
		}
		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(img, tex.tex));
		const color_info pq1000 =
		    parametric_color{color_primaries::bt2020, transfer_function::pq, {.mastering_max_nits = 1000.0f}};
		const tile_draw tile = tile_with_color(tex.tex, pq1000);

		image_buffer scene;
		QVERIFY(render_tile(renderer_, tile, scene));
		const float scene_white = read_fp16_pixel(scene, patch_px / 2, patch_px / 2)[1];
		const float scene_peak = read_fp16_pixel(scene, patch_px + patch_px / 2, patch_px / 2)[1];
		QVERIFY2(std::abs(scene_white - 1.0f) < 0.01f && std::abs(scene_peak - 1000.0f / sdr_white_nits) < 0.03f,
		         qPrintable(QStringLiteral("Scene: white %1, peak %2").arg(scene_white).arg(scene_peak)));

		image_buffer shown;
		QVERIFY(render_tile(renderer_, tile, shown, display_with_headroom(headroom)));
		const float white = read_fp16_pixel(shown, patch_px / 2, patch_px / 2)[1];
		const float peak = read_fp16_pixel(shown, patch_px + patch_px / 2, patch_px / 2)[1];
		const QString values = QStringLiteral("white %1, peak %2").arg(white).arg(peak);
		if (headroom >= 1000.0f / sdr_white_nits)
		{
			// The display shows the whole image: nothing is tone-mapped.
			QVERIFY2(std::abs(white - scene_white) < 0.005f && std::abs(peak - scene_peak) < 0.02f, qPrintable(values));
			return;
		}
		// The peak fits the display, SDR white is not brightened, and the highlight stays brighter than white.
		// libplacebo's tone curve darkens SDR white too (to about 0.41 on an SDR display).
		QVERIFY2(peak <= headroom * 1.01f && peak > 0.9f * headroom, qPrintable(values));
		QVERIFY2(white <= 1.0f + 0.005f && white > 0.25f && peak > white, qPrintable(values));
	}

	void test_output_description_data()
	{
		QTest::addColumn<float>("max_nits");
		QTest::addColumn<float>("reference_nits");
		QTest::addColumn<int>("expected_signal");
		QTest::addColumn<float>("expected_peak_nits");
		QTest::newRow("sdr") << sdr_white_nits << sdr_white_nits << static_cast<int>(output_signal::sdr)
		                     << sdr_white_nits;
		QTest::newRow("sdr_rounding") << 204.0f << sdr_white_nits << static_cast<int>(output_signal::sdr)
		                              << sdr_white_nits;
		QTest::newRow("hdr_kwin") << 1200.0f << 400.0f << static_cast<int>(output_signal::pq) << 609.0f;
		QTest::newRow("hdr_1000") << 1000.0f << sdr_white_nits << static_cast<int>(output_signal::pq) << 1000.0f;
	}

	/// Verifies the output is SDR for an SDR display and PQ peaking at the display's headroom for an HDR one.
	void test_output_description()
	{
		QFETCH(float, max_nits);
		QFETCH(float, reference_nits);
		QFETCH(int, expected_signal);
		QFETCH(float, expected_peak_nits);
		const output_description output = output_description_for({0.0f, max_nits, reference_nits});
		QCOMPARE(static_cast<int>(output.signal), expected_signal);
		QCOMPARE(output.peak_nits, expected_peak_nits);
	}

	void test_output_encoding_data()
	{
		QTest::addColumn<float>("headroom");
		QTest::newRow("sdr") << 1.0f;
		QTest::newRow("hdr") << 4.0f;
	}

	/// Verifies what the compositor receives: BT.2020 in Gamma 2.2 for an SDR display, and BT.2100 PQ with SDR
	/// white at 203 nits for an HDR one, so the display's headroom never darkens SDR images.
	void test_output_encoding()
	{
		QFETCH(float, headroom);

		// sRGB mid-gray, red and white, and the same in linear BT.2020.
		constexpr int patch_px = 8;
		constexpr std::array<std::array<uint8_t, 3>, 3> srgb = {{{128, 128, 128}, {255, 0, 0}, {255, 255, 255}}};
		constexpr float gray = 0.21586f;
		const std::array<std::array<float, 3>, 3> bt2020 = {
		    {{gray, gray, gray}, {0.62740f, 0.06910f, 0.01639f}, {1.0f, 1.0f, 1.0f}}};
		image_buffer img;
		img.allocate(patch_px * 3, patch_px, pixel_format::rgba8, false);
		for (int y = 0; y < patch_px; ++y)
		{
			uint8_t * row = img.scan_line(y);
			for (int x = 0; x < patch_px * 3; ++x)
			{
				for (int c = 0; c < 3; ++c)
					row[x * 4 + c] = srgb[x / patch_px][c];
				row[x * 4 + 3] = 255;
			}
		}
		tex_guard tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(img, tex.tex));
		tile_draw tile{};
		tile.texture = &tex.tex;

		image_buffer out;
		QVERIFY(render_tile(renderer_, tile, out, display_with_headroom(headroom), true));
		QCOMPARE(out.format(), pixel_format::rgba16);
		for (int p = 0; p < 3; ++p)
		{
			const auto * px = reinterpret_cast<const uint16_t *>(out.const_scan_line(patch_px / 2)) +
			                  (p * patch_px + patch_px / 2) * 4;
			for (int c = 0; c < 3; ++c)
			{
				const float linear = bt2020[p][c];
				const float expected =
				    (headroom > 1.0f) ? pq_code(sdr_white_nits * linear) : std::pow(linear, 1.0f / 2.2f);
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

	/// Verifies that decoding a reduced region for a Browse thumbnail preserves aspect ratio and color.
	void test_thumbnail_downscale_max_dimension_data()
	{
		QTest::addColumn<QString>("format");
		QTest::newRow("JPG") << QStringLiteral("jpg");
		QTest::newRow("PNG") << QStringLiteral("png");
		QTest::newRow("JXL") << QStringLiteral("jxl");
	}

	void test_thumbnail_downscale_max_dimension()
	{
		QFETCH(QString, format);

		constexpr int test_width = 256;
		constexpr int test_height = 128;
		const QString path = tmp_dir_.filePath(QStringLiteral("thumb_%1.%2").arg(QTest::currentDataTag(), format));
		if (format == QStringLiteral("jpg"))
		{
			QVERIFY(write_jpeg_solid(path, test_width, test_height, 64, 192, 128));
		}
		else
		{
			std::vector<uint16_t> rgb16(static_cast<size_t>(test_width) * test_height * 3);
			for (int i = 0; i < test_width * test_height; ++i)
			{
				rgb16[i * 3 + 0] = static_cast<uint16_t>(64 * 257);
				rgb16[i * 3 + 1] = static_cast<uint16_t>(192 * 257);
				rgb16[i * 3 + 2] = static_cast<uint16_t>(128 * 257);
			}
			if (format == QStringLiteral("png"))
				QVERIFY(write_png16(path, test_width, test_height, rgb16));
			else
				QVERIFY(write_jxl_uint16(path, test_width, test_height, 16, rgb16));
		}

		const auto doc_res = decode_file(fs_path(path), image_region{{64, 64}});
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.width(), 64);
		QCOMPARE(doc_res->primary.height(), 32);

		const image_buffer rgba8 = doc_res->primary.convert_to_rgba8();
		const uint8_t * px = rgba8.const_scan_line(16) + 32 * 4;
		QVERIFY(std::abs(static_cast<int>(px[0]) - 64) <= 3);
		QVERIFY(std::abs(static_cast<int>(px[1]) - 192) <= 3);
		QVERIFY(std::abs(static_cast<int>(px[2]) - 128) <= 3);
	}

	/// Pure CPU unit tests for display_luminance::headroom_ratio().
	void test_display_luminance()
	{
		const display_luminance sdr{0.0f, sdr_white_nits, sdr_white_nits};
		QCOMPARE(sdr.headroom_ratio(), 1.0f);

		const display_luminance hdr1000{0.0005f, 1000.0f, sdr_white_nits};
		QVERIFY(std::abs(hdr1000.headroom_ratio() - (1000.0f / sdr_white_nits)) < 1e-4f);

		const display_luminance invalid_zero{0.0f, 0.0f, 0.0f};
		QCOMPARE(invalid_zero.headroom_ratio(), 1.0f);

		const display_luminance inverted{0.0f, 80.0f, 200.0f};
		QCOMPARE(inverted.headroom_ratio(), 1.0f);
	}
};

QTEST_GUILESS_MAIN(test_display_fidelity)
#include "test_display_fidelity.moc"
