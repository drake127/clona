#include "codec_base.h"
#include "iso_gain_map.h"

#include <QScopeGuard>

#include <csetjmp>
#include <cstdio>
#include <jerror.h>
#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

struct jpeg_error_handler
{
	jpeg_error_mgr pub;
	jmp_buf env;
	char msg[JMSG_LENGTH_MAX];
};

void jpeg_error_exit(j_common_ptr cinfo)
{
	auto * err = reinterpret_cast<jpeg_error_handler *>(cinfo->err);
	(*cinfo->err->format_message)(cinfo, err->msg);
	longjmp(err->env, 1);
}

std::vector<uint8_t> extract_jpeg_icc(j_decompress_ptr cinfo)
{
	constexpr char icc_sig[] = "ICC_PROFILE";
	constexpr size_t icc_sig_len = 12;
	std::array<std::vector<uint8_t>, 256> chunks;
	int total = 0;

	for (jpeg_saved_marker_ptr m = cinfo->marker_list; m != nullptr; m = m->next)
	{
		if (m->marker == JPEG_APP0 + 2 && m->data_length > icc_sig_len + 2 &&
		    std::memcmp(m->data, icc_sig, icc_sig_len) == 0)
		{
			const int seq = m->data[icc_sig_len];
			const int cnt = m->data[icc_sig_len + 1];
			if (seq >= 1 && seq <= cnt && cnt <= 255)
			{
				total = cnt;
				chunks[seq].assign(m->data + icc_sig_len + 2, m->data + m->data_length);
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

/// Parses the header and computes the output geometry, DCT-scaled no further than fitting stored pixels into
/// @p fit (when not empty). Returns false on libjpeg error.
bool read_jpeg_header(jpeg_decompress_struct & cinfo, std::span<const uint8_t> bytes, image_size fit,
                      bool as_gray) noexcept
{
	if (setjmp(reinterpret_cast<jpeg_error_handler *>(cinfo.err)->env))
		return false;

	jpeg_create_decompress(&cinfo);
	jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
	jpeg_mem_src(&cinfo, bytes.data(), static_cast<unsigned long>(bytes.size()));
	jpeg_read_header(&cinfo, TRUE);

	if (fit.width > 0 && fit.height > 0)
	{
		const double scale = std::min(static_cast<double>(fit.width) / cinfo.image_width,
		                              static_cast<double>(fit.height) / cinfo.image_height);
		for (const unsigned int denom : {8u, 4u, 2u})
		{
			if (scale * denom <= 1.0)
			{
				cinfo.scale_num = 1;
				cinfo.scale_denom = denom;
				break;
			}
		}
	}

	cinfo.out_color_space = (as_gray && cinfo.num_components == 1) ? JCS_GRAYSCALE : JCS_EXT_RGBA;
	jpeg_calc_output_dimensions(&cinfo);
	return true;
}

/// Decodes all scanlines into caller-owned memory with @p stride bytes per row, or those before @p stop is
/// requested. Returns false on libjpeg error.
bool read_jpeg_pixels(jpeg_decompress_struct & cinfo, uint8_t * dst, size_t stride,
                      const std::stop_token & stop) noexcept
{
	if (setjmp(reinterpret_cast<jpeg_error_handler *>(cinfo.err)->env))
		return false;

	jpeg_start_decompress(&cinfo);
	while (cinfo.output_scanline < cinfo.output_height)
	{
		if (stop.stop_requested())
			return true;
		JSAMPROW row = dst + static_cast<size_t>(cinfo.output_scanline) * stride;
		jpeg_read_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_decompress(&cinfo);
	return true;
}

image_document decode_jpeg_raw_bytes(std::span<const uint8_t> bytes, image_size fit, bool as_gray,
                                     const std::stop_token & stop)
{
	jpeg_decompress_struct cinfo{};
	jpeg_error_handler jerr{};
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpeg_error_exit;
	const auto cleanup = qScopeGuard([&cinfo] { jpeg_destroy_decompress(&cinfo); }); // Safe if never created.

	if (!read_jpeg_header(cinfo, bytes, fit, as_gray))
		throw jpeg_decode_error(jerr.msg, jerr.pub.msg_code);

	image_document doc;
	doc.source_size = image_size{static_cast<int>(cinfo.image_width), static_cast<int>(cinfo.image_height)};
	const bool out_gray = (cinfo.out_color_space == JCS_GRAYSCALE);
	doc.primary.allocate(static_cast<int>(cinfo.output_width), static_cast<int>(cinfo.output_height),
	                     out_gray ? pixel_format::gray8 : pixel_format::rgba8, false);
	// APP2 markers are saved while reading the header and freed by jpeg_finish_decompress().
	if (std::vector<uint8_t> icc = extract_jpeg_icc(&cinfo); !icc.empty())
		doc.color = icc_profile{std::move(icc)};

	if (!read_jpeg_pixels(cinfo, doc.primary.raw_data(), doc.primary.stride_bytes(), stop))
		throw jpeg_decode_error(jerr.msg, jerr.pub.msg_code);
	throw_if_stopped(stop);
	return doc;
}

struct extracted_jpeg_gain_map
{
	gain_map_params params;
	std::span<const uint8_t> jpeg_span;
};

/// The gain map of the JPEG @p bytes, whose primary image has the XMP packet @p primary_xmp. Metadata of a
/// candidate gain map that cannot be read is recorded in @p ignored.
std::optional<extracted_jpeg_gain_map> extract_jpeg_gain_map_info(std::span<const uint8_t> bytes,
                                                                  std::string_view primary_xmp,
                                                                  std::vector<std::string> & ignored)
{
	std::optional<std::span<const uint8_t>> gm_span = parse_jpeg_mpf_secondary(bytes);

	auto try_parse_span = [&](std::span<const uint8_t> span) -> std::optional<extracted_jpeg_gain_map>
	{
		if (auto iso = parse_jpeg_iso_app2(span))
			return extracted_jpeg_gain_map{*iso, span};
		try
		{
			const auto gm_img = Exiv2::ImageFactory::open(span.data(), span.size());
			gm_img->readMetadata();
			if (auto xmp = format_codec::parse_hdrgm_xmp(gm_img->xmpData()))
				return extracted_jpeg_gain_map{*xmp, span};
		}
		catch (const Exiv2::Error & e)
		{
			ignored.push_back(std::format("gain map whose metadata Exiv2 cannot read ({})", e.what()));
		}
		return std::nullopt;
	};

	if (gm_span)
	{
		if (auto res = try_parse_span(*gm_span))
			return res;
	}

	// Fallback to XMP GContainer:Directory
	Exiv2::XmpData prim_xmp;
	if (!primary_xmp.empty())
		(void)Exiv2::XmpParser::decode(prim_xmp, std::string(primary_xmp)); // Invalid ones are reported on reading.
	const int64_t gm_len = format_codec::find_gain_map_length_from_xmp(prim_xmp);
	if (gm_len > 64 && static_cast<size_t>(gm_len) < bytes.size())
	{
		const auto sub = bytes.subspan(bytes.size() - static_cast<size_t>(gm_len));
		if (sub.size() >= 4 && sub[0] == 0xFF && sub[1] == 0xD8)
		{
			if (auto res = try_parse_span(sub))
				return res;
			if (auto xmp = format_codec::parse_hdrgm_xmp(prim_xmp))
				return extracted_jpeg_gain_map{*xmp, sub};
		}
	}
	if (gm_span)
	{
		if (auto xmp = format_codec::parse_hdrgm_xmp(prim_xmp))
			return extracted_jpeg_gain_map{*xmp, *gm_span};
	}
	return std::nullopt;
}

/// Growable libjpeg output buffer. jpeg_mem_dest() is unusable with longjmp error handling: it publishes the buffer
/// pointer only in term_destination(), but frees the previous buffer on every growth, so after an error the caller
/// holds an already freed pointer while the live buffer leaks. Here every (re)allocation updates @c buffer
/// immediately, and the caller frees it on every path.
struct jpeg_memory_destination
{
	jpeg_destination_mgr pub{}; // Must stay the first member: libjpeg hands back &pub as cinfo->dest.
	unsigned char * buffer = nullptr;
	size_t capacity = 0;
};

jpeg_memory_destination & jpeg_destination(j_compress_ptr cinfo) noexcept
{
	return *reinterpret_cast<jpeg_memory_destination *>(cinfo->dest);
}

void jpeg_destination_init(j_compress_ptr cinfo) noexcept
{
	jpeg_memory_destination & d = jpeg_destination(cinfo);
	constexpr size_t initial_capacity = 64 * 1024;
	d.buffer = static_cast<unsigned char *>(std::malloc(initial_capacity));
	if (!d.buffer)
		ERREXIT1(cinfo, JERR_OUT_OF_MEMORY, 0); // longjmps, never returns.
	d.capacity = initial_capacity;
	d.pub.next_output_byte = d.buffer;
	d.pub.free_in_buffer = d.capacity;
}

boolean jpeg_destination_grow(j_compress_ptr cinfo) noexcept
{
	jpeg_memory_destination & d = jpeg_destination(cinfo);
	auto * grown = static_cast<unsigned char *>(std::realloc(d.buffer, d.capacity * 2));
	if (!grown)
		ERREXIT1(cinfo, JERR_OUT_OF_MEMORY, 1); // longjmps; d.buffer stays valid and owned.
	d.buffer = grown;
	d.pub.next_output_byte = grown + d.capacity;
	d.pub.free_in_buffer = d.capacity;
	d.capacity *= 2;
	return TRUE;
}

void jpeg_destination_term(j_compress_ptr /*cinfo*/) noexcept {}

/// Compresses @p src into @p dest (see the setjmp note above read_jpeg_header). Returns false on libjpeg error.
bool compress_jpeg(jpeg_compress_struct & cinfo, jpeg_memory_destination & dest, const image_buffer & src, bool is_gray,
                   int quality, bool progressive, std::span<const std::vector<uint8_t>> icc_markers) noexcept
{
	if (setjmp(reinterpret_cast<jpeg_error_handler *>(cinfo.err)->env))
		return false;

	jpeg_create_compress(&cinfo);
	cinfo.dest = &dest.pub;
	cinfo.image_width = static_cast<JDIMENSION>(src.width());
	cinfo.image_height = static_cast<JDIMENSION>(src.height());
	cinfo.input_components = is_gray ? 1 : 4;
	cinfo.in_color_space = is_gray ? JCS_GRAYSCALE : JCS_EXT_RGBX;

	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, quality, TRUE);
	if (progressive)
		jpeg_simple_progression(&cinfo);

	jpeg_start_compress(&cinfo, TRUE);
	for (const std::vector<uint8_t> & marker : icc_markers)
	{
		jpeg_write_marker(&cinfo, JPEG_APP0 + 2, marker.data(), static_cast<unsigned int>(marker.size()));
	}
	while (cinfo.next_scanline < cinfo.image_height)
	{
		JSAMPROW row = const_cast<JSAMPROW>(src.const_scan_line(static_cast<int>(cinfo.next_scanline)));
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	return true;
}

std::vector<uint8_t> encode_jpeg_to_memory(const image_buffer & img, std::span<const uint8_t> icc_profile, int quality,
                                           bool progressive)
{
	const bool is_gray = (img.format() == pixel_format::gray8);
	const image_buffer src = is_gray ? img : img.convert_to_rgba8();

	// ICC_PROFILE APP2 chunks are built up front: C++ allocations must not happen inside the setjmp step.
	std::vector<std::vector<uint8_t>> icc_markers;
	constexpr char icc_sig[] = "ICC_PROFILE";
	constexpr size_t chunk_max = 65519;
	const size_t num_chunks = (icc_profile.size() + chunk_max - 1) / chunk_max;
	if (num_chunks <= 255)
	{
		for (size_t i = 0; i < num_chunks; ++i)
		{
			const size_t off = i * chunk_max;
			const size_t len = std::min(chunk_max, icc_profile.size() - off);
			std::vector<uint8_t> & marker = icc_markers.emplace_back(14 + len);
			std::memcpy(marker.data(), icc_sig, 12);
			marker[12] = static_cast<uint8_t>(i + 1);
			marker[13] = static_cast<uint8_t>(num_chunks);
			std::memcpy(marker.data() + 14, icc_profile.data() + off, len);
		}
	}

	jpeg_compress_struct cinfo{};
	jpeg_error_handler jerr{};
	cinfo.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = jpeg_error_exit;
	jpeg_memory_destination dest{};
	dest.pub.init_destination = jpeg_destination_init;
	dest.pub.empty_output_buffer = jpeg_destination_grow;
	dest.pub.term_destination = jpeg_destination_term;
	const auto cleanup = qScopeGuard(
	    [&cinfo, &dest]
	    {
		    jpeg_destroy_compress(&cinfo); // Safe if never created.
		    std::free(dest.buffer);
	    });

	if (!compress_jpeg(cinfo, dest, src, is_gray, std::clamp(quality, 1, 100), progressive, icc_markers))
		throw encode_error(std::string("libjpeg: ") + jerr.msg);
	return std::vector<uint8_t>(dest.buffer, dest.buffer + (dest.capacity - dest.pub.free_in_buffer));
}

class jpeg_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const image_metadata & metadata,
	                      const std::optional<image_region> & region, std::stop_token stop) const override
	{
		const orientation stored = metadata.exif().orientation.value_or(orientation::normal);
		const image_size fit = region ? stored_size(*region, stored) : image_size{};
		image_document doc = decode_jpeg_raw_bytes(bytes, fit, false, stop);
		doc.geometry.orientation = stored;

		if (auto extracted = extract_jpeg_gain_map_info(bytes, metadata.xmp_packet(), doc.ignored))
		{
			// A gain map without an orientation of its own is stored like the primary image.
			const std::optional<orientation> gm_orient =
			    read_metadata(extracted->jpeg_span, doc.ignored).exif().orientation;
			if (gm_orient && *gm_orient != orientation::normal && *gm_orient != stored)
			{
				doc.ignored.push_back("gain map stored in another orientation than the image");
			}
			else
			{
				try
				{
					image_document gm_doc =
					    decode_jpeg_raw_bytes(extracted->jpeg_span, fit, !extracted->params.is_multichannel, stop);
					doc.gain_map = gain_map_data{extracted->params, std::move(gm_doc.primary)};
				}
				catch (const jpeg_decode_error & e)
				{
					doc.ignored.push_back(std::format("gain map that cannot be decoded ({})", e.what()));
				}
			}
		}
		return doc;
	}

	void encode(const std::filesystem::path & dst_path, const image_document & doc, const export_settings & settings,
	            const prepared_metadata & meta) const override
	{
		const std::span<const uint8_t> icc = settings.strip_icc ? std::span<const uint8_t>{} : icc_bytes(doc.color);
		std::vector<uint8_t> primary_bytes =
		    encode_jpeg_to_memory(doc.primary, icc, settings.jpeg_quality, settings.jpeg_progressive);
		std::vector<uint8_t> gm_bytes;

		if (doc.gain_map)
		{
			gm_bytes = encode_jpeg_to_memory(doc.gain_map->image, {}, 95, false);

			const auto gm_img = Exiv2::ImageFactory::open(gm_bytes.data(), gm_bytes.size());
			gm_img->readMetadata();
			const gain_map_params & p = doc.gain_map->params;
			Exiv2::XmpData xmp;
			xmp["Xmp.hdrgm.Version"] = "1.0";
			xmp["Xmp.hdrgm.GainMapMin"] = format_number(p.gain_map_min[0]);
			xmp["Xmp.hdrgm.GainMapMax"] = format_number(p.gain_map_max[0]);
			xmp["Xmp.hdrgm.Gamma"] = format_number(p.gamma[0]);
			xmp["Xmp.hdrgm.OffsetSDR"] = format_number(p.offset_sdr[0]);
			xmp["Xmp.hdrgm.OffsetHDR"] = format_number(p.offset_hdr[0]);
			xmp["Xmp.hdrgm.HDRCapacityMin"] = format_number(p.hdr_capacity_min);
			xmp["Xmp.hdrgm.HDRCapacityMax"] = format_number(p.hdr_capacity_max);
			xmp["Xmp.hdrgm.BaseRenditionIsHDR"] = p.base_is_hdr ? "True" : "False";
			set_xmp(*gm_img, xmp);
			gm_img->writeMetadata();
			auto & io = gm_img->io();
			gm_bytes.resize(io.size());
			io.seek(0, Exiv2::BasicIo::beg);
			io.read(gm_bytes.data(), gm_bytes.size());

			auto iso = serialize_iso214961(doc.gain_map->params);
			if (!iso)
				throw encode_error(iso.error());
			inject_jpeg_app2_segment(gm_bytes, build_jpeg_iso_app2_payload(*iso));
		}

		if (meta.valid || !gm_bytes.empty())
		{
			const auto prim_img = Exiv2::ImageFactory::open(primary_bytes.data(), primary_bytes.size());
			prim_img->readMetadata();
			if (meta.valid && !meta.exif.empty())
				prim_img->setExifData(meta.exif);
			if (meta.valid && !meta.iptc.empty())
				prim_img->setIptcData(meta.iptc);
			Exiv2::XmpData xmp = meta.valid ? meta.xmp : Exiv2::XmpData{};
			if (!gm_bytes.empty())
			{
				xmp["Xmp.hdrgm.Version"] = "1.0";
				Exiv2::XmpTextValue directory;
				directory.setXmpArrayType(Exiv2::XmpValue::xaSeq);
				xmp.add(Exiv2::XmpKey("Xmp.Container.Directory"), &directory);
				xmp["Xmp.Container.Directory[1]/Container:Item/Item:Mime"] = "image/jpeg";
				xmp["Xmp.Container.Directory[1]/Container:Item/Item:Semantic"] = "Primary";
				xmp["Xmp.Container.Directory[2]/Container:Item/Item:Mime"] = "image/jpeg";
				xmp["Xmp.Container.Directory[2]/Container:Item/Item:Semantic"] = "GainMap";
				xmp["Xmp.Container.Directory[2]/Container:Item/Item:Length"] = format_number(gm_bytes.size());
			}
			if (!xmp.empty())
				set_xmp(*prim_img, xmp);
			prim_img->writeMetadata();
			auto & io = prim_img->io();
			primary_bytes.resize(io.size());
			io.seek(0, Exiv2::BasicIo::beg);
			io.read(primary_bytes.data(), primary_bytes.size());
		}

		if (!gm_bytes.empty())
		{
			inject_jpeg_ultra_hdr_app2(primary_bytes, gm_bytes.size());
			primary_bytes.insert(primary_bytes.end(), gm_bytes.begin(), gm_bytes.end());
		}

		write_whole_file(dst_path, primary_bytes);
	}
};

} // namespace

const format_codec & jpeg_codec()
{
	static const jpeg_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
