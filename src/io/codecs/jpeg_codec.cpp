#include "../iso_gain_map.h"
#include "codec_base.h"

#include <QScopeGuard>

#include <csetjmp>
#include <cstdio>
#include <jerror.h>
#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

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
	if (total == 0)
		return {};
	std::vector<uint8_t> icc;
	for (int i = 1; i <= total; ++i)
	{
		if (chunks[i].empty())
			return {};
		icc.insert(icc.end(), chunks[i].begin(), chunks[i].end());
	}
	return icc;
}

// libjpeg reports fatal errors by longjmp'ing out of error_exit(). In C++ such a jump is undefined behaviour if it
// skips a non-trivial destructor, and locals of the function that called setjmp() which were modified before the
// jump have indeterminate values afterwards. Every libjpeg step that may fail therefore runs in its own function that
// arms setjmp() itself and has only trivially destructible locals; the caller owns the decompressor and all buffers
// and releases them on every path (including exceptions).

/// Parses the header and computes the (optionally DCT-scaled) output geometry. Returns false on libjpeg error.
bool jpegReadHeader(jpeg_decompress_struct & cinfo, std::span<const uint8_t> bytes, int maxDimension,
                    bool asGray) noexcept
{
	if (setjmp(reinterpret_cast<JpegErrorMgr *>(cinfo.err)->env))
		return false;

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
	jpeg_calc_output_dimensions(&cinfo);
	return true;
}

/// Decodes all scanlines into caller-owned memory with @p stride bytes per row. Returns false on libjpeg error.
bool jpegReadPixels(jpeg_decompress_struct & cinfo, uint8_t * dst, size_t stride) noexcept
{
	if (setjmp(reinterpret_cast<JpegErrorMgr *>(cinfo.err)->env))
		return false;

	jpeg_start_decompress(&cinfo);
	while (cinfo.output_scanline < cinfo.output_height)
	{
		JSAMPROW row = dst + static_cast<size_t>(cinfo.output_scanline) * stride;
		jpeg_read_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_decompress(&cinfo);
	return true;
}

std::expected<ImageDocument, std::string> decodeJpegRawBytes(std::span<const uint8_t> bytes, int maxDimension,
                                                             bool asGray = false)
{
	jpeg_decompress_struct cinfo{};
	JpegErrorMgr jerr{};
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpegErrorExit;
	const auto cleanup = qScopeGuard([&cinfo] { jpeg_destroy_decompress(&cinfo); }); // Safe if never created.

	if (!jpegReadHeader(cinfo, bytes, maxDimension, asGray))
	{
		return std::unexpected(std::string("libjpeg decode error: ") + jerr.msg);
	}

	ImageDocument doc;
	const bool outGray = (cinfo.out_color_space == JCS_GRAYSCALE);
	doc.primary.allocate(static_cast<int>(cinfo.output_width), static_cast<int>(cinfo.output_height),
	                     outGray ? PixelFormat::Gray8 : PixelFormat::Rgba8, false);
	// APP2 markers are saved while reading the header and freed by jpeg_finish_decompress().
	if (std::vector<uint8_t> icc = extractJpegIcc(&cinfo); !icc.empty())
		doc.color = IccProfile{std::move(icc)};

	if (!jpegReadPixels(cinfo, doc.primary.rawData(), doc.primary.strideBytes))
	{
		return std::unexpected(std::string("libjpeg decode error: ") + jerr.msg);
	}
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
		if (havePrimXmp)
			return;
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
		if (auto iso = parseJpegIsoApp2(span))
			return ExtractedJpegGainMap{*iso, span};
		try
		{
			if (auto gmImg = Exiv2::ImageFactory::open(span.data(), span.size()))
			{
				gmImg->readMetadata();
				if (auto xmp = FormatCodec::parseHdrgmXmp(gmImg->xmpData()))
					return ExtractedJpegGainMap{*xmp, span};
			}
		}
		catch (...)
		{
		}
		return std::nullopt;
	};

	if (gmSpan)
	{
		if (auto res = tryParseSpan(*gmSpan))
			return res;
	}

	// Fallback to XMP GContainer:Directory
	loadPrimXmp();
	const int64_t gmLen = FormatCodec::findGainMapLengthFromXmp(primXmp);
	if (gmLen > 64 && static_cast<size_t>(gmLen) < bytes.size())
	{
		const auto sub = bytes.subspan(bytes.size() - static_cast<size_t>(gmLen));
		if (sub.size() >= 4 && sub[0] == 0xFF && sub[1] == 0xD8)
		{
			if (auto res = tryParseSpan(sub))
				return res;
			if (auto xmp = FormatCodec::parseHdrgmXmp(primXmp))
				return ExtractedJpegGainMap{*xmp, sub};
		}
	}
	if (gmSpan)
	{
		if (auto xmp = FormatCodec::parseHdrgmXmp(primXmp))
			return ExtractedJpegGainMap{*xmp, *gmSpan};
	}
	return std::nullopt;
}

