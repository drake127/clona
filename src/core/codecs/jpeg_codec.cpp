#include "../iso_gain_map.h"
#include "codec_base.h"

#include <csetjmp>
#include <cstdio>
#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace clona::codecs
{

namespace
{

struct JpegErrorMgr
{
	jpeg_error_mgr pub;
	jmp_buf env;
	char msg[JMSG_LENGTH_MAX];
};

void jpegErrorExit(j_common_ptr cinfo)
{
	auto * err = reinterpret_cast<JpegErrorMgr *>(cinfo->err);
	(*cinfo->err->format_message)(cinfo, err->msg);
	longjmp(err->env, 1);
}

std::vector<uint8_t> extractJpegIcc(j_decompress_ptr cinfo)
{
	constexpr char kIccSig[] = "ICC_PROFILE";
	constexpr size_t kIccSigLen = 12;
	std::array<std::vector<uint8_t>, 256> chunks;
	int total = 0;

	for (jpeg_saved_marker_ptr m = cinfo->marker_list; m != nullptr; m = m->next)
	{
		if (m->marker == JPEG_APP0 + 2 && m->data_length > kIccSigLen + 2 &&
		    std::memcmp(m->data, kIccSig, kIccSigLen) == 0)
		{
			const int seq = m->data[kIccSigLen];
			const int cnt = m->data[kIccSigLen + 1];
			if (seq >= 1 && seq <= cnt && cnt <= 255)
			{
				total = cnt;
				chunks[seq].assign(m->data + kIccSigLen + 2, m->data + m->data_length);
			}
		}
	}
	if (total == 0) return {};
	std::vector<uint8_t> icc;
	for (int i = 1; i <= total; ++i)
	{
		if (chunks[i].empty()) return {};
		icc.insert(icc.end(), chunks[i].begin(), chunks[i].end());
	}
	return icc;
}

std::expected<ImageDocument, std::string> decodeJpegRawBytes(std::span<const uint8_t> bytes, int maxDimension,
                                                             bool asGray = false)
{
	jpeg_decompress_struct cinfo{};
	JpegErrorMgr jerr{};
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpegErrorExit;

	if (setjmp(jerr.env))
	{
		jpeg_destroy_decompress(&cinfo);
		return std::unexpected(std::string("libjpeg decode error: ") + jerr.msg);
	}

	jpeg_create_decompress(&cinfo);
	jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
	jpeg_mem_src(&cinfo, bytes.data(), static_cast<unsigned long>(bytes.size()));
	jpeg_read_header(&cinfo, TRUE);

	if (maxDimension > 0)
	{
		const int longest = std::max(static_cast<int>(cinfo.image_width), static_cast<int>(cinfo.image_height));
		if (longest >= maxDimension * 8)
		{
			cinfo.scale_num = 1;
			cinfo.scale_denom = 8;
		}
		else if (longest >= maxDimension * 4)
		{
			cinfo.scale_num = 1;
			cinfo.scale_denom = 4;
		}
		else if (longest >= maxDimension * 2)
		{
			cinfo.scale_num = 1;
			cinfo.scale_denom = 2;
		}
	}

	cinfo.out_color_space = (asGray && cinfo.num_components == 1) ? JCS_GRAYSCALE : JCS_EXT_RGBA;
	jpeg_start_decompress(&cinfo);

	ImageDocument doc;
	const bool outGray = (cinfo.out_color_space == JCS_GRAYSCALE);
	doc.primary.allocate(static_cast<int>(cinfo.output_width), static_cast<int>(cinfo.output_height),
	                     outGray ? PixelFormat::Gray8 : PixelFormat::Rgba8, false);

	while (cinfo.output_scanline < cinfo.output_height)
	{
		JSAMPROW row = doc.primary.scanLine(static_cast<int>(cinfo.output_scanline));
		jpeg_read_scanlines(&cinfo, &row, 1);
	}

	doc.color.iccProfile = extractJpegIcc(&cinfo);
	jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);
	FormatCodec::populateColorDescription(doc.color);
	return doc;
}

struct ExtractedJpegGainMap
{
	GainMapParams params;
	std::span<const uint8_t> jpegSpan;
};

std::optional<ExtractedJpegGainMap> extractJpegGainMapInfo(std::span<const uint8_t> bytes)
{
	std::optional<std::span<const uint8_t>> gmSpan = parseJpegMpfSecondary(bytes);
	Exiv2::XmpData primXmp;
	bool havePrimXmp = false;

	auto loadPrimXmp = [&]()
	{
		if (havePrimXmp) return;
		havePrimXmp = true;
		try
		{
			if (auto prim = Exiv2::ImageFactory::open(bytes.data(), bytes.size()))
			{
				prim->readMetadata();
				primXmp = prim->xmpData();
			}
		}
		catch (...)
		{
		}
	};

	auto tryParseSpan = [&](std::span<const uint8_t> span) -> std::optional<ExtractedJpegGainMap>
	{
		if (auto iso = parseJpegIsoApp2(span)) return ExtractedJpegGainMap{*iso, span};
		try
		{
			if (auto gmImg = Exiv2::ImageFactory::open(span.data(), span.size()))
			{
				gmImg->readMetadata();
				if (auto xmp = FormatCodec::parseHdrgmXmp(gmImg->xmpData())) return ExtractedJpegGainMap{*xmp, span};
			}
		}
		catch (...)
		{
		}
		return std::nullopt;
	};

	if (gmSpan)
	{
		if (auto res = tryParseSpan(*gmSpan)) return res;
	}

	// Fallback to XMP GContainer:Directory
	loadPrimXmp();
	const int64_t gmLen = FormatCodec::findGainMapLengthFromXmp(primXmp);
	if (gmLen > 64 && static_cast<size_t>(gmLen) < bytes.size())
	{
		const auto sub = bytes.subspan(bytes.size() - static_cast<size_t>(gmLen));
		if (sub.size() >= 4 && sub[0] == 0xFF && sub[1] == 0xD8)
		{
			if (auto res = tryParseSpan(sub)) return res;
			if (auto xmp = FormatCodec::parseHdrgmXmp(primXmp)) return ExtractedJpegGainMap{*xmp, sub};
		}
	}
	if (gmSpan)
	{
		if (auto xmp = FormatCodec::parseHdrgmXmp(primXmp)) return ExtractedJpegGainMap{*xmp, *gmSpan};
	}
	return std::nullopt;
}

class JpegCodec final : public FormatCodec
{
public:
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const QString & /*path*/) const override
	{
		jpeg_decompress_struct cinfo{};
		JpegErrorMgr jerr{};
		cinfo.err = jpeg_std_error(&jerr.pub);
		jerr.pub.error_exit = jpegErrorExit;

		if (setjmp(jerr.env))
		{
			jpeg_destroy_decompress(&cinfo);
			return std::unexpected(std::string("libjpeg probe error: ") + jerr.msg);
		}

		jpeg_create_decompress(&cinfo);
		jpeg_mem_src(&cinfo, bytes.data(), static_cast<unsigned long>(bytes.size()));
		jpeg_read_header(&cinfo, TRUE);
		int w = static_cast<int>(cinfo.image_width);
		int h = static_cast<int>(cinfo.image_height);
		jpeg_destroy_decompress(&cinfo);

		const int orient = readJpegExifOrientationFast(bytes);
		if (orient >= 5 && orient <= 8) std::swap(w, h);

		ImageProbeInfo info{w, h, std::nullopt, "JPEG"};
		if (auto gm = extractJpegGainMapInfo(bytes)) info.gainMap = gm->params;
		return info;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes, const QString & /*path*/,
	                                                 int maxDimension, bool decodeGainMap) const override
	{
		auto docRes = decodeJpegRawBytes(bytes, maxDimension, false);
		if (!docRes) return std::unexpected(docRes.error());

		const int primOrient = readJpegExifOrientationFast(bytes);
		if (primOrient != 1) docRes->primary = docRes->primary.applyExifOrientation(primOrient);
		if (maxDimension > 0) docRes->primary = docRes->primary.downscaleToMaxDim(maxDimension);

		if (decodeGainMap)
		{
			if (auto extracted = extractJpegGainMapInfo(bytes))
			{
				if (auto gmDoc = decodeJpegRawBytes(extracted->jpegSpan, 0, !extracted->params.isMultichannel))
				{
					const int gmOrient = readJpegExifOrientationFast(extracted->jpegSpan);
					const int effOrient = (gmOrient != 1) ? gmOrient : primOrient;
					if (effOrient != 1) gmDoc->primary = gmDoc->primary.applyExifOrientation(effOrient);
					docRes->gainMap = GainMapData{extracted->params, std::move(gmDoc->primary), {}};
				}
			}
		}
		return docRes;
	}
};

} // namespace

const FormatCodec & jpegCodec()
{
	static const JpegCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
