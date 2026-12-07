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

constexpr char kIsoUrnPrefix[] = "urn:iso:std:iso:ts:21496:-1";
constexpr size_t kIsoUrnPrefixLen = sizeof(kIsoUrnPrefix); // Includes null terminator (28 bytes).

void pushU16BE(std::vector<uint8_t> & out, uint16_t v)
{
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void pushU32BE(std::vector<uint8_t> & out, uint32_t v)
{
	out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void pushS32BE(std::vector<uint8_t> & out, int32_t v)
{
	pushU32BE(out, static_cast<uint32_t>(v));
}

bool pushSignedRat(std::vector<uint8_t> & out, float value)
{
	avifSignedFraction f{};
	if (!avifDoubleToSignedFraction(value, &f))
		return false;
	pushS32BE(out, f.n);
	pushU32BE(out, f.d);
	return true;
}

bool pushUnsignedRat(std::vector<uint8_t> & out, float value)
{
	avifUnsignedFraction f{};
	if (!avifDoubleToUnsignedFraction(value, &f))
		return false;
	pushU32BE(out, f.n);
	pushU32BE(out, f.d);
	return true;
}

struct ByteReader
{
	std::span<const uint8_t> data;
	size_t pos = 0;

	bool has(size_t n) const noexcept { return pos + n <= data.size(); }

	bool readU8(uint8_t & v) noexcept
	{
		if (!has(1))
			return false;
		v = data[pos++];
		return true;
	}

	bool readU16BE(uint16_t & v) noexcept
	{
		if (!has(2))
			return false;
		v = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
		pos += 2;
		return true;
	}

	bool readU32BE(uint32_t & v) noexcept
	{
		if (!has(4))
			return false;
		v = (static_cast<uint32_t>(data[pos]) << 24) | (static_cast<uint32_t>(data[pos + 1]) << 16) |
		    (static_cast<uint32_t>(data[pos + 2]) << 8) | static_cast<uint32_t>(data[pos + 3]);
		pos += 4;
		return true;
	}

	bool readS32BE(int32_t & v) noexcept
	{
		uint32_t u = 0;
		if (!readU32BE(u))
			return false;
		v = static_cast<int32_t>(u);
		return true;
	}

	bool readSignedRat(float & out) noexcept
	{
		int32_t n = 0;
		uint32_t d = 0;
		if (!readS32BE(n) || !readU32BE(d) || d == 0)
			return false;
		out = static_cast<float>(static_cast<double>(n) / static_cast<double>(d));
		return true;
	}

	bool readUnsignedRat(float & out) noexcept
	{
		uint32_t n = 0;
		uint32_t d = 0;
		if (!readU32BE(n) || !readU32BE(d) || d == 0)
			return false;
		out = static_cast<float>(static_cast<double>(n) / static_cast<double>(d));
		return true;
	}
};

uint16_t readU16Endian(const uint8_t * p, bool bigEndian) noexcept
{
	return bigEndian ? static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1])
	                 : static_cast<uint16_t>((static_cast<uint16_t>(p[1]) << 8) | p[0]);
}

uint32_t readU32Endian(const uint8_t * p, bool bigEndian) noexcept
{
	return bigEndian ? ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
	                    (static_cast<uint32_t>(p[2]) << 8) | p[3])
	                 : ((static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[2]) << 16) |
	                    (static_cast<uint32_t>(p[1]) << 8) | p[0]);
}

/// Finds the byte offset right after SOI and any leading APP0/APP1 markers where new APP2 segments belong.
size_t findApp2InsertPos(std::span<const uint8_t> jpeg)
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
			const uint16_t segLen = static_cast<uint16_t>((static_cast<uint16_t>(jpeg[pos + 2]) << 8) | jpeg[pos + 3]);
			if (segLen < 2 || pos + 2 + segLen > jpeg.size())
				break;
			pos += 2 + segLen;
			continue;
		}
		break;
	}
	return pos;
}

