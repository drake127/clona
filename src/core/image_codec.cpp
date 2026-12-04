#include "image_codec.h"
#include "codecs/codec_base.h"

#include <QFileInfo>

#include <algorithm>
#include <cstring>

namespace clona
{

namespace
{

using codecs::FormatCodec;

const FormatCodec * codecForBytes(std::span<const uint8_t> head, const QString & path)
{
	if (head.size() >= 12)
	{
		static constexpr uint8_t kJxlContainer[12] = {0x00, 0x00, 0x00, 0x0C, 0x4A, 0x58,
		                                              0x4C, 0x20, 0x0D, 0x0A, 0x87, 0x0A};
		if (std::memcmp(head.data(), kJxlContainer, 12) == 0) return &codecs::jxlCodec();

		static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
		if (std::memcmp(head.data(), kPngSig, 8) == 0) return &codecs::pngCodec();

		if (std::memcmp(head.data(), "RIFF", 4) == 0 && std::memcmp(head.data() + 8, "WEBP", 4) == 0)
		{
			return &codecs::webpCodec();
		}
	}
	if (head.size() >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) return &codecs::jpegCodec();
	if (head.size() >= 2 && head[0] == 0xFF && head[1] == 0x0A) return &codecs::jxlCodec();

	const QString ext = QFileInfo(path).suffix().toLower();
	if (ext == QStringLiteral("svg") || ext == QStringLiteral("svgz")) return &codecs::svgCodec();
	if (ext == QStringLiteral("jxl")) return &codecs::jxlCodec();
	if (ext == QStringLiteral("jpg") || ext == QStringLiteral("jpeg")) return &codecs::jpegCodec();
	if (ext == QStringLiteral("png")) return &codecs::pngCodec();
	if (ext == QStringLiteral("webp")) return &codecs::webpCodec();
	return nullptr;
}

bool isSvgPath(const QString & path)
{
	return path.endsWith(QStringLiteral(".svg"), Qt::CaseInsensitive) ||
	       path.endsWith(QStringLiteral(".svgz"), Qt::CaseInsensitive);
}

} // namespace

std::expected<ImageProbeInfo, std::string> ImageCodec::probe(const QString & path)
{
	if (isSvgPath(path)) return codecs::svgCodec().probe({}, path);
	auto bytesRes = FormatCodec::readWholeFile(path);
	if (!bytesRes) return std::unexpected(bytesRes.error());

	const FormatCodec * codec = codecForBytes(*bytesRes, path);
	if (!codec) return std::unexpected("Unsupported image format: " + path.toStdString());
	return codec->probe(*bytesRes, path);
}

std::expected<ImageDocument, std::string> ImageCodec::decode(const QString & path, int maxDimension, bool decodeGainMap)
{
	if (isSvgPath(path)) return codecs::svgCodec().decode({}, path, maxDimension, false);
	auto bytesRes = FormatCodec::readWholeFile(path);
	if (!bytesRes) return std::unexpected(bytesRes.error());

	const FormatCodec * codec = codecForBytes(*bytesRes, path);
	if (!codec) return std::unexpected("Unsupported image format: " + path.toStdString());
	return codec->decode(*bytesRes, path, maxDimension, decodeGainMap);
}

const QStringList & ImageCodec::supportedReadExtensions()
{
	static const QStringList kExts = {
	    QStringLiteral("jxl"),  QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
	    QStringLiteral("webp"), QStringLiteral("svg"), QStringLiteral("svgz"),
	};
	return kExts;
}

QString ImageCodec::openFileDialogFilter()
{
	return QStringLiteral("Images (*.jxl *.jpg *.jpeg *.png *.webp *.svg *.svgz);;"
	                      "JPEG XL (*.jxl);;JPEG (*.jpg *.jpeg);;PNG (*.png);;WebP (*.webp);;SVG (*.svg *.svgz);;"
	                      "All Files (*)");
}

} // namespace clona
