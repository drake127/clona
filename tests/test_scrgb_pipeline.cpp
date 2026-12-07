#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers_io.h"
#include "test_helpers_render.h"
#include "vulkan_renderer.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <jxl/encode.h>
#include <jxl/encode_cxx.h>
#include <lcms2.h>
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
#include <string>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::core;
using namespace clona::io;
using namespace clona::render;
using namespace clona::test_helpers;

enum class test_color_space
{
	srgb,
	display_p3,
	bt2020,
	adobe_rgb,
	no_icc,
};

enum class test_file_format
{
	jpeg,
	png,
	jxl,
};

struct color_patch
{
	const char * name;
	std::array<float, 3> rgb; // Encoded [0..1] in source color space
};

constexpr int patch_size = 16;
constexpr std::array<color_patch, 8> patches = {{
    {"Black", {0.0f, 0.0f, 0.0f}},
    {"White", {1.0f, 1.0f, 1.0f}},
    {"MidGray", {0.5f, 0.5f, 0.5f}},
    {"DarkGray", {0.2f, 0.2f, 0.2f}},
    {"Red", {1.0f, 0.0f, 0.0f}},
    {"Green", {0.0f, 1.0f, 0.0f}},
    {"Blue", {0.0f, 0.0f, 1.0f}},
    {"Teal", {0.2f, 0.8f, 0.6f}},
}};

