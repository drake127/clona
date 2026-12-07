#include "codecs/codec_base.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "iso_gain_map.h"
#include "test_helpers_io.h"
#include "test_helpers_render.h"
#include "vulkan_renderer.h"

#include <QByteArray>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <avif/avif.h>
#include <jxl/encode.h>
#include <jxl/encode_cxx.h>
#include <lcms2.h>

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

constexpr int patch_size = 16;
constexpr int num_patches = 4;
constexpr int img_w = patch_size * num_patches; // 64
constexpr int img_h = patch_size;               // 16

// 4 patches:
// 0: DarkGray (0.2, 0.2, 0.2), gm = 0.0 (1.0x gain)
// 1: MidGray  (0.5, 0.5, 0.5), gm = 0.5 (2.0x gain when gm_max = 2.0)
// 2: White    (1.0, 1.0, 1.0), gm = 1.0 (4.0x gain -> true HDR peak ~4.0)
// 3: Pure Red (1.0, 0.0, 0.0), gm = 1.0 (4.0x gain -> wide-gamut HDR when Display P3)
constexpr std::array<std::array<float, 3>, num_patches> base_patches = {{
    {0.2f, 0.2f, 0.2f},
    {0.5f, 0.5f, 0.5f},
    {1.0f, 1.0f, 1.0f},
    {1.0f, 0.0f, 0.0f},
}};

constexpr std::array<std::array<float, 3>, num_patches> gm_patches_mono = {{
    {0.0f, 0.0f, 0.0f},
    {0.5f, 0.5f, 0.5f},
    {1.0f, 1.0f, 1.0f},
    {1.0f, 1.0f, 1.0f},
}};

constexpr std::array<std::array<float, 3>, num_patches> gm_patches_rgb = {{
    {0.0f, 0.0f, 0.0f},
    {0.5f, 0.25f, 0.75f},
    {1.0f, 1.0f, 1.0f},
    {1.0f, 0.5f, 0.0f},
}};

