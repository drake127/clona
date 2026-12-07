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
struct XmpParserSession
{
	XmpParserSession() { Exiv2::XmpParser::initialize(); }
	~XmpParserSession() { Exiv2::XmpParser::terminate(); }
	XmpParserSession(const XmpParserSession &) = delete;
	XmpParserSession & operator=(const XmpParserSession &) = delete;
};

const XmpParserSession xmpParserSession;

/// The error of the last failed stream operation; streams do not always set errno, so callers clear it first.
std::error_code lastError() noexcept
{
	return errno != 0 ? std::error_code(errno, std::generic_category()) : std::make_error_code(std::errc::io_error);
}

std::optional<float> readXmpFloat(const Exiv2::XmpData & xmp, const char * key)
{
	try
	{
		if (auto it = xmp.findKey(Exiv2::XmpKey(key)); it != xmp.end())
			return parseNumber<float>(it->toString());
	}
	catch (...)
	{
	}
	return std::nullopt;
}

// ITU-T H.273 code points (tables 2 and 3) that Clona does not apply, by name; empty for those it applies.
// Unspecified (2) is taken as sRGB.
/// The primaries of CICP code point @p code, if Clona can display them (2, unspecified, is not one).
std::optional<ColorPrimaries> cicpPrimaries(int code)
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
		return static_cast<ColorPrimaries>(code);
	case 7: // SMPTE 240M, the same primaries as SMPTE 170M.
		return ColorPrimaries::Bt601_525;
	default:
		return std::nullopt;
	}
}

/// The transfer function of CICP code point @p code, if Clona can display it (2, unspecified, is not one).
std::optional<TransferFunction> cicpTransfer(int code)
{
	switch (code)
	{
	case 1:
	case 6:  // BT.601, the same curve as BT.709.
	case 14: // BT.2020 10-bit, the same curve as BT.709.
	case 15: // BT.2020 12-bit, the same curve as BT.709.
		return TransferFunction::Bt709;
	case 4:
	case 5:
	case 8:
	case 13:
	case 16:
	case 18:
		return static_cast<TransferFunction>(code);
	default:
		return std::nullopt;
	}
}

} // namespace

std::vector<uint8_t> PreparedMetadata::encodeExifBlob() const
{
	if (exif.empty())
		return {};
	try
	{
		Exiv2::Blob blob;
		Exiv2::ExifData copy = exif;
		Exiv2::ExifParser::encode(blob, Exiv2::littleEndian, copy);
		return blob;
	}
	catch (...)
	{
		return {};
	}
}

std::vector<uint8_t> PreparedMetadata::encodeXmpBlob() const
{
	if (xmp.empty())
		return {};
	try
	{
		std::string pkt;
		if (Exiv2::XmpParser::encode(pkt, xmp) == 0 && !pkt.empty())
		{
			return std::vector<uint8_t>(pkt.begin(), pkt.end());
		}
	}
	catch (...)
	{
	}
	return {};
}

std::vector<uint8_t> FormatCodec::readWholeFile(const std::filesystem::path & path)
{
	std::error_code ec;
	const std::uintmax_t sz = std::filesystem::file_size(path, ec);
	if (ec)
		throw FileError("Cannot read", path, ec);
	errno = 0;
	std::ifstream f(path, std::ios::binary);
	if (!f)
		throw FileError("Cannot open", path, lastError());
	if (sz == 0)
		throw DecoderError("The file is empty.");
	std::vector<uint8_t> buf(static_cast<size_t>(sz));
	if (!f.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(sz)))
		throw FileError("Cannot read", path, lastError());
	return buf;
}

void FormatCodec::writeWholeFile(const std::filesystem::path & path, std::span<const uint8_t> data)
{
	errno = 0;
	std::ofstream f(path, std::ios::binary | std::ios::trunc);
	if (!f)
		throw FileError("Cannot create", path, lastError());
	f.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
	f.close();
	if (!f)
		throw FileError("Cannot write", path, lastError());
}

Size FormatCodec::storedSize(const ImageRegion & region, Orientation orientation) noexcept
{
	const bool swapsAxes = static_cast<int>(orientation) >= static_cast<int>(Orientation::Transpose);
	return swapsAxes ? Size{region.pixels.height, region.pixels.width} : region.pixels;
}

std::vector<uint8_t> FormatCodec::stripAlphaToRgb8(const ImageBuffer & rgba8)
{
	std::vector<uint8_t> out(static_cast<size_t>(rgba8.width) * static_cast<size_t>(rgba8.height) * 3);
	for (int y = 0; y < rgba8.height; ++y)
	{
		const uint8_t * s = rgba8.constScanLine(y);
		uint8_t * d = out.data() + static_cast<size_t>(y) * rgba8.width * 3;
		for (int x = 0; x < rgba8.width; ++x)
		{
			d[x * 3 + 0] = s[x * 4 + 0];
			d[x * 3 + 1] = s[x * 4 + 1];
			d[x * 3 + 2] = s[x * 4 + 2];
		}
	}
	return out;
}

