#include "ultrahdr_parser.h"

#include <QBuffer>
#include <QByteArray>
#include <QFile>
#include <QFloat16>
#include <QImageReader>
#include <QTransform>

#include <exiv2/exiv2.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace clona
{

namespace
{

bool isJpegPath(const QString & path)
{
	return path.endsWith(QStringLiteral(".jpg"), Qt::CaseInsensitive) ||
	       path.endsWith(QStringLiteral(".jpeg"), Qt::CaseInsensitive);
}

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

/// Parses ISO 21496-1 / Adobe/Google `hdrgm:` XMP tags into GainMapParams.
std::optional<GainMapParams> parseHdrgmXmp(const Exiv2::XmpData & xmp)
{
	auto maxGain = readXmpFloat(xmp, "Xmp.hdrgm.GainMapMax");
	if (!maxGain || *maxGain <= 0.001f) return std::nullopt;

	GainMapParams p;
	p.gainMapMax = *maxGain;
	p.gainMapMin = readXmpFloat(xmp, "Xmp.hdrgm.GainMapMin").value_or(0.0f);
	p.gamma = std::max(readXmpFloat(xmp, "Xmp.hdrgm.Gamma").value_or(1.0f), 0.01f);
	p.offsetSdr = readXmpFloat(xmp, "Xmp.hdrgm.OffsetSDR").value_or(1.0f / 64.0f);
	p.offsetHdr = readXmpFloat(xmp, "Xmp.hdrgm.OffsetHDR").value_or(1.0f / 64.0f);
	p.hdrCapacityMin = readXmpFloat(xmp, "Xmp.hdrgm.HDRCapacityMin").value_or(0.0f);
	p.hdrCapacityMax = readXmpFloat(xmp, "Xmp.hdrgm.HDRCapacityMax").value_or(p.gainMapMax);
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

/// Reads the Gain Map item byte length from primary JPEG's GContainer / Container:Directory XMP.
int64_t findGainMapLengthFromXmp(const Exiv2::XmpData & xmp)
{
	for (int i = 1; i <= 8; ++i)
	{
		const std::string base = "Xmp.Container.Directory[" + std::to_string(i) + "]/Container:Item/";
		try
		{
			auto semIt = xmp.findKey(Exiv2::XmpKey(base + "Item:Semantic"));
			if (semIt == xmp.end() || semIt->toString() != "GainMap") continue;
			auto lenIt = xmp.findKey(Exiv2::XmpKey(base + "Item:Length"));
			if (lenIt != xmp.end())
			{
				return std::stoll(lenIt->toString());
			}
		}
		catch (...)
		{
		}
	}
	return 0;
}

/// Extracts the appended Gain Map JPEG payload + its parsed hdrgm parameters.
struct RawGainMap
{
	GainMapParams params;
	QByteArray jpegBytes;
};

std::optional<RawGainMap> extractRawGainMap(const QString & path)
{
	if (!isJpegPath(path)) return std::nullopt;

	try
	{
		auto primary = Exiv2::ImageFactory::open(path.toStdString());
		if (!primary) return std::nullopt;
		primary->readMetadata();

		const Exiv2::XmpData & primXmp = primary->xmpData();
		const int64_t gmLen = findGainMapLengthFromXmp(primXmp);
		if (gmLen <= 64) return std::nullopt;

		QFile f(path);
		if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
		const int64_t fileSize = f.size();
		if (gmLen >= fileSize || !f.seek(fileSize - gmLen)) return std::nullopt;

		QByteArray gmBytes = f.read(gmLen);
		if (gmBytes.size() < 4 || static_cast<uint8_t>(gmBytes[0]) != 0xFF || static_cast<uint8_t>(gmBytes[1]) != 0xD8)
		{
			return std::nullopt;
		}

		// Pixel / Android stores `hdrgm:` XMP inside the secondary Gain Map JPEG itself.
		auto gmImg = Exiv2::ImageFactory::open(reinterpret_cast<const Exiv2::byte *>(gmBytes.constData()),
		                                       static_cast<size_t>(gmBytes.size()));
		if (gmImg)
		{
			gmImg->readMetadata();
			if (auto params = parseHdrgmXmp(gmImg->xmpData()))
			{
				return RawGainMap{*params, std::move(gmBytes)};
			}
		}
		// Fallback: some encoders place `hdrgm:` tags in the primary XMP.
		if (auto params = parseHdrgmXmp(primXmp))
		{
			return RawGainMap{*params, std::move(gmBytes)};
		}
	}
	catch (const Exiv2::Error &)
	{
	}
	return std::nullopt;
}

/// Applies the primary JPEG's EXIF orientation transform to a Gain Map that omits its own orientation tag.
QImage applyOrientation(const QImage & img, QImageIOHandler::Transformations tf)
{
	if (tf == QImageIOHandler::TransformationNone) return img;
	QImage out = img;
	if (tf & QImageIOHandler::TransformationMirror) out = out.flipped(Qt::Horizontal);
	if (tf & QImageIOHandler::TransformationFlip) out = out.flipped(Qt::Vertical);
	if (tf & QImageIOHandler::TransformationRotate90)
	{
		QTransform rot;
		rot.rotate(90.0);
		out = out.transformed(rot);
	}
	return out;
}

/// Precomputed 256-entry sRGB EOTF lookup table (8-bit sRGB -> linear light [0, 1]).
std::array<float, 256> buildSrgbToLinearLut()
{
	std::array<float, 256> lut{};
	for (int i = 0; i < 256; ++i)
	{
		const float v = static_cast<float>(i) / 255.0f;
		lut[i] = (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
	}
	return lut;
}

} // namespace

QString GainMapParams::description() const
{
	return QStringLiteral("Ultra HDR (+%1 EV Gain Map)").arg(hdrCapacityMax, 0, 'f', 1);
}

std::optional<GainMapParams> UltraHdrParser::probe(const QString & path)
{
	if (auto raw = extractRawGainMap(path))
	{
		return raw->params;
	}
	return std::nullopt;
}

std::optional<UltraHdrData> UltraHdrParser::loadGainMap(const QString & path)
{
	auto raw = extractRawGainMap(path);
	if (!raw) return std::nullopt;

	QBuffer buf(&raw->jpegBytes);
	buf.open(QIODevice::ReadOnly);
	QImageReader gmReader(&buf, "jpeg");
	gmReader.setAutoTransform(true);
	const auto gmTf = gmReader.transformation();
	QImage gm = gmReader.read();
	if (gm.isNull()) return std::nullopt;

	// If the Gain Map JPEG lacks its own EXIF orientation, mirror the primary image's orientation.
	if (gmTf == QImageIOHandler::TransformationNone)
	{
		QImageReader primReader(path);
		gm = applyOrientation(gm, primReader.transformation());
	}

	if (gm.format() != QImage::Format_Grayscale8)
	{
		gm = gm.convertToFormat(QImage::Format_Grayscale8);
	}
	return UltraHdrData{raw->params, std::move(gm)};
}

QImage UltraHdrParser::reconstructHdrFp16(const QImage & sdrBase, const UltraHdrData & uhdr, float hdrHeadroomEv)
{
	if (sdrBase.isNull() || uhdr.gainMap.isNull()) return {};

	const GainMapParams & p = uhdr.params;
	const float denom = std::max(p.hdrCapacityMax - p.hdrCapacityMin, 1e-4f);
	const float weight = std::clamp((hdrHeadroomEv - p.hdrCapacityMin) / denom, 0.0f, 1.0f);

	static const std::array<float, 256> kSrgbLut = buildSrgbToLinearLut();
	std::array<float, 256> gainLut{};
	const float invGamma = 1.0f / p.gamma;
	for (int i = 0; i < 256; ++i)
	{
		const float norm = static_cast<float>(i) / 255.0f;
		const float logGain = p.gainMapMin + std::pow(norm, invGamma) * (p.gainMapMax - p.gainMapMin);
		gainLut[i] = std::exp2(weight * logGain);
	}

	// Determine channel order of 8-bit SDR base (zero-copy for RGB32/ARGB32/RGBA8888/RGBX8888).
	const bool bgr = (sdrBase.format() == QImage::Format_RGB32 || sdrBase.format() == QImage::Format_ARGB32);
	const bool hasAlpha = (sdrBase.format() == QImage::Format_ARGB32 || sdrBase.format() == QImage::Format_RGBA8888);
	const QImage src =
	    (bgr || sdrBase.format() == QImage::Format_RGBA8888 || sdrBase.format() == QImage::Format_RGBX8888)
	        ? sdrBase
	        : sdrBase.convertToFormat(QImage::Format_RGBA8888);

	const int w = src.width();
	const int h = src.height();
	const int gmW = uhdr.gainMap.width();
	const int gmH = uhdr.gainMap.height();
	QImage out(w, h, QImage::Format_RGBA16FPx4);

	auto processRange = [&](int yBegin, int yEnd)
	{
		std::vector<float> rowFlt(static_cast<size_t>(w) * 4);
		const int rIdx = bgr ? 2 : 0;
		const int bIdx = bgr ? 0 : 2;

		for (int y = yBegin; y < yEnd; ++y)
		{
			const uint8_t * srcRow = src.constScanLine(y);
			const int gy = std::min((y * gmH) / h, gmH - 1);
			const uint8_t * gmRow = uhdr.gainMap.constScanLine(gy);

			for (int x = 0; x < w; ++x)
			{
				const int gx = std::min((x * gmW) / w, gmW - 1);
				const float g = gainLut[gmRow[gx]];
				const uint8_t * px = srcRow + x * 4;
				float * dst = rowFlt.data() + x * 4;

				dst[0] = std::max((kSrgbLut[px[rIdx]] + p.offsetSdr) * g - p.offsetHdr, 0.0f);
				dst[1] = std::max((kSrgbLut[px[1]] + p.offsetSdr) * g - p.offsetHdr, 0.0f);
				dst[2] = std::max((kSrgbLut[px[bIdx]] + p.offsetSdr) * g - p.offsetHdr, 0.0f);
				dst[3] = hasAlpha ? (static_cast<float>(px[3]) / 255.0f) : 1.0f;
			}
			auto * outRow = reinterpret_cast<qfloat16 *>(out.scanLine(y));
			qFloatToFloat16(outRow, rowFlt.data(), static_cast<qsizetype>(rowFlt.size()));
		}
	};

	const unsigned hw = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
	const int strips = (static_cast<int64_t>(w) * h >= 1'000'000 && hw > 1) ? static_cast<int>(hw) : 1;
	if (strips == 1)
	{
		processRange(0, h);
	}
	else
	{
		std::vector<std::jthread> workers;
		workers.reserve(static_cast<size_t>(strips - 1));
		for (int s = 0; s < strips; ++s)
		{
			const int y0 = (h * s) / strips;
			const int y1 = (h * (s + 1)) / strips;
			if (s == strips - 1)
				processRange(y0, y1);
			else
				workers.emplace_back([&, y0, y1] { processRange(y0, y1); });
		}
	}
	return out;
}

} // namespace clona
