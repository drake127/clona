#include "export_settings.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers.h"
#include "vulkan_renderer.h"

#include <QTemporaryDir>
#include <QtTest/QtTest>

namespace
{

using namespace clona;

} // namespace

class TestCodecRoundtrip : public QObject
{
	Q_OBJECT

private:
	VulkanRenderer m_renderer;
	QTemporaryDir m_tmpDir;

private slots:
	void initTestCase()
	{
		QVERIFY2(m_tmpDir.isValid(), "Failed to create temporary directory");
		if (!m_renderer.initHeadless())
		{
			QSKIP("No Vulkan device available for headless codec round-trip tests");
		}
	}

	void cleanupTestCase() { m_renderer.shutdown(); }

	void testExportSettingsDefaultsAndExtensions()
	{
		const ExportSettings def{};
		QCOMPARE(def.defaultFormat, ExportFormat::SameAsSource);
		QCOMPARE(def.colorSpace, ExportColorSpace::KeepOriginal);
		QCOMPARE(extensionForFormat(ExportFormat::Jxl), QStringLiteral("jxl"));
		QCOMPARE(extensionForFormat(ExportFormat::Jpeg), QStringLiteral("jpg"));
		QCOMPARE(extensionForFormat(ExportFormat::Png), QStringLiteral("png"));
		QCOMPARE(extensionForFormat(ExportFormat::Heic), QStringLiteral("heic"));
		QCOMPARE(extensionForFormat(ExportFormat::Avif), QStringLiteral("avif"));
		QCOMPARE(extensionForFormat(ExportFormat::Webp), QStringLiteral("webp"));
		QCOMPARE(formatFromExtension(QStringLiteral("JPEG")), ExportFormat::Jpeg);
		QCOMPARE(formatFromExtension(QStringLiteral("heif")), ExportFormat::Heic);
		QCOMPARE(formatFromExtension(QStringLiteral("unknown")), ExportFormat::SameAsSource);
		QVERIFY(ImageCodec::isFormatWritable(ExportFormat::SameAsSource));
	}

	void testEncodeRejectsEmptyImage()
	{
		ImageDocument emptyDoc;
		const QString outPath = m_tmpDir.filePath(QStringLiteral("empty.jpg"));
		const auto res = ImageCodec::encode(outPath, emptyDoc, ExportFormat::Jpeg, ExportSettings{});
		QVERIFY(!res.has_value());
	}
};

QTEST_GUILESS_MAIN(TestCodecRoundtrip)
#include "test_codec_roundtrip.moc"
