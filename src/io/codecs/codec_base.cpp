#include "codec_base.h"

#include <cerrno>
#include <cstring>
#include <format>
#include <fstream>
#include <optional>

namespace clona::io::codecs
{

using namespace core;

namespace
{

// Exiv2 initializes the XMP Toolkit lazily and unsynchronized on first use, which would happen concurrently
// from decode workers, and frees the namespaces it registers for unknown XMP schemas only in terminate().
// Initialize it during static initialization, before any thread exists, and terminate it after main().
// Exiv2 knows the prefixes of Ultra HDR only once a file has declared them; until then, keys with them throw.
struct xmp_parser_session
{
	xmp_parser_session()
	{
		Exiv2::XmpParser::initialize();
		Exiv2::XmpProperties::registerNs("http://ns.adobe.com/hdr-gain-map/1.0/", "hdrgm");
		Exiv2::XmpProperties::registerNs("http://ns.google.com/photos/1.0/container/", "Container");
		Exiv2::XmpProperties::registerNs("http://ns.google.com/photos/1.0/container/item/", "Item");
	}
	~xmp_parser_session() { Exiv2::XmpParser::terminate(); }
	xmp_parser_session(const xmp_parser_session &) = delete;
	xmp_parser_session & operator=(const xmp_parser_session &) = delete;
};

const xmp_parser_session xmp_parser;

/// The error of the last failed stream operation; streams do not always set errno, so callers clear it first.
std::error_code last_error() noexcept
{
	return errno != 0 ? std::error_code(errno, std::generic_category()) : std::make_error_code(std::errc::io_error);
}

std::optional<float> read_xmp_float(const Exiv2::XmpData & xmp, const char * key)
{
	if (auto it = xmp.findKey(Exiv2::XmpKey(key)); it != xmp.end())
		return parse_number<float>(it->toString());
	return std::nullopt;
}

/// The packet of @p xmp. Exiv2 itself only logs a packet it cannot encode and writes the file without it.
std::string encode_xmp_packet(const Exiv2::XmpData & xmp)
{
	std::string packet;
	if (Exiv2::XmpParser::encode(packet, xmp) != 0)
		throw encode_error("Exiv2 cannot encode the XMP metadata.");
	return packet;
}

// ITU-T H.273 code points (tables 2 and 3) that Clona does not apply, by name; empty for those it applies.
// Unspecified (2) is taken as sRGB.
/// The primaries of CICP code point @p code, if Clona can display them (2, unspecified, is not one).
std::optional<color_primaries> cicp_primaries(int code)
{
	switch (code)
	{
	case 1:
	case 4:
	case 5:
	case 6:
	case 9:
	case 11:
	case 12:
	case 22:
		return static_cast<color_primaries>(code);
	case 7: // SMPTE 240M, the same primaries as SMPTE 170M.
		return color_primaries::bt601_525;
	default:
		return std::nullopt;
	}
}

/// The transfer function of CICP code point @p code, if Clona can display it (2, unspecified, is not one).
std::optional<transfer_function> cicp_transfer(int code)
{
	switch (code)
	{
	case 1:
	case 6:  // BT.601, the same curve as BT.709.
	case 14: // BT.2020 10-bit, the same curve as BT.709.
	case 15: // BT.2020 12-bit, the same curve as BT.709.
		return transfer_function::bt709;
	case 4:
	case 5:
	case 8:
	case 13:
	case 16:
	case 18:
		return static_cast<transfer_function>(code);
	default:
		return std::nullopt;
	}
}

} // namespace

std::vector<uint8_t> prepared_metadata::encode_exif_blob() const
{
	if (exif.empty())
		return {};
	Exiv2::Blob blob;
	Exiv2::ExifData copy = exif;
	Exiv2::ExifParser::encode(blob, Exiv2::littleEndian, copy);
	return blob;
}

std::vector<uint8_t> prepared_metadata::encode_xmp_blob() const
{
	if (xmp.empty())
		return {};
	const std::string packet = encode_xmp_packet(xmp);
	return std::vector<uint8_t>(packet.begin(), packet.end());
}

std::vector<uint8_t> format_codec::read_whole_file(const std::filesystem::path & path)
{
	std::error_code ec;
	const std::uintmax_t sz = std::filesystem::file_size(path, ec);
	if (ec)
		throw file_error("Cannot read", path, ec);
	errno = 0;
	std::ifstream f(path, std::ios::binary);
	if (!f)
		throw file_error("Cannot open", path, last_error());
	if (sz == 0)
		throw decode_error("The file is empty.");
	std::vector<uint8_t> buf(static_cast<size_t>(sz));
	if (!f.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(sz)))
		throw file_error("Cannot read", path, last_error());
	return buf;
}