unique_profile create_test_profile(test_color_space cs)
{
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	constexpr cmsFloat64Number srgb_params[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	constexpr cmsFloat64Number bt2020_params[5] = {
	    1.0 / 0.45, 1.0 / 1.09929682680944, 0.09929682680944 / 1.09929682680944, 1.0 / 4.5, 0.0812428582986315,
	};

	switch (cs)
	{
	case test_color_space::srgb:
	case test_color_space::no_icc:
		return unique_profile(cmsCreate_sRGBProfile());
	case test_color_space::display_p3:
	{
		constexpr cmsCIExyYTRIPLE p3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
		unique_tone_curve trc(cmsBuildParametricToneCurve(nullptr, 4, srgb_params));
		cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
		return unique_profile(cmsCreateRGBProfile(&d65, &p3, curves));
	}
	case test_color_space::bt2020:
	{
		constexpr cmsCIExyYTRIPLE k2020 = {{0.708, 0.292, 1.0}, {0.170, 0.797, 1.0}, {0.131, 0.046, 1.0}};
		unique_tone_curve trc(cmsBuildParametricToneCurve(nullptr, 4, bt2020_params));
		cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
		return unique_profile(cmsCreateRGBProfile(&d65, &k2020, curves));
	}
	case test_color_space::adobe_rgb:
	{
		constexpr cmsCIExyYTRIPLE adobe = {{0.640, 0.330, 1.0}, {0.210, 0.710, 1.0}, {0.150, 0.060, 1.0}};
		unique_tone_curve trc(cmsBuildGamma(nullptr, 563.0 / 256.0));
		cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
		return unique_profile(cmsCreateRGBProfile(&d65, &adobe, curves));
	}
	}
	return unique_profile(cmsCreate_sRGBProfile());
}

std::vector<uint8_t> serialize_profile(cmsHPROFILE prof)
{
	if (!prof)
		return {};
	cmsUInt32Number sz = 0;
	if (!cmsSaveProfileToMem(prof, nullptr, &sz) || sz == 0)
		return {};
	std::vector<uint8_t> out(sz);
	if (!cmsSaveProfileToMem(prof, out.data(), &sz))
		return {};
	out.resize(sz);
	return out;
}

unique_profile create_linear_scrgb_profile()
{
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE bt709 = {{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};
	unique_tone_curve lin(cmsBuildGamma(nullptr, 1.0));
	cmsToneCurve * curves[3] = {lin.get(), lin.get(), lin.get()};
	return unique_profile(cmsCreateRGBProfile(&d65, &bt709, curves));
}

/// Computes ground-truth unbounded linear scRGB (BT.709 primaries, gamma 1.0) for each quantized patch.
std::array<std::array<float, 3>, patches.size()> compute_expected_scrgb(test_color_space cs, int bit_depth)
{
	unique_profile src = create_test_profile(cs);
	unique_profile dst = create_linear_scrgb_profile();
	unique_transform xf(cmsCreateTransform(src.get(), TYPE_RGB_FLT, dst.get(), TYPE_RGB_FLT,
	                                       INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));

	const float max_code = static_cast<float>((1u << bit_depth) - 1u);
	std::array<std::array<float, 3>, patches.size()> expected{};
	for (size_t i = 0; i < patches.size(); ++i)
	{
		float in_rgb[3]{};
		for (int c = 0; c < 3; ++c)
		{
			const float q = std::round(std::clamp(patches[i].rgb[c], 0.0f, 1.0f) * max_code) / max_code;
			in_rgb[c] = q;
		}
		cmsDoTransform(xf.get(), in_rgb, expected[i].data(), 1);
	}
	return expected;
}

bool write_jpeg_test_pattern(const QString & path, const std::vector<uint8_t> & icc)
{
	const int w = static_cast<int>(patches.size()) * patch_size;
	const int h = patch_size;
	std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
	for (int y = 0; y < h; ++y)
	{
		for (size_t p = 0; p < patches.size(); ++p)
		{
			const uint8_t r = static_cast<uint8_t>(std::lround(patches[p].rgb[0] * 255.0f));
			const uint8_t g = static_cast<uint8_t>(std::lround(patches[p].rgb[1] * 255.0f));
			const uint8_t b = static_cast<uint8_t>(std::lround(patches[p].rgb[2] * 255.0f));
			for (int x = 0; x < patch_size; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * w + p * patch_size + x) * 3;
				rgb[idx + 0] = r;
				rgb[idx + 1] = g;
				rgb[idx + 2] = b;
			}
		}
	}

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
	// 4:4:4 sampling so solid color patches have zero chroma subsampling bleed.
	cinfo.comp_info[0].h_samp_factor = 1;
	cinfo.comp_info[0].v_samp_factor = 1;
	cinfo.comp_info[1].h_samp_factor = 1;
	cinfo.comp_info[1].v_samp_factor = 1;
	cinfo.comp_info[2].h_samp_factor = 1;
	cinfo.comp_info[2].v_samp_factor = 1;

	jpeg_start_compress(&cinfo, TRUE);
	if (!icc.empty())
	{
		jpeg_write_icc_profile(&cinfo, icc.data(), static_cast<unsigned int>(icc.size()));
	}
	for (int y = 0; y < h; ++y)
	{
		JSAMPROW row = rgb.data() + static_cast<size_t>(y) * w * 3;
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	std::fclose(fp);
	return true;
}

bool write_png_test_pattern(const QString & path, int bit_depth, const std::vector<uint8_t> & icc)
{
	const int w = static_cast<int>(patches.size()) * patch_size;
	const int h = patch_size;

	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp)
		return false;

	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	png_infop info = png ? png_create_info_struct(png) : nullptr;
	if (!png || !info)
	{
		if (png)
			png_destroy_write_struct(&png, &info);
		std::fclose(fp);
		return false;
	}
	if (setjmp(png_jmpbuf(png)))
	{
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);
		return false;
	}

	png_init_io(png, fp);
	png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), bit_depth, PNG_COLOR_TYPE_RGB,
	             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	if (!icc.empty())
	{
		png_set_iCCP(png, info, "ICC Profile", PNG_COMPRESSION_TYPE_BASE, icc.data(),
		             static_cast<png_uint_32>(icc.size()));
	}
	png_write_info(png, info);

	if (bit_depth == 16)
	{
		std::vector<uint8_t> row(static_cast<size_t>(w) * 6);
		for (size_t p = 0; p < patches.size(); ++p)
		{
			const uint16_t vals[3] = {
			    static_cast<uint16_t>(std::lround(patches[p].rgb[0] * 65535.0f)),
			    static_cast<uint16_t>(std::lround(patches[p].rgb[1] * 65535.0f)),
			    static_cast<uint16_t>(std::lround(patches[p].rgb[2] * 65535.0f)),
			};
			for (int x = 0; x < patch_size; ++x)
			{
				const size_t base = (p * patch_size + x) * 6;
				for (int c = 0; c < 3; ++c)
				{
					row[base + c * 2 + 0] = static_cast<uint8_t>(vals[c] >> 8);
					row[base + c * 2 + 1] = static_cast<uint8_t>(vals[c] & 0xFF);
				}
			}
		}
		for (int y = 0; y < h; ++y)
			png_write_row(png, row.data());
	}
	else
	{
		std::vector<uint8_t> row(static_cast<size_t>(w) * 3);
		for (size_t p = 0; p < patches.size(); ++p)
		{
			const uint8_t r = static_cast<uint8_t>(std::lround(patches[p].rgb[0] * 255.0f));
			const uint8_t g = static_cast<uint8_t>(std::lround(patches[p].rgb[1] * 255.0f));
			const uint8_t b = static_cast<uint8_t>(std::lround(patches[p].rgb[2] * 255.0f));
			for (int x = 0; x < patch_size; ++x)
			{
				const size_t base = (p * patch_size + x) * 3;
				row[base + 0] = r;
				row[base + 1] = g;
				row[base + 2] = b;
			}
		}
		for (int y = 0; y < h; ++y)
			png_write_row(png, row.data());
	}

	png_write_end(png, info);
	png_destroy_write_struct(&png, &info);
	std::fclose(fp);
	return true;
}