unique_profile create_srgb_or_p3_profile(bool display_p3)
{
	if (!display_p3)
		return unique_profile(cmsCreate_sRGBProfile());
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE p3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
	constexpr cmsFloat64Number srgb_params[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	unique_tone_curve trc(cmsBuildParametricToneCurve(nullptr, 4, srgb_params));
	cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
	return unique_profile(cmsCreateRGBProfile(&d65, &p3, curves));
}

unique_profile create_linear_profile(color_primaries prim)
{
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	cmsCIExyYTRIPLE p = (prim == color_primaries::display_p3)
	                        ? cmsCIExyYTRIPLE{{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}}
	                        : cmsCIExyYTRIPLE{{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};
	unique_tone_curve lin(cmsBuildGamma(nullptr, 1.0));
	cmsToneCurve * curves[3] = {lin.get(), lin.get(), lin.get()};
	return unique_profile(cmsCreateRGBProfile(&d65, &p, curves));
}

std::vector<uint8_t> serialize_profile(cmsHPROFILE prof)
{
	cmsUInt32Number sz = 0;
	if (!prof || !cmsSaveProfileToMem(prof, nullptr, &sz) || sz == 0)
		return {};
	std::vector<uint8_t> out(sz);
	if (!cmsSaveProfileToMem(prof, out.data(), &sz))
		return {};
	out.resize(sz);
	return out;
}

/// Computes ground-truth FP16 linear scRGB for each patch after ISO 21496-1 Gain Map reconstruction
/// in linear Display P3 space (matching vulkan_renderer's Pass 1 -> Pass 2 -> Pass 3).
std::array<std::array<float, 3>, num_patches> compute_expected_hdr_scrgb(bool display_p3, const gain_map_params & gp,
                                                                         bool multichannel)
{
	unique_profile src_prof = create_srgb_or_p3_profile(display_p3);
	unique_profile lin_p3 = create_linear_profile(color_primaries::display_p3);
	unique_profile lin_scrgb = create_linear_profile(color_primaries::bt709);

	unique_transform to_lin_p3(cmsCreateTransform(src_prof.get(), TYPE_RGB_FLT, lin_p3.get(), TYPE_RGB_FLT,
	                                              INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));
	unique_transform p3_to_scrgb(cmsCreateTransform(lin_p3.get(), TYPE_RGB_FLT, lin_scrgb.get(), TYPE_RGB_FLT,
	                                                INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));

	const auto & gm_patches = multichannel ? gm_patches_rgb : gm_patches_mono;
	std::array<std::array<float, 3>, num_patches> out{};

	for (int p = 0; p < num_patches; ++p)
	{
		float sdr_q[3]{};
		for (int c = 0; c < 3; ++c)
		{
			sdr_q[c] = std::round(base_patches[p][c] * 255.0f) / 255.0f;
		}
		float base_lin[3]{};
		cmsDoTransform(to_lin_p3.get(), sdr_q, base_lin, 1);

		float hdr_lin_p3[3]{};
		for (int c = 0; c < 3; ++c)
		{
			const float gm_q = std::round(gm_patches[p][c] * 255.0f) / 255.0f;
			const float inv_g = 1.0f / std::max(gp.gamma[c], 0.01f);
			const float log_g = gp.gain_map_min[c] + std::pow(gm_q, inv_g) * (gp.gain_map_max[c] - gp.gain_map_min[c]);
			const float gain = std::exp2(log_g);
			hdr_lin_p3[c] = std::max((base_lin[c] + gp.offset_sdr[c]) * gain - gp.offset_hdr[c], 0.0f);
		}
		cmsDoTransform(p3_to_scrgb.get(), hdr_lin_p3, out[p].data(), 1);
	}
	return out;
}

std::vector<uint8_t> encode_jpeg_mem(int w, int h, bool gray, const std::vector<uint8_t> & pixels,
                                     const std::vector<uint8_t> & icc, const std::string & xmp_packet = {})
{
	jpeg_compress_struct cinfo{};
	jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	unsigned char * mem_buf = nullptr;
	unsigned long mem_size = 0;

	jpeg_create_compress(&cinfo);
	jpeg_mem_dest(&cinfo, &mem_buf, &mem_size);

	cinfo.image_width = static_cast<JDIMENSION>(w);
	cinfo.image_height = static_cast<JDIMENSION>(h);
	cinfo.input_components = gray ? 1 : 3;
	cinfo.in_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, 100, TRUE);
	if (!gray)
	{
		cinfo.comp_info[0].h_samp_factor = 1;
		cinfo.comp_info[0].v_samp_factor = 1;
		cinfo.comp_info[1].h_samp_factor = 1;
		cinfo.comp_info[1].v_samp_factor = 1;
		cinfo.comp_info[2].h_samp_factor = 1;
		cinfo.comp_info[2].v_samp_factor = 1;
	}

	jpeg_start_compress(&cinfo, TRUE);
	if (!xmp_packet.empty())
	{
		constexpr char xmp_ns[] = "http://ns.adobe.com/xap/1.0/";
		std::vector<uint8_t> app1(sizeof(xmp_ns) + xmp_packet.size());
		std::memcpy(app1.data(), xmp_ns, sizeof(xmp_ns)); // includes null terminator
		std::memcpy(app1.data() + sizeof(xmp_ns), xmp_packet.data(), xmp_packet.size());
		jpeg_write_marker(&cinfo, JPEG_APP0 + 1, app1.data(), static_cast<unsigned int>(app1.size()));
	}
	if (!icc.empty())
	{
		jpeg_write_icc_profile(&cinfo, icc.data(), static_cast<unsigned int>(icc.size()));
	}

	const int stride = w * (gray ? 1 : 3);
	for (int y = 0; y < h; ++y)
	{
		JSAMPROW row = const_cast<JSAMPROW>(pixels.data() + static_cast<size_t>(y) * stride);
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);

	std::vector<uint8_t> out(mem_buf, mem_buf + mem_size);
	std::free(mem_buf);
	return out;
}

std::vector<uint8_t> make_base_rgb8()
{
	std::vector<uint8_t> rgb(static_cast<size_t>(img_w) * img_h * 3);
	for (int y = 0; y < img_h; ++y)
	{
		for (int p = 0; p < num_patches; ++p)
		{
			const uint8_t r = static_cast<uint8_t>(std::lround(base_patches[p][0] * 255.0f));
			const uint8_t g = static_cast<uint8_t>(std::lround(base_patches[p][1] * 255.0f));
			const uint8_t b = static_cast<uint8_t>(std::lround(base_patches[p][2] * 255.0f));
			for (int x = 0; x < patch_size; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * img_w + p * patch_size + x) * 3;
				rgb[idx + 0] = r;
				rgb[idx + 1] = g;
				rgb[idx + 2] = b;
			}
		}
	}
	return rgb;
}

std::vector<uint8_t> make_gain_map_pixels(bool multichannel, bool quarter_res, int & out_w, int & out_h)
{
	const int ps = quarter_res ? (patch_size / 4) : patch_size;
	out_w = ps * num_patches;
	out_h = ps;
	const auto & patches = multichannel ? gm_patches_rgb : gm_patches_mono;
	const int ch = multichannel ? 3 : 1;
	std::vector<uint8_t> buf(static_cast<size_t>(out_w) * out_h * ch);
	for (int y = 0; y < out_h; ++y)
	{
		for (int p = 0; p < num_patches; ++p)
		{
			for (int x = 0; x < ps; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * out_w + p * ps + x) * ch;
				for (int c = 0; c < ch; ++c)
				{
					buf[idx + c] = static_cast<uint8_t>(std::lround(patches[p][c] * 255.0f));
				}
			}
		}
	}
	return buf;
}