/// Growable libjpeg output buffer. jpeg_mem_dest() is unusable with longjmp error handling: it publishes the buffer
/// pointer only in term_destination(), but frees the previous buffer on every growth, so after an error the caller
/// holds an already freed pointer while the live buffer leaks. Here every (re)allocation updates @c buffer
/// immediately, and the caller frees it on every path.
struct JpegMemoryDestination
{
	jpeg_destination_mgr pub{}; // Must stay the first member: libjpeg hands back &pub as cinfo->dest.
	unsigned char * buffer = nullptr;
	size_t capacity = 0;
};

JpegMemoryDestination & jpegDestination(j_compress_ptr cinfo) noexcept
{
	return *reinterpret_cast<JpegMemoryDestination *>(cinfo->dest);
}

void jpegDestinationInit(j_compress_ptr cinfo) noexcept
{
	JpegMemoryDestination & d = jpegDestination(cinfo);
	constexpr size_t kInitialCapacity = 64 * 1024;
	d.buffer = static_cast<unsigned char *>(std::malloc(kInitialCapacity));
	if (!d.buffer)
		ERREXIT1(cinfo, JERR_OUT_OF_MEMORY, 0); // longjmps, never returns.
	d.capacity = kInitialCapacity;
	d.pub.next_output_byte = d.buffer;
	d.pub.free_in_buffer = d.capacity;
}

boolean jpegDestinationGrow(j_compress_ptr cinfo) noexcept
{
	JpegMemoryDestination & d = jpegDestination(cinfo);
	auto * grown = static_cast<unsigned char *>(std::realloc(d.buffer, d.capacity * 2));
	if (!grown)
		ERREXIT1(cinfo, JERR_OUT_OF_MEMORY, 1); // longjmps; d.buffer stays valid and owned.
	d.buffer = grown;
	d.pub.next_output_byte = grown + d.capacity;
	d.pub.free_in_buffer = d.capacity;
	d.capacity *= 2;
	return TRUE;
}

void jpegDestinationTerm(j_compress_ptr /*cinfo*/) noexcept {}

/// Compresses @p src into @p dest (see the setjmp note above jpegReadHeader). Returns false on libjpeg error.
bool jpegCompress(jpeg_compress_struct & cinfo, JpegMemoryDestination & dest, const ImageBuffer & src, bool isGray,
                  int quality, bool progressive, std::span<const std::vector<uint8_t>> iccMarkers) noexcept
{
	if (setjmp(reinterpret_cast<JpegErrorMgr *>(cinfo.err)->env))
		return false;

	jpeg_create_compress(&cinfo);
	cinfo.dest = &dest.pub;
	cinfo.image_width = static_cast<JDIMENSION>(src.width);
	cinfo.image_height = static_cast<JDIMENSION>(src.height);
	cinfo.input_components = isGray ? 1 : 4;
	cinfo.in_color_space = isGray ? JCS_GRAYSCALE : JCS_EXT_RGBX;

	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, quality, TRUE);
	if (progressive)
		jpeg_simple_progression(&cinfo);

	jpeg_start_compress(&cinfo, TRUE);
	for (const std::vector<uint8_t> & marker : iccMarkers)
	{
		jpeg_write_marker(&cinfo, JPEG_APP0 + 2, marker.data(), static_cast<unsigned int>(marker.size()));
	}
	while (cinfo.next_scanline < cinfo.image_height)
	{
		JSAMPROW row = const_cast<JSAMPROW>(src.constScanLine(static_cast<int>(cinfo.next_scanline)));
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	return true;
}