bool write_jxl_test_pattern(const QString & path, int bit_depth, const std::vector<uint8_t> & icc)
{
	const int w = static_cast<int>(patches.size()) * patch_size;
	const int h = patch_size;

	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		return false;

	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(w);
	info.ysize = static_cast<uint32_t>(h);
	info.bits_per_sample = static_cast<uint32_t>(bit_depth);
	info.num_color_channels = 3;
	info.num_extra_channels = 0;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
		return false;

	if (!icc.empty())
	{
		if (JxlEncoderSetICCProfile(enc.get(), icc.data(), icc.size()) != JXL_ENC_SUCCESS)
			return false;
	}
	else
	{
		JxlColorEncoding color_enc{};
		JxlColorEncodingSetToSRGB(&color_enc, JXL_FALSE);
		if (JxlEncoderSetColorEncoding(enc.get(), &color_enc) != JXL_ENC_SUCCESS)
			return false;
	}

	JxlEncoderFrameSettings * opts = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
	if (!opts)
		return false;
	JxlEncoderSetFrameLossless(opts, JXL_TRUE);

	JxlPixelFormat fmt{};
	fmt.num_channels = 3;
	fmt.endianness = JXL_NATIVE_ENDIAN;
	fmt.align = 0;

	if (bit_depth == 8)
	{
		fmt.data_type = JXL_TYPE_UINT8;
		std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 3);
		for (int y = 0; y < h; ++y)
		{
			for (size_t p = 0; p < patches.size(); ++p)
			{
				const uint8_t r = static_cast<uint8_t>(std::lround(patches[p].rgb[0] * 255.0f));
				const uint8_t g = static_cast<uint8_t>(std::lround(patches[p].rgb[1] * 255.0f));
				const uint8_t b = static_cast<uint8_t>(std::lround(patches[p].rgb[2] * 255.0f));
				for (int x = 0; x < patch_size; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * w + p * patch_size + x) * 3;
					pixels[idx + 0] = r;
					pixels[idx + 1] = g;
					pixels[idx + 2] = b;
				}
			}
		}
		if (JxlEncoderAddImageFrame(opts, &fmt, pixels.data(), pixels.size()) != JXL_ENC_SUCCESS)
			return false;
	}
	else
	{
		// libjxl scales JXL_TYPE_UINT16 input [0..65535] to the codestream's bits_per_sample (10 or 16).
		fmt.data_type = JXL_TYPE_UINT16;
		const float max_code = static_cast<float>((1u << bit_depth) - 1u);
		std::vector<uint16_t> pixels(static_cast<size_t>(w) * h * 3);
		for (int y = 0; y < h; ++y)
		{
			for (size_t p = 0; p < patches.size(); ++p)
			{
				auto to_u16 = [&](float v) -> uint16_t
				{
					const float q = std::round(std::clamp(v, 0.0f, 1.0f) * max_code) / max_code;
					return static_cast<uint16_t>(std::lround(q * 65535.0f));
				};
				const uint16_t r = to_u16(patches[p].rgb[0]);
				const uint16_t g = to_u16(patches[p].rgb[1]);
				const uint16_t b = to_u16(patches[p].rgb[2]);
				for (int x = 0; x < patch_size; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * w + p * patch_size + x) * 3;
					pixels[idx + 0] = r;
					pixels[idx + 1] = g;
					pixels[idx + 2] = b;
				}
			}
		}
		if (JxlEncoderAddImageFrame(opts, &fmt, pixels.data(), pixels.size() * sizeof(uint16_t)) != JXL_ENC_SUCCESS)
		{
			return false;
		}
	}

	JxlEncoderCloseInput(enc.get());
	std::vector<uint8_t> compressed(4096);
	uint8_t * next_out = compressed.data();
	size_t avail_out = compressed.size();
	for (;;)
	{
		const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &next_out, &avail_out);
		if (st == JXL_ENC_NEED_MORE_OUTPUT)
		{
			const size_t written = static_cast<size_t>(next_out - compressed.data());
			compressed.resize(compressed.size() * 2);
			next_out = compressed.data() + written;
			avail_out = compressed.size() - written;
		}
		else if (st == JXL_ENC_SUCCESS)
		{
			compressed.resize(static_cast<size_t>(next_out - compressed.data()));
			break;
		}
		else
		{
			return false;
		}
	}

	return write_bytes_file(path, compressed);
}

} // namespace