/// Builds the 86-byte MPF APP2 payload ("MPF\0" + big-endian TIFF IFD with 2 MPEntries).
std::vector<uint8_t> buildMpfPayload(uint32_t primaryTotalSize, uint32_t gainMapSize, uint32_t gainMapOffsetFromTiff)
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
	pushU16BE(p, 0x002A);
	pushU32BE(p, 8);

	// IFD0: 3 entries
	// Size of IFD0: 2 (count) + 3 * 12 (entries) + 4 (next IFD = 0) = 42 bytes
	// MPEntry value data starts at TIFF offset 8 + 42 = 50
	pushU16BE(p, 3);

	// Entry 1: MPFVersion (0xB000), UNDEFINED (7), count 4, value "0100"
	pushU16BE(p, 0xB000);
	pushU16BE(p, 7);
	pushU32BE(p, 4);
	p.push_back('0');
	p.push_back('1');
	p.push_back('0');
	p.push_back('0');

	// Entry 2: NumberOfImages (0xB001), LONG (4), count 1, value 2
	pushU16BE(p, 0xB001);
	pushU16BE(p, 4);
	pushU32BE(p, 1);
	pushU32BE(p, 2);

	// Entry 3: MPEntry (0xB002), UNDEFINED (7), count 32 (2 * 16), offset 50
	pushU16BE(p, 0xB002);
	pushU16BE(p, 7);
	pushU32BE(p, 32);
	pushU32BE(p, 50);

	// Next IFD offset = 0
	pushU32BE(p, 0);

	// MPEntry #0: Primary image (Baseline MP Primary Image: 0x030000), size = primaryTotalSize, offset = 0
	pushU32BE(p, 0x030000u);
	pushU32BE(p, primaryTotalSize);
	pushU32BE(p, 0u);
	pushU16BE(p, 0);
	pushU16BE(p, 0);

	// MPEntry #1: Secondary Gain Map image (Undefined type: 0x000000), size = gainMapSize, offset from MPF TIFF start
	pushU32BE(p, 0x000000u);
	pushU32BE(p, gainMapSize);
	pushU32BE(p, gainMapOffsetFromTiff);
	pushU16BE(p, 0);
	pushU16BE(p, 0);

	return p;
}

} // namespace

std::expected<std::vector<uint8_t>, std::string> serializeIso214961(const GainMapParams & p)
{
	std::vector<uint8_t> out;
	out.reserve(p.isMultichannel ? 141 : 61);

	pushU16BE(out, 0); // minimum_version
	pushU16BE(out, 0); // writer_version

	uint8_t flags = 0;
	if (p.isMultichannel)
		flags |= 0x80u;
	if (p.useBaseColorSpace)
		flags |= 0x40u;
	out.push_back(flags);

	const char * invalid = nullptr;
	const auto pushSigned = [&](float v, const char * name)
	{
		if (!pushSignedRat(out, v) && !invalid)
			invalid = name;
	};
	const auto pushUnsigned = [&](float v, const char * name)
	{
		if (!pushUnsignedRat(out, v) && !invalid)
			invalid = name;
	};

	pushUnsigned(p.hdrCapacityMin, "base_hdr_headroom");
	pushUnsigned(p.hdrCapacityMax, "alternate_hdr_headroom");

	const int count = p.isMultichannel ? 3 : 1;
	for (int c = 0; c < count; ++c)
	{
		pushSigned(p.gainMapMin[c], "gain_map_min");
		pushSigned(p.gainMapMax[c], "gain_map_max");
		pushUnsigned(std::max(p.gamma[c], 0.01f), "gain_map_gamma");
		pushSigned(p.offsetSdr[c], "base_offset");
		pushSigned(p.offsetHdr[c], "alternate_offset");
	}
	if (invalid)
		return std::unexpected(std::format("Gain map {} cannot be stored as an ISO 21496-1 fraction.", invalid));
	return out;
}

namespace
{

/// The minimal 4-byte ISO/IEC 21496-1 version header required in the primary JPEG's APP2 segment.
std::vector<uint8_t> serializeIso214961VersionOnly()
{
	std::vector<uint8_t> out;
	out.reserve(4);
	pushU16BE(out, 0); // minimum_version
	pushU16BE(out, 0); // writer_version
	return out;
}

} // namespace