std::expected<std::vector<uint8_t>, std::string>
encodeJpegToMemory(const ImageBuffer & img, std::span<const uint8_t> iccProfile, int quality, bool progressive)
{
	const bool isGray = (img.format == PixelFormat::Gray8);
	const ImageBuffer src = isGray ? img : img.convertToRgba8();

	// ICC_PROFILE APP2 chunks are built up front: C++ allocations must not happen inside the setjmp step.
	std::vector<std::vector<uint8_t>> iccMarkers;
	constexpr char kIccSig[] = "ICC_PROFILE";
	constexpr size_t kChunkMax = 65519;
	const size_t numChunks = (iccProfile.size() + kChunkMax - 1) / kChunkMax;
	if (numChunks <= 255)
	{
		for (size_t i = 0; i < numChunks; ++i)
		{
			const size_t off = i * kChunkMax;
			const size_t len = std::min(kChunkMax, iccProfile.size() - off);
			std::vector<uint8_t> & marker = iccMarkers.emplace_back(14 + len);
			std::memcpy(marker.data(), kIccSig, 12);
			marker[12] = static_cast<uint8_t>(i + 1);
			marker[13] = static_cast<uint8_t>(numChunks);
			std::memcpy(marker.data() + 14, iccProfile.data() + off, len);
		}
	}

	jpeg_compress_struct cinfo{};
	JpegErrorMgr jerr{};
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpegErrorExit;
	JpegMemoryDestination dest{};
	dest.pub.init_destination = jpegDestinationInit;
	dest.pub.empty_output_buffer = jpegDestinationGrow;
	dest.pub.term_destination = jpegDestinationTerm;
	const auto cleanup = qScopeGuard(
	    [&cinfo, &dest]
	    {
		    jpeg_destroy_compress(&cinfo); // Safe if never created.
		    std::free(dest.buffer);
	    });

	if (!jpegCompress(cinfo, dest, src, isGray, std::clamp(quality, 1, 100), progressive, iccMarkers))
	{
		return std::unexpected(std::string("libjpeg encode error: ") + jerr.msg);
	}
	return std::vector<uint8_t>(dest.buffer, dest.buffer + (dest.capacity - dest.pub.free_in_buffer));
}

class JpegCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }
	bool preservesGainMap() const noexcept override { return true; }
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/) const override
	{
		jpeg_decompress_struct cinfo{};
		JpegErrorMgr jerr{};
		cinfo.err = jpeg_std_error(&jerr.pub);
		jerr.pub.error_exit = jpegErrorExit;
		const auto cleanup = qScopeGuard([&cinfo] { jpeg_destroy_decompress(&cinfo); });

		if (!jpegReadHeader(cinfo, bytes, 0, false))
		{
			return std::unexpected(std::string("libjpeg probe error: ") + jerr.msg);
		}
		int w = static_cast<int>(cinfo.image_width);
		int h = static_cast<int>(cinfo.image_height);

		const int orient = readJpegExifOrientationFast(bytes);
		if (orient >= 5 && orient <= 8)
			std::swap(w, h);

		ImageProbeInfo info{w, h, std::nullopt, "JPEG"};
		if (auto gm = extractJpegGainMapInfo(bytes))
			info.gainMap = gm->params;
		return info;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/, int maxDimension,
	                                                 bool decodeGainMap) const override
	{
		auto docRes = decodeJpegRawBytes(bytes, maxDimension, false);
		if (!docRes)
			return std::unexpected(docRes.error());

		const int primOrient = readJpegExifOrientationFast(bytes);
		docRes->geometry.orientation = orientationFromExif(primOrient).value_or(Orientation::Normal);
		if (maxDimension > 0)
			docRes->primary = docRes->primary.downscaleToMaxDim(maxDimension);

		if (decodeGainMap)
		{
			if (auto extracted = extractJpegGainMapInfo(bytes))
			{
				if (auto gmDoc = decodeJpegRawBytes(extracted->jpegSpan, 0, !extracted->params.isMultichannel))
				{
					// A gain map without an orientation of its own is stored like the primary image.
					const int gmOrient = readJpegExifOrientationFast(extracted->jpegSpan);
					if (gmOrient != 1 && gmOrient != primOrient)
					{
						docRes->ignored.push_back("gain map stored in another orientation than the image");
					}
					else
					{
						docRes->gainMap = GainMapData{extracted->params, std::move(gmDoc->primary), {}};
					}
				}
			}
		}
		return docRes;
	}

	std::expected<void, std::string> encode(const std::filesystem::path & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		const std::span<const uint8_t> icc = settings.stripIcc ? std::span<const uint8_t>{} : iccBytes(doc.color);
		auto primRes = encodeJpegToMemory(doc.primary, icc, settings.jpegQuality, settings.jpegProgressive);
		if (!primRes)
			return std::unexpected(primRes.error());

		std::vector<uint8_t> primaryBytes = std::move(*primRes);
		std::vector<uint8_t> gmBytes;

		if (doc.gainMap)
		{
			auto gmEnc = encodeJpegToMemory(doc.gainMap->image, {}, 95, false);
			if (!gmEnc)
				return std::unexpected(gmEnc.error());
			gmBytes = std::move(*gmEnc);

			try
			{
				if (auto gmImg = Exiv2::ImageFactory::open(gmBytes.data(), gmBytes.size()))
				{
					gmImg->readMetadata();
					const GainMapParams & p = doc.gainMap->params;
					Exiv2::XmpData xmp;
					xmp["Xmp.hdrgm.Version"] = "1.0";
					xmp["Xmp.hdrgm.GainMapMin"] = formatNumber(p.gainMapMin[0]);
					xmp["Xmp.hdrgm.GainMapMax"] = formatNumber(p.gainMapMax[0]);
					xmp["Xmp.hdrgm.Gamma"] = formatNumber(p.gamma[0]);
					xmp["Xmp.hdrgm.OffsetSDR"] = formatNumber(p.offsetSdr[0]);
					xmp["Xmp.hdrgm.OffsetHDR"] = formatNumber(p.offsetHdr[0]);
					xmp["Xmp.hdrgm.HDRCapacityMin"] = formatNumber(p.hdrCapacityMin);
					xmp["Xmp.hdrgm.HDRCapacityMax"] = formatNumber(p.hdrCapacityMax);
					xmp["Xmp.hdrgm.BaseRenditionIsHDR"] = p.baseIsHdr ? "True" : "False";
					gmImg->setXmpData(xmp);
					gmImg->writeMetadata();
					auto & io = gmImg->io();
					gmBytes.resize(io.size());
					io.seek(0, Exiv2::BasicIo::beg);
					io.read(gmBytes.data(), gmBytes.size());
				}
			}
			catch (...)
			{
			}

			auto iso = serializeIso214961(doc.gainMap->params);
			if (!iso)
				return std::unexpected(iso.error());
			injectJpegApp2Segment(gmBytes, buildJpegIsoApp2Payload(*iso));
		}

		if (meta.valid || !gmBytes.empty())
		{
			try
			{
				if (auto primImg = Exiv2::ImageFactory::open(primaryBytes.data(), primaryBytes.size()))
				{
					primImg->readMetadata();
					if (meta.valid && !meta.exif.empty())
						primImg->setExifData(meta.exif);
					if (meta.valid && !meta.iptc.empty())
						primImg->setIptcData(meta.iptc);
					Exiv2::XmpData xmp = meta.valid ? meta.xmp : Exiv2::XmpData{};
					if (!gmBytes.empty())
					{
						xmp["Xmp.hdrgm.Version"] = "1.0";
						xmp["Xmp.Container.Directory"] = "";
						xmp["Xmp.Container.Directory[1]/Container:Item/Item:Mime"] = "image/jpeg";
						xmp["Xmp.Container.Directory[1]/Container:Item/Item:Semantic"] = "Primary";
						xmp["Xmp.Container.Directory[2]/Container:Item/Item:Mime"] = "image/jpeg";
						xmp["Xmp.Container.Directory[2]/Container:Item/Item:Semantic"] = "GainMap";
						xmp["Xmp.Container.Directory[2]/Container:Item/Item:Length"] = formatNumber(gmBytes.size());
					}
					if (!xmp.empty())
						primImg->setXmpData(xmp);
					primImg->writeMetadata();
					auto & io = primImg->io();
					primaryBytes.resize(io.size());
					io.seek(0, Exiv2::BasicIo::beg);
					io.read(primaryBytes.data(), primaryBytes.size());
				}
			}
			catch (...)
			{
			}
		}

		if (!gmBytes.empty())
		{
			injectJpegUltraHdrApp2(primaryBytes, gmBytes.size());
			primaryBytes.insert(primaryBytes.end(), gmBytes.begin(), gmBytes.end());
		}

		return writeWholeFile(dstPath, primaryBytes);
	}
};

} // namespace

const FormatCodec & jpegCodec()
{
	static const JpegCodec kInstance;
	return kInstance;
}

} // namespace clona::io::codecs