void format_codec::write_whole_file(const std::filesystem::path & path, std::span<const uint8_t> data)
{
	errno = 0;
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	if (!f)
		throw file_error("Cannot create", path, last_error());
	f.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
	f.close();
	if (!f)
		throw file_error("Cannot write", path, last_error());
}

image_size format_codec::stored_size(const image_region & region, orientation orientation) noexcept
{
	const bool swaps_axes = static_cast<int>(orientation) >= static_cast<int>(orientation::transpose);
	return swaps_axes ? image_size{region.pixels.height, region.pixels.width} : region.pixels;
}

std::vector<uint8_t> format_codec::strip_alpha_to_rgb8(const image_buffer & rgba8)
{
	std::vector<uint8_t> out(static_cast<size_t>(rgba8.width()) * static_cast<size_t>(rgba8.height()) * 3);
	for (int y = 0; y < rgba8.height(); ++y)
	{
		const uint8_t * s = rgba8.const_scan_line(y);
		uint8_t * d = out.data() + static_cast<size_t>(y) * rgba8.width() * 3;
		for (int x = 0; x < rgba8.width(); ++x)
		{
			d[x * 3 + 0] = s[x * 4 + 0];
			d[x * 3 + 1] = s[x * 4 + 1];
			d[x * 3 + 2] = s[x * 4 + 2];
		}
	}
	return out;
}

std::vector<uint8_t> format_codec::strip_alpha_to_rgb16(const image_buffer & rgba16)
{
	std::vector<uint8_t> out(static_cast<size_t>(rgba16.width()) * static_cast<size_t>(rgba16.height()) * 6);
	for (int y = 0; y < rgba16.height(); ++y)
	{
		const auto * s = reinterpret_cast<const uint16_t *>(rgba16.const_scan_line(y));
		auto * d = reinterpret_cast<uint16_t *>(out.data() + static_cast<size_t>(y) * rgba16.width() * 6);
		for (int x = 0; x < rgba16.width(); ++x)
		{
			d[x * 3 + 0] = s[x * 4 + 0];
			d[x * 3 + 1] = s[x * 4 + 1];
			d[x * 3 + 2] = s[x * 4 + 2];
		}
	}
	return out;
}

void format_codec::record_unknown_hdr_peak(image_document & doc)
{
	const auto * color = std::get_if<parametric_color>(&doc.color);
	if (!color || color->hdr.mastering_max_nits > 0.0f || color->hdr.max_cll_nits > 0.0f)
		return;
	if (color->transfer == transfer_function::pq)
	{
		doc.guesses.push_back("peak luminance of the PQ image (tone-mapped as 10000 nits)");
	}
	else if (color->transfer == transfer_function::linear && doc.primary.is_float())
	{
		doc.guesses.push_back("peak luminance of the linear image (values above SDR white are clipped to the display)");
	}
}