std::string build_google_gcontainer_xmp(size_t gm_byte_size, const gain_map_params * embed_hdrgm = nullptr)
{
	std::string xmp = "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
	                  "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
	                  "<rdf:Description rdf:about=\"\""
	                  " xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\""
	                  " xmlns:Container=\"http://ns.google.com/photos/1.0/container/\""
	                  " xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\"";
	if (embed_hdrgm)
	{
		xmp += " hdrgm:Version=\"1.0\"";
		xmp += " hdrgm:GainMapMin=\"" + codecs::format_number(embed_hdrgm->gain_map_min[0]) + "\"";
		xmp += " hdrgm:GainMapMax=\"" + codecs::format_number(embed_hdrgm->gain_map_max[0]) + "\"";
		xmp += " hdrgm:Gamma=\"" + codecs::format_number(embed_hdrgm->gamma[0]) + "\"";
		xmp += " hdrgm:OffsetSDR=\"" + codecs::format_number(embed_hdrgm->offset_sdr[0]) + "\"";
		xmp += " hdrgm:OffsetHDR=\"" + codecs::format_number(embed_hdrgm->offset_hdr[0]) + "\"";
		xmp += " hdrgm:HDRCapacityMin=\"" + codecs::format_number(embed_hdrgm->hdr_capacity_min) + "\"";
		xmp += " hdrgm:HDRCapacityMax=\"" + codecs::format_number(embed_hdrgm->hdr_capacity_max) + "\"";
		xmp += " hdrgm:BaseRenditionIsHDR=\"False\"";
	}
	else
	{
		xmp += " hdrgm:Version=\"1.0\"";
	}
	xmp += ">"
	       "<Container:Directory><rdf:Seq>"
	       "<rdf:li rdf:parseType=\"Resource\"><Container:Item Item:Semantic=\"Primary\" "
	       "Item:Mime=\"image/jpeg\"/></rdf:li>"
	       "<rdf:li rdf:parseType=\"Resource\"><Container:Item Item:Semantic=\"GainMap\" Item:Mime=\"image/jpeg\" "
	       "Item:Length=\"" +
	       codecs::format_number(gm_byte_size) +
	       "\"/></rdf:li>"
	       "</rdf:Seq></Container:Directory>"
	       "</rdf:Description></rdf:RDF></x:xmpmeta>";
	return xmp;
}

std::string build_google_hdrgm_secondary_xmp(const gain_map_params & gp)
{
	return "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
	       "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
	       "<rdf:Description rdf:about=\"\""
	       " xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\""
	       " hdrgm:Version=\"1.0\""
	       " hdrgm:GainMapMin=\"" +
	       codecs::format_number(gp.gain_map_min[0]) +
	       "\""
	       " hdrgm:GainMapMax=\"" +
	       codecs::format_number(gp.gain_map_max[0]) +
	       "\""
	       " hdrgm:Gamma=\"" +
	       codecs::format_number(gp.gamma[0]) +
	       "\""
	       " hdrgm:OffsetSDR=\"" +
	       codecs::format_number(gp.offset_sdr[0]) +
	       "\""
	       " hdrgm:OffsetHDR=\"" +
	       codecs::format_number(gp.offset_hdr[0]) +
	       "\""
	       " hdrgm:HDRCapacityMin=\"" +
	       codecs::format_number(gp.hdr_capacity_min) +
	       "\""
	       " hdrgm:HDRCapacityMax=\"" +
	       codecs::format_number(gp.hdr_capacity_max) +
	       "\""
	       " hdrgm:BaseRenditionIsHDR=\"False\"/>"
	       "</rdf:RDF></x:xmpmeta>";
}

std::vector<uint8_t> encode_naked_jxl_codestream(int w, int h, bool gray, const std::vector<uint8_t> & pixels,
                                                 const std::vector<uint8_t> & icc, bool use_container,
                                                 std::span<const uint8_t> jhgm_box_payload = {})
{
	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		return {};
	if (use_container)
	{
		JxlEncoderUseBoxes(enc.get());
	}

	JxlBasicInfo info{};
	JxlEncoderInitBasicInfo(&info);
	info.xsize = static_cast<uint32_t>(w);
	info.ysize = static_cast<uint32_t>(h);
	info.bits_per_sample = 8;
	info.num_color_channels = gray ? 1 : 3;
	info.uses_original_profile = JXL_TRUE;
	if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
		return {};

	if (!icc.empty())
	{
		if (JxlEncoderSetICCProfile(enc.get(), icc.data(), icc.size()) != JXL_ENC_SUCCESS)
			return {};
	}
	else
	{
		JxlColorEncoding ce{};
		JxlColorEncodingSetToSRGB(&ce, gray ? JXL_TRUE : JXL_FALSE);
		if (JxlEncoderSetColorEncoding(enc.get(), &ce) != JXL_ENC_SUCCESS)
			return {};
	}

	JxlEncoderFrameSettings * opts = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
	JxlEncoderSetFrameLossless(opts, JXL_TRUE);

	JxlPixelFormat fmt{};
	fmt.num_channels = gray ? 1 : 3;
	fmt.data_type = JXL_TYPE_UINT8;
	fmt.endianness = JXL_NATIVE_ENDIAN;
	if (JxlEncoderAddImageFrame(opts, &fmt, pixels.data(), pixels.size()) != JXL_ENC_SUCCESS)
		return {};

	if (use_container && !jhgm_box_payload.empty())
	{
		JxlBoxType box_type = {'j', 'h', 'g', 'm'};
		if (JxlEncoderAddBox(enc.get(), box_type, jhgm_box_payload.data(), jhgm_box_payload.size(), JXL_FALSE) !=
		    JXL_ENC_SUCCESS)
		{
			return {};
		}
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
			const size_t written = static_cast<size_t>(next_out - out.data());
			out.resize(out.size() * 2);
			next_out = out.data() + written;
			avail = out.size() - written;
		}
		else if (st == JXL_ENC_SUCCESS)
		{
			out.resize(static_cast<size_t>(next_out - out.data()));
			return out;
		}
		else
		{
			return {};
		}
	}
}

