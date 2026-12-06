#include "iso_gain_map.h"

#include <QtTest/QtTest>

#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

Q_DECLARE_METATYPE(clona::core::GainMapParams)

namespace
{

using namespace clona;
using namespace clona::core;
using namespace clona::io;

} // namespace

class TestIsoGainMap : public QObject
{
	Q_OBJECT

private slots:
	void testIso214961MetadataRoundTrip_data()
	{
		QTest::addColumn<GainMapParams>("input");

		GainMapParams monoStd;
		monoStd.gainMapMin = {0.0f, 0.0f, 0.0f};
		monoStd.gainMapMax = {2.3f, 2.3f, 2.3f};
		monoStd.gamma = {1.0f, 1.0f, 1.0f};
		monoStd.hdrCapacityMin = 0.0f;
		monoStd.hdrCapacityMax = 2.3f;
		QTest::newRow("mono_standard") << monoStd;

		GainMapParams monoNeg;
		monoNeg.gainMapMin = {-0.5f, -0.5f, -0.5f};
		monoNeg.gainMapMax = {3.25f, 3.25f, 3.25f};
		monoNeg.gamma = {1.5f, 1.5f, 1.5f};
		monoNeg.offsetSdr = {0.02f, 0.02f, 0.02f};
		monoNeg.offsetHdr = {0.01f, 0.01f, 0.01f};
		monoNeg.hdrCapacityMin = 0.25f;
		monoNeg.hdrCapacityMax = 3.25f;
		QTest::newRow("mono_negative_min_custom_gamma") << monoNeg;

		GainMapParams multiCh;
		multiCh.gainMapMin = {-0.2f, 0.0f, 0.1f};
		multiCh.gainMapMax = {2.0f, 2.5f, 1.8f};
		multiCh.gamma = {1.0f, 1.2f, 0.9f};
		multiCh.offsetSdr = {0.01f, 0.02f, 0.03f};
		multiCh.offsetHdr = {0.015f, 0.025f, 0.035f};
		multiCh.hdrCapacityMin = 0.0f;
		multiCh.hdrCapacityMax = 2.5f;
		multiCh.isMultichannel = true;
		multiCh.useBaseColorSpace = false;
		QTest::newRow("multichannel_3ch") << multiCh;

		GainMapParams baseHdr = monoStd;
		baseHdr.baseIsHdr = true;
		baseHdr.hdrCapacityMin = 2.3f;
		baseHdr.hdrCapacityMax = 0.0f;
		QTest::newRow("base_is_hdr") << baseHdr;
	}

	void testIso214961MetadataRoundTrip()
	{
		QFETCH(GainMapParams, input);

		const auto serialized = serializeIso214961(input);
		QVERIFY2(serialized.has_value(), serialized ? "" : serialized.error().c_str());
		const std::vector<uint8_t> & blob = *serialized;
		QVERIFY(!blob.empty());

		const auto parsed = parseIso214961(blob);
		QVERIFY2(parsed.has_value(), "parseIso214961 failed on valid serialized metadata");

		for (int c = 0; c < 3; ++c)
		{
			QVERIFY(std::abs(parsed->gainMapMin[c] - input.gainMapMin[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->gainMapMax[c] - input.gainMapMax[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->gamma[c] - input.gamma[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->offsetSdr[c] - input.offsetSdr[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->offsetHdr[c] - input.offsetHdr[c]) < 1e-4f);
		}
		QVERIFY(std::abs(parsed->hdrCapacityMin - input.hdrCapacityMin) < 1e-4f);
		QVERIFY(std::abs(parsed->hdrCapacityMax - input.hdrCapacityMax) < 1e-4f);
		QCOMPARE(parsed->isMultichannel, input.isMultichannel);
		QCOMPARE(parsed->useBaseColorSpace, input.useBaseColorSpace);
		QCOMPARE(parsed->baseIsHdr, input.baseIsHdr);

		QVERIFY(!parseIso214961({}).has_value());
		QVERIFY(!parseIso214961(std::span<const uint8_t>(blob.data(), 4)).has_value());
		QVERIFY(!parseIso214961(std::span<const uint8_t>(blob.data(), blob.size() - 3)).has_value());
	}

	void testJhgmBoxRoundTrip()
	{
		GainMapParams gp;
		gp.gainMapMax = {2.5f, 2.5f, 2.5f};
		gp.hdrCapacityMax = 2.5f;
		const std::vector<uint8_t> iso = serializeIso214961(gp).value();
		const std::vector<uint8_t> fakeCodestream = {0xFF, 0x0A, 0x11, 0x22, 0x33, 0x44};

		const std::vector<uint8_t> box = serializeJhgmBox(iso, fakeCodestream);
		const auto parsed = parseJhgmBox(box);
		QVERIFY(parsed.has_value());
		QCOMPARE(parsed->isoMetadata.size(), iso.size());
		QCOMPARE(parsed->gainMapCodestream.size(), fakeCodestream.size());

		const auto parsedParams = parseIso214961(parsed->isoMetadata);
		QVERIFY(parsedParams.has_value());
		QVERIFY(std::abs(parsedParams->gainMapMax[0] - 2.5f) < 1e-4f);
		QVERIFY(!parseJhgmBox({}).has_value());
	}

	void testJpegApp2AndMpfRoundTrip()
	{
		GainMapParams gp;
		gp.gainMapMax = {2.0f, 2.0f, 2.0f};
		gp.hdrCapacityMax = 2.0f;

		// Minimal primary JPEG: SOI + EOI, plus minimal secondary JPEG containing ISO APP2.
		std::vector<uint8_t> primary = {0xFF, 0xD8, 0xFF, 0xD9};
		std::vector<uint8_t> secondary = {0xFF, 0xD8, 0xFF, 0xD9};

		injectJpegApp2Segment(secondary, buildJpegIsoApp2Payload(serializeIso214961(gp).value()));
		const auto gmParams = parseJpegIsoApp2(secondary);
		QVERIFY(gmParams.has_value());
		QVERIFY(std::abs(gmParams->gainMapMax[0] - 2.0f) < 1e-4f);

		injectJpegUltraHdrApp2(primary, secondary.size());
		primary.insert(primary.end(), secondary.begin(), secondary.end());

		const auto secView = parseJpegMpfSecondary(primary);
		QVERIFY(secView.has_value());
		QCOMPARE(secView->size(), secondary.size());
		const auto gmFromMpf = parseJpegIsoApp2(*secView);
		QVERIFY(gmFromMpf.has_value());
		QVERIFY(std::abs(gmFromMpf->hdrCapacityMax - 2.0f) < 1e-4f);
	}
};

QTEST_GUILESS_MAIN(TestIsoGainMap)
#include "test_iso_gain_map.moc"