parametric_color format_codec::color_from_cicp(int primaries, int transfer, std::vector<std::string> & ignored)
{
	constexpr int unspecified = 2;
	parametric_color color;
	if (const std::optional<color_primaries> known = cicp_primaries(primaries))
		color.primaries = *known;
	else if (primaries != unspecified)
		ignored.push_back(std::format("color primaries {} (shown as sRGB)", primaries));
	if (const std::optional<transfer_function> known = cicp_transfer(transfer))
		color.transfer = *known;
	else if (transfer != unspecified)
		ignored.push_back(std::format("transfer function {} (shown as sRGB)", transfer));
	return color;
}

image_metadata format_codec::read_metadata(std::span<const uint8_t> bytes, std::vector<std::string> & ignored)
{
	try
	{
		const auto image = Exiv2::ImageFactory::open(bytes.data(), bytes.size());
		image->readMetadata();
		std::vector<uint8_t> exif;
		if (!image->exifData().empty())
		{
			Exiv2::ExifData copy = image->exifData();
			Exiv2::ExifParser::encode(exif, Exiv2::littleEndian, copy);
		}
		std::vector<uint8_t> iptc;
		if (!image->iptcData().empty())
		{
			const Exiv2::DataBuf buf = Exiv2::IptcParser::encode(image->iptcData());
			iptc.assign(buf.c_data(), buf.c_data() + buf.size());
		}
		// Exiv2 only logs a packet it cannot parse and keeps it; an export cannot copy it.
		Exiv2::XmpData xmp;
		if (!image->xmpPacket().empty() && Exiv2::XmpParser::decode(xmp, image->xmpPacket()) != 0)
			ignored.push_back("XMP metadata that cannot be parsed");
		return image_metadata(std::move(exif), image->xmpPacket(), std::move(iptc));
	}
	catch (const Exiv2::Error & e)
	{
		ignored.push_back(std::format("metadata that Exiv2 cannot read ({})", e.what()));
	}
	catch (const metadata_error & e)
	{
		ignored.push_back(std::format("metadata that cannot be parsed ({})", e.what()));
	}
	return {};
}

prepared_metadata format_codec::prepare_metadata(const image_metadata & source, bool strip, int out_w, int out_h,
                                                 orientation orientation, bool strip_g_container)
{
	prepared_metadata out;
	const auto write_orientation = [&]
	{
		if (orientation == orientation::normal && out.exif.empty())
			return;
		out.exif["Exif.Image.Orientation"] = static_cast<uint16_t>(orientation);
		out.valid = true;
	};
	if (strip || source.empty())
	{
		write_orientation();
		return out;
	}
	const std::span<const uint8_t> exif = source.exif_bytes();
	if (!exif.empty() && Exiv2::ExifParser::decode(out.exif, exif.data(), exif.size()) == Exiv2::invalidByteOrder)
		throw encode_error("Exiv2 cannot parse the EXIF metadata to copy.");
	const std::span<const uint8_t> iptc = source.iptc_bytes();
	if (!iptc.empty() && Exiv2::IptcParser::decode(out.iptc, iptc.data(), iptc.size()) != 0)
		throw encode_error("Exiv2 cannot parse the IPTC metadata to copy.");
	if (!source.xmp_packet().empty() && Exiv2::XmpParser::decode(out.xmp, std::string(source.xmp_packet())) != 0)
		throw encode_error("Exiv2 cannot parse the XMP metadata to copy.");
	out.valid = true;

	if (!out.exif.empty())
	{
		out.exif["Exif.Photo.PixelXDimension"] = static_cast<uint32_t>(out_w);
		out.exif["Exif.Photo.PixelYDimension"] = static_cast<uint32_t>(out_h);
		if (auto it = out.exif.findKey(Exiv2::ExifKey("Exif.Image.ImageWidth")); it != out.exif.end())
		{
			out.exif["Exif.Image.ImageWidth"] = static_cast<uint32_t>(out_w);
		}
		if (auto it = out.exif.findKey(Exiv2::ExifKey("Exif.Image.ImageLength")); it != out.exif.end())
		{
			out.exif["Exif.Image.ImageLength"] = static_cast<uint32_t>(out_h);
		}
	}
	if (strip_g_container && !out.xmp.empty())
	{
		for (auto it = out.xmp.begin(); it != out.xmp.end();)
		{
			const std::string k = it->key();
			if (k.find("Xmp.Container.") == 0 || k.find("Xmp.GContainer.") == 0 || k.find("Xmp.hdrgm.") == 0)
			{
				it = out.xmp.erase(it);
			}
			else
			{
				++it;
			}
		}
	}
	write_orientation();
	return out;
}