std::optional<GainMapParams> parseIso214961(std::span<const uint8_t> data)
{
	ByteReader r{data, 0};
	uint16_t minVer = 0;
	uint16_t writerVer = 0;
	if (!r.readU16BE(minVer) || !r.readU16BE(writerVer))
		return std::nullopt;
	if (minVer != 0)
		return std::nullopt;

	// Version-only header (4 bytes, found in primary JPEG APP2) has no gain map parameters.
	if (!r.has(1))
		return std::nullopt;

	uint8_t flags = 0;
	if (!r.readU8(flags))
		return std::nullopt;

	GainMapParams p;
	p.isMultichannel = (flags & 0x80u) != 0;
	p.useBaseColorSpace = (flags & 0x40u) != 0;

	if (!r.readUnsignedRat(p.hdrCapacityMin) || !r.readUnsignedRat(p.hdrCapacityMax))
	{
		return std::nullopt;
	}
	p.baseIsHdr = (p.hdrCapacityMin > p.hdrCapacityMax);

	const int count = p.isMultichannel ? 3 : 1;
	for (int c = 0; c < count; ++c)
	{
		if (!r.readSignedRat(p.gainMapMin[c]) || !r.readSignedRat(p.gainMapMax[c]) || !r.readUnsignedRat(p.gamma[c]) ||
		    !r.readSignedRat(p.offsetSdr[c]) || !r.readSignedRat(p.offsetHdr[c]))
		{
			return std::nullopt;
		}
		p.gamma[c] = std::max(p.gamma[c], 0.01f);
	}
	if (!p.isMultichannel)
	{
		for (int c = 1; c < 3; ++c)
		{
			p.gainMapMin[c] = p.gainMapMin[0];
			p.gainMapMax[c] = p.gainMapMax[0];
			p.gamma[c] = p.gamma[0];
			p.offsetSdr[c] = p.offsetSdr[0];
			p.offsetHdr[c] = p.offsetHdr[0];
		}
	}

	const float maxGain = std::max({p.gainMapMax[0], p.gainMapMax[1], p.gainMapMax[2]});
	if (maxGain <= 0.001f && p.hdrCapacityMax <= 0.001f)
		return std::nullopt;
	return p;
}

std::vector<uint8_t> buildJpegIsoApp2Payload(std::span<const uint8_t> isoBlob)
{
	std::vector<uint8_t> out;
	out.reserve(kIsoUrnPrefixLen + isoBlob.size());
	out.insert(out.end(), reinterpret_cast<const uint8_t *>(kIsoUrnPrefix),
	           reinterpret_cast<const uint8_t *>(kIsoUrnPrefix) + kIsoUrnPrefixLen);
	out.insert(out.end(), isoBlob.begin(), isoBlob.end());
	return out;
}

std::optional<GainMapParams> parseJpegIsoApp2(std::span<const uint8_t> jpegBytes)
{
	if (jpegBytes.size() < 4 || jpegBytes[0] != 0xFF || jpegBytes[1] != 0xD8)
		return std::nullopt;
	size_t pos = 2;
	while (pos + 4 <= jpegBytes.size())
	{
		if (jpegBytes[pos] != 0xFF)
			break;
		while (pos < jpegBytes.size() && jpegBytes[pos] == 0xFF)
			++pos;
		if (pos >= jpegBytes.size())
			break;
		const uint8_t marker = jpegBytes[pos++];
		if (marker == 0xDA || marker == 0xD9)
			break; // SOS / EOI
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
			continue;
		if (pos + 2 > jpegBytes.size())
			break;

		const uint16_t segLen =
		    static_cast<uint16_t>((static_cast<uint16_t>(jpegBytes[pos]) << 8) | jpegBytes[pos + 1]);
		if (segLen < 2 || pos + segLen > jpegBytes.size())
			break;

		if (marker == 0xE2 && static_cast<size_t>(segLen - 2) > kIsoUrnPrefixLen)
		{
			const auto payload = jpegBytes.subspan(pos + 2, segLen - 2);
			if (std::memcmp(payload.data(), kIsoUrnPrefix, kIsoUrnPrefixLen) == 0)
			{
				if (auto parsed = parseIso214961(payload.subspan(kIsoUrnPrefixLen)))
				{
					return parsed;
				}
			}
		}
		pos += segLen;
	}
	return std::nullopt;
}

