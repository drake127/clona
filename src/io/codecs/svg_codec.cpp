#include "codec_base.h"

#include <QFile>
#include <QImage>
#include <QPainter>
#include <QSvgRenderer>

#include <algorithm>
#include <cmath>

namespace clona::io::codecs
{

using namespace core;

namespace
{

QString toQString(const std::filesystem::path & path)
{
	return QFile::decodeName(path.c_str());
}

class SvgCodec final : public FormatCodec
{
public:
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> /*bytes*/,
	                                                 const std::filesystem::path & path) const override
	{
		QSvgRenderer svg(toQString(path));
		if (!svg.isValid())
			return std::unexpected("Invalid SVG file.");
		const QSize sz = svg.defaultSize();
		return ImageProbeInfo{sz.width(), sz.height(), std::nullopt, "SVG"};
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> /*bytes*/,
	                                                 const std::filesystem::path & path, int maxDimension,
	                                                 bool /*decodeGainMap*/) const override
	{
		QSvgRenderer svg(toQString(path));
		if (!svg.isValid())
			return std::unexpected("Failed to load SVG: " + path.string());
		QSize sz = svg.defaultSize();
		if (!sz.isValid() || sz.isEmpty())
			sz = QSize(512, 512);
		const int longest = std::max(sz.width(), sz.height());
		if (maxDimension > 0 && longest > maxDimension)
		{
			sz = sz.scaled(maxDimension, maxDimension, Qt::KeepAspectRatio);
		}
		else if (longest < 256)
		{
			const int target = (maxDimension > 0) ? std::min(maxDimension, 256) : 256;
			sz = sz.scaled(target, target, Qt::KeepAspectRatio);
		}

		ImageDocument doc;
		doc.primary.allocate(sz.width(), sz.height(), PixelFormat::Rgba8, true);
		QImage wrap(doc.primary.rawData(), sz.width(), sz.height(), static_cast<qsizetype>(doc.primary.strideBytes),
		            QImage::Format_RGBA8888_Premultiplied);
		wrap.fill(Qt::transparent);
		QPainter p(&wrap);
		svg.render(&p);
		p.end();

		for (int y = 0; y < sz.height(); ++y)
		{
			uint8_t * row = doc.primary.scanLine(y);
			for (int x = 0; x < sz.width(); ++x)
			{
				uint8_t * px = row + x * 4;
				if (px[3] > 0 && px[3] < 255)
				{
					const float invA = 255.0f / static_cast<float>(px[3]);
					px[0] = static_cast<uint8_t>(std::min(255.0f, std::round(px[0] * invA)));
					px[1] = static_cast<uint8_t>(std::min(255.0f, std::round(px[1] * invA)));
					px[2] = static_cast<uint8_t>(std::min(255.0f, std::round(px[2] * invA)));
				}
			}
		}
		return doc;
	}
};

} // namespace

const FormatCodec & svgCodec()
{
	static const SvgCodec kInstance;
	return kInstance;
}

} // namespace clona::io::codecs
