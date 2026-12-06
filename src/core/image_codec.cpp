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
		if (std::memcmp(head.data(), kJxlContainer, 12) == 0)
			return &codecs::jxlCodec();

		static constexpr uint8_t kPngSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
		if (std::memcmp(head.data(), kPngSig, 8) == 0)
			return &codecs::pngCodec();

		if (std::memcmp(head.data(), "RIFF", 4) == 0 && std::memcmp(head.data() + 8, "WEBP", 4) == 0)
		{
			return &codecs::webpCodec();
		}

		if (std::memcmp(head.data() + 4, "ftyp", 4) == 0)
		{
			const char * brand = reinterpret_cast<const char *>(head.data() + 8);
			if (std::memcmp(brand, "avif", 4) == 0 || std::memcmp(brand, "avis", 4) == 0)
				return &codecs::avifCodec();
			if (std::memcmp(brand, "heic", 4) == 0 || std::memcmp(brand, "heix", 4) == 0 ||
			    std::memcmp(brand, "hevc", 4) == 0 || std::memcmp(brand, "hevx", 4) == 0 ||
			    std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0)
			{
				if (std::memcmp(brand, "mif1", 4) == 0 || std::memcmp(brand, "msf1", 4) == 0)
				{
					const size_t scanEnd = std::min<size_t>(head.size(), 64);
					for (size_t off = 16; off + 4 <= scanEnd; off += 4)
					{
						if (std::memcmp(head.data() + off, "avif", 4) == 0)
							return &codecs::avifCodec();
					}
				}
				return &codecs::heifCodec();
			}
		}
	}
	if (head.size() >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF)
		return &codecs::jpegCodec();
	if (head.size() >= 2 && head[0] == 0xFF && head[1] == 0x0A)
		return &codecs::jxlCodec();

	const QString ext = QFileInfo(path).suffix().toLower();
	if (ext == QStringLiteral("svg") || ext == QStringLiteral("svgz"))
		return &codecs::svgCodec();
	if (ext == QStringLiteral("jxl"))
		return &codecs::jxlCodec();
	if (ext == QStringLiteral("jpg") || ext == QStringLiteral("jpeg"))
		return &codecs::jpegCodec();
	if (ext == QStringLiteral("avif"))
		return &codecs::avifCodec();
	if (ext == QStringLiteral("heic") || ext == QStringLiteral("heif") || ext == QStringLiteral("hif"))
	{
		return &codecs::heifCodec();
	}
	if (ext == QStringLiteral("png"))
		return &codecs::pngCodec();
	if (ext == QStringLiteral("webp"))
		return &codecs::webpCodec();
	return nullptr;
}

const FormatCodec * codecForExportFormat(ExportFormat format) noexcept
{
	switch (format)
	{
	case ExportFormat::Jxl:
		return &codecs::jxlCodec();
	case ExportFormat::Jpeg:
		return &codecs::jpegCodec();
	case ExportFormat::Avif:
		return &codecs::avifCodec();
	case ExportFormat::Heic:
		return &codecs::heifCodec();
	case ExportFormat::Png:
		return &codecs::pngCodec();
	case ExportFormat::Webp:
		return &codecs::webpCodec();
	case ExportFormat::SameAsSource:
		return nullptr;
	}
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
	if (isSvgPath(path))
		return codecs::svgCodec().probe({}, path);
	auto bytesRes = FormatCodec::readWholeFile(path);
	if (!bytesRes)
		return std::unexpected(bytesRes.error());

	const FormatCodec * codec = codecForBytes(*bytesRes, path);
	if (!codec)
		return std::unexpected("Unsupported image format: " + path.toStdString());
	return codec->probe(*bytesRes, path);
}

