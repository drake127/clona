#pragma once

#include <QSettings>
#include <QString>

#include <algorithm>

namespace clona
{

/// Supported output image formats for Save As / Export.
enum class ExportFormat
{
	SameAsSource,
	Jxl,
	Jpeg,
	Png,
	Heic,
	Avif,
	Webp,
};

/// Color space handling applied during export across all output formats.
enum class ExportColorSpace
{
	KeepOriginal,
	ConvertToSrgb,
};

/// Persistent encoder and export defaults (configured in Settings -> Output and overridable in Save As).
struct ExportSettings
{
	ExportFormat defaultFormat = ExportFormat::SameAsSource;
	QString filenameSuffix = QStringLiteral("_edited");

	// Universal options
	ExportColorSpace colorSpace = ExportColorSpace::KeepOriginal;
	bool stripExif = false;
	bool stripIcc = false;

	// JPEG XL
	int jxlQuality = 90; ///< 1..100 (100 = lossless or use jxlLossless)
	int jxlEffort = 7;   ///< 1 (Lightning) .. 7 (Squirrel) .. 9 (Tortoise)
	bool jxlLossless = false;

	// JPEG (compatibility)
	int jpegQuality = 95; ///< 1..100
	bool jpegProgressive = true;

	// HEIC
	int heicQuality = 90; ///< 1..100
	bool heicLossless = false;

	// AVIF
	int avifQuality = 90; ///< 1..100
	bool avifLossless = false;

	// WebP
	int webpQuality = 90; ///< 1..100
	bool webpLossless = false;

	[[nodiscard]] static ExportSettings load()
	{
		QSettings s(QStringLiteral("clona"), QStringLiteral("clona"));
		ExportSettings cfg;
		const int fmt = s.value(QStringLiteral("output/defaultFormat"), static_cast<int>(cfg.defaultFormat)).toInt();
		if (fmt >= static_cast<int>(ExportFormat::SameAsSource) && fmt <= static_cast<int>(ExportFormat::Webp))
		{
			cfg.defaultFormat = static_cast<ExportFormat>(fmt);
		}
		cfg.filenameSuffix = s.value(QStringLiteral("output/filenameSuffix"), cfg.filenameSuffix).toString();

		const int cs = s.value(QStringLiteral("output/colorSpace"), static_cast<int>(cfg.colorSpace)).toInt();
		cfg.colorSpace = (cs == static_cast<int>(ExportColorSpace::ConvertToSrgb)) ? ExportColorSpace::ConvertToSrgb
		                                                                           : ExportColorSpace::KeepOriginal;
		cfg.stripExif = s.value(QStringLiteral("output/stripExif"), cfg.stripExif).toBool();
		cfg.stripIcc = s.value(QStringLiteral("output/stripIcc"), cfg.stripIcc).toBool();

		cfg.jxlQuality = std::clamp(s.value(QStringLiteral("output/jxlQuality"), cfg.jxlQuality).toInt(), 1, 100);
		cfg.jxlEffort = std::clamp(s.value(QStringLiteral("output/jxlEffort"), cfg.jxlEffort).toInt(), 1, 9);
		cfg.jxlLossless = s.value(QStringLiteral("output/jxlLossless"), cfg.jxlLossless).toBool();

		cfg.jpegQuality = std::clamp(s.value(QStringLiteral("output/jpegQuality"), cfg.jpegQuality).toInt(), 1, 100);
		cfg.jpegProgressive = s.value(QStringLiteral("output/jpegProgressive"), cfg.jpegProgressive).toBool();

		cfg.heicQuality = std::clamp(s.value(QStringLiteral("output/heicQuality"), cfg.heicQuality).toInt(), 1, 100);
		cfg.heicLossless = s.value(QStringLiteral("output/heicLossless"), cfg.heicLossless).toBool();

		cfg.avifQuality = std::clamp(s.value(QStringLiteral("output/avifQuality"), cfg.avifQuality).toInt(), 1, 100);
		cfg.avifLossless = s.value(QStringLiteral("output/avifLossless"), cfg.avifLossless).toBool();

		cfg.webpQuality = std::clamp(s.value(QStringLiteral("output/webpQuality"), cfg.webpQuality).toInt(), 1, 100);
		cfg.webpLossless = s.value(QStringLiteral("output/webpLossless"), cfg.webpLossless).toBool();
		return cfg;
	}

	void save() const
	{
		QSettings s(QStringLiteral("clona"), QStringLiteral("clona"));
		s.setValue(QStringLiteral("output/defaultFormat"), static_cast<int>(defaultFormat));
		s.setValue(QStringLiteral("output/filenameSuffix"), filenameSuffix);
		s.setValue(QStringLiteral("output/colorSpace"), static_cast<int>(colorSpace));
		s.setValue(QStringLiteral("output/stripExif"), stripExif);
		s.setValue(QStringLiteral("output/stripIcc"), stripIcc);

		s.setValue(QStringLiteral("output/jxlQuality"), jxlQuality);
		s.setValue(QStringLiteral("output/jxlEffort"), jxlEffort);
		s.setValue(QStringLiteral("output/jxlLossless"), jxlLossless);

		s.setValue(QStringLiteral("output/jpegQuality"), jpegQuality);
		s.setValue(QStringLiteral("output/jpegProgressive"), jpegProgressive);

		s.setValue(QStringLiteral("output/heicQuality"), heicQuality);
		s.setValue(QStringLiteral("output/heicLossless"), heicLossless);

		s.setValue(QStringLiteral("output/avifQuality"), avifQuality);
		s.setValue(QStringLiteral("output/avifLossless"), avifLossless);

		s.setValue(QStringLiteral("output/webpQuality"), webpQuality);
		s.setValue(QStringLiteral("output/webpLossless"), webpLossless);
	}
};

/// Returns canonical lowercase file extension for a concrete ExportFormat.
[[nodiscard]] inline QString extensionForFormat(ExportFormat fmt)
{
	switch (fmt)
	{
	case ExportFormat::Jxl:
		return QStringLiteral("jxl");
	case ExportFormat::Jpeg:
		return QStringLiteral("jpg");
	case ExportFormat::Png:
		return QStringLiteral("png");
	case ExportFormat::Heic:
		return QStringLiteral("heic");
	case ExportFormat::Avif:
		return QStringLiteral("avif");
	case ExportFormat::Webp:
		return QStringLiteral("webp");
	case ExportFormat::SameAsSource:
		return {};
	}
	return {};
}

/// Maps a file suffix (e.g. "jpg", "jxl", "heif") to an ExportFormat, or SameAsSource if unrecognized.
[[nodiscard]] inline ExportFormat formatFromExtension(const QString & suffix)
{
	const QString ext = suffix.toLower();
	if (ext == QStringLiteral("jxl"))
		return ExportFormat::Jxl;
	if (ext == QStringLiteral("jpg") || ext == QStringLiteral("jpeg"))
		return ExportFormat::Jpeg;
	if (ext == QStringLiteral("png"))
		return ExportFormat::Png;
	if (ext == QStringLiteral("heic") || ext == QStringLiteral("heif"))
		return ExportFormat::Heic;
	if (ext == QStringLiteral("avif"))
		return ExportFormat::Avif;
	if (ext == QStringLiteral("webp"))
		return ExportFormat::Webp;
	return ExportFormat::SameAsSource;
}

} // namespace clona
