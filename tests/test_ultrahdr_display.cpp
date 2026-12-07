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

constexpr int kPatchSize = 16;
constexpr int kNumPatches = 4;
constexpr int kImgW = kPatchSize * kNumPatches; // 64
constexpr int kImgH = kPatchSize;               // 16

// 4 patches:
// 0: DarkGray (0.2, 0.2, 0.2), gm = 0.0 (1.0x gain)
// 1: MidGray  (0.5, 0.5, 0.5), gm = 0.5 (2.0x gain when gmMax = 2.0)
// 2: White    (1.0, 1.0, 1.0), gm = 1.0 (4.0x gain -> true HDR peak ~4.0)
// 3: Pure Red (1.0, 0.0, 0.0), gm = 1.0 (4.0x gain -> wide-gamut HDR when Display P3)
constexpr std::array<std::array<float, 3>, kNumPatches> kBasePatches = {{
    {0.2f, 0.2f, 0.2f},
    {0.5f, 0.5f, 0.5f},
    {1.0f, 1.0f, 1.0f},
    {1.0f, 0.0f, 0.0f},
}};

constexpr std::array<std::array<float, 3>, kNumPatches> kGmPatchesMono = {{
    {0.0f, 0.0f, 0.0f},
    {0.5f, 0.5f, 0.5f},
    {1.0f, 1.0f, 1.0f},
    {1.0f, 1.0f, 1.0f},
}};

constexpr std::array<std::array<float, 3>, kNumPatches> kGmPatchesRgb = {{
    {0.0f, 0.0f, 0.0f},
    {0.5f, 0.25f, 0.75f},
    {1.0f, 1.0f, 1.0f},
    {1.0f, 0.5f, 0.0f},
}};