std::expected<ImageDocument, std::string> ImageCodec::decode(const QString & path, int maxDimension, bool decodeGainMap)
{
	if (isSvgPath(path))
		return codecs::svgCodec().decode({}, path, maxDimension, false);
	auto bytesRes = FormatCodec::readWholeFile(path);
	if (!bytesRes)
		return std::unexpected(bytesRes.error());

	const FormatCodec * codec = codecForBytes(*bytesRes, path);
	if (!codec)
		return std::unexpected("Unsupported image format: " + path.toStdString());
	return codec->decode(*bytesRes, path, maxDimension, decodeGainMap);
}

std::expected<void, std::string> ImageCodec::encode(const QString & dstPath, const ImageDocument & doc,
                                                    ExportFormat format, const ExportSettings & settings,
                                                    const EncodeMetadataOptions & metaOpts)
{
	if (doc.primary.isEmpty())
		return std::unexpected("Cannot encode empty image.");
	// Not every format can store a crop, so every encoder gets just the presented region of the stored
	// pixels (rows are copied, nothing is resampled); the orientation is still written as metadata.
	if (doc.geometry.crop)
	{
		ImageDocument cropped = doc;
		cropped.primary = doc.primary.copyRect(*doc.geometry.crop);
		if (cropped.gainMap && !cropped.gainMap->image.isEmpty())
		{
			ImageGeometry gainGeometry = doc.geometry;
			scaleCrop(gainGeometry, doc.primary.width, doc.primary.height, doc.gainMap->image.width,
			          doc.gainMap->image.height);
			cropped.gainMap->image = doc.gainMap->image.copyRect(*gainGeometry.crop);
		}
		cropped.geometry.crop.reset();
		return encode(dstPath, cropped, format, settings, metaOpts);
	}
	const FormatCodec * codec = codecForExportFormat(format);
	if (!codec)
		return std::unexpected("Unsupported export format.");

	const bool stripGContainer = (format != ExportFormat::Jpeg);
	const codecs::PreparedMetadata meta = FormatCodec::prepareMetadata(metaOpts, doc.primary.width, doc.primary.height,
	                                                                   doc.geometry.orientation, stripGContainer);
	return codec->encode(dstPath, doc, settings, meta);
}

bool ImageCodec::formatPreservesGainMap(ExportFormat format) noexcept
{
	const FormatCodec * codec = codecForExportFormat(format);
	return codec && codec->preservesGainMap();
}

bool ImageCodec::isFormatWritable(ExportFormat format) noexcept
{
	if (format == ExportFormat::SameAsSource)
		return true;
	const FormatCodec * codec = codecForExportFormat(format);
	return codec && codec->supportsEncode();
}

const QStringList & ImageCodec::supportedReadExtensions()
{
	static const QStringList kExts = {
	    QStringLiteral("jxl"),  QStringLiteral("jpg"),  QStringLiteral("jpeg"), QStringLiteral("avif"),
	    QStringLiteral("heic"), QStringLiteral("heif"), QStringLiteral("hif"),  QStringLiteral("png"),
	    QStringLiteral("webp"), QStringLiteral("svg"),  QStringLiteral("svgz"),
	};
	return kExts;
}

QString ImageCodec::openFileDialogFilter()
{
	return QStringLiteral("Images (*.jxl *.jpg *.jpeg *.avif *.heic *.heif *.hif *.png *.webp *.svg *.svgz);;"
	                      "JPEG XL (*.jxl);;JPEG (*.jpg *.jpeg);;AVIF (*.avif);;HEIC (*.heic *.heif *.hif);;"
	                      "PNG (*.png);;WebP (*.webp);;SVG (*.svg *.svgz);;All Files (*)");
}

QString ImageCodec::saveFileDialogFilter()
{
	return QStringLiteral("Images (*.jxl *.jpg *.jpeg *.avif *.heic *.heif *.png *.webp);;"
	                      "JPEG XL (*.jxl);;JPEG (*.jpg *.jpeg);;AVIF (*.avif);;HEIC (*.heic *.heif);;"
	                      "PNG (*.png);;WebP (*.webp);;All Files (*)");
}

} // namespace clona