bool write_avif_ultra_hdr(const QString & path, const std::vector<uint8_t> & icc, const gain_map_params & gp)
{
	auto to_signed_frac = [](float v) -> avifSignedFraction
	{ return {static_cast<int32_t>(std::llround(v * 1'000'000.0)), 1'000'000u}; };
	auto to_unsigned_frac = [](float v) -> avifUnsignedFraction
	{ return {static_cast<uint32_t>(std::llround(std::max(v, 0.0f) * 1'000'000.0)), 1'000'000u}; };

	std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
	    avifImageCreate(img_w, img_h, 8, AVIF_PIXEL_FORMAT_YUV444), avifImageDestroy);
	if (!img)
		return false;
	img->colorPrimaries = AVIF_COLOR_PRIMARIES_SMPTE432;
	img->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
	img->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
	img->yuvRange = AVIF_RANGE_FULL;
	if (!icc.empty() && avifImageSetProfileICC(img.get(), icc.data(), icc.size()) != AVIF_RESULT_OK)
		return false;

	const std::vector<uint8_t> base_rgb = make_base_rgb8();
	avifRGBImage rgb{};
	avifRGBImageSetDefaults(&rgb, img.get());
	rgb.format = AVIF_RGB_FORMAT_RGB;
	rgb.depth = 8;
	rgb.pixels = const_cast<uint8_t *>(base_rgb.data());
	rgb.rowBytes = static_cast<uint32_t>(img_w * 3);
	if (avifImageRGBToYUV(img.get(), &rgb) != AVIF_RESULT_OK)
		return false;

	img->gainMap = avifGainMapCreate();
	if (!img->gainMap)
		return false;
	for (int c = 0; c < 3; ++c)
	{
		img->gainMap->gainMapMin[c] = to_signed_frac(gp.gain_map_min[c]);
		img->gainMap->gainMapMax[c] = to_signed_frac(gp.gain_map_max[c]);
		img->gainMap->gainMapGamma[c] = to_unsigned_frac(gp.gamma[c]);
		img->gainMap->baseOffset[c] = to_signed_frac(gp.offset_sdr[c]);
		img->gainMap->alternateOffset[c] = to_signed_frac(gp.offset_hdr[c]);
	}
	img->gainMap->baseHdrHeadroom = to_unsigned_frac(gp.hdr_capacity_min);
	img->gainMap->alternateHdrHeadroom = to_unsigned_frac(gp.hdr_capacity_max);
	img->gainMap->useBaseColorSpace = AVIF_TRUE;

	int gm_w = 0, gm_h = 0;
	const std::vector<uint8_t> gm_gray = make_gain_map_pixels(false, false, gm_w, gm_h);
	img->gainMap->image = avifImageCreate(gm_w, gm_h, 8, AVIF_PIXEL_FORMAT_YUV400);
	if (!img->gainMap->image)
		return false;
	img->gainMap->image->yuvRange = AVIF_RANGE_FULL;
	if (avifImageAllocatePlanes(img->gainMap->image, AVIF_PLANES_YUV) != AVIF_RESULT_OK)
		return false;
	for (int y = 0; y < gm_h; ++y)
	{
		std::memcpy(img->gainMap->image->yuvPlanes[AVIF_CHAN_Y] + y * img->gainMap->image->yuvRowBytes[AVIF_CHAN_Y],
		            gm_gray.data() + static_cast<size_t>(y) * gm_w, static_cast<size_t>(gm_w));
	}

	std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> enc(avifEncoderCreate(), avifEncoderDestroy);
	if (!enc)
		return false;
	enc->quality = AVIF_QUALITY_LOSSLESS;
	enc->qualityGainMap = AVIF_QUALITY_LOSSLESS;
	enc->speed = 10;

	avifRWData encoded = AVIF_DATA_EMPTY;
	const avifResult res = avifEncoderWrite(enc.get(), img.get(), &encoded);
	bool ok = false;
	if (res == AVIF_RESULT_OK && encoded.size > 0)
	{
		ok = write_bytes_file(path, {encoded.data, encoded.size});
	}
	avifRWDataFree(&encoded);
	return ok;
}

enum class ultra_hdr_variant
{
	jpeg_iso_srgb_mono_full,
	jpeg_iso_p3_mono_quarter,
	jpeg_iso_p3_rgb_full,
	jpeg_google_xmp_secondary_srgb,
	jpeg_google_xmp_primary_p3,
	jxl_iso_jhgm_p3_mono,
	avif_iso_tmap_p3_mono,
};

} // namespace

