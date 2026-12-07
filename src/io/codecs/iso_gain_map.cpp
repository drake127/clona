#include "iso_gain_map.h"

#include <avif/avif.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>

namespace clona::io
{

using namespace core;

namespace
{

constexpr char iso_urn_prefix[] = "urn:iso:std:iso:ts:21496:-1";
constexpr size_t iso_urn_prefix_len = sizeof(iso_urn_prefix); // Includes null terminator (28 bytes).

void push_u16_be(std::vector<uint8_t> & out, uint16_t v)
{
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void push_u32_be(std::vector<uint8_t> & out, uint32_t v)
{
	out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void push_s32_be(std::vector<uint8_t> & out, int32_t v)
{
	push_u32_be(out, static_cast<uint32_t>(v));
}

bool push_signed_rat(std::vector<uint8_t> & out, float value)
{
	avifSignedFraction f{};
	if (!avifDoubleToSignedFraction(value, &f))
		return false;
	push_s32_be(out, f.n);
	push_u32_be(out, f.d);
	return true;
}

bool push_unsigned_rat(std::vector<uint8_t> & out, float value)
{
	avifUnsignedFraction f{};
	if (!avifDoubleToUnsignedFraction(value, &f))
		return false;
	push_u32_be(out, f.n);
	push_u32_be(out, f.d);
	return true;
}

struct byte_reader
{
	std::span<const uint8_t> data;
	size_t pos = 0;

	bool has(size_t n) const noexcept { return pos + n <= data.size(); }

	bool read_u8(uint8_t & v) noexcept
	{
		if (!has(1))
			return false;
		v = data[pos++];
		return true;
	}

	bool read_u16_be(uint16_t & v) noexcept
	{
		if (!has(2))
			return false;
		v = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
		pos += 2;
		return true;
	}

	bool read_u32_be(uint32_t & v) noexcept
	{
		if (!has(4))
			return false;
		v = (static_cast<uint32_t>(data[pos]) << 24) | (static_cast<uint32_t>(data[pos + 1]) << 16) |
		    (static_cast<uint32_t>(data[pos + 2]) << 8) | static_cast<uint32_t>(data[pos + 3]);
		pos += 4;
		return true;
	}

	bool read_s32_be(int32_t & v) noexcept
	{
		uint32_t u = 0;
		if (!read_u32_be(u))
			return false;
		v = static_cast<int32_t>(u);
		return true;
	}

	bool read_signed_rat(float & out) noexcept
	{
		int32_t n = 0;
		uint32_t d = 0;
		if (!read_s32_be(n) || !read_u32_be(d) || d == 0)
			return false;
		out = static_cast<float>(static_cast<double>(n) / static_cast<double>(d));
		return true;
	}

	bool read_unsigned_rat(float & out) noexcept
	{
		uint32_t n = 0;
		uint32_t d = 0;
		if (!read_u32_be(n) || !read_u32_be(d) || d == 0)
			return false;
		out = static_cast<float>(static_cast<double>(n) / static_cast<double>(d));
		return true;
	}
};

uint16_t read_u16_endian(const uint8_t * p, bool big_endian) noexcept
{
	return big_endian ? static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1])
	                  : static_cast<uint16_t>((static_cast<uint16_t>(p[1]) << 8) | p[0]);
}

uint32_t read_u32_endian(const uint8_t * p, bool big_endian) noexcept
{
	return big_endian ? ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
	                     (static_cast<uint32_t>(p[2]) << 8) | p[3])
	                  : ((static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[2]) << 16) |
	                     (static_cast<uint32_t>(p[1]) << 8) | p[0]);
}

