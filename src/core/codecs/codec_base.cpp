#include "codec_base.h"

#include <QFile>

#include <charconv>
#include <cstring>

namespace clona::codecs
{

namespace
{

std::optional<float> readXmpFloat(const Exiv2::XmpData & xmp, const char * key)
{
	try
	{
		if (auto it = xmp.findKey(Exiv2::XmpKey(key)); it != xmp.end())
		{
			const std::string s = it->toString();
			float val = 0.0f;
			auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
			if (ec == std::errc{}) return val;
		}
	}
	catch (...)
	{
	}
	return std::nullopt;
}

} // namespace

std::expected<std::vector<uint8_t>, std::string> FormatCodec::readWholeFile(const QString & path)
{
	QFile f(path);
	if (!f.open(QIODevice::ReadOnly)) return std::unexpected("Failed to open file: " + path.toStdString());
	const qint64 sz = f.size();
	if (sz <= 0) return std::unexpected("File is empty: " + path.toStdString());
	std::vector<uint8_t> buf(static_cast<size_t>(sz));
	if (f.read(reinterpret_cast<char *>(buf.data()), sz) != sz)
	{
		return std::unexpected("Failed to read file: " + path.toStdString());
	}
	return buf;
}

void FormatCodec::populateColorDescription(ColorInfo & color)
{
	if (!color.iccProfile.empty())
	{
		color.description = describeIccProfile(color.iccProfile);
		color.primaries = detectPrimariesFromIcc(color.iccProfile);
	}
	if (color.description.empty())
	{
		switch (color.primaries)
		{
		case ColorPrimaries::DisplayP3:
			color.description = color.isLinear ? "Display P3 (Linear)" : "Display P3";
			break;
		case ColorPrimaries::Bt2020:
			color.description = color.isLinear ? "Rec.2020 (Linear)" : "Rec.2020";
			break;
		case ColorPrimaries::Bt709:
		case ColorPrimaries::Unknown:
		default:
			color.description = color.isLinear ? "sRGB (Linear)" : "sRGB";
			break;
		}
	}
}

int FormatCodec::readJpegExifOrientationFast(std::span<const uint8_t> bytes)
{
	if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) return 1;
	size_t pos = 2;
	while (pos + 4 <= bytes.size())
	{
		if (bytes[pos] != 0xFF) break;
		while (pos < bytes.size() && bytes[pos] == 0xFF)
			++pos;
		if (pos >= bytes.size()) break;
		const uint8_t marker = bytes[pos++];
		if (marker == 0xDA || marker == 0xD9) break;
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) continue;
		if (pos + 2 > bytes.size()) break;
		const uint16_t segLen = static_cast<uint16_t>((static_cast<uint16_t>(bytes[pos]) << 8) | bytes[pos + 1]);
		if (segLen < 2 || pos + segLen > bytes.size()) break;

		if (marker == 0xE1 && segLen >= 2 + 14)
		{
			const auto seg = bytes.subspan(pos + 2, segLen - 2);
			if (seg.size() >= 14 && std::memcmp(seg.data(), "Exif\0\0", 6) == 0)
			{
				const auto tiff = seg.subspan(6);
				const bool be = (tiff[0] == 'M' && tiff[1] == 'M');
				const bool le = (tiff[0] == 'I' && tiff[1] == 'I');
				if (!be && !le) return 1;
				auto r16 = [&](size_t o) -> uint16_t
				{
					return be ? static_cast<uint16_t>((tiff[o] << 8) | tiff[o + 1])
					          : static_cast<uint16_t>((tiff[o + 1] << 8) | tiff[o]);
				};
				auto r32 = [&](size_t o) -> uint32_t
				{
					return be ? ((uint32_t(tiff[o]) << 24) | (uint32_t(tiff[o + 1]) << 16) |
					             (uint32_t(tiff[o + 2]) << 8) | tiff[o + 3])
					          : ((uint32_t(tiff[o + 3]) << 24) | (uint32_t(tiff[o + 2]) << 16) |
					             (uint32_t(tiff[o + 1]) << 8) | tiff[o]);
				};
				const uint32_t ifd0 = r32(4);
				if (ifd0 + 2 <= tiff.size())
				{
					const uint16_t n = r16(ifd0);
					for (uint16_t i = 0; i < n; ++i)
					{
						const size_t e = ifd0 + 2 + static_cast<size_t>(i) * 12;
						if (e + 12 > tiff.size()) break;
						if (r16(e) == 0x0112)
						{
							const int val = static_cast<int>(r16(e + 8));
							return (val >= 1 && val <= 8) ? val : 1;
						}
					}
				}
				return 1;
			}
		}
		pos += segLen;
	}
	return 1;
}

std::optional<GainMapParams> FormatCodec::parseHdrgmXmp(const Exiv2::XmpData & xmp)
{
	auto maxGain = readXmpFloat(xmp, "Xmp.hdrgm.GainMapMax");
	if (!maxGain || *maxGain <= 0.001f) return std::nullopt;

	GainMapParams p;
	const float mn = readXmpFloat(xmp, "Xmp.hdrgm.GainMapMin").value_or(0.0f);
	const float mx = *maxGain;
	const float gm = std::max(readXmpFloat(xmp, "Xmp.hdrgm.Gamma").value_or(1.0f), 0.01f);
	const float oSdr = readXmpFloat(xmp, "Xmp.hdrgm.OffsetSDR").value_or(1.0f / 64.0f);
	const float oHdr = readXmpFloat(xmp, "Xmp.hdrgm.OffsetHDR").value_or(1.0f / 64.0f);
	p.gainMapMin = {mn, mn, mn};
	p.gainMapMax = {mx, mx, mx};
	p.gamma = {gm, gm, gm};
	p.offsetSdr = {oSdr, oSdr, oSdr};
	p.offsetHdr = {oHdr, oHdr, oHdr};
	p.hdrCapacityMin = readXmpFloat(xmp, "Xmp.hdrgm.HDRCapacityMin").value_or(0.0f);
	p.hdrCapacityMax = readXmpFloat(xmp, "Xmp.hdrgm.HDRCapacityMax").value_or(mx);
	p.useBaseColorSpace = true;
	p.isMultichannel = false;
	try
	{
		if (auto it = xmp.findKey(Exiv2::XmpKey("Xmp.hdrgm.BaseRenditionIsHDR")); it != xmp.end())
		{
			const std::string v = it->toString();
			p.baseIsHdr = (v == "True" || v == "true" || v == "1");
		}
	}
	catch (...)
	{
	}
	return p;
}

int64_t FormatCodec::findGainMapLengthFromXmp(const Exiv2::XmpData & xmp)
{
	for (int i = 1; i <= 8; ++i)
	{
		const std::string base = "Xmp.Container.Directory[" + std::to_string(i) + "]/Container:Item/";
		try
		{
			auto semIt = xmp.findKey(Exiv2::XmpKey(base + "Item:Semantic"));
			if (semIt == xmp.end() || semIt->toString() != "GainMap") continue;
			auto lenIt = xmp.findKey(Exiv2::XmpKey(base + "Item:Length"));
			if (lenIt != xmp.end()) return std::stoll(lenIt->toString());
		}
		catch (...)
		{
		}
	}
	return 0;
}

} // namespace clona::codecs
