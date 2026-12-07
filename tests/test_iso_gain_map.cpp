#include "iso_gain_map.h"

#include <QtTest/QtTest>

#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

Q_DECLARE_METATYPE(clona::core::gain_map_params)

namespace
{

using namespace clona;
using namespace clona::core;
using namespace clona::io;

} // namespace

class test_iso_gain_map : public QObject
{
	Q_OBJECT

private slots:
	void test_iso214961_metadata_round_trip_data()
	{
		QTest::addColumn<gain_map_params>("input");

		gain_map_params mono_std;
		mono_std.gain_map_min = {0.0f, 0.0f, 0.0f};
		mono_std.gain_map_max = {2.3f, 2.3f, 2.3f};
		mono_std.gamma = {1.0f, 1.0f, 1.0f};
		mono_std.hdr_capacity_min = 0.0f;
		mono_std.hdr_capacity_max = 2.3f;
		QTest::newRow("mono_standard") << mono_std;

		gain_map_params mono_neg;
		mono_neg.gain_map_min = {-0.5f, -0.5f, -0.5f};
		mono_neg.gain_map_max = {3.25f, 3.25f, 3.25f};
		mono_neg.gamma = {1.5f, 1.5f, 1.5f};
		mono_neg.offset_sdr = {0.02f, 0.02f, 0.02f};
		mono_neg.offset_hdr = {0.01f, 0.01f, 0.01f};
		mono_neg.hdr_capacity_min = 0.25f;
		mono_neg.hdr_capacity_max = 3.25f;
		QTest::newRow("mono_negative_min_custom_gamma") << mono_neg;

		gain_map_params multi_ch;
		multi_ch.gain_map_min = {-0.2f, 0.0f, 0.1f};
		multi_ch.gain_map_max = {2.0f, 2.5f, 1.8f};
		multi_ch.gamma = {1.0f, 1.2f, 0.9f};
		multi_ch.offset_sdr = {0.01f, 0.02f, 0.03f};
		multi_ch.offset_hdr = {0.015f, 0.025f, 0.035f};
		multi_ch.hdr_capacity_min = 0.0f;
		multi_ch.hdr_capacity_max = 2.5f;
		multi_ch.is_multichannel = true;
		multi_ch.use_base_color_space = false;
		QTest::newRow("multichannel_3ch") << multi_ch;

		gain_map_params base_hdr = mono_std;
		base_hdr.base_is_hdr = true;
		base_hdr.hdr_capacity_min = 2.3f;
		base_hdr.hdr_capacity_max = 0.0f;
		QTest::newRow("base_is_hdr") << base_hdr;
	}

	void test_iso214961_metadata_round_trip()
	{
		QFETCH(gain_map_params, input);

		const auto serialized = serialize_iso214961(input);
		QVERIFY2(serialized.has_value(), serialized ? "" : serialized.error().c_str());
		const std::vector<uint8_t> & blob = *serialized;
		QVERIFY(!blob.empty());

		const auto parsed = parse_iso214961(blob);
		QVERIFY2(parsed.has_value(), "parseIso214961 failed on valid serialized metadata");

		for (int c = 0; c < 3; ++c)
		{
			QVERIFY(std::abs(parsed->gain_map_min[c] - input.gain_map_min[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->gain_map_max[c] - input.gain_map_max[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->gamma[c] - input.gamma[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->offset_sdr[c] - input.offset_sdr[c]) < 1e-4f);
			QVERIFY(std::abs(parsed->offset_hdr[c] - input.offset_hdr[c]) < 1e-4f);
		}
		QVERIFY(std::abs(parsed->hdr_capacity_min - input.hdr_capacity_min) < 1e-4f);
		QVERIFY(std::abs(parsed->hdr_capacity_max - input.hdr_capacity_max) < 1e-4f);
		QCOMPARE(parsed->is_multichannel, input.is_multichannel);
		QCOMPARE(parsed->use_base_color_space, input.use_base_color_space);
		QCOMPARE(parsed->base_is_hdr, input.base_is_hdr);

		QVERIFY(!parse_iso214961({}).has_value());
		QVERIFY(!parse_iso214961(std::span<const uint8_t>(blob.data(), 4)).has_value());
		QVERIFY(!parse_iso214961(std::span<const uint8_t>(blob.data(), blob.size() - 3)).has_value());
	}

	void test_jhgm_box_round_trip()
	{
		gain_map_params gp;
		gp.gain_map_max = {2.5f, 2.5f, 2.5f};
		gp.hdr_capacity_max = 2.5f;
		const std::vector<uint8_t> iso = serialize_iso214961(gp).value();
		const std::vector<uint8_t> fake_codestream = {0xFF, 0x0A, 0x11, 0x22, 0x33, 0x44};

		const std::vector<uint8_t> box = serialize_jhgm_box(iso, fake_codestream);
		const auto parsed = parse_jhgm_box(box);
		QVERIFY(parsed.has_value());
		QCOMPARE(parsed->iso_metadata.size(), iso.size());
		QCOMPARE(parsed->gain_map_codestream.size(), fake_codestream.size());

		const auto parsed_params = parse_iso214961(parsed->iso_metadata);
		QVERIFY(parsed_params.has_value());
		QVERIFY(std::abs(parsed_params->gain_map_max[0] - 2.5f) < 1e-4f);
		QVERIFY(!parse_jhgm_box({}).has_value());
	}

	void test_jpeg_app2_and_mpf_round_trip()
	{
		gain_map_params gp;
		gp.gain_map_max = {2.0f, 2.0f, 2.0f};
		gp.hdr_capacity_max = 2.0f;

		// Minimal primary JPEG: SOI + EOI, plus minimal secondary JPEG containing ISO APP2.
		std::vector<uint8_t> primary = {0xFF, 0xD8, 0xFF, 0xD9};
		std::vector<uint8_t> secondary = {0xFF, 0xD8, 0xFF, 0xD9};

		inject_jpeg_app2_segment(secondary, build_jpeg_iso_app2_payload(serialize_iso214961(gp).value()));
		const auto gm_params = parse_jpeg_iso_app2(secondary);
		QVERIFY(gm_params.has_value());
		QVERIFY(std::abs(gm_params->gain_map_max[0] - 2.0f) < 1e-4f);

		inject_jpeg_ultra_hdr_app2(primary, secondary.size());
		primary.insert(primary.end(), secondary.begin(), secondary.end());

		const auto sec_view = parse_jpeg_mpf_secondary(primary);
		QVERIFY(sec_view.has_value());
		QCOMPARE(sec_view->size(), secondary.size());
		const auto gm_from_mpf = parse_jpeg_iso_app2(*sec_view);
		QVERIFY(gm_from_mpf.has_value());
		QVERIFY(std::abs(gm_from_mpf->hdr_capacity_max - 2.0f) < 1e-4f);
	}
};

QTEST_GUILESS_MAIN(test_iso_gain_map)
#include "test_iso_gain_map.moc"