/// Finds the byte offset right after SOI and any leading APP0/APP1 markers where new APP2 segments belong.
size_t find_app2_insert_pos(std::span<const uint8_t> jpeg)
{
	if (jpeg.size() < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8)
		return 0;
	size_t pos = 2;
	while (pos + 4 <= jpeg.size() && jpeg[pos] == 0xFF)
	{
		const uint8_t marker = jpeg[pos + 1];
		if (marker == 0xDA || marker == 0xD9)
			break;                            // SOS / EOI
		if (marker == 0xE0 || marker == 0xE1) // Keep APP0 (JFIF) and APP1 (EXIF/XMP) ahead of APP2.
		{
			const uint16_t seg_len = static_cast<uint16_t>((static_cast<uint16_t>(jpeg[pos + 2]) << 8) | jpeg[pos + 3]);
			if (seg_len < 2 || pos + 2 + seg_len > jpeg.size())
				break;
			pos += 2 + seg_len;
			continue;
		}
		break;
	}
	return pos;
}

/// Builds the 86-byte MPF APP2 payload ("MPF\0" + big-endian TIFF IFD with 2 MPEntries).
std::vector<uint8_t> build_mpf_payload(uint32_t primary_total_size, uint32_t gain_map_size,
                                       uint32_t gain_map_offset_from_tiff)
{
	std::vector<uint8_t> p;
	p.reserve(86);
	// Signature "MPF\0"
	p.push_back('M');
	p.push_back('P');
	p.push_back('F');
	p.push_back(0x00);

	// Big-endian TIFF header ("MM", 0x002A, offset to IFD0 = 8)
	p.push_back('M');
	p.push_back('M');
	push_u16_be(p, 0x002A);
	push_u32_be(p, 8);

	// IFD0: 3 entries
	// Size of IFD0: 2 (count) + 3 * 12 (entries) + 4 (next IFD = 0) = 42 bytes
	// MPEntry value data starts at TIFF offset 8 + 42 = 50
	push_u16_be(p, 3);

	// Entry 1: MPFVersion (0xB000), UNDEFINED (7), count 4, value "0100"
	push_u16_be(p, 0xB000);
	push_u16_be(p, 7);
	push_u32_be(p, 4);
	p.push_back('0');
	p.push_back('1');
	p.push_back('0');
	p.push_back('0');

	// Entry 2: NumberOfImages (0xB001), LONG (4), count 1, value 2
	push_u16_be(p, 0xB001);
	push_u16_be(p, 4);
	push_u32_be(p, 1);
	push_u32_be(p, 2);

	// Entry 3: MPEntry (0xB002), UNDEFINED (7), count 32 (2 * 16), offset 50
	push_u16_be(p, 0xB002);
	push_u16_be(p, 7);
	push_u32_be(p, 32);
	push_u32_be(p, 50);

	// Next IFD offset = 0
	push_u32_be(p, 0);

	// MPEntry #0: Primary image (Baseline MP Primary Image: 0x030000), size = primary_total_size, offset = 0
	push_u32_be(p, 0x030000u);
	push_u32_be(p, primary_total_size);
	push_u32_be(p, 0u);
	push_u16_be(p, 0);
	push_u16_be(p, 0);

	// MPEntry #1: Secondary Gain Map image (Undefined type: 0x000000), size = gain_map_size, offset from MPF TIFF start
	push_u32_be(p, 0x000000u);
	push_u32_be(p, gain_map_size);
	push_u32_be(p, gain_map_offset_from_tiff);
	push_u16_be(p, 0);
	push_u16_be(p, 0);

	return p;
}

} // namespace

