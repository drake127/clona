#include "codec_base.h"

#include <QByteArray>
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

class svg_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const image_metadata & /*metadata*/,
	                      const std::optional<image_region> & region, std::stop_token /*stop*/) const override
	{
		// Qt SVG recognizes compressed SVG (svgz) by its gzip signature.
		QSvgRenderer svg(QByteArray::fromRawData(reinterpret_cast<const char *>(bytes.data()),
		                                         static_cast<qsizetype>(bytes.size())));
		if (!svg.isValid())
			throw svg_decode_error("Qt SVG cannot load the image.");
		QSize sz = svg.defaultSize();
		if (!sz.isValid() || sz.isEmpty())
			sz = QSize(512, 512);
		// Small drawings are rendered with at least 256 pixels along their longer side.
		if (std::max(sz.width(), sz.height()) < 256)
			sz = sz.scaled(256, 256, Qt::KeepAspectRatio);
		const image_size source_size{sz.width(), sz.height()};
		if (region && (sz.width() > region->pixels.width || sz.height() > region->pixels.height))
			sz = sz.scaled(region->pixels.width, region->pixels.height, Qt::KeepAspectRatio);

		image_document doc;
		doc.source_size = source_size;
		doc.primary.allocate(sz.width(), sz.height(), pixel_format::rgba8, true);
		QImage wrap(doc.primary.raw_data(), sz.width(), sz.height(), static_cast<qsizetype>(doc.primary.stride_bytes()),
		            QImage::Format_RGBA8888_Premultiplied);
		wrap.fill(Qt::transparent);
		QPainter p(&wrap);
		svg.render(&p);
		p.end();

		for (int y = 0; y < sz.height(); ++y)
		{
			uint8_t * row = doc.primary.scan_line(y);
			for (int x = 0; x < sz.width(); ++x)
			{
				uint8_t * px = row + x * 4;
				if (px[3] > 0 && px[3] < 255)
				{
					const float inv_a = 255.0f / static_cast<float>(px[3]);
					px[0] = static_cast<uint8_t>(std::min(255.0f, std::round(px[0] * inv_a)));
					px[1] = static_cast<uint8_t>(std::min(255.0f, std::round(px[1] * inv_a)));
					px[2] = static_cast<uint8_t>(std::min(255.0f, std::round(px[2] * inv_a)));
				}
			}
		}
		return doc;
	}
};

} // namespace

const format_codec & svg_codec()
{
	static const svg_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