std::optional<std::span<const uint8_t>> parseJpegMpfSecondary(std::span<const uint8_t> jpegBytes)
{
	if (jpegBytes.size() < 4 || jpegBytes[0] != 0xFF || jpegBytes[1] != 0xD8)
		return std::nullopt;
	size_t pos = 2;
	while (pos + 4 <= jpegBytes.size())
	{
		if (jpegBytes[pos] != 0xFF)
			break;
		while (pos < jpegBytes.size() && jpegBytes[pos] == 0xFF)
			++pos;
		if (pos >= jpegBytes.size())
			break;
		const uint8_t marker = jpegBytes[pos++];
		if (marker == 0xDA || marker == 0xD9)
			break;
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
			continue;
		if (pos + 2 > jpegBytes.size())
			break;

		const uint16_t segLen =
		    static_cast<uint16_t>((static_cast<uint16_t>(jpegBytes[pos]) << 8) | jpegBytes[pos + 1]);
		if (segLen < 2 || pos + segLen > jpegBytes.size())
			break;

		if (marker == 0xE2 && segLen >= 2 + 12)
		{
			const size_t payloadStart = pos + 2;
			const auto payload = jpegBytes.subspan(payloadStart, segLen - 2);
			if (payload.size() >= 12 && payload[0] == 'M' && payload[1] == 'P' && payload[2] == 'F' && payload[3] == 0)
			{
				const size_t tiffBase = payloadStart + 4;
				const auto tiff = payload.subspan(4);
				if (tiff.size() < 8)
					break;
				const bool bigEndian = (tiff[0] == 'M' && tiff[1] == 'M');
				const bool littleEndian = (tiff[0] == 'I' && tiff[1] == 'I');
				if (!bigEndian && !littleEndian)
					break;
				if (readU16Endian(tiff.data() + 2, bigEndian) != 0x002A)
					break;

				const uint32_t ifdOffset = readU32Endian(tiff.data() + 4, bigEndian);
				if (ifdOffset > tiff.size() - 2)
					break;
				const uint16_t numEntries = readU16Endian(tiff.data() + ifdOffset, bigEndian);

				uint32_t numImages = 0;
				uint32_t mpEntryOffset = 0;
				uint32_t mpEntryCount = 0;

				for (uint16_t i = 0; i < numEntries; ++i)
				{
					const size_t ePos = ifdOffset + 2 + static_cast<size_t>(i) * 12;
					if (ePos + 12 > tiff.size())
						break;
					const uint16_t tag = readU16Endian(tiff.data() + ePos, bigEndian);
					const uint32_t cnt = readU32Endian(tiff.data() + ePos + 4, bigEndian);
					const uint32_t val = readU32Endian(tiff.data() + ePos + 8, bigEndian);
					if (tag == 0xB001)
						numImages = val;
					if (tag == 0xB002)
					{
						mpEntryCount = cnt;
						mpEntryOffset = val;
					}
				}

				if (numImages >= 2 && mpEntryCount >= 32 && mpEntryOffset <= tiff.size())
				{
					// Scan secondary MP entries (index 1..numImages-1) for a valid JPEG payload.
					const size_t entriesInSegment = (tiff.size() - mpEntryOffset) / 16;
					const size_t maxEntries = std::min(
					    {static_cast<size_t>(numImages), static_cast<size_t>(mpEntryCount / 16), entriesInSegment});
					for (size_t idx = 1; idx < maxEntries; ++idx)
					{
						const size_t mpPos = mpEntryOffset + idx * 16;
						const uint32_t imgSize = readU32Endian(tiff.data() + mpPos + 4, bigEndian);
						const uint32_t imgOff = readU32Endian(tiff.data() + mpPos + 8, bigEndian);
						if (imgSize < 64 || imgOff == 0 || imgOff > jpegBytes.size() - tiffBase)
							continue;
						const size_t absOff = tiffBase + imgOff;
						if (imgSize <= jpegBytes.size() - absOff && jpegBytes[absOff] == 0xFF &&
						    jpegBytes[absOff + 1] == 0xD8)
						{
							return jpegBytes.subspan(absOff, imgSize);
						}
					}
				}
			}
		}
		pos += segLen;
	}
	return std::nullopt;
}

void injectJpegApp2Segment(std::vector<uint8_t> & jpegBytes, std::span<const uint8_t> payload)
{
	if (payload.size() + 2 > 0xFFFF)
		return;
	const size_t insertPos = findApp2InsertPos(jpegBytes);
	if (insertPos == 0)
		return;

	std::vector<uint8_t> seg;
	seg.reserve(4 + payload.size());
	seg.push_back(0xFF);
	seg.push_back(0xE2);
	pushU16BE(seg, static_cast<uint16_t>(payload.size() + 2));
	seg.insert(seg.end(), payload.begin(), payload.end());

	jpegBytes.insert(jpegBytes.begin() + static_cast<std::ptrdiff_t>(insertPos), seg.begin(), seg.end());
}