Q_DECLARE_METATYPE(ultra_hdr_variant)

class test_ultra_hdr_display : public QObject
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

	void test_ultra_hdr_display_pipeline_data()
	{
		QTest::addColumn<ultra_hdr_variant>("variant");
		QTest::addColumn<bool>("display_p3");
		QTest::addColumn<bool>("multichannel");

		QTest::newRow("JPEG_ISO_sRGB_Mono_FullRes") << ultra_hdr_variant::jpeg_iso_srgb_mono_full << false << false;
		QTest::newRow("JPEG_ISO_P3_Mono_QuarterRes") << ultra_hdr_variant::jpeg_iso_p3_mono_quarter << true << false;
		QTest::newRow("JPEG_ISO_P3_RGB_FullRes") << ultra_hdr_variant::jpeg_iso_p3_rgb_full << true << true;
		QTest::newRow("JPEG_GoogleXMP_Secondary_sRGB")
		    << ultra_hdr_variant::jpeg_google_xmp_secondary_srgb << false << false;
		QTest::newRow("JPEG_GoogleXMP_Primary_P3") << ultra_hdr_variant::jpeg_google_xmp_primary_p3 << true << false;
		QTest::newRow("JXL_ISO_jhgm_P3_Mono") << ultra_hdr_variant::jxl_iso_jhgm_p3_mono << true << false;
		QTest::newRow("AVIF_ISO_tmap_P3_Mono") << ultra_hdr_variant::avif_iso_tmap_p3_mono << true << false;
	}

	void test_ultra_hdr_display_pipeline()
	{
		QFETCH(ultra_hdr_variant, variant);
		QFETCH(bool, display_p3);
		QFETCH(bool, multichannel);

		gain_map_params gp;
		if (multichannel)
		{
			gp.gain_map_min = {0.0f, 0.0f, 0.0f};
			gp.gain_map_max = {2.0f, 1.5f, 1.0f};
			gp.gamma = {1.0f, 1.0f, 1.0f};
			gp.is_multichannel = true;
		}
		else
		{
			gp.gain_map_min = {0.0f, 0.0f, 0.0f};
			gp.gain_map_max = {2.0f, 2.0f, 2.0f};
			gp.gamma = {1.0f, 1.0f, 1.0f};
			gp.is_multichannel = false;
		}
		gp.offset_sdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
		gp.offset_hdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
		gp.hdr_capacity_min = 0.0f;
		gp.hdr_capacity_max = 2.0f;

		unique_profile prof = create_srgb_or_p3_profile(display_p3);
		const std::vector<uint8_t> icc = serialize_profile(prof.get());
		QVERIFY(!icc.empty());

		const bool is_jxl = (variant == ultra_hdr_variant::jxl_iso_jhgm_p3_mono);
		const bool is_avif = (variant == ultra_hdr_variant::avif_iso_tmap_p3_mono);
		const char * ext = is_jxl ? "jxl" : is_avif ? "avif" : "jpg";
		const QString file_path = tmp_dir_.filePath(QStringLiteral("%1.%2").arg(QTest::currentDataTag(), ext));

		if (is_jxl)
		{
			int gm_w = 0, gm_h = 0;
			const std::vector<uint8_t> gm_px = make_gain_map_pixels(false, false, gm_w, gm_h);
			const std::vector<uint8_t> gm_codestream = encode_naked_jxl_codestream(gm_w, gm_h, true, gm_px, {}, false);
			QVERIFY(!gm_codestream.empty());
			const std::vector<uint8_t> iso_blob = serialize_iso214961(gp).value();
			const std::vector<uint8_t> jhgm = serialize_jhgm_box(iso_blob, gm_codestream);
			const std::vector<uint8_t> jxl =
			    encode_naked_jxl_codestream(img_w, img_h, false, make_base_rgb8(), icc, true, jhgm);
			QVERIFY(!jxl.empty());
			QVERIFY(write_bytes_file(file_path, jxl));
		}
		else if (is_avif)
		{
			QVERIFY2(write_avif_ultra_hdr(file_path, icc, gp), "Failed to encode AVIF Ultra HDR test image");
		}
		else
		{
			const bool quarter_res = (variant == ultra_hdr_variant::jpeg_iso_p3_mono_quarter);
			int gm_w = 0, gm_h = 0;
			const std::vector<uint8_t> gm_px = make_gain_map_pixels(multichannel, quarter_res, gm_w, gm_h);

			std::vector<uint8_t> gm_jpeg;
			std::vector<uint8_t> prim_jpeg;
			if (variant == ultra_hdr_variant::jpeg_google_xmp_secondary_srgb)
			{
				// Google Ultra HDR v1: XMP hdrgm:* in secondary gain map JPEG, GContainer:Directory in primary JPEG.
				gm_jpeg = encode_jpeg_mem(gm_w, gm_h, true, gm_px, {}, build_google_hdrgm_secondary_xmp(gp));
				const std::string gcontainer = build_google_gcontainer_xmp(gm_jpeg.size(), nullptr);
				prim_jpeg = encode_jpeg_mem(img_w, img_h, false, make_base_rgb8(), icc, gcontainer);
			}
			else if (variant == ultra_hdr_variant::jpeg_google_xmp_primary_p3)
			{
				// Google Ultra HDR v1 fallback: MPF + XMP hdrgm:* in primary JPEG.
				gm_jpeg = encode_jpeg_mem(gm_w, gm_h, true, gm_px, {});
				const std::string prim_xmp = build_google_gcontainer_xmp(gm_jpeg.size(), &gp);
				prim_jpeg = encode_jpeg_mem(img_w, img_h, false, make_base_rgb8(), icc, prim_xmp);
				inject_jpeg_ultra_hdr_app2(prim_jpeg, gm_jpeg.size());
			}
			else
			{
				// ISO 21496-1 Ultra HDR: ISO APP2 in secondary gain map JPEG + MPF/version APP2 in primary JPEG.
				gm_jpeg = encode_jpeg_mem(gm_w, gm_h, !multichannel, gm_px, {});
				const std::vector<uint8_t> iso_payload = build_jpeg_iso_app2_payload(serialize_iso214961(gp).value());
				inject_jpeg_app2_segment(gm_jpeg, iso_payload);
				prim_jpeg = encode_jpeg_mem(img_w, img_h, false, make_base_rgb8(), icc);
				inject_jpeg_ultra_hdr_app2(prim_jpeg, gm_jpeg.size());
			}

			std::vector<uint8_t> combined;
			combined.reserve(prim_jpeg.size() + gm_jpeg.size());
			combined.insert(combined.end(), prim_jpeg.begin(), prim_jpeg.end());
			combined.insert(combined.end(), gm_jpeg.begin(), gm_jpeg.end());
			QVERIFY(write_bytes_file(file_path, combined));
		}

		// 1. Decoding returns the image with its gain map and parameters.
		const auto doc_res = decode_file(fs_path(file_path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		const image_document & doc = *doc_res;
		QCOMPARE(doc.primary.width(), img_w);
		QCOMPARE(doc.primary.height(), img_h);
		QVERIFY2(doc.gain_map.has_value(), "decode() failed to decode the gain map");
		QVERIFY(!doc.gain_map->image.is_empty());
		QVERIFY(std::abs(doc.gain_map->params.gain_map_max[0] - 2.0f) < 0.01f);
		QCOMPARE(doc.gain_map->params.is_multichannel, multichannel);

		// 2. Upload both primary and gain map to Vulkan and render via the 3-pass GPU Gain Map shader.
		scoped_gpu_tex base_tex{renderer_, {}};
		scoped_gpu_tex gm_tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(doc.primary, base_tex.tex));
		QVERIFY(renderer_.upload_texture(doc.gain_map->image, gm_tex.tex));

		tile_draw tile = tile_with_color(base_tex.tex, doc.color);
		tile.gain_map_tex = &gm_tex.tex;
		tile.gain_map_params = &doc.gain_map->params;

		// 3a. HDR display (headroom = 4.0x = +2.0 EV): full HDR dynamic range passthrough!
		image_buffer hdr_out;
		QVERIFY2(render_tile(renderer_, tile, hdr_out, display_with_headroom(4.0f)), "GPU Gain Map HDR render failed");

		const auto expected = compute_expected_hdr_scrgb(display_p3, gp, multichannel);
		const float tol = (is_jxl || is_avif) ? 0.04f : 0.12f; // JPEG YCbCr 8-bit error scales by 4x under +2 EV gain
		QStringList failures;
		for (int p = 0; p < num_patches; ++p)
		{
			const int cx = p * patch_size + patch_size / 2;
			const int cy = patch_size / 2;
			const auto actual = read_fp16_pixel(hdr_out, cx, cy);
			for (int c = 0; c < 3; ++c)
			{
				const float diff = std::abs(actual[c] - expected[p][c]);
				if (diff > tol)
				{
					failures.append(QStringLiteral("Patch %1 ch=%2: actual=%3 expected=%4 (diff=%5 > tol=%6)")
					                    .arg(p)
					                    .arg(c)
					                    .arg(actual[c], 0, 'f', 4)
					                    .arg(expected[p][c], 0, 'f', 4)
					                    .arg(diff, 0, 'f', 4)
					                    .arg(tol, 0, 'f', 4));
				}
			}
		}
		if (!failures.isEmpty())
		{
			QFAIL(qPrintable(failures.join(QStringLiteral("\n  "))));
		}

		// Explicit HDR peak & wide-gamut HDR checks:
		const auto hdr_white = read_fp16_pixel(hdr_out, 2 * patch_size + patch_size / 2, patch_size / 2);
		QVERIFY2(hdr_white[0] > 3.7f, "Ultra HDR White R peak did not reach ~4.0x SDR white");
		if (!multichannel)
		{
			QVERIFY2(hdr_white[1] > 3.7f && hdr_white[2] > 3.7f,
			         "Ultra HDR White G/B peaks did not reach ~4.0x SDR white");
		}
		if (display_p3)
		{
			const auto hdr_red = read_fp16_pixel(hdr_out, 3 * patch_size + patch_size / 2, patch_size / 2);
			QVERIFY2(hdr_red[0] > 4.5f && hdr_red[1] < -0.10f,
			         "Display P3 Ultra HDR Red was clipped instead of unbounded wide-gamut HDR");
		}

		// 3b. SDR display (headroom = 1.0x): ISO 21496-1 weight 0 shows the SDR base rendition itself.
		image_buffer sdr_out;
		QVERIFY2(render_tile(renderer_, tile, sdr_out, display_with_headroom(1.0f)), "GPU Gain Map SDR render failed");
		tile_draw base_tile = tile;
		base_tile.gain_map_tex = nullptr;
		base_tile.gain_map_params = nullptr;
		image_buffer base_out;
		QVERIFY(render_tile(renderer_, base_tile, base_out, display_with_headroom(1.0f)));
		for (int p = 0; p < num_patches; ++p)
		{
			const auto sdr = read_fp16_pixel(sdr_out, p * patch_size + patch_size / 2, patch_size / 2);
			const auto base = read_fp16_pixel(base_out, p * patch_size + patch_size / 2, patch_size / 2);
			for (int c = 0; c < 3; ++c)
			{
				QVERIFY2(std::abs(sdr[c] - base[c]) < 0.01f,
				         qPrintable(QStringLiteral("Patch %1 ch=%2 on an SDR display: %3 instead of the SDR base %4")
				                        .arg(p)
				                        .arg(c)
				                        .arg(sdr[c])
				                        .arg(base[c])));
			}
		}

		// 3c. Display with half the headroom of the image (2.0x of 4.0x): weight 0.5 brings white to the display's
		// peak, not tone-mapped from the full range.
		image_buffer mid_out;
		QVERIFY(render_tile(renderer_, tile, mid_out, display_with_headroom(2.0f)));
		const auto mid_white = read_fp16_pixel(mid_out, 2 * patch_size + patch_size / 2, patch_size / 2);
		QVERIFY2(std::abs(mid_white[0] - 2.0f) < tol,
		         qPrintable(QStringLiteral("White at 2.0x headroom rendered as %1").arg(mid_white[0])));
	}

	/// A gain map whose own EXIF orientation differs from the image's is not applied, but recorded as ignored.
	void test_gain_map_in_another_orientation_is_ignored()
	{
		int gm_w = 0, gm_h = 0;
		const std::vector<uint8_t> gm_px = make_gain_map_pixels(false, false, gm_w, gm_h);
		std::vector<uint8_t> gm_jpeg = encode_jpeg_mem(gm_w, gm_h, true, gm_px, {});
		gain_map_params gp;
		gp.gain_map_max = {2.0f, 2.0f, 2.0f};
		gp.hdr_capacity_max = 2.0f;
		inject_jpeg_app2_segment(gm_jpeg, build_jpeg_iso_app2_payload(serialize_iso214961(gp).value()));
		// An APP1 EXIF segment right after SOI turns the gain map by 180 degrees.
		const std::vector<uint8_t> exif = build_exif_orientation_app1(3);
		const size_t segment_length = exif.size() + 2;
		std::vector<uint8_t> app1 = {0xFF, 0xE1, static_cast<uint8_t>(segment_length >> 8),
		                             static_cast<uint8_t>(segment_length & 0xFF)};
		app1.insert(app1.end(), exif.begin(), exif.end());
		gm_jpeg.insert(gm_jpeg.begin() + 2, app1.begin(), app1.end());

		std::vector<uint8_t> combined = encode_jpeg_mem(img_w, img_h, false, make_base_rgb8(), {});
		inject_jpeg_ultra_hdr_app2(combined, gm_jpeg.size());
		combined.insert(combined.end(), gm_jpeg.begin(), gm_jpeg.end());
		const QString path = tmp_dir_.filePath(QStringLiteral("gain_map_rotated.jpg"));
		QVERIFY(write_bytes_file(path, combined));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->geometry.orientation, orientation::normal);
		QVERIFY(!doc_res->gain_map.has_value());
		QVERIFY(std::ranges::contains(doc_res->ignored,
		                              std::string("gain map stored in another orientation than the image")));
	}

	void test_gain_map_on_display_data()
	{
		QTest::addColumn<float>("headroom");
		QTest::addColumn<float>("expected_weight");

		// The gain map reaches 2.67 stops (6.4x, like Pixel photos). A reference HDR monitor of 1000 nits with
		// a 203-nit reference white has 2.30 stops of headroom: too little for the whole gain map.
		constexpr float capacity = 2.67f;
		QTest::newRow("sdr") << 1.0f << 0.0f;
		QTest::newRow("hdr_capped") << 1000.0f / sdr_white_nits << std::log2(1000.0f / sdr_white_nits) / capacity;
		QTest::newRow("hdr_uncapped") << 10.0f << 1.0f;
	}

	/// Verifies the gain map is applied for the display with the weight ISO 21496-1 gives its headroom, per channel
	/// in the gain map's primaries, while the scene keeps the base rendition whatever the display.
	void test_gain_map_on_display()
	{
		QFETCH(float, headroom);
		QFETCH(float, expected_weight);

		// Two patches of a Display P3 base (mid-gray and pure red) under a uniform full-strength RGB gain map.
		constexpr int patch_px = 8;
		constexpr std::array<std::array<float, 3>, 2> base_colors = {{{0.5f, 0.5f, 0.5f}, {1.0f, 0.0f, 0.0f}}};
		image_buffer base;
		base.allocate(patch_px * 2, patch_px, pixel_format::rgba16, false);
		for (int y = 0; y < patch_px; ++y)
		{
			auto * row = reinterpret_cast<uint16_t *>(base.scan_line(y));
			for (int x = 0; x < patch_px * 2; ++x)
			{
				for (int c = 0; c < 3; ++c)
					row[x * 4 + c] = static_cast<uint16_t>(std::lround(base_colors[x / patch_px][c] * 65535.0f));
				row[x * 4 + 3] = 65535;
			}
		}
		image_buffer gain_map;
		gain_map.allocate(patch_px, patch_px / 2, pixel_format::rgba8, false);
		for (int y = 0; y < patch_px / 2; ++y)
			std::memset(gain_map.scan_line(y), 255, static_cast<size_t>(patch_px) * 4);

		gain_map_params gp;
		gp.gain_map_max = {2.67f, 1.5f, 2.0f};
		gp.offset_sdr = {0.0f, 0.0f, 0.0f};
		gp.offset_hdr = {0.0f, 0.0f, 0.0f};
		gp.hdr_capacity_max = 2.67f;
		gp.is_multichannel = true;

		scoped_gpu_tex base_tex{renderer_, {}};
		scoped_gpu_tex gm_tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(base, base_tex.tex));
		QVERIFY(renderer_.upload_texture(gain_map, gm_tex.tex));
		const color_info p3 = parametric_color{color_primaries::display_p3, transfer_function::srgb, {}};
		tile_draw tile = tile_with_color(base_tex.tex, p3);
		tile.gain_map_tex = &gm_tex.tex;
		tile.gain_map_params = &gp;

		image_buffer scene;
		QVERIFY(render_tile(renderer_, tile, scene));
		image_buffer shown;
		QVERIFY(render_tile(renderer_, tile, shown, display_with_headroom(headroom)));

		if (expected_weight == 0.0f)
		{
			// Weight 0 leaves the scene as it is.
			for (int y = 0; y < patch_px; ++y)
				QVERIFY(std::memcmp(shown.const_scan_line(y), scene.const_scan_line(y),
				                    static_cast<size_t>(patch_px) * 2 * 8) == 0);
			return;
		}

		unique_profile lin_p3 = create_linear_profile(color_primaries::display_p3);
		unique_profile lin_scrgb = create_linear_profile(color_primaries::bt709);
		unique_transform p3_to_scrgb(cmsCreateTransform(lin_p3.get(), TYPE_RGB_FLT, lin_scrgb.get(), TYPE_RGB_FLT,
		                                                INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));
		const auto srgb_eotf = [](float v)
		{ return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
		for (int p = 0; p < 2; ++p)
		{
			float base_p3[3]{};
			float shown_p3[3]{};
			for (int c = 0; c < 3; ++c)
			{
				base_p3[c] = srgb_eotf(base_colors[p][c]);
				shown_p3[c] = base_p3[c] * std::exp2(expected_weight * gp.gain_map_max[c]);
			}
			std::array<float, 3> expected_scene{};
			std::array<float, 3> expected_shown{};
			cmsDoTransform(p3_to_scrgb.get(), base_p3, expected_scene.data(), 1);
			cmsDoTransform(p3_to_scrgb.get(), shown_p3, expected_shown.data(), 1);

			const auto scene_px = read_fp16_pixel(scene, p * patch_px + patch_px / 2, patch_px / 2);
			const auto shown_px = read_fp16_pixel(shown, p * patch_px + patch_px / 2, patch_px / 2);
			for (int c = 0; c < 3; ++c)
			{
				QVERIFY2(std::abs(scene_px[c] - expected_scene[c]) < 0.01f,
				         qPrintable(QStringLiteral("Patch %1 ch=%2 in the scene: %3 instead of the base %4")
				                        .arg(p)
				                        .arg(c)
				                        .arg(scene_px[c])
				                        .arg(expected_scene[c])));
				QVERIFY2(std::abs(shown_px[c] - expected_shown[c]) < 0.01f + 0.005f * std::abs(expected_shown[c]),
				         qPrintable(QStringLiteral("Patch %1 ch=%2 on the display: %3 instead of %4")
				                        .arg(p)
				                        .arg(c)
				                        .arg(shown_px[c])
				                        .arg(expected_shown[c])));
			}
		}
	}
};

QTEST_GUILESS_MAIN(test_ultra_hdr_display)
#include "test_ultrahdr_display.moc"