std::vector<uint8_t> FormatCodec::stripAlphaToRgb16(const ImageBuffer & rgba16)
{
	std::vector<uint8_t> out(static_cast<size_t>(rgba16.width) * static_cast<size_t>(rgba16.height) * 6);
	for (int y = 0; y < rgba16.height; ++y)
	{
		const auto * s = reinterpret_cast<const uint16_t *>(rgba16.constScanLine(y));
		auto * d = reinterpret_cast<uint16_t *>(out.data() + static_cast<size_t>(y) * rgba16.width * 6);
		for (int x = 0; x < rgba16.width; ++x)
		{
			d[x * 3 + 0] = s[x * 4 + 0];
			d[x * 3 + 1] = s[x * 4 + 1];
			d[x * 3 + 2] = s[x * 4 + 2];
		}
	}
	return out;
}

void FormatCodec::recordUnknownHdrPeak(ImageDocument & doc)
{
	const auto * color = std::get_if<ParametricColor>(&doc.color);
	if (!color || color->hdr.masteringMaxNits > 0.0f || color->hdr.maxCllNits > 0.0f)
		return;
	if (color->transfer == TransferFunction::Pq)
	{
		doc.guesses.push_back("peak luminance of the PQ image (tone-mapped as 10000 nits)");
	}
	else if (color->transfer == TransferFunction::Linear && doc.primary.isFloat())
	{
		doc.guesses.push_back("peak luminance of the linear image (values above SDR white are clipped to the display)");
	}
}

ParametricColor FormatCodec::colorFromCicp(int primaries, int transfer, std::vector<std::string> & ignored)
{
	constexpr int kUnspecified = 2;
	ParametricColor color;
	if (const std::optional<ColorPrimaries> known = cicpPrimaries(primaries))
		color.primaries = *known;
	else if (primaries != kUnspecified)
		ignored.push_back(std::format("color primaries {} (shown as sRGB)", primaries));
	if (const std::optional<TransferFunction> known = cicpTransfer(transfer))
		color.transfer = *known;
	else if (transfer != kUnspecified)
		ignored.push_back(std::format("transfer function {} (shown as sRGB)", transfer));
	return color;
}

ImageMetadata FormatCodec::readMetadata(std::span<const uint8_t> bytes, std::vector<std::string> & ignored)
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
		return ImageMetadata(std::move(exif), image->xmpPacket(), std::move(iptc));
	}
	catch (const Exiv2::Error & e)
	{
		ignored.push_back(std::format("metadata that Exiv2 cannot read ({})", e.what()));
	}
	catch (const MetadataError & e)
	{
		ignored.push_back(std::format("metadata that cannot be parsed ({})", e.what()));
	}
	return {};
}

PreparedMetadata FormatCodec::prepareMetadata(const ImageMetadata & source, bool strip, int outW, int outH,
                                              Orientation orientation, bool stripGContainer)
{
	PreparedMetadata out;
	const auto writeOrientation = [&]
	{
		if (orientation == Orientation::Normal && out.exif.empty())
			return;
		out.exif["Exif.Image.Orientation"] = static_cast<uint16_t>(orientation);
		out.valid = true;
	};
	if (strip || source.empty())
	{
		writeOrientation();
		return out;
	}
	try
	{
		if (const std::span<const uint8_t> exif = source.exifBytes(); !exif.empty())
			Exiv2::ExifParser::decode(out.exif, exif.data(), exif.size());
		if (const std::span<const uint8_t> iptc = source.iptcBytes(); !iptc.empty())
			Exiv2::IptcParser::decode(out.iptc, iptc.data(), iptc.size());
		if (!source.xmpPacket().empty())
			Exiv2::XmpParser::decode(out.xmp, std::string(source.xmpPacket()));
		out.valid = true;

		if (!out.exif.empty())
		{
			out.exif["Exif.Photo.PixelXDimension"] = static_cast<uint32_t>(outW);
			out.exif["Exif.Photo.PixelYDimension"] = static_cast<uint32_t>(outH);
			if (auto it = out.exif.findKey(Exiv2::ExifKey("Exif.Image.ImageWidth")); it != out.exif.end())
			{
				out.exif["Exif.Image.ImageWidth"] = static_cast<uint32_t>(outW);
			}
			if (auto it = out.exif.findKey(Exiv2::ExifKey("Exif.Image.ImageLength")); it != out.exif.end())
			{
				out.exif["Exif.Image.ImageLength"] = static_cast<uint32_t>(outH);
			}
		}
		if (stripGContainer && !out.xmp.empty())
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
	}
	catch (...)
	{
	}
	writeOrientation();
	return out;
}

