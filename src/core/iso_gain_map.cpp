#include "iso_gain_map.h"

#include <algorithm>
#include <cmath>

namespace clona
{

namespace
{

constexpr uint32_t kFixedDenom = 1'000'000u;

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

void pushSignedRat(std::vector<uint8_t> & out, float value)
{
	const double scaled = std::round(static_cast<double>(value) * static_cast<double>(kFixedDenom));
	const int32_t num = static_cast<int32_t>(std::clamp(scaled, -2.0e9, 2.0e9));
	pushS32BE(out, num);
	pushU32BE(out, kFixedDenom);
}

void pushUnsignedRat(std::vector<uint8_t> & out, float value)
{
	const double scaled = std::round(std::max(0.0, static_cast<double>(value)) * static_cast<double>(kFixedDenom));
	const uint32_t num = static_cast<uint32_t>(std::clamp(scaled, 0.0, 4.0e9));
	pushU32BE(out, num);
	pushU32BE(out, kFixedDenom);
}

struct ByteReader
{
	std::span<const uint8_t> data;
	size_t pos = 0;

	bool has(size_t n) const noexcept { return pos + n <= data.size(); }

	bool readU8(uint8_t & v) noexcept
	{
		if (!has(1)) return false;
		v = data[pos++];
		return true;
	}

	bool readU16BE(uint16_t & v) noexcept
	{
		if (!has(2)) return false;
		v = static_cast<uint16_t>((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
		pos += 2;
		return true;
	}

	bool readU32BE(uint32_t & v) noexcept
	{
		if (!has(4)) return false;
		v = (static_cast<uint32_t>(data[pos]) << 24) | (static_cast<uint32_t>(data[pos + 1]) << 16) |
		    (static_cast<uint32_t>(data[pos + 2]) << 8) | static_cast<uint32_t>(data[pos + 3]);
		pos += 4;
		return true;
	}

	bool readS32BE(int32_t & v) noexcept
	{
		uint32_t u = 0;
		if (!readU32BE(u)) return false;
		v = static_cast<int32_t>(u);
		return true;
	}

	bool readSignedRat(float & out) noexcept
	{
		int32_t n = 0;
		uint32_t d = 0;
		if (!readS32BE(n) || !readU32BE(d) || d == 0) return false;
		out = static_cast<float>(static_cast<double>(n) / static_cast<double>(d));
		return true;
	}

	bool readUnsignedRat(float & out) noexcept
	{
		uint32_t n = 0;
		uint32_t d = 0;
		if (!readU32BE(n) || !readU32BE(d) || d == 0) return false;
		out = static_cast<float>(static_cast<double>(n) / static_cast<double>(d));
		return true;
	}
};

} // namespace

std::vector<uint8_t> serializeIso214961(const GainMapParams & p)
{
	std::vector<uint8_t> out;
	out.reserve(p.isMultichannel ? 141 : 61);

	pushU16BE(out, 0); // minimum_version
	pushU16BE(out, 0); // writer_version

	uint8_t flags = 0;
	if (p.isMultichannel) flags |= 0x80u;
	if (p.useBaseColorSpace) flags |= 0x40u;
	out.push_back(flags);

	pushUnsignedRat(out, p.hdrCapacityMin); // base_hdr_headroom
	pushUnsignedRat(out, p.hdrCapacityMax); // alternate_hdr_headroom

	const int count = p.isMultichannel ? 3 : 1;
	for (int c = 0; c < count; ++c)
	{
		pushSignedRat(out, p.gainMapMin[c]);
		pushSignedRat(out, p.gainMapMax[c]);
		pushUnsignedRat(out, std::max(p.gamma[c], 0.01f));
		pushSignedRat(out, p.offsetSdr[c]);
		pushSignedRat(out, p.offsetHdr[c]);
	}
	return out;
}

std::vector<uint8_t> serializeIso214961VersionOnly()
{
	std::vector<uint8_t> out;
	out.reserve(4);
	pushU16BE(out, 0); // minimum_version
	pushU16BE(out, 0); // writer_version
	return out;
}

std::optional<GainMapParams> parseIso214961(std::span<const uint8_t> data)
{
	ByteReader r{data, 0};
	uint16_t minVer = 0;
	uint16_t writerVer = 0;
	if (!r.readU16BE(minVer) || !r.readU16BE(writerVer)) return std::nullopt;
	if (minVer != 0) return std::nullopt;

	// Version-only header (4 bytes, found in primary JPEG APP2) has no gain map parameters.
	if (!r.has(1)) return std::nullopt;

	uint8_t flags = 0;
	if (!r.readU8(flags)) return std::nullopt;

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
	if (maxGain <= 0.001f && p.hdrCapacityMax <= 0.001f) return std::nullopt;
	return p;
}

} // namespace clona