UniqueProfile createSrgbOrP3Profile(bool displayP3)
{
	if (!displayP3)
		return UniqueProfile(cmsCreate_sRGBProfile());
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE kP3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
	constexpr cmsFloat64Number kSrgbParams[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	UniqueToneCurve trc(cmsBuildParametricToneCurve(nullptr, 4, kSrgbParams));
	cmsToneCurve * curves[3] = {trc.get(), trc.get(), trc.get()};
	return UniqueProfile(cmsCreateRGBProfile(&kD65, &kP3, curves));
}

UniqueProfile createLinearProfile(ColorPrimaries prim)
{
	constexpr cmsCIExyY kD65 = {0.3127, 0.3290, 1.0};
	cmsCIExyYTRIPLE p = (prim == ColorPrimaries::DisplayP3)
	                        ? cmsCIExyYTRIPLE{{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}}
	                        : cmsCIExyYTRIPLE{{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};
	UniqueToneCurve lin(cmsBuildGamma(nullptr, 1.0));
	cmsToneCurve * curves[3] = {lin.get(), lin.get(), lin.get()};
	return UniqueProfile(cmsCreateRGBProfile(&kD65, &p, curves));
}

std::vector<uint8_t> serializeProfile(cmsHPROFILE prof)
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
/// in linear Display P3 space (matching VulkanRenderer's Pass 1 -> Pass 2 -> Pass 3).
std::array<std::array<float, 3>, kNumPatches> computeExpectedHdrScRgb(bool displayP3, const GainMapParams & gp,
                                                                      bool multichannel)
{
	UniqueProfile srcProf = createSrgbOrP3Profile(displayP3);
	UniqueProfile linP3 = createLinearProfile(ColorPrimaries::DisplayP3);
	UniqueProfile linScRgb = createLinearProfile(ColorPrimaries::Bt709);

	UniqueTransform toLinP3(cmsCreateTransform(srcProf.get(), TYPE_RGB_FLT, linP3.get(), TYPE_RGB_FLT,
	                                           INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));
	UniqueTransform p3ToScRgb(cmsCreateTransform(linP3.get(), TYPE_RGB_FLT, linScRgb.get(), TYPE_RGB_FLT,
	                                             INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));

	const auto & gmPatches = multichannel ? kGmPatchesRgb : kGmPatchesMono;
	std::array<std::array<float, 3>, kNumPatches> out{};

	for (int p = 0; p < kNumPatches; ++p)
	{
		float sdrQ[3]{};
		for (int c = 0; c < 3; ++c)
		{
			sdrQ[c] = std::round(kBasePatches[p][c] * 255.0f) / 255.0f;
		}
		float baseLin[3]{};
		cmsDoTransform(toLinP3.get(), sdrQ, baseLin, 1);

		float hdrLinP3[3]{};
		for (int c = 0; c < 3; ++c)
		{
			const float gmQ = std::round(gmPatches[p][c] * 255.0f) / 255.0f;
			const float invG = 1.0f / std::max(gp.gamma[c], 0.01f);
			const float logG = gp.gainMapMin[c] + std::pow(gmQ, invG) * (gp.gainMapMax[c] - gp.gainMapMin[c]);
			const float gain = std::exp2(logG);
			hdrLinP3[c] = std::max((baseLin[c] + gp.offsetSdr[c]) * gain - gp.offsetHdr[c], 0.0f);
		}
		cmsDoTransform(p3ToScRgb.get(), hdrLinP3, out[p].data(), 1);
	}
	return out;
}

std::vector<uint8_t> encodeJpegMem(int w, int h, bool gray, const std::vector<uint8_t> & pixels,
                                   const std::vector<uint8_t> & icc, const std::string & xmpPacket = {})
{
	jpeg_compress_struct cinfo{};
	jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	unsigned char * memBuf = nullptr;
	unsigned long memSize = 0;

	jpeg_create_compress(&cinfo);
	jpeg_mem_dest(&cinfo, &memBuf, &memSize);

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
	if (!xmpPacket.empty())
	{
		constexpr char kXmpNs[] = "http://ns.adobe.com/xap/1.0/";
		std::vector<uint8_t> app1(sizeof(kXmpNs) + xmpPacket.size());
		std::memcpy(app1.data(), kXmpNs, sizeof(kXmpNs)); // includes null terminator
		std::memcpy(app1.data() + sizeof(kXmpNs), xmpPacket.data(), xmpPacket.size());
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

	std::vector<uint8_t> out(memBuf, memBuf + memSize);
	std::free(memBuf);
	return out;
}

std::vector<uint8_t> makeBaseRgb8()
{
	std::vector<uint8_t> rgb(static_cast<size_t>(kImgW) * kImgH * 3);
	for (int y = 0; y < kImgH; ++y)
	{
		for (int p = 0; p < kNumPatches; ++p)
		{
			const uint8_t r = static_cast<uint8_t>(std::lround(kBasePatches[p][0] * 255.0f));
			const uint8_t g = static_cast<uint8_t>(std::lround(kBasePatches[p][1] * 255.0f));
			const uint8_t b = static_cast<uint8_t>(std::lround(kBasePatches[p][2] * 255.0f));
			for (int x = 0; x < kPatchSize; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * kImgW + p * kPatchSize + x) * 3;
				rgb[idx + 0] = r;
				rgb[idx + 1] = g;
				rgb[idx + 2] = b;
			}
		}
	}
	return rgb;
}

std::vector<uint8_t> makeGainMapPixels(bool multichannel, bool quarterRes, int & outW, int & outH)
{
	const int ps = quarterRes ? (kPatchSize / 4) : kPatchSize;
	outW = ps * kNumPatches;
	outH = ps;
	const auto & patches = multichannel ? kGmPatchesRgb : kGmPatchesMono;
	const int ch = multichannel ? 3 : 1;
	std::vector<uint8_t> buf(static_cast<size_t>(outW) * outH * ch);
	for (int y = 0; y < outH; ++y)
	{
		for (int p = 0; p < kNumPatches; ++p)
		{
			for (int x = 0; x < ps; ++x)
			{
				const size_t idx = (static_cast<size_t>(y) * outW + p * ps + x) * ch;
				for (int c = 0; c < ch; ++c)
				{
					buf[idx + c] = static_cast<uint8_t>(std::lround(patches[p][c] * 255.0f));
				}
			}
		}
	}
	return buf;
}

std::string buildGoogleGContainerXmp(size_t gmByteSize, const GainMapParams * embedHdrgm = nullptr)
{
	std::string xmp = "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
	                  "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
	                  "<rdf:Description rdf:about=\"\""
	                  " xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\""
	                  " xmlns:Container=\"http://ns.google.com/photos/1.0/container/\""
	                  " xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\"";
	if (embedHdrgm)
	{
		xmp += " hdrgm:Version=\"1.0\"";
		xmp += " hdrgm:GainMapMin=\"" + codecs::formatNumber(embedHdrgm->gainMapMin[0]) + "\"";
		xmp += " hdrgm:GainMapMax=\"" + codecs::formatNumber(embedHdrgm->gainMapMax[0]) + "\"";
		xmp += " hdrgm:Gamma=\"" + codecs::formatNumber(embedHdrgm->gamma[0]) + "\"";
		xmp += " hdrgm:OffsetSDR=\"" + codecs::formatNumber(embedHdrgm->offsetSdr[0]) + "\"";
		xmp += " hdrgm:OffsetHDR=\"" + codecs::formatNumber(embedHdrgm->offsetHdr[0]) + "\"";
		xmp += " hdrgm:HDRCapacityMin=\"" + codecs::formatNumber(embedHdrgm->hdrCapacityMin) + "\"";
		xmp += " hdrgm:HDRCapacityMax=\"" + codecs::formatNumber(embedHdrgm->hdrCapacityMax) + "\"";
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
	       codecs::formatNumber(gmByteSize) +
	       "\"/></rdf:li>"
	       "</rdf:Seq></Container:Directory>"
	       "</rdf:Description></rdf:RDF></x:xmpmeta>";
	return xmp;
}

std::string buildGoogleHdrgmSecondaryXmp(const GainMapParams & gp)
{
	return "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">"
	       "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
	       "<rdf:Description rdf:about=\"\""
	       " xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\""
	       " hdrgm:Version=\"1.0\""
	       " hdrgm:GainMapMin=\"" +
	       codecs::formatNumber(gp.gainMapMin[0]) +
	       "\""
	       " hdrgm:GainMapMax=\"" +
	       codecs::formatNumber(gp.gainMapMax[0]) +
	       "\""
	       " hdrgm:Gamma=\"" +
	       codecs::formatNumber(gp.gamma[0]) +
	       "\""
	       " hdrgm:OffsetSDR=\"" +
	       codecs::formatNumber(gp.offsetSdr[0]) +
	       "\""
	       " hdrgm:OffsetHDR=\"" +
	       codecs::formatNumber(gp.offsetHdr[0]) +
	       "\""
	       " hdrgm:HDRCapacityMin=\"" +
	       codecs::formatNumber(gp.hdrCapacityMin) +
	       "\""
	       " hdrgm:HDRCapacityMax=\"" +
	       codecs::formatNumber(gp.hdrCapacityMax) +
	       "\""
	       " hdrgm:BaseRenditionIsHDR=\"False\"/>"
	       "</rdf:RDF></x:xmpmeta>";
}

std::vector<uint8_t> encodeNakedJxlCodestream(int w, int h, bool gray, const std::vector<uint8_t> & pixels,
                                              const std::vector<uint8_t> & icc, bool useContainer,
                                              std::span<const uint8_t> jhgmBoxPayload = {})
{
	auto enc = JxlEncoderMake(nullptr);
	if (!enc)
		return {};
	if (useContainer)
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

	if (useContainer && !jhgmBoxPayload.empty())
	{
		JxlBoxType boxType = {'j', 'h', 'g', 'm'};
		if (JxlEncoderAddBox(enc.get(), boxType, jhgmBoxPayload.data(), jhgmBoxPayload.size(), JXL_FALSE) !=
		    JXL_ENC_SUCCESS)
		{
			return {};
		}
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
			const size_t written = static_cast<size_t>(nextOut - out.data());
			out.resize(out.size() * 2);
			nextOut = out.data() + written;
			avail = out.size() - written;
		}
		else if (st == JXL_ENC_SUCCESS)
		{
			out.resize(static_cast<size_t>(nextOut - out.data()));
			return out;
		}
		else
		{
			return {};
		}
	}
}

bool writeAvifUltraHdr(const QString & path, const std::vector<uint8_t> & icc, const GainMapParams & gp)
{
	auto toSignedFrac = [](float v) -> avifSignedFraction
	{ return {static_cast<int32_t>(std::llround(v * 1'000'000.0)), 1'000'000u}; };
	auto toUnsignedFrac = [](float v) -> avifUnsignedFraction
	{ return {static_cast<uint32_t>(std::llround(std::max(v, 0.0f) * 1'000'000.0)), 1'000'000u}; };

	std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
	    avifImageCreate(kImgW, kImgH, 8, AVIF_PIXEL_FORMAT_YUV444), avifImageDestroy);
	if (!img)
		return false;
	img->colorPrimaries = AVIF_COLOR_PRIMARIES_SMPTE432;
	img->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
	img->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
	img->yuvRange = AVIF_RANGE_FULL;
	if (!icc.empty() && avifImageSetProfileICC(img.get(), icc.data(), icc.size()) != AVIF_RESULT_OK)
		return false;

	const std::vector<uint8_t> baseRgb = makeBaseRgb8();
	avifRGBImage rgb{};
	avifRGBImageSetDefaults(&rgb, img.get());
	rgb.format = AVIF_RGB_FORMAT_RGB;
	rgb.depth = 8;
	rgb.pixels = const_cast<uint8_t *>(baseRgb.data());
	rgb.rowBytes = static_cast<uint32_t>(kImgW * 3);
	if (avifImageRGBToYUV(img.get(), &rgb) != AVIF_RESULT_OK)
		return false;

	img->gainMap = avifGainMapCreate();
	if (!img->gainMap)
		return false;
	for (int c = 0; c < 3; ++c)
	{
		img->gainMap->gainMapMin[c] = toSignedFrac(gp.gainMapMin[c]);
		img->gainMap->gainMapMax[c] = toSignedFrac(gp.gainMapMax[c]);
		img->gainMap->gainMapGamma[c] = toUnsignedFrac(gp.gamma[c]);
		img->gainMap->baseOffset[c] = toSignedFrac(gp.offsetSdr[c]);
		img->gainMap->alternateOffset[c] = toSignedFrac(gp.offsetHdr[c]);
	}
	img->gainMap->baseHdrHeadroom = toUnsignedFrac(gp.hdrCapacityMin);
	img->gainMap->alternateHdrHeadroom = toUnsignedFrac(gp.hdrCapacityMax);
	img->gainMap->useBaseColorSpace = AVIF_TRUE;

	int gmW = 0, gmH = 0;
	const std::vector<uint8_t> gmGray = makeGainMapPixels(false, false, gmW, gmH);
	img->gainMap->image = avifImageCreate(gmW, gmH, 8, AVIF_PIXEL_FORMAT_YUV400);
	if (!img->gainMap->image)
		return false;
	img->gainMap->image->yuvRange = AVIF_RANGE_FULL;
	if (avifImageAllocatePlanes(img->gainMap->image, AVIF_PLANES_YUV) != AVIF_RESULT_OK)
		return false;
	for (int y = 0; y < gmH; ++y)
	{
		std::memcpy(img->gainMap->image->yuvPlanes[AVIF_CHAN_Y] + y * img->gainMap->image->yuvRowBytes[AVIF_CHAN_Y],
		            gmGray.data() + static_cast<size_t>(y) * gmW, static_cast<size_t>(gmW));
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
		ok = writeBytesFile(path, {encoded.data, encoded.size});
	}
	avifRWDataFree(&encoded);
	return ok;
}

enum class UltraHdrVariant
{
	JpegIsoSrgbMonoFull,
	JpegIsoP3MonoQuarter,
	JpegIsoP3RgbFull,
	JpegGoogleXmpSecondarySrgb,
	JpegGoogleXmpPrimaryP3,
	JxlIsoJhgmP3Mono,
	AvifIsoTmapP3Mono,
};

} // namespace