std::expected<std::vector<uint8_t>, std::string> serialize_iso214961(const gain_map_params & p)
{
	std::vector<uint8_t> out;
	out.reserve(p.is_multichannel ? 141 : 61);

	push_u16_be(out, 0); // minimum_version
	push_u16_be(out, 0); // writer_version

	uint8_t flags = 0;
	if (p.is_multichannel)
		flags |= 0x80u;
	if (p.use_base_color_space)
		flags |= 0x40u;
	out.push_back(flags);

	const char * invalid = nullptr;
	const auto push_signed = [&](float v, const char * name)
	{
		if (!push_signed_rat(out, v) && !invalid)
			invalid = name;
	};
	const auto push_unsigned = [&](float v, const char * name)
	{
		if (!push_unsigned_rat(out, v) && !invalid)
			invalid = name;
	};

	push_unsigned(p.hdr_capacity_min, "base_hdr_headroom");
	push_unsigned(p.hdr_capacity_max, "alternate_hdr_headroom");

	const int count = p.is_multichannel ? 3 : 1;
	for (int c = 0; c < count; ++c)
	{
		push_signed(p.gain_map_min[c], "gain_map_min");
		push_signed(p.gain_map_max[c], "gain_map_max");
		push_unsigned(std::max(p.gamma[c], 0.01f), "gain_map_gamma");
		push_signed(p.offset_sdr[c], "base_offset");
		push_signed(p.offset_hdr[c], "alternate_offset");
	}
	if (invalid)
		return std::unexpected(std::format("Gain map {} cannot be stored as an ISO 21496-1 fraction.", invalid));
	return out;
}

namespace
{

/// The minimal 4-byte ISO/IEC 21496-1 version header required in the primary JPEG's APP2 segment.
std::vector<uint8_t> serialize_iso214961_version_only()
{
	std::vector<uint8_t> out;
	out.reserve(4);
	push_u16_be(out, 0); // minimum_version
	push_u16_be(out, 0); // writer_version
	return out;
}

} // namespace

std::optional<gain_map_params> parse_iso214961(std::span<const uint8_t> data)
{
	byte_reader r{data, 0};
	uint16_t min_ver = 0;
	uint16_t writer_ver = 0;
	if (!r.read_u16_be(min_ver) || !r.read_u16_be(writer_ver))
		return std::nullopt;
	if (min_ver != 0)
		return std::nullopt;

	// Version-only header (4 bytes, found in primary JPEG APP2) has no gain map parameters.
	if (!r.has(1))
		return std::nullopt;

	uint8_t flags = 0;
	if (!r.read_u8(flags))
		return std::nullopt;

	gain_map_params p;
	p.is_multichannel = (flags & 0x80u) != 0;
	p.use_base_color_space = (flags & 0x40u) != 0;

	if (!r.read_unsigned_rat(p.hdr_capacity_min) || !r.read_unsigned_rat(p.hdr_capacity_max))
	{
		return std::nullopt;
	}
	p.base_is_hdr = (p.hdr_capacity_min > p.hdr_capacity_max);

	const int count = p.is_multichannel ? 3 : 1;
	for (int c = 0; c < count; ++c)
	{
		if (!r.read_signed_rat(p.gain_map_min[c]) || !r.read_signed_rat(p.gain_map_max[c]) ||
		    !r.read_unsigned_rat(p.gamma[c]) || !r.read_signed_rat(p.offset_sdr[c]) ||
		    !r.read_signed_rat(p.offset_hdr[c]))
		{
			return std::nullopt;
		}
		p.gamma[c] = std::max(p.gamma[c], 0.01f);
	}
	if (!p.is_multichannel)
	{
		for (int c = 1; c < 3; ++c)
		{
			p.gain_map_min[c] = p.gain_map_min[0];
			p.gain_map_max[c] = p.gain_map_max[0];
			p.gamma[c] = p.gamma[0];
			p.offset_sdr[c] = p.offset_sdr[0];
			p.offset_hdr[c] = p.offset_hdr[0];
		}
	}

	const float max_gain = std::max({p.gain_map_max[0], p.gain_map_max[1], p.gain_map_max[2]});
	if (max_gain <= 0.001f && p.hdr_capacity_max <= 0.001f)
		return std::nullopt;
	return p;
}

std::vector<uint8_t> build_jpeg_iso_app2_payload(std::span<const uint8_t> iso_blob)
{
	std::vector<uint8_t> out;
	out.reserve(iso_urn_prefix_len + iso_blob.size());
	out.insert(out.end(), reinterpret_cast<const uint8_t *>(iso_urn_prefix),
	           reinterpret_cast<const uint8_t *>(iso_urn_prefix) + iso_urn_prefix_len);
	out.insert(out.end(), iso_blob.begin(), iso_blob.end());
	return out;
}