Q_DECLARE_METATYPE(test_color_space)
Q_DECLARE_METATYPE(test_file_format)

class test_scrgb_pipeline : public QObject
{
	Q_OBJECT

private:
	vulkan_renderer renderer_;
	QTemporaryDir tmp_dir_;

private slots:
	void initTestCase()
	{
		QVERIFY2(tmp_dir_.isValid(), "Failed to create temporary directory for test patterns");
		QVERIFY2(renderer_.init_headless(), "No Vulkan device available (a software one such as lavapipe suffices)");
	}

	void cleanupTestCase() { renderer_.shutdown(); }

	void test_color_space_to_scrgb_data()
	{
		QTest::addColumn<test_file_format>("format");
		QTest::addColumn<int>("bit_depth");
		QTest::addColumn<test_color_space>("color_space");

		struct format_spec
		{
			const char * label;
			test_file_format fmt;
			int bits;
		};
		constexpr std::array<format_spec, 6> formats = {{
		    {"JPG_8b", test_file_format::jpeg, 8},
		    {"PNG_8b", test_file_format::png, 8},
		    {"PNG_16b", test_file_format::png, 16},
		    {"JXL_8b", test_file_format::jxl, 8},
		    {"JXL_10b", test_file_format::jxl, 10},
		    {"JXL_16b", test_file_format::jxl, 16},
		}};

		struct cs_spec
		{
			const char * label;
			test_color_space cs;
		};
		constexpr std::array<cs_spec, 5> color_spaces = {{
		    {"sRGB", test_color_space::srgb},
		    {"DisplayP3", test_color_space::display_p3},
		    {"BT2020", test_color_space::bt2020},
		    {"AdobeRGB", test_color_space::adobe_rgb},
		    {"NoICC", test_color_space::no_icc},
		}};

		for (const auto & f : formats)
		{
			for (const auto & c : color_spaces)
			{
				const std::string tag = std::string(f.label) + "_" + c.label;
				QTest::newRow(tag.c_str()) << f.fmt << f.bits << c.cs;
			}
		}
	}

