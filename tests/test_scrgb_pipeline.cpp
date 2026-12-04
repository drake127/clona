#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers.h"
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
using namespace clona::test_helpers;

enum class TestColorSpace
{
	Srgb,
	DisplayP3,
	Bt2020,
	AdobeRgb,
	NoIcc,
};

enum class TestFileFormat
{
	Jpeg,
	Png,
	Jxl,
};

struct ColorPatch
{
	const char * name;
	std::array<float, 3> rgb; // Encoded [0..1] in source color space
};

constexpr int kPatchSize = 16;
constexpr std::array<ColorPatch, 8> kPatches = {{
    {"Black", {0.0f, 0.0f, 0.0f}},
    {"White", {1.0f, 1.0f, 1.0f}},
    {"MidGray", {0.5f, 0.5f, 0.5f}},
    {"DarkGray", {0.2f, 0.2f, 0.2f}},
    {"Red", {1.0f, 0.0f, 0.0f}},
    {"Green", {0.0f, 1.0f, 0.0f}},
    {"Blue", {0.0f, 0.0f, 1.0f}},
    {"Teal", {0.2f, 0.8f, 0.6f}},
}};

UniqueProfile createTestProfile(TestColorSpace cs)
{
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	constexpr cmsFloat64Number kSrgbParams[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	constexpr cmsFloat64Number kBt2020Params[5] = {
	    1.0 / 0.45, 1.0 / 1.09929682680944, 0.09929682680944 / 1.09929682680944, 1.0 / 4.5, 0.0812428582986315,
	};

	switch (cs)
	{
	case TestColorSpace::Srgb:
	case TestColorSpace::NoIcc:
		return UniqueProfile(cmsCreate_sRGBProfile());
	case TestColorSpace::DisplayP3:
	{
		constexpr cmsCIExyYTRIPLE kP3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
		UniqueToneCurve trc(cmsBuildParametricToneCurve(nullptr, 4, kSrgbParams));
		cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
		return UniqueProfile(cmsCreateRGBProfile(&kD65, &kP3, curves));
	}
	case TestColorSpace::Bt2020:
	{
		constexpr cmsCIExyYTRIPLE k2020 = {{0.708, 0.292, 1.0}, {0.170, 0.797, 1.0}, {0.131, 0.046, 1.0}};
		UniqueToneCurve trc(cmsBuildParametricToneCurve(nullptr, 4, kBt2020Params));
		cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
		return UniqueProfile(cmsCreateRGBProfile(&kD65, &k2020, curves));
	}
	case TestColorSpace::AdobeRgb:
	{
		constexpr cmsCIExyYTRIPLE kAdobe = {{0.640, 0.330, 1.0}, {0.210, 0.710, 1.0}, {0.150, 0.060, 1.0}};
		UniqueToneCurve trc(cmsBuildGamma(nullptr, 563.0 / 256.0));
		cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
		return UniqueProfile(cmsCreateRGBProfile(&kD65, &kAdobe, curves));
	}
	}
	return UniqueProfile(cmsCreate_sRGBProfile());
}

std::vector<uint8_t> serializeProfile(cmsHPROFILE prof)
{
	if (!prof) return {};
	cmsUInt32Number sz = 0;
	if (!cmsSaveProfileToMem(prof, nullptr, &sz) || sz == 0) return {};
	std::vector<uint8_t> out(sz);
	if (!cmsSaveProfileToMem(prof, out.data(), &sz)) return {};
	out.resize(sz);
	return out;
}

UniqueProfile createLinearScRgbProfile()
{
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE kBt709 = {{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};
	UniqueToneCurve lin(cmsBuildGamma(nullptr, 1.0));
	cmsToneCurve * curves[3] = {lin.get(), lin.get(), lin.get()};
	return UniqueProfile(cmsCreateRGBProfile(&kD65, &kBt709, curves));
}

/// Computes ground-truth unbounded linear scRGB (BT.709 primaries, gamma 1.0) for each quantized patch.
std::array<std::array<float, 3>, kPatches.size()> computeExpectedScRgb(TestColorSpace cs, int bitDepth)
{
	UniqueProfile src = createTestProfile(cs);
	UniqueProfile dst = createLinearScRgbProfile();
	UniqueTransform xf(cmsCreateTransform(src.get(), TYPE_RGB_FLT, dst.get(), TYPE_RGB_FLT,
	                                      INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));

	const float maxCode = static_cast<float>((1u << bitDepth) - 1u);
	std::array<std::array<float, 3>, kPatches.size()> expected{};
	for (size_t i = 0; i < kPatches.size(); ++i)
	{
		float inRgb[3]{};
		for (int c = 0; c < 3; ++c)
		{
			const float q = std::round(std::clamp(kPatches[i].rgb[c], 0.0f, 1.0f) * maxCode) / maxCode;
			inRgb[c] = q;
		}
		cmsDoTransform(xf.get(), inRgb, expected[i].data(), 1);
	}
	return expected;
}

bool writeJpegTestPattern(const QString & path, const std::vector<uint8_t> & icc)
{
	const int w = static_cast<int>(kPatches.size()) * kPatchSize;
	const int h = kPatchSize;
	std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
	for (int y = 0; y < h; ++y)
	{
		for (size_t p = 0; p < kPatches.size(); ++p)
		{
			const uint8_t r = static_cast<uint8_t>(std::lround(kPatches[p].rgb[0] * 255.0f));
			const uint8_t g = static_cast<uint8_t>(std::lround(kPatches[p].rgb[1] * 255.0f));
			const uint8_t b = static_cast<uint8_t>(std::lround(kPatches[p].rgb[2] * 255.0f));
			for (int x = 0; x < kPatchSize; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * w + p * kPatchSize + x) * 3;
				rgb[idx + 0] = r;
				rgb[idx + 1] = g;
				rgb[idx + 2] = b;
			}
		}
	}

	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp) return false;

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

bool writePngTestPattern(const QString & path, int bitDepth, const std::vector<uint8_t> & icc)
{
	const int w = static_cast<int>(kPatches.size()) * kPatchSize;
	const int h = kPatchSize;

	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp) return false;

	png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
	png_infop info = png ? png_create_info_struct(png) : nullptr;
	if (!png || !info)
	{
		if (png) png_destroy_write_struct(&png, &info);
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
	png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), bitDepth, PNG_COLOR_TYPE_RGB,
	             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	if (!icc.empty())
	{
		png_set_iCCP(png, info, "ICC Profile", PNG_COMPRESSION_TYPE_BASE, icc.data(),
		             static_cast<png_uint_32>(icc.size()));
	}
	png_write_info(png, info);

	if (bitDepth == 16)
	{
		std::vector<uint8_t> row(static_cast<size_t>(w) * 6);
		for (size_t p = 0; p < kPatches.size(); ++p)
		{
			const uint16_t vals[3] = {
			    static_cast<uint16_t>(std::lround(kPatches[p].rgb[0] * 65535.0f)),
			    static_cast<uint16_t>(std::lround(kPatches[p].rgb[1] * 65535.0f)),
			    static_cast<uint16_t>(std::lround(kPatches[p].rgb[2] * 65535.0f)),
			};
			for (int x = 0; x < kPatchSize; ++x)
			{
				const size_t base = (p * kPatchSize + x) * 6;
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
		for (size_t p = 0; p < kPatches.size(); ++p)
		{
			const uint8_t r = static_cast<uint8_t>(std::lround(kPatches[p].rgb[0] * 255.0f));
			const uint8_t g = static_cast<uint8_t>(std::lround(kPatches[p].rgb[1] * 255.0f));
			const uint8_t b = static_cast<uint8_t>(std::lround(kPatches[p].rgb[2] * 255.0f));
			for (int x = 0; x < kPatchSize; ++x)
			{
				const size_t base = (p * kPatchSize + x) * 3;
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

bool writeJxlTestPattern(const QString & path, int bitDepth, const std::vector<uint8_t> & icc)
{
	const int w = static_cast<int>(kPatches.size()) * kPatchSize;
	const int h = kPatchSize;

	auto enc = JxlEncoderMake(nullptr);
	if (!enc) return false;

	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(w);
	info.ysize = static_cast<uint32_t>(h);
	info.bits_per_sample = static_cast<uint32_t>(bitDepth);
	info.num_color_channels = 3;
	info.num_extra_channels = 0;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS) return false;

	if (!icc.empty())
	{
		if (JxlEncoderSetICCProfile(enc.get(), icc.data(), icc.size()) != JXL_ENC_SUCCESS) return false;
	}
	else
	{
		JxlColorEncoding colorEnc{};
		JxlColorEncodingSetToSRGB(&colorEnc, JXL_FALSE);
		if (JxlEncoderSetColorEncoding(enc.get(), &colorEnc) != JXL_ENC_SUCCESS) return false;
	}

	JxlEncoderFrameSettings * opts = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
	if (!opts) return false;
	JxlEncoderSetFrameLossless(opts, JXL_TRUE);

	JxlPixelFormat fmt{};
	fmt.num_channels = 3;
	fmt.endianness = JXL_NATIVE_ENDIAN;
	fmt.align = 0;

	if (bitDepth == 8)
	{
		fmt.data_type = JXL_TYPE_UINT8;
		std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 3);
		for (int y = 0; y < h; ++y)
		{
			for (size_t p = 0; p < kPatches.size(); ++p)
			{
				const uint8_t r = static_cast<uint8_t>(std::lround(kPatches[p].rgb[0] * 255.0f));
				const uint8_t g = static_cast<uint8_t>(std::lround(kPatches[p].rgb[1] * 255.0f));
				const uint8_t b = static_cast<uint8_t>(std::lround(kPatches[p].rgb[2] * 255.0f));
				for (int x = 0; x < kPatchSize; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * w + p * kPatchSize + x) * 3;
					pixels[idx + 0] = r;
					pixels[idx + 1] = g;
					pixels[idx + 2] = b;
				}
			}
		}
		if (JxlEncoderAddImageFrame(opts, &fmt, pixels.data(), pixels.size()) != JXL_ENC_SUCCESS) return false;
	}
	else
	{
		// libjxl scales JXL_TYPE_UINT16 input [0..65535] to the codestream's bits_per_sample (10 or 16).
		fmt.data_type = JXL_TYPE_UINT16;
		const float maxCode = static_cast<float>((1u << bitDepth) - 1u);
		std::vector<uint16_t> pixels(static_cast<size_t>(w) * h * 3);
		for (int y = 0; y < h; ++y)
		{
			for (size_t p = 0; p < kPatches.size(); ++p)
			{
				auto toU16 = [&](float v) -> uint16_t
				{
					const float q = std::round(std::clamp(v, 0.0f, 1.0f) * maxCode) / maxCode;
					return static_cast<uint16_t>(std::lround(q * 65535.0f));
				};
				const uint16_t r = toU16(kPatches[p].rgb[0]);
				const uint16_t g = toU16(kPatches[p].rgb[1]);
				const uint16_t b = toU16(kPatches[p].rgb[2]);
				for (int x = 0; x < kPatchSize; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * w + p * kPatchSize + x) * 3;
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
	uint8_t * nextOut = compressed.data();
	size_t availOut = compressed.size();
	for (;;)
	{
		const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &nextOut, &availOut);
		if (st == JXL_ENC_NEED_MORE_OUTPUT)
		{
			const size_t written = static_cast<size_t>(nextOut - compressed.data());
			compressed.resize(compressed.size() * 2);
			nextOut = compressed.data() + written;
			availOut = compressed.size() - written;
		}
		else if (st == JXL_ENC_SUCCESS)
		{
			compressed.resize(static_cast<size_t>(nextOut - compressed.data()));
			break;
		}
		else
		{
			return false;
		}
	}

	return writeBytesFile(path, compressed);
}

} // namespace

Q_DECLARE_METATYPE(TestColorSpace)
Q_DECLARE_METATYPE(TestFileFormat)

class TestScRgbPipeline : public QObject
{
	Q_OBJECT

private:
	VulkanRenderer m_renderer;
	QTemporaryDir m_tmpDir;

private slots:
	void initTestCase()
	{
		QVERIFY2(m_tmpDir.isValid(), "Failed to create temporary directory for test patterns");
		if (!m_renderer.initHeadless())
		{
			CLONA_SKIP_WITHOUT_VULKAN("No Vulkan device (hardware or software/Lavapipe) available for headless scRGB tests");
		}
	}

	void cleanupTestCase() { m_renderer.shutdown(); }

	void testColorSpaceToScRgb_data()
	{
		QTest::addColumn<TestFileFormat>("format");
		QTest::addColumn<int>("bitDepth");
		QTest::addColumn<TestColorSpace>("colorSpace");

		struct FormatSpec
		{
			const char * label;
			TestFileFormat fmt;
			int bits;
		};
		constexpr std::array<FormatSpec, 6> kFormats = {{
		    {"JPG_8b", TestFileFormat::Jpeg, 8},
		    {"PNG_8b", TestFileFormat::Png, 8},
		    {"PNG_16b", TestFileFormat::Png, 16},
		    {"JXL_8b", TestFileFormat::Jxl, 8},
		    {"JXL_10b", TestFileFormat::Jxl, 10},
		    {"JXL_16b", TestFileFormat::Jxl, 16},
		}};

		struct CsSpec
		{
			const char * label;
			TestColorSpace cs;
		};
		constexpr std::array<CsSpec, 5> kColorSpaces = {{
		    {"sRGB", TestColorSpace::Srgb},
		    {"DisplayP3", TestColorSpace::DisplayP3},
		    {"BT2020", TestColorSpace::Bt2020},
		    {"AdobeRGB", TestColorSpace::AdobeRgb},
		    {"NoICC", TestColorSpace::NoIcc},
		}};

		for (const auto & f : kFormats)
		{
			for (const auto & c : kColorSpaces)
			{
				const std::string tag = std::string(f.label) + "_" + c.label;
				QTest::newRow(tag.c_str()) << f.fmt << f.bits << c.cs;
			}
		}
	}

	void testColorSpaceToScRgb()
	{
		QFETCH(TestFileFormat, format);
		QFETCH(int, bitDepth);
		QFETCH(TestColorSpace, colorSpace);

		std::vector<uint8_t> iccBytes;
		if (colorSpace != TestColorSpace::NoIcc)
		{
			UniqueProfile prof = createTestProfile(colorSpace);
			QVERIFY(prof != nullptr);
			iccBytes = serializeProfile(prof.get());
			QVERIFY(!iccBytes.empty());
		}

		const char * ext = (format == TestFileFormat::Jpeg) ? "jpg" : (format == TestFileFormat::Png) ? "png" : "jxl";
		const QString filePath = m_tmpDir.filePath(QStringLiteral("%1.%2").arg(QTest::currentDataTag(), ext));

		bool wrote = false;
		switch (format)
		{
		case TestFileFormat::Jpeg:
			wrote = writeJpegTestPattern(filePath, iccBytes);
			break;
		case TestFileFormat::Png:
			wrote = writePngTestPattern(filePath, bitDepth, iccBytes);
			break;
		case TestFileFormat::Jxl:
			wrote = writeJxlTestPattern(filePath, bitDepth, iccBytes);
			break;
		}
		QVERIFY2(wrote, "Failed to encode synthetic test pattern");

		// 1. Decode via Clona's production ImageCodec.
		auto decoded = ImageCodec::decode(filePath);
		QVERIFY2(decoded.has_value(), decoded.has_value() ? "" : decoded.error().c_str());

		const ImageDocument & doc = *decoded;
		QCOMPARE(doc.primary.width, static_cast<int>(kPatches.size()) * kPatchSize);
		QCOMPARE(doc.primary.height, kPatchSize);
		const PixelFormat expectedFmt = (bitDepth > 8) ? PixelFormat::Rgba16 : PixelFormat::Rgba8;
		QCOMPARE(doc.primary.format, expectedFmt);

		if (colorSpace == TestColorSpace::NoIcc && format != TestFileFormat::Jxl)
		{
			QVERIFY(doc.color.iccProfile.empty());
			QCOMPARE(doc.color.primaries, ColorPrimaries::Bt709);
			QVERIFY(!doc.color.isLinear);
		}
		else if (colorSpace != TestColorSpace::NoIcc)
		{
			QVERIFY(!doc.color.iccProfile.empty());
		}

		// 2. Upload to Vulkan and render 1:1 into FP16 linear scRGB via the production pipeline.
		GpuTexture gpuTex;
		QVERIFY2(m_renderer.uploadTexture(doc.primary, gpuTex), "VulkanRenderer::uploadTexture failed");

		QByteArray iccQa;
		uint64_t iccSig = 0;
		if (!doc.color.iccProfile.empty())
		{
			iccQa = QByteArray(reinterpret_cast<const char *>(doc.color.iccProfile.data()),
			                   static_cast<qsizetype>(doc.color.iccProfile.size()));
			iccSig = VulkanRenderer::computeIccSignature(iccQa);
		}

		TileDraw tile{};
		tile.texture = &gpuTex;
		tile.iccProfile = iccQa.isEmpty() ? nullptr : &iccQa;
		tile.iccSignature = iccSig;
		tile.srcIsLinear = doc.color.isLinear;
		tile.srcPrimaries = doc.color.primaries;

		ImageBuffer scRgbFp16;
		const bool ok = m_renderer.renderToScRgbFp16(tile, scRgbFp16);
		m_renderer.destroyTexture(gpuTex);
		QVERIFY2(ok, "VulkanRenderer::renderToScRgbFp16 failed");
		QCOMPARE(scRgbFp16.format, PixelFormat::Rgba16F);
		QCOMPARE(scRgbFp16.width, doc.primary.width);
		QCOMPARE(scRgbFp16.height, doc.primary.height);

		// 3. Compare every patch center against ground-truth linear scRGB (unbounded).
		// Tolerance accounts for libplacebo's 65^3 GPU ICC 3D-LUT interpolation + FP16 quantization
		// (and slight YCbCr quantization for 8-bit JPEG).
		const auto expected = computeExpectedScRgb(colorSpace, bitDepth);
		const float tol = (format == TestFileFormat::Jpeg) ? 0.025f : 0.008f;

		QStringList failures;
		for (size_t p = 0; p < kPatches.size(); ++p)
		{
			const int cx = static_cast<int>(p) * kPatchSize + (kPatchSize / 2);
			const int cy = kPatchSize / 2;
			const auto actual = readFp16Pixel(scRgbFp16, cx, cy);

			for (int c = 0; c < 3; ++c)
			{
				const float diff = std::abs(actual[c] - expected[p][c]);
				if (diff > tol)
				{
					failures.append(QStringLiteral("Patch %1 ch=%2: actual=%3 expected=%4 (diff=%5 > tol=%6)")
					                    .arg(kPatches[p].name)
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
		const auto redPx = readFp16Pixel(scRgbFp16, 4 * kPatchSize + kPatchSize / 2, kPatchSize / 2);
		const auto greenPx = readFp16Pixel(scRgbFp16, 5 * kPatchSize + kPatchSize / 2, kPatchSize / 2);
		if (colorSpace == TestColorSpace::DisplayP3)
		{
			QVERIFY2(redPx[0] > 1.15f && redPx[1] < -0.02f, "Display P3 red was clipped instead of unbounded scRGB");
			QVERIFY2(greenPx[0] < -0.10f && greenPx[1] > 1.02f,
			         "Display P3 green was clipped instead of unbounded scRGB");
		}
		else if (colorSpace == TestColorSpace::Bt2020)
		{
			QVERIFY2(redPx[0] > 1.55f && redPx[1] < -0.10f, "BT.2020 red was clipped instead of unbounded scRGB");
			QVERIFY2(greenPx[0] < -0.50f && greenPx[1] > 1.10f, "BT.2020 green was clipped instead of unbounded scRGB");
		}
		else if (colorSpace == TestColorSpace::AdobeRgb)
		{
			QVERIFY2(redPx[0] > 1.30f && greenPx[0] < -0.35f,
			         "AdobeRGB primaries were clipped instead of unbounded scRGB");
		}
	}
};

QTEST_GUILESS_MAIN(TestScRgbPipeline)
#include "test_scrgb_pipeline.moc"