void FormatCodec::writeExiv2MetadataToFile(const std::filesystem::path & path, const PreparedMetadata & meta)
{
	if (!meta.valid)
		return;
	try
	{
		auto img = Exiv2::ImageFactory::open(path.string());
		if (!img)
			return;
		img->readMetadata();
		if (!meta.exif.empty())
			img->setExifData(meta.exif);
		if (!meta.iptc.empty())
			img->setIptcData(meta.iptc);
		if (!meta.xmp.empty())
			img->setXmpData(meta.xmp);
		img->writeMetadata();
	}
	catch (...)
	{
	}
}

int FormatCodec::readExifOrientation(std::span<const uint8_t> exif)
{
	if (exif.size() >= 6 && std::memcmp(exif.data(), "Exif\0\0", 6) == 0)
		exif = exif.subspan(6);
	if (exif.size() < 8)
		return 1;
	const bool be = (exif[0] == 'M' && exif[1] == 'M');
	const bool le = (exif[0] == 'I' && exif[1] == 'I');
	if (!be && !le)
		return 1;
	auto r16 = [&](size_t o) -> uint16_t
	{
		return be ? static_cast<uint16_t>((exif[o] << 8) | exif[o + 1])
		          : static_cast<uint16_t>((exif[o + 1] << 8) | exif[o]);
	};
	auto r32 = [&](size_t o) -> uint32_t
	{
		return be ? ((uint32_t(exif[o]) << 24) | (uint32_t(exif[o + 1]) << 16) | (uint32_t(exif[o + 2]) << 8) |
		             exif[o + 3])
		          : ((uint32_t(exif[o + 3]) << 24) | (uint32_t(exif[o + 2]) << 16) | (uint32_t(exif[o + 1]) << 8) |
		             exif[o]);
	};
	const uint32_t ifd0 = r32(4);
	if (ifd0 > exif.size() - 2)
		return 1;
	const uint16_t n = r16(ifd0);
	for (uint16_t i = 0; i < n; ++i)
	{
		const size_t e = ifd0 + 2 + static_cast<size_t>(i) * 12;
		if (e + 12 > exif.size())
			break;
		if (r16(e) == 0x0112)
		{
			const int val = static_cast<int>(r16(e + 8));
			return (val >= 1 && val <= 8) ? val : 1;
		}
	}
	return 1;
}

int FormatCodec::readJpegExifOrientationFast(std::span<const uint8_t> bytes)
{
	if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8)
		return 1;
	size_t pos = 2;
	while (pos + 4 <= bytes.size())
	{
		if (bytes[pos] != 0xFF)
			break;
		while (pos < bytes.size() && bytes[pos] == 0xFF)
			++pos;
		if (pos >= bytes.size())
			break;
		const uint8_t marker = bytes[pos++];
		if (marker == 0xDA || marker == 0xD9)
			break;
		if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
			continue;
		if (pos + 2 > bytes.size())
			break;
		const uint16_t segLen = static_cast<uint16_t>((static_cast<uint16_t>(bytes[pos]) << 8) | bytes[pos + 1]);
		if (segLen < 2 || pos + segLen > bytes.size())
			break;

		if (marker == 0xE1 && segLen >= 2 + 14)
		{
			const auto seg = bytes.subspan(pos + 2, segLen - 2);
			if (seg.size() >= 14 && std::memcmp(seg.data(), "Exif\0\0", 6) == 0)
				return readExifOrientation(seg);
		}
		pos += segLen;
	}
	return 1;
}

std::optional<GainMapParams> FormatCodec::parseHdrgmXmp(const Exiv2::XmpData & xmp)
{
	auto maxGain = readXmpFloat(xmp, "Xmp.hdrgm.GainMapMax");
	if (!maxGain || *maxGain <= 0.001f)
		return std::nullopt;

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
		const std::string base = "Xmp.Container.Directory[" + formatNumber(i) + "]/Container:Item/";
		try
		{
			auto semIt = xmp.findKey(Exiv2::XmpKey(base + "Item:Semantic"));
			if (semIt == xmp.end() || semIt->toString() != "GainMap")
				continue;
			auto lenIt = xmp.findKey(Exiv2::XmpKey(base + "Item:Length"));
			if (lenIt == xmp.end())
				continue;
			if (auto len = parseNumber<int64_t>(lenIt->toString()))
				return *len;
		}
		catch (...)
		{
		}
	}
	return 0;
}

} // namespace clona::io::codecs