void format_codec::write_exiv2_metadata_to_file(const std::filesystem::path & path, const prepared_metadata & meta)
{
	if (!meta.valid)
		return;
	auto img = Exiv2::ImageFactory::open(path.string());
	img->readMetadata();
	if (!meta.exif.empty())
		img->setExifData(meta.exif);
	if (!meta.iptc.empty())
		img->setIptcData(meta.iptc);
	if (!meta.xmp.empty())
		set_xmp(*img, meta.xmp);
	img->writeMetadata();
}

void format_codec::set_xmp(Exiv2::Image & image, const Exiv2::XmpData & xmp)
{
	image.setXmpPacket(encode_xmp_packet(xmp));
	image.writeXmpFromPacket(true);
}

std::optional<gain_map_params> format_codec::parse_hdrgm_xmp(const Exiv2::XmpData & xmp)
{
	auto max_gain = read_xmp_float(xmp, "Xmp.hdrgm.GainMapMax");
	if (!max_gain || *max_gain <= 0.001f)
		return std::nullopt;

	gain_map_params p;
	const float mn = read_xmp_float(xmp, "Xmp.hdrgm.GainMapMin").value_or(0.0f);
	const float mx = *max_gain;
	const float gm = std::max(read_xmp_float(xmp, "Xmp.hdrgm.Gamma").value_or(1.0f), 0.01f);
	const float o_sdr = read_xmp_float(xmp, "Xmp.hdrgm.OffsetSDR").value_or(1.0f / 64.0f);
	const float o_hdr = read_xmp_float(xmp, "Xmp.hdrgm.OffsetHDR").value_or(1.0f / 64.0f);
	p.gain_map_min = {mn, mn, mn};
	p.gain_map_max = {mx, mx, mx};
	p.gamma = {gm, gm, gm};
	p.offset_sdr = {o_sdr, o_sdr, o_sdr};
	p.offset_hdr = {o_hdr, o_hdr, o_hdr};
	p.hdr_capacity_min = read_xmp_float(xmp, "Xmp.hdrgm.HDRCapacityMin").value_or(0.0f);
	p.hdr_capacity_max = read_xmp_float(xmp, "Xmp.hdrgm.HDRCapacityMax").value_or(mx);
	p.use_base_color_space = true;
	p.is_multichannel = false;
	if (auto it = xmp.findKey(Exiv2::XmpKey("Xmp.hdrgm.BaseRenditionIsHDR")); it != xmp.end())
	{
		const std::string v = it->toString();
		p.base_is_hdr = (v == "True" || v == "true" || v == "1");
	}
	return p;
}

int64_t format_codec::find_gain_map_length_from_xmp(const Exiv2::XmpData & xmp)
{
	for (int i = 1; i <= 8; ++i)
	{
		const std::string base = "Xmp.Container.Directory[" + format_number(i) + "]/Container:Item/";
		auto sem_it = xmp.findKey(Exiv2::XmpKey(base + "Item:Semantic"));
		if (sem_it == xmp.end() || sem_it->toString() != "GainMap")
			continue;
		auto len_it = xmp.findKey(Exiv2::XmpKey(base + "Item:Length"));
		if (len_it == xmp.end())
			continue;
		if (auto len = parse_number<int64_t>(len_it->toString()))
			return *len;
	}
	return 0;
}

} // namespace clona::io::codecs