	void test_color_space_to_scrgb()
	{
		QFETCH(test_file_format, format);
		QFETCH(int, bit_depth);
		QFETCH(test_color_space, color_space);

		std::vector<uint8_t> icc_bytes;
		if (color_space != test_color_space::no_icc)
		{
			unique_profile prof = create_test_profile(color_space);
			QVERIFY(prof != nullptr);
			icc_bytes = serialize_profile(prof.get());
			QVERIFY(!icc_bytes.empty());
		}

		const char * ext = (format == test_file_format::jpeg)  ? "jpg"
		                   : (format == test_file_format::png) ? "png"
		                                                       : "jxl";
		const QString file_path = tmp_dir_.filePath(QStringLiteral("%1.%2").arg(QTest::currentDataTag(), ext));

		bool wrote = false;
		switch (format)
		{
		case test_file_format::jpeg:
			wrote = write_jpeg_test_pattern(file_path, icc_bytes);
			break;
		case test_file_format::png:
			wrote = write_png_test_pattern(file_path, bit_depth, icc_bytes);
			break;
		case test_file_format::jxl:
			wrote = write_jxl_test_pattern(file_path, bit_depth, icc_bytes);
			break;
		}
		QVERIFY2(wrote, "Failed to encode synthetic test pattern");

		// 1. Decode via Clona's production codecs.
		auto decoded = decode_file(fs_path(file_path));
		QVERIFY2(decoded.has_value(), decoded.has_value() ? "" : decoded.error().c_str());

		const image_document & doc = *decoded;
		QCOMPARE(doc.primary.width(), static_cast<int>(patches.size()) * patch_size);
		QCOMPARE(doc.primary.height(), patch_size);
		const pixel_format expected_fmt = (bit_depth > 8) ? pixel_format::rgba16 : pixel_format::rgba8;
		QCOMPARE(doc.primary.format(), expected_fmt);

		if (color_space == test_color_space::no_icc && format != test_file_format::jxl)
		{
			QCOMPARE(doc.color, color_info{parametric_color{}});
		}
		else if (color_space != test_color_space::no_icc)
		{
			QVERIFY(std::holds_alternative<icc_profile>(doc.color));
		}

		// 2. Upload to Vulkan and render 1:1 into FP16 linear scRGB via the production pipeline.
		gpu_texture gpu_tex;
		QVERIFY2(renderer_.upload_texture(doc.primary, gpu_tex), "vulkan_renderer::upload_texture failed");

		const tile_draw tile = tile_with_color(gpu_tex, doc.color);

		image_buffer scrgb_fp16;
		const bool ok = render_tile(renderer_, tile, scrgb_fp16);
		renderer_.destroy_texture(gpu_tex);
		QVERIFY2(ok, "vulkan_renderer::render_offscreen failed");
		QCOMPARE(scrgb_fp16.format(), pixel_format::rgba16f);
		QCOMPARE(scrgb_fp16.width(), doc.primary.width());
		QCOMPARE(scrgb_fp16.height(), doc.primary.height());

		// 3. Compare every patch center against ground-truth linear scRGB (unbounded).
		// Tolerance accounts for libplacebo's 65^3 GPU ICC 3D-LUT interpolation + FP16 quantization
		// (and slight YCbCr quantization for 8-bit JPEG).
		const auto expected = compute_expected_scrgb(color_space, bit_depth);
		const float tol = (format == test_file_format::jpeg) ? 0.025f : 0.008f;

		QStringList failures;
		for (size_t p = 0; p < patches.size(); ++p)
		{
			const int cx = static_cast<int>(p) * patch_size + (patch_size / 2);
			const int cy = patch_size / 2;
			const auto actual = read_fp16_pixel(scrgb_fp16, cx, cy);

			for (int c = 0; c < 3; ++c)
			{
				const float diff = std::abs(actual[c] - expected[p][c]);
				if (diff > tol)
				{
					failures.append(QStringLiteral("Patch %1 ch=%2: actual=%3 expected=%4 (diff=%5 > tol=%6)")
					                    .arg(patches[p].name)
					                    .arg(c)
					                    .arg(actual[c], 0, 'f', 5)
					                    .arg(expected[p][c], 0, 'f', 5)
					                    .arg(diff, 0, 'f', 5)
					                    .arg(tol, 0, 'f', 5));
				}
			}
			// Opaque alpha must stay 1.0 in FP16 scRGB.
			QVERIFY2(std::abs(actual[3] - 1.0f) < 0.002f, "Opaque image alpha diverged from 1.0");
		}
		if (!failures.isEmpty())
		{
			QFAIL(qPrintable(failures.join(QStringLiteral("\n  "))));
		}

		// 4. Explicitly verify unbounded wide-gamut scRGB (no clipping to [0, 1] for P3 / BT.2020 / AdobeRGB).
		const auto red_px = read_fp16_pixel(scrgb_fp16, 4 * patch_size + patch_size / 2, patch_size / 2);
		const auto green_px = read_fp16_pixel(scrgb_fp16, 5 * patch_size + patch_size / 2, patch_size / 2);
		if (color_space == test_color_space::display_p3)
		{
			QVERIFY2(red_px[0] > 1.15f && red_px[1] < -0.02f, "Display P3 red was clipped instead of unbounded scRGB");
			QVERIFY2(green_px[0] < -0.10f && green_px[1] > 1.02f,
			         "Display P3 green was clipped instead of unbounded scRGB");
		}
		else if (color_space == test_color_space::bt2020)
		{
			QVERIFY2(red_px[0] > 1.55f && red_px[1] < -0.10f, "BT.2020 red was clipped instead of unbounded scRGB");
			QVERIFY2(green_px[0] < -0.50f && green_px[1] > 1.10f,
			         "BT.2020 green was clipped instead of unbounded scRGB");
		}
		else if (color_space == test_color_space::adobe_rgb)
		{
			QVERIFY2(red_px[0] > 1.30f && green_px[0] < -0.35f,
			         "AdobeRGB primaries were clipped instead of unbounded scRGB");
		}
	}
};

QTEST_GUILESS_MAIN(test_scrgb_pipeline)
#include "test_scrgb_pipeline.moc"