void injectJpegUltraHdrApp2(std::vector<uint8_t> & primaryJpeg, size_t gainMapSize)
{
	if (primaryJpeg.size() < 4 || gainMapSize == 0)
		return;

	// 1. Insert ISO/IEC 21496-1 version-only APP2 segment first.
	const auto isoVerPayload = buildJpegIsoApp2Payload(serializeIso214961VersionOnly());
	injectJpegApp2Segment(primaryJpeg, isoVerPayload);

	// 2. Insert MPF APP2 segment pointing to the secondary Gain Map JPEG appended right after primary EOI.
	const size_t mpfInsertPos = findApp2InsertPos(primaryJpeg);
	if (mpfInsertPos == 0)
		return;

	// MPF payload is always 86 bytes -> total APP2 segment size is 4 + 86 = 90 bytes.
	constexpr size_t kMpfPayloadLen = 86;
	constexpr size_t kMpfSegmentLen = 4 + kMpfPayloadLen;
	const uint32_t finalPrimarySize = static_cast<uint32_t>(primaryJpeg.size() + kMpfSegmentLen);
	// MPF TIFF header starts 8 bytes into the MPF APP2 segment (2 marker + 2 length + 4 "MPF\0").
	const uint32_t tiffBasePos = static_cast<uint32_t>(mpfInsertPos + 8);
	const uint32_t gainMapOffsetFromTiff = finalPrimarySize - tiffBasePos;

	const auto mpfPayload =
	    buildMpfPayload(finalPrimarySize, static_cast<uint32_t>(gainMapSize), gainMapOffsetFromTiff);

	std::vector<uint8_t> seg;
	seg.reserve(4 + mpfPayload.size());
	seg.push_back(0xFF);
	seg.push_back(0xE2);
	pushU16BE(seg, static_cast<uint16_t>(mpfPayload.size() + 2));
	seg.insert(seg.end(), mpfPayload.begin(), mpfPayload.end());

	primaryJpeg.insert(primaryJpeg.begin() + static_cast<std::ptrdiff_t>(mpfInsertPos), seg.begin(), seg.end());
}

std::vector<uint8_t> serializeJhgmBox(std::span<const uint8_t> isoMetadata, std::span<const uint8_t> gainMapCodestream)
{
	if (isoMetadata.size() > 0xFFFFu)
		return {};
	if (gainMapCodestream.size() > std::numeric_limits<size_t>::max() - 8u - isoMetadata.size())
		return {};

	const std::array<uint8_t, 3> header{
	    0, // jhgm_version = 0
	    static_cast<uint8_t>((isoMetadata.size() >> 8) & 0xFF),
	    static_cast<uint8_t>(isoMetadata.size() & 0xFF),
	};
	constexpr std::array<uint8_t, 5> colorEncoding{}; // color_encoding_size = 0, alt_icc_size = 0

	std::vector<uint8_t> out;
	out.reserve(header.size() + isoMetadata.size() + colorEncoding.size() + gainMapCodestream.size());
	out.insert(out.end(), header.begin(), header.end());
	out.insert(out.end(), isoMetadata.begin(), isoMetadata.end());
	out.insert(out.end(), colorEncoding.begin(), colorEncoding.end());
	out.insert(out.end(), gainMapCodestream.begin(), gainMapCodestream.end());
	return out;
}

std::optional<ParsedJhgmBox> parseJhgmBox(std::span<const uint8_t> boxBytes)
{
	// Layout (libjxl lib/extras/gain_map.cc): u8 jhgm_version, u16 BE metadata size, ISO 21496-1 metadata,
	// u8 color_encoding_size, bit-packed JxlColorEncoding, u32 BE alt_icc_size, compressed alt ICC,
	// naked JXL gain map codestream (rest of the box). Sizes are untrusted: compare as `n > size - pos`.
	if (boxBytes.size() < 3 || boxBytes[0] != 0)
		return std::nullopt; // jhgm_version must be 0
	size_t pos = 1;

	const uint16_t metaSize = static_cast<uint16_t>((static_cast<uint16_t>(boxBytes[1]) << 8) | boxBytes[2]);
	pos += 2;
	if (metaSize > boxBytes.size() - pos)
		return std::nullopt;
	const auto isoMeta = boxBytes.subspan(pos, metaSize);
	pos += metaSize;

	if (pos >= boxBytes.size())
		return std::nullopt;
	const size_t colorEncodingSize = boxBytes[pos++];
	if (colorEncodingSize > boxBytes.size() - pos)
		return std::nullopt;
	pos += colorEncodingSize;

	if (boxBytes.size() - pos < 4)
		return std::nullopt;
	const uint32_t altIccSize = readU32Endian(boxBytes.data() + pos, true);
	pos += 4;
	if (altIccSize > boxBytes.size() - pos)
		return std::nullopt;
	pos += altIccSize;

	if (boxBytes.size() - pos < 2)
		return std::nullopt; // Gain map codestream (at least its signature).
	return ParsedJhgmBox{isoMeta, boxBytes.subspan(pos)};
}

} // namespace clona::io