std::optional<gain_map_params> parse_jpeg_iso_app2(std::span<const uint8_t> jpeg_bytes)
{
	if (jpeg_bytes.size() < 4 || jpeg_bytes[0] != 0xFF || jpeg_bytes[1] != 0xD8)
		return std::nullopt;
	size_t pos = 2;
	while (pos + 4 <= jpeg_bytes.size())
	{
		if (jpeg_bytes[pos] != 0xFF)
			break;
		while (pos < jpeg_bytes.size() && jpeg_bytes[pos] == 0xFF)
			++pos;
		if (pos >= jpeg_bytes.size())
			break;
		const uint8_t marker = jpeg_bytes[pos++];
		if (marker == 0xDA || marker == 0xD9)
			break; // SOS / EOI
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
			continue;
		if (pos + 2 > jpeg_bytes.size())
			break;

		const uint16_t seg_len =
		    static_cast<uint16_t>((static_cast<uint16_t>(jpeg_bytes[pos]) << 8) | jpeg_bytes[pos + 1]);
		if (seg_len < 2 || pos + seg_len > jpeg_bytes.size())
			break;

		if (marker == 0xE2 && static_cast<size_t>(seg_len - 2) > iso_urn_prefix_len)
		{
			const auto payload = jpeg_bytes.subspan(pos + 2, seg_len - 2);
			if (std::memcmp(payload.data(), iso_urn_prefix, iso_urn_prefix_len) == 0)
			{
				if (auto parsed = parse_iso214961(payload.subspan(iso_urn_prefix_len)))
				{
					return parsed;
				}
			}
		}
		pos += seg_len;
	}
	return std::nullopt;
}

std::optional<std::span<const uint8_t>> parse_jpeg_mpf_secondary(std::span<const uint8_t> jpeg_bytes)
{
	if (jpeg_bytes.size() < 4 || jpeg_bytes[0] != 0xFF || jpeg_bytes[1] != 0xD8)
		return std::nullopt;
	size_t pos = 2;
	while (pos + 4 <= jpeg_bytes.size())
	{
		if (jpeg_bytes[pos] != 0xFF)
			break;
		while (pos < jpeg_bytes.size() && jpeg_bytes[pos] == 0xFF)
			++pos;
		if (pos >= jpeg_bytes.size())
			break;
		const uint8_t marker = jpeg_bytes[pos++];
		if (marker == 0xDA || marker == 0xD9)
			break;
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
			continue;
		if (pos + 2 > jpeg_bytes.size())
			break;

		const uint16_t seg_len =
		    static_cast<uint16_t>((static_cast<uint16_t>(jpeg_bytes[pos]) << 8) | jpeg_bytes[pos + 1]);
		if (seg_len < 2 || pos + seg_len > jpeg_bytes.size())
			break;

		if (marker == 0xE2 && seg_len >= 2 + 12)
		{
			const size_t payload_start = pos + 2;
			const auto payload = jpeg_bytes.subspan(payload_start, seg_len - 2);
			if (payload.size() >= 12 && payload[0] == 'M' && payload[1] == 'P' && payload[2] == 'F' && payload[3] == 0)
			{
				const size_t tiff_base = payload_start + 4;
				const auto tiff = payload.subspan(4);
				if (tiff.size() < 8)
					break;
				const bool big_endian = (tiff[0] == 'M' && tiff[1] == 'M');
				const bool little_endian = (tiff[0] == 'I' && tiff[1] == 'I');
				if (!big_endian && !little_endian)
					break;
				if (read_u16_endian(tiff.data() + 2, big_endian) != 0x002A)
					break;

				const uint32_t ifd_offset = read_u32_endian(tiff.data() + 4, big_endian);
				if (ifd_offset > tiff.size() - 2)
					break;
				const uint16_t num_entries = read_u16_endian(tiff.data() + ifd_offset, big_endian);

				uint32_t num_images = 0;
				uint32_t mp_entry_offset = 0;
				uint32_t mp_entry_count = 0;

				for (uint16_t i = 0; i < num_entries; ++i)
				{
					const size_t e_pos = ifd_offset + 2 + static_cast<size_t>(i) * 12;
					if (e_pos + 12 > tiff.size())
						break;
					const uint16_t tag = read_u16_endian(tiff.data() + e_pos, big_endian);
					const uint32_t cnt = read_u32_endian(tiff.data() + e_pos + 4, big_endian);
					const uint32_t val = read_u32_endian(tiff.data() + e_pos + 8, big_endian);
					if (tag == 0xB001)
						num_images = val;
					if (tag == 0xB002)
					{
						mp_entry_count = cnt;
						mp_entry_offset = val;
					}
				}

				if (num_images >= 2 && mp_entry_count >= 32 && mp_entry_offset <= tiff.size())
				{
					// Scan secondary MP entries (index 1..num_images-1) for a valid JPEG payload.
					const size_t entries_in_segment = (tiff.size() - mp_entry_offset) / 16;
					const size_t max_entries = std::min({static_cast<size_t>(num_images),
					                                     static_cast<size_t>(mp_entry_count / 16), entries_in_segment});
					for (size_t idx = 1; idx < max_entries; ++idx)
					{
						const size_t mp_pos = mp_entry_offset + idx * 16;
						const uint32_t img_size = read_u32_endian(tiff.data() + mp_pos + 4, big_endian);
						const uint32_t img_off = read_u32_endian(tiff.data() + mp_pos + 8, big_endian);
						if (img_size < 64 || img_off == 0 || img_off > jpeg_bytes.size() - tiff_base)
							continue;
						const size_t abs_off = tiff_base + img_off;
						if (img_size <= jpeg_bytes.size() - abs_off && jpeg_bytes[abs_off] == 0xFF &&
						    jpeg_bytes[abs_off + 1] == 0xD8)
						{
							return jpeg_bytes.subspan(abs_off, img_size);
						}
					}
				}
			}
		}
		pos += seg_len;
	}
	return std::nullopt;
}