Q_DECLARE_METATYPE(UltraHdrVariant)

class TestUltraHdrDisplay : public QObject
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

	void testUltraHdrDisplayPipeline_data()
	{
		QTest::addColumn<UltraHdrVariant>("variant");
		QTest::addColumn<bool>("displayP3");
		QTest::addColumn<bool>("multichannel");

		QTest::newRow("JPEG_ISO_sRGB_Mono_FullRes") << UltraHdrVariant::JpegIsoSrgbMonoFull << false << false;
		QTest::newRow("JPEG_ISO_P3_Mono_QuarterRes") << UltraHdrVariant::JpegIsoP3MonoQuarter << true << false;
		QTest::newRow("JPEG_ISO_P3_RGB_FullRes") << UltraHdrVariant::JpegIsoP3RgbFull << true << true;
		QTest::newRow("JPEG_GoogleXMP_Secondary_sRGB") << UltraHdrVariant::JpegGoogleXmpSecondarySrgb << false << false;
		QTest::newRow("JPEG_GoogleXMP_Primary_P3") << UltraHdrVariant::JpegGoogleXmpPrimaryP3 << true << false;
		QTest::newRow("JXL_ISO_jhgm_P3_Mono") << UltraHdrVariant::JxlIsoJhgmP3Mono << true << false;
		QTest::newRow("AVIF_ISO_tmap_P3_Mono") << UltraHdrVariant::AvifIsoTmapP3Mono << true << false;
	}

	void testUltraHdrDisplayPipeline()
	{
		QFETCH(UltraHdrVariant, variant);
		QFETCH(bool, displayP3);
		QFETCH(bool, multichannel);

		GainMapParams gp;
		if (multichannel)
		{
			gp.gainMapMin = {0.0f, 0.0f, 0.0f};
			gp.gainMapMax = {2.0f, 1.5f, 1.0f};
			gp.gamma = {1.0f, 1.0f, 1.0f};
			gp.isMultichannel = true;
		}
		else
		{
			gp.gainMapMin = {0.0f, 0.0f, 0.0f};
			gp.gainMapMax = {2.0f, 2.0f, 2.0f};
			gp.gamma = {1.0f, 1.0f, 1.0f};
			gp.isMultichannel = false;
		}
		gp.offsetSdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
		gp.offsetHdr = {1.0f / 64.0f, 1.0f / 64.0f, 1.0f / 64.0f};
		gp.hdrCapacityMin = 0.0f;
		gp.hdrCapacityMax = 2.0f;

		UniqueProfile prof = createSrgbOrP3Profile(displayP3);
		const std::vector<uint8_t> icc = serializeProfile(prof.get());
		QVERIFY(!icc.empty());

		const bool isJxl = (variant == UltraHdrVariant::JxlIsoJhgmP3Mono);
		const bool isAvif = (variant == UltraHdrVariant::AvifIsoTmapP3Mono);
		const char * ext = isJxl ? "jxl" : isAvif ? "avif" : "jpg";
		const QString filePath = m_tmpDir.filePath(QStringLiteral("%1.%2").arg(QTest::currentDataTag(), ext));

		if (isJxl)
		{
			int gmW = 0, gmH = 0;
			const std::vector<uint8_t> gmPx = makeGainMapPixels(false, false, gmW, gmH);
			const std::vector<uint8_t> gmCodestream = encodeNakedJxlCodestream(gmW, gmH, true, gmPx, {}, false);
			QVERIFY(!gmCodestream.empty());
			const std::vector<uint8_t> isoBlob = serializeIso214961(gp).value();
			const std::vector<uint8_t> jhgm = serializeJhgmBox(isoBlob, gmCodestream);
			const std::vector<uint8_t> jxl =
			    encodeNakedJxlCodestream(kImgW, kImgH, false, makeBaseRgb8(), icc, true, jhgm);
			QVERIFY(!jxl.empty());
			QVERIFY(writeBytesFile(filePath, jxl));
		}
		else if (isAvif)
		{
			QVERIFY2(writeAvifUltraHdr(filePath, icc, gp), "Failed to encode AVIF Ultra HDR test image");
		}
		else
		{
			const bool quarterRes = (variant == UltraHdrVariant::JpegIsoP3MonoQuarter);
			int gmW = 0, gmH = 0;
			const std::vector<uint8_t> gmPx = makeGainMapPixels(multichannel, quarterRes, gmW, gmH);

			std::vector<uint8_t> gmJpeg;
			std::vector<uint8_t> primJpeg;
			if (variant == UltraHdrVariant::JpegGoogleXmpSecondarySrgb)
			{
				// Google Ultra HDR v1: XMP hdrgm:* in secondary gain map JPEG, GContainer:Directory in primary JPEG.
				gmJpeg = encodeJpegMem(gmW, gmH, true, gmPx, {}, buildGoogleHdrgmSecondaryXmp(gp));
				const std::string gcontainer = buildGoogleGContainerXmp(gmJpeg.size(), nullptr);
				primJpeg = encodeJpegMem(kImgW, kImgH, false, makeBaseRgb8(), icc, gcontainer);
			}
			else if (variant == UltraHdrVariant::JpegGoogleXmpPrimaryP3)
			{
				// Google Ultra HDR v1 fallback: MPF + XMP hdrgm:* in primary JPEG.
				gmJpeg = encodeJpegMem(gmW, gmH, true, gmPx, {});
				const std::string primXmp = buildGoogleGContainerXmp(gmJpeg.size(), &gp);
				primJpeg = encodeJpegMem(kImgW, kImgH, false, makeBaseRgb8(), icc, primXmp);
				injectJpegUltraHdrApp2(primJpeg, gmJpeg.size());
			}
			else
			{
				// ISO 21496-1 Ultra HDR: ISO APP2 in secondary gain map JPEG + MPF/version APP2 in primary JPEG.
				gmJpeg = encodeJpegMem(gmW, gmH, !multichannel, gmPx, {});
				const std::vector<uint8_t> isoPayload = buildJpegIsoApp2Payload(serializeIso214961(gp).value());
				injectJpegApp2Segment(gmJpeg, isoPayload);
				primJpeg = encodeJpegMem(kImgW, kImgH, false, makeBaseRgb8(), icc);
				injectJpegUltraHdrApp2(primJpeg, gmJpeg.size());
			}

			std::vector<uint8_t> combined;
			combined.reserve(primJpeg.size() + gmJpeg.size());
			combined.insert(combined.end(), primJpeg.begin(), primJpeg.end());
			combined.insert(combined.end(), gmJpeg.begin(), gmJpeg.end());
			QVERIFY(writeBytesFile(filePath, combined));
		}

		// 1. Decoding returns the image with its gain map and parameters.
		const auto docRes = decodeFile(fsPath(filePath));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		const ImageDocument & doc = *docRes;
		QCOMPARE(doc.primary.width(), kImgW);
		QCOMPARE(doc.primary.height(), kImgH);
		QVERIFY2(doc.gainMap.has_value(), "ImageCodec::decode failed to decode Gain Map");
		QVERIFY(!doc.gainMap->image.isEmpty());
		QVERIFY(std::abs(doc.gainMap->params.gainMapMax[0] - 2.0f) < 0.01f);
		QCOMPARE(doc.gainMap->params.isMultichannel, multichannel);

		// 2. Upload both primary and gain map to Vulkan and render via the 3-pass GPU Gain Map shader.
		ScopedGpuTex baseTex{m_renderer, {}};
		ScopedGpuTex gmTex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(doc.primary, baseTex.tex));
		QVERIFY(m_renderer.uploadTexture(doc.gainMap->image, gmTex.tex));

		TileDraw tile = tileWithColor(baseTex.tex, doc.color);
		tile.gainMapTex = &gmTex.tex;
		tile.gainMapParams = &doc.gainMap->params;

		// 3a. HDR display (headroom = 4.0x = +2.0 EV): full HDR dynamic range passthrough!
		ImageBuffer hdrOut;
		QVERIFY2(renderTile(m_renderer, tile, hdrOut, displayWithHeadroom(4.0f)), "GPU Gain Map HDR render failed");

		const auto expected = computeExpectedHdrScRgb(displayP3, gp, multichannel);
		const float tol = (isJxl || isAvif) ? 0.04f : 0.12f; // JPEG YCbCr 8-bit error scales by 4x under +2 EV gain
		QStringList failures;
		for (int p = 0; p < kNumPatches; ++p)
		{
			const int cx = p * kPatchSize + kPatchSize / 2;
			const int cy = kPatchSize / 2;
			const auto actual = readFp16Pixel(hdrOut, cx, cy);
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
		const auto hdrWhite = readFp16Pixel(hdrOut, 2 * kPatchSize + kPatchSize / 2, kPatchSize / 2);
		QVERIFY2(hdrWhite[0] > 3.7f, "Ultra HDR White R peak did not reach ~4.0x SDR white");
		if (!multichannel)
		{
			QVERIFY2(hdrWhite[1] > 3.7f && hdrWhite[2] > 3.7f,
			         "Ultra HDR White G/B peaks did not reach ~4.0x SDR white");
		}
		if (displayP3)
		{
			const auto hdrRed = readFp16Pixel(hdrOut, 3 * kPatchSize + kPatchSize / 2, kPatchSize / 2);
			QVERIFY2(hdrRed[0] > 4.5f && hdrRed[1] < -0.10f,
			         "Display P3 Ultra HDR Red was clipped instead of unbounded wide-gamut HDR");
		}

		// 3b. SDR display (headroom = 1.0x): ISO 21496-1 weight 0 shows the SDR base rendition itself.
		ImageBuffer sdrOut;
		QVERIFY2(renderTile(m_renderer, tile, sdrOut, displayWithHeadroom(1.0f)), "GPU Gain Map SDR render failed");
		TileDraw baseTile = tile;
		baseTile.gainMapTex = nullptr;
		baseTile.gainMapParams = nullptr;
		ImageBuffer baseOut;
		QVERIFY(renderTile(m_renderer, baseTile, baseOut, displayWithHeadroom(1.0f)));
		for (int p = 0; p < kNumPatches; ++p)
		{
			const auto sdr = readFp16Pixel(sdrOut, p * kPatchSize + kPatchSize / 2, kPatchSize / 2);
			const auto base = readFp16Pixel(baseOut, p * kPatchSize + kPatchSize / 2, kPatchSize / 2);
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
		ImageBuffer midOut;
		QVERIFY(renderTile(m_renderer, tile, midOut, displayWithHeadroom(2.0f)));
		const auto midWhite = readFp16Pixel(midOut, 2 * kPatchSize + kPatchSize / 2, kPatchSize / 2);
		QVERIFY2(std::abs(midWhite[0] - 2.0f) < tol,
		         qPrintable(QStringLiteral("White at 2.0x headroom rendered as %1").arg(midWhite[0])));
	}

	/// A gain map whose own EXIF orientation differs from the image's is not applied, but recorded as ignored.
	void testGainMapInAnotherOrientationIsIgnored()
	{
		int gmW = 0, gmH = 0;
		const std::vector<uint8_t> gmPx = makeGainMapPixels(false, false, gmW, gmH);
		std::vector<uint8_t> gmJpeg = encodeJpegMem(gmW, gmH, true, gmPx, {});
		GainMapParams gp;
		gp.gainMapMax = {2.0f, 2.0f, 2.0f};
		gp.hdrCapacityMax = 2.0f;
		injectJpegApp2Segment(gmJpeg, buildJpegIsoApp2Payload(serializeIso214961(gp).value()));
		// An APP1 EXIF segment right after SOI turns the gain map by 180 degrees.
		const std::vector<uint8_t> exif = buildExifOrientationApp1(3);
		const size_t segmentLength = exif.size() + 2;
		std::vector<uint8_t> app1 = {0xFF, 0xE1, static_cast<uint8_t>(segmentLength >> 8),
		                             static_cast<uint8_t>(segmentLength & 0xFF)};
		app1.insert(app1.end(), exif.begin(), exif.end());
		gmJpeg.insert(gmJpeg.begin() + 2, app1.begin(), app1.end());

		std::vector<uint8_t> combined = encodeJpegMem(kImgW, kImgH, false, makeBaseRgb8(), {});
		injectJpegUltraHdrApp2(combined, gmJpeg.size());
		combined.insert(combined.end(), gmJpeg.begin(), gmJpeg.end());
		const QString path = m_tmpDir.filePath(QStringLiteral("gain_map_rotated.jpg"));
		QVERIFY(writeBytesFile(path, combined));

		const auto docRes = decodeFile(fsPath(path));
		QVERIFY2(docRes.has_value(), docRes.has_value() ? "" : docRes.error().c_str());
		QCOMPARE(docRes->geometry.orientation, Orientation::Normal);
		QVERIFY(!docRes->gainMap.has_value());
		QVERIFY(std::ranges::contains(docRes->ignored,
		                              std::string("gain map stored in another orientation than the image")));
	}

	void testGainMapOnDisplay_data()
	{
		QTest::addColumn<float>("headroom");
		QTest::addColumn<float>("expectedWeight");

		// The gain map reaches 2.67 stops (6.4x, like Pixel photos). A reference HDR monitor of 1000 nits with
		// a 203-nit reference white has 2.30 stops of headroom: too little for the whole gain map.
		constexpr float kCapacity = 2.67f;
		QTest::newRow("sdr") << 1.0f << 0.0f;
		QTest::newRow("hdr_capped") << 1000.0f / kSdrWhiteNits << std::log2(1000.0f / kSdrWhiteNits) / kCapacity;
		QTest::newRow("hdr_uncapped") << 10.0f << 1.0f;
	}

	/// Verifies the gain map is applied for the display with the weight ISO 21496-1 gives its headroom, per channel
	/// in the gain map's primaries, while the scene keeps the base rendition whatever the display.
	void testGainMapOnDisplay()
	{
		QFETCH(float, headroom);
		QFETCH(float, expectedWeight);

		// Two patches of a Display P3 base (mid-gray and pure red) under a uniform full-strength RGB gain map.
		constexpr int kPS = 8;
		constexpr std::array<std::array<float, 3>, 2> kBase = {{{0.5f, 0.5f, 0.5f}, {1.0f, 0.0f, 0.0f}}};
		ImageBuffer base;
		base.allocate(kPS * 2, kPS, PixelFormat::Rgba16, false);
		for (int y = 0; y < kPS; ++y)
		{
			auto * row = reinterpret_cast<uint16_t *>(base.scanLine(y));
			for (int x = 0; x < kPS * 2; ++x)
			{
				for (int c = 0; c < 3; ++c)
					row[x * 4 + c] = static_cast<uint16_t>(std::lround(kBase[x / kPS][c] * 65535.0f));
				row[x * 4 + 3] = 65535;
			}
		}
		ImageBuffer gainMap;
		gainMap.allocate(kPS, kPS / 2, PixelFormat::Rgba8, false);
		for (int y = 0; y < kPS / 2; ++y)
			std::memset(gainMap.scanLine(y), 255, static_cast<size_t>(kPS) * 4);

		GainMapParams gp;
		gp.gainMapMax = {2.67f, 1.5f, 2.0f};
		gp.offsetSdr = {0.0f, 0.0f, 0.0f};
		gp.offsetHdr = {0.0f, 0.0f, 0.0f};
		gp.hdrCapacityMax = 2.67f;
		gp.isMultichannel = true;

		ScopedGpuTex baseTex{m_renderer, {}};
		ScopedGpuTex gmTex{m_renderer, {}};
		QVERIFY(m_renderer.uploadTexture(base, baseTex.tex));
		QVERIFY(m_renderer.uploadTexture(gainMap, gmTex.tex));
		const ColorInfo p3 = ParametricColor{ColorPrimaries::DisplayP3, TransferFunction::Srgb, {}};
		TileDraw tile = tileWithColor(baseTex.tex, p3);
		tile.gainMapTex = &gmTex.tex;
		tile.gainMapParams = &gp;

		ImageBuffer scene;
		QVERIFY(renderTile(m_renderer, tile, scene));
		ImageBuffer shown;
		QVERIFY(renderTile(m_renderer, tile, shown, displayWithHeadroom(headroom)));

		if (expectedWeight == 0.0f)
		{
			// Weight 0 leaves the scene as it is.
			for (int y = 0; y < kPS; ++y)
				QVERIFY(std::memcmp(shown.constScanLine(y), scene.constScanLine(y), static_cast<size_t>(kPS) * 2 * 8) ==
				        0);
			return;
		}

		UniqueProfile linP3 = createLinearProfile(ColorPrimaries::DisplayP3);
		UniqueProfile linScRgb = createLinearProfile(ColorPrimaries::Bt709);
		UniqueTransform p3ToScRgb(cmsCreateTransform(linP3.get(), TYPE_RGB_FLT, linScRgb.get(), TYPE_RGB_FLT,
		                                             INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));
		const auto srgbEotf = [](float v)
		{ return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
		for (int p = 0; p < 2; ++p)
		{
			float baseP3[3]{};
			float shownP3[3]{};
			for (int c = 0; c < 3; ++c)
			{
				baseP3[c] = srgbEotf(kBase[p][c]);
				shownP3[c] = baseP3[c] * std::exp2(expectedWeight * gp.gainMapMax[c]);
			}
			std::array<float, 3> expectedScene{};
			std::array<float, 3> expectedShown{};
			cmsDoTransform(p3ToScRgb.get(), baseP3, expectedScene.data(), 1);
			cmsDoTransform(p3ToScRgb.get(), shownP3, expectedShown.data(), 1);

			const auto scenePx = readFp16Pixel(scene, p * kPS + kPS / 2, kPS / 2);
			const auto shownPx = readFp16Pixel(shown, p * kPS + kPS / 2, kPS / 2);
			for (int c = 0; c < 3; ++c)
			{
				QVERIFY2(std::abs(scenePx[c] - expectedScene[c]) < 0.01f,
				         qPrintable(QStringLiteral("Patch %1 ch=%2 in the scene: %3 instead of the base %4")
				                        .arg(p)
				                        .arg(c)
				                        .arg(scenePx[c])
				                        .arg(expectedScene[c])));
				QVERIFY2(std::abs(shownPx[c] - expectedShown[c]) < 0.01f + 0.005f * std::abs(expectedShown[c]),
				         qPrintable(QStringLiteral("Patch %1 ch=%2 on the display: %3 instead of %4")
				                        .arg(p)
				                        .arg(c)
				                        .arg(shownPx[c])
				                        .arg(expectedShown[c])));
			}
		}
	}
};

QTEST_GUILESS_MAIN(TestUltraHdrDisplay)
#include "test_ultrahdr_display.moc"