void inject_jpeg_app2_segment(std::vector<uint8_t> & jpeg_bytes, std::span<const uint8_t> payload)
{
	if (payload.size() + 2 > 0xFFFF)
		return;
	const size_t insert_pos = find_app2_insert_pos(jpeg_bytes);
	if (insert_pos == 0)
		return;

	std::vector<uint8_t> seg;
	seg.reserve(4 + payload.size());
	seg.push_back(0xFF);
	seg.push_back(0xE2);
	push_u16_be(seg, static_cast<uint16_t>(payload.size() + 2));
	seg.insert(seg.end(), payload.begin(), payload.end());

	jpeg_bytes.insert(jpeg_bytes.begin() + static_cast<std::ptrdiff_t>(insert_pos), seg.begin(), seg.end());
}

void inject_jpeg_ultra_hdr_app2(std::vector<uint8_t> & primary_jpeg, size_t gain_map_size)
{
	if (primary_jpeg.size() < 4 || gain_map_size == 0)
		return;

	// 1. Insert ISO/IEC 21496-1 version-only APP2 segment first.
	const auto iso_ver_payload = build_jpeg_iso_app2_payload(serialize_iso214961_version_only());
	inject_jpeg_app2_segment(primary_jpeg, iso_ver_payload);

	// 2. Insert MPF APP2 segment pointing to the secondary Gain Map JPEG appended right after primary EOI.
	const size_t mpf_insert_pos = find_app2_insert_pos(primary_jpeg);
	if (mpf_insert_pos == 0)
		return;

	// MPF payload is always 86 bytes -> total APP2 segment size is 4 + 86 = 90 bytes.
	constexpr size_t mpf_payload_len = 86;
	constexpr size_t mpf_segment_len = 4 + mpf_payload_len;
	const uint32_t final_primary_size = static_cast<uint32_t>(primary_jpeg.size() + mpf_segment_len);
	// MPF TIFF header starts 8 bytes into the MPF APP2 segment (2 marker + 2 length + 4 "MPF\0").
	const uint32_t tiff_base_pos = static_cast<uint32_t>(mpf_insert_pos + 8);
	const uint32_t gain_map_offset_from_tiff = final_primary_size - tiff_base_pos;

	const auto mpf_payload =
	    build_mpf_payload(final_primary_size, static_cast<uint32_t>(gain_map_size), gain_map_offset_from_tiff);

	std::vector<uint8_t> seg;
	seg.reserve(4 + mpf_payload.size());
	seg.push_back(0xFF);
	seg.push_back(0xE2);
	push_u16_be(seg, static_cast<uint16_t>(mpf_payload.size() + 2));
	seg.insert(seg.end(), mpf_payload.begin(), mpf_payload.end());

	primary_jpeg.insert(primary_jpeg.begin() + static_cast<std::ptrdiff_t>(mpf_insert_pos), seg.begin(), seg.end());
}

std::vector<uint8_t> serialize_jhgm_box(std::span<const uint8_t> iso_metadata,
                                        std::span<const uint8_t> gain_map_codestream)
{
	if (iso_metadata.size() > 0xFFFFu)
		return {};
	if (gain_map_codestream.size() > std::numeric_limits<size_t>::max() - 8u - iso_metadata.size())
		return {};

	const std::array<uint8_t, 3> header{
	    0, // jhgm_version = 0
	    static_cast<uint8_t>((iso_metadata.size() >> 8) & 0xFF),
	    static_cast<uint8_t>(iso_metadata.size() & 0xFF),
	};
	constexpr std::array<uint8_t, 5> color_encoding{}; // color_encoding_size = 0, alt_icc_size = 0

	std::vector<uint8_t> out;
	out.reserve(header.size() + iso_metadata.size() + color_encoding.size() + gain_map_codestream.size());
	out.insert(out.end(), header.begin(), header.end());
	out.insert(out.end(), iso_metadata.begin(), iso_metadata.end());
	out.insert(out.end(), color_encoding.begin(), color_encoding.end());
	out.insert(out.end(), gain_map_codestream.begin(), gain_map_codestream.end());
	return out;
}

std::optional<parsed_jhgm_box> parse_jhgm_box(std::span<const uint8_t> box_bytes)
{
	// Layout (libjxl lib/extras/gain_map.cc): u8 jhgm_version, u16 BE metadata size, ISO 21496-1 metadata,
	// u8 color_encoding_size, bit-packed JxlColorEncoding, u32 BE alt_icc_size, compressed alt ICC,
	// naked JXL gain map codestream (rest of the box). Sizes are untrusted: compare as `n > size - pos`.
	if (box_bytes.size() < 3 || box_bytes[0] != 0)
		return std::nullopt; // jhgm_version must be 0
	size_t pos = 1;

	const uint16_t meta_size = static_cast<uint16_t>((static_cast<uint16_t>(box_bytes[1]) << 8) | box_bytes[2]);
	pos += 2;
	if (meta_size > box_bytes.size() - pos)
		return std::nullopt;
	const auto iso_meta = box_bytes.subspan(pos, meta_size);
	pos += meta_size;

	if (pos >= box_bytes.size())
		return std::nullopt;
	const size_t color_encoding_size = box_bytes[pos++];
	if (color_encoding_size > box_bytes.size() - pos)
		return std::nullopt;
	pos += color_encoding_size;

	if (box_bytes.size() - pos < 4)
		return std::nullopt;
	const uint32_t alt_icc_size = read_u32_endian(box_bytes.data() + pos, true);
	pos += 4;
	if (alt_icc_size > box_bytes.size() - pos)
		return std::nullopt;
	pos += alt_icc_size;

	if (box_bytes.size() - pos < 2)
		return std::nullopt; // Gain map codestream (at least its signature).
	return parsed_jhgm_box{iso_meta, box_bytes.subspan(pos)};
}

} // namespace clona::io
