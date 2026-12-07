#include "image_buffer.h"
#include "image_geometry.h"
#include "test_helpers.h"

#include <QFloat16>
#include <QtTest/QtTest>

#include <lcms2.h>

#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::core;
using test_helpers::unique_profile;

std::vector<uint8_t> build_rgb_icc(const cmsCIExyYTRIPLE & primaries, const char * description)
{
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	const cmsFloat64Number srgb_params[5] = {2.4, 1.0 / 1.055, 0.055 / 1.055, 1.0 / 12.92, 0.04045};
	cmsToneCurve * trc = cmsBuildParametricToneCurve(nullptr, 4, srgb_params);
	cmsToneCurve * curves[3] = {trc, trc, trc};
	unique_profile prof(cmsCreateRGBProfile(&d65, &primaries, curves));
	cmsFreeToneCurve(trc);

	if (description && *description)
	{
		cmsMLU * mlu = cmsMLUalloc(nullptr, 1);
		cmsMLUsetASCII(mlu, "en", "US", description);
		cmsWriteTag(prof.get(), cmsSigProfileDescriptionTag, mlu);
		cmsMLUfree(mlu);
	}

	cmsUInt32Number bytes_needed = 0;
	cmsSaveProfileToMem(prof.get(), nullptr, &bytes_needed);
	std::vector<uint8_t> icc(bytes_needed);
	cmsSaveProfileToMem(prof.get(), icc.data(), &bytes_needed);
	return icc;
}

image_buffer make2x3_rgba8_pattern()
{
	// 2x3 image with 6 distinct pixels:
	// (0,0)=R=10  (1,0)=R=20
	// (0,1)=R=30  (1,1)=R=40
	// (0,2)=R=50  (1,2)=R=60
	image_buffer buf;
	buf.allocate(2, 3, pixel_format::rgba8, true);
	for (int y = 0; y < 3; ++y)
	{
		uint8_t * row = buf.scan_line(y);
		for (int x = 0; x < 2; ++x)
		{
			const uint8_t tag = static_cast<uint8_t>((y * 2 + x + 1) * 10);
			row[x * 4 + 0] = tag;
			row[x * 4 + 1] = static_cast<uint8_t>(x * 100);
			row[x * 4 + 2] = static_cast<uint8_t>(y * 80);
			row[x * 4 + 3] = 200;
		}
	}
	return buf;
}

uint8_t px_red(const image_buffer & buf, int x, int y)
{
	return buf.const_scan_line(y)[x * 4 + 0];
}

/// Stored pixel coordinates that a display point samples, following libplacebo's semantics:
/// the (possibly mirrored) crop is rotated clockwise by @c clockwise_turns onto @p display_rect.
std::pair<float, float> sample_stored(const stored_sampling & s, rect_f display_rect, float px, float py)
{
	float u = (px - display_rect.x0) / (display_rect.x1 - display_rect.x0);
	float v = (py - display_rect.y0) / (display_rect.y1 - display_rect.y0);
	for (int i = 0; i < s.clockwise_turns; ++i)
	{
		// A clockwise turn maps normalized (u, v) to (1 - v, u); undo it.
		const float prev_u = v;
		const float prev_v = 1.0f - u;
		u = prev_u;
		v = prev_v;
	}
	return {s.crop.x0 + u * (s.crop.x1 - s.crop.x0), s.crop.y0 + v * (s.crop.y1 - s.crop.y0)};
}

/// Red value of the stored pixel that the center of display pixel (@p x, @p y) samples.
int sampled_red(const image_buffer & stored, const stored_sampling & s, rect_f display_rect, int x, int y)
{
	const auto [sx, sy] = sample_stored(s, display_rect, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f);
	return px_red(stored, static_cast<int>(std::floor(sx)), static_cast<int>(std::floor(sy)));
}

} // namespace

class test_image_buffer : public QObject
{
	Q_OBJECT

private slots:
	void test_allocate_and_copy_on_write()
	{
		image_buffer a;
		QVERIFY(a.is_empty());
		a.allocate(4, 3, pixel_format::rgba16f, true);
		QVERIFY(!a.is_empty());
		QCOMPARE(a.bpp(), 8);
		QVERIFY(a.is_float());
		QCOMPARE(a.stride_bytes(), size_t{32});
		QCOMPARE(a.size_in_bytes(), size_t{96});

		a.scan_line(0)[0] = 42;
		image_buffer b = a; // copies share the pixels
		QCOMPARE(std::as_const(a).raw_data(), std::as_const(b).raw_data());
		b.scan_line(0)[0] = 99; // until one of them writes
		QVERIFY(std::as_const(a).raw_data() != std::as_const(b).raw_data());
		QCOMPARE(a.const_scan_line(0)[0], uint8_t{42});
		QCOMPARE(b.const_scan_line(0)[0], uint8_t{99});
	}

	void test_exif_orientations_data()
	{
		QTest::addColumn<int>("orientation");
		QTest::addColumn<int>("exp_w");
		QTest::addColumn<int>("exp_h");
		QTest::addColumn<int>("exp_top_left");
		QTest::addColumn<int>("exp_top_right");
		QTest::addColumn<int>("exp_bot_left");

		QTest::newRow("1_identity") << 1 << 2 << 3 << 10 << 20 << 50;
		QTest::newRow("2_flip_h") << 2 << 2 << 3 << 20 << 10 << 60;
		QTest::newRow("3_rot_180") << 3 << 2 << 3 << 60 << 50 << 20;
		QTest::newRow("4_flip_v") << 4 << 2 << 3 << 50 << 60 << 10;
		QTest::newRow("5_transpose") << 5 << 3 << 2 << 10 << 50 << 20;
		QTest::newRow("6_rot_90_cw") << 6 << 3 << 2 << 50 << 10 << 60;
		QTest::newRow("7_transverse") << 7 << 3 << 2 << 60 << 20 << 50;
		QTest::newRow("8_rot_270_cw") << 8 << 3 << 2 << 20 << 60 << 10;
	}

	void test_exif_orientations()
	{
		QFETCH(int, orientation);
		QFETCH(int, exp_w);
		QFETCH(int, exp_h);
		QFETCH(int, exp_top_left);
		QFETCH(int, exp_top_right);
		QFETCH(int, exp_bot_left);

		const image_buffer out =
		    test_helpers::orient_on_cpu(make2x3_rgba8_pattern(), *orientation_from_exif(orientation));
		QCOMPARE(out.width(), exp_w);
		QCOMPARE(out.height(), exp_h);
		QCOMPARE(static_cast<int>(px_red(out, 0, 0)), exp_top_left);
		QCOMPARE(static_cast<int>(px_red(out, exp_w - 1, 0)), exp_top_right);
		QCOMPARE(static_cast<int>(px_red(out, 0, exp_h - 1)), exp_bot_left);
	}

	void test_geometry_matches_exif_orientation_data()
	{
		QTest::addColumn<int>("orientation");
		for (int o = 1; o <= 8; ++o)
			QTest::newRow(qPrintable(QStringLiteral("orientation_%1").arg(o))) << o;
	}

	void test_geometry_matches_exif_orientation()
	{
		QFETCH(int, orientation);

		const image_buffer stored = make2x3_rgba8_pattern();
		const image_buffer reference = test_helpers::orient_on_cpu(stored, *orientation_from_exif(orientation));
		const image_geometry geometry{*orientation_from_exif(orientation), std::nullopt};

		const auto [dw, dh] = geometry.display_size({stored.width(), stored.height()});
		QCOMPARE(dw, reference.width());
		QCOMPARE(dh, reference.height());

		// The whole image and a single-pixel view (as when zoomed in) must sample the same pixels.
		const rect_f whole{0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh)};
		const stored_sampling all = map_display_rect_to_stored(geometry, stored.width(), stored.height(), whole);
		for (int y = 0; y < dh; ++y)
		{
			for (int x = 0; x < dw; ++x)
			{
				QCOMPARE(sampled_red(stored, all, whole, x, y), static_cast<int>(px_red(reference, x, y)));

				const rect_f pixel{static_cast<float>(x), static_cast<float>(y), static_cast<float>(x + 1),
				                   static_cast<float>(y + 1)};
				const stored_sampling one =
				    map_display_rect_to_stored(geometry, stored.width(), stored.height(), pixel);
				QCOMPARE(sampled_red(stored, one, pixel, x, y), static_cast<int>(px_red(reference, x, y)));
			}
		}
	}

	void test_geometry_crop_before_orientation()
	{
		// Crop the right column (20, 40, 60 top to bottom), then rotate it 90° clockwise into a row.
		const image_buffer stored = make2x3_rgba8_pattern();
		const image_geometry geometry{orientation::rotate90, pixel_rect{1, 0, 1, 3}};
		QCOMPARE(geometry.display_size({stored.width(), stored.height()}), (image_size{3, 1}));

		const rect_f whole{0.0f, 0.0f, 3.0f, 1.0f};
		const stored_sampling s = map_display_rect_to_stored(geometry, stored.width(), stored.height(), whole);
		QCOMPARE(sampled_red(stored, s, whole, 0, 0), 60);
		QCOMPARE(sampled_red(stored, s, whole, 1, 0), 40);
		QCOMPARE(sampled_red(stored, s, whole, 2, 0), 20);
	}

	void test_compose_orientations()
	{
		const image_buffer pattern = make2x3_rgba8_pattern();
		for (int first = 1; first <= 8; ++first)
		{
			for (int second = 1; second <= 8; ++second)
			{
				const image_buffer twice =
				    test_helpers::orient_on_cpu(test_helpers::orient_on_cpu(pattern, *orientation_from_exif(first)),
					                            *orientation_from_exif(second));
				const orientation composed =
				    compose_orientations(*orientation_from_exif(first), *orientation_from_exif(second));
				const image_buffer once = test_helpers::orient_on_cpu(pattern, composed);
				QCOMPARE(once.width(), twice.width());
				QCOMPARE(once.height(), twice.height());
				for (int y = 0; y < once.height(); ++y)
				{
					for (int x = 0; x < once.width(); ++x)
					{
						QVERIFY2(px_red(once, x, y) == px_red(twice, x, y),
						         qPrintable(QStringLiteral("%1 then %2").arg(first).arg(second)));
					}
				}
			}
		}
	}

	void test_crop_displayed_after_rotation()
	{
		// Rotated 90° clockwise, the 2x3 pattern displays as 3x2; keep its right two display columns.
		const image_buffer stored = make2x3_rgba8_pattern();
		image_geometry geometry{orientation::rotate90, std::nullopt};
		crop_displayed(geometry, stored.width(), stored.height(), pixel_rect{1, 0, 2, 2});
		QCOMPARE(geometry.display_size({stored.width(), stored.height()}), (image_size{2, 2}));

		const image_buffer oriented = test_helpers::orient_on_cpu(stored, orientation::rotate90);
		const rect_f whole{0.0f, 0.0f, 2.0f, 2.0f};
		const stored_sampling s = map_display_rect_to_stored(geometry, stored.width(), stored.height(), whole);
		for (int y = 0; y < 2; ++y)
		{
			for (int x = 0; x < 2; ++x)
			{
				QCOMPARE(sampled_red(stored, s, whole, x, y), static_cast<int>(px_red(oriented, x + 1, y)));
			}
		}
	}

	void test_scale_crop()
	{
		image_geometry geometry{orientation::normal, pixel_rect{8, 4, 100, 50}};
		scale_crop(geometry, 400, 200, 200, 100);
		QCOMPARE(geometry.crop->x, 4);
		QCOMPARE(geometry.crop->y, 2);
		QCOMPARE(geometry.crop->width, 50);
		QCOMPARE(geometry.crop->height, 25);
	}

	/// The displayed size in pixels of the file scales the crop of a reduced decoding to the file first.
	void test_source_display_size()
	{
		const image_geometry geometry{orientation::rotate90, pixel_rect{10, 5, 40, 20}};
		QCOMPARE(source_display_size(geometry, {100, 50}, {400, 200}), (image_size{80, 160}));
		QCOMPARE(source_display_size(geometry, {100, 50}, {}), (image_size{20, 40}));
	}

	void test_orientation_from_exif()
	{
		QVERIFY(!orientation_from_exif(0).has_value());
		QVERIFY(!orientation_from_exif(9).has_value());
		QCOMPARE(*orientation_from_exif(6), orientation::rotate90);
	}

	void test_format_conversions()
	{
		image_buffer src;
		src.allocate(2, 1, pixel_format::rgba8, true);
		src.scan_line(0)[0] = 255;
		src.scan_line(0)[1] = 0;
		src.scan_line(0)[2] = 128;
		src.scan_line(0)[3] = 200;
		src.scan_line(0)[4] = 100;
		src.scan_line(0)[5] = 100;
		src.scan_line(0)[6] = 100;
		src.scan_line(0)[7] = 255;

		const image_buffer f16 = src.convert_to_rgba16f();
		QCOMPARE(f16.format(), pixel_format::rgba16f);
		float unpacked[4]{};
		qFloatFromFloat16(unpacked, reinterpret_cast<const qfloat16 *>(f16.const_scan_line(0)), 4);
		QVERIFY(std::abs(unpacked[0] - 1.0f) < 1e-3f);
		QVERIFY(std::abs(unpacked[1] - 0.0f) < 1e-3f);
		QVERIFY(std::abs(unpacked[2] - (128.0f / 255.0f)) < 2e-3f);

		const image_buffer u16 = f16.convert_to_rgba16();
		QCOMPARE(u16.format(), pixel_format::rgba16);
		const image_buffer back8 = u16.convert_to_rgba8();
		QCOMPARE(back8.format(), pixel_format::rgba8);
		QCOMPARE(back8.const_scan_line(0)[0], uint8_t{255});
		QCOMPARE(back8.const_scan_line(0)[2], uint8_t{128});
	}

	void test_downscale_to_fit()
	{
		image_buffer big;
		big.allocate(16, 8, pixel_format::rgba8, false);
		for (int y = 0; y < 8; ++y)
		{
			uint8_t * row = big.scan_line(y);
			for (int x = 0; x < 16; ++x)
			{
				row[x * 4 + 0] = 100;
				row[x * 4 + 1] = 150;
				row[x * 4 + 2] = 200;
				row[x * 4 + 3] = 255;
			}
		}
		const image_buffer small = big.downscale_to_fit(8, 2);
		QCOMPARE(small.width(), 4);
		QCOMPARE(small.height(), 2);
		QCOMPARE(small.format(), pixel_format::rgba8);
		QCOMPARE(small.const_scan_line(0)[0], uint8_t{100});
		QCOMPARE(small.const_scan_line(0)[1], uint8_t{150});
		QCOMPARE(small.const_scan_line(0)[2], uint8_t{200});
	}

	void test_icc_helpers()
	{
		constexpr cmsCIExyYTRIPLE p3 = {{0.680, 0.320, 1.0}, {0.265, 0.690, 1.0}, {0.150, 0.060, 1.0}};
		constexpr cmsCIExyYTRIPLE bt2020 = {{0.708, 0.292, 1.0}, {0.170, 0.797, 1.0}, {0.131, 0.046, 1.0}};
		constexpr cmsCIExyYTRIPLE bt709 = {{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};

		const auto p3_desc = build_rgb_icc(p3, "Display P3");
		QCOMPARE(QString::fromStdString(describe_color(icc_profile{p3_desc})), QStringLiteral("Display P3"));
		QCOMPARE(estimate_primaries(icc_profile{p3_desc}), color_primaries::display_p3);

		// Generic description still classifies gamut via chromaticity transform.
		const auto bt2020_generic = build_rgb_icc(bt2020, "Generic");
		QCOMPARE(estimate_primaries(icc_profile{bt2020_generic}), color_primaries::bt2020);
		QCOMPARE(estimate_primaries(icc_profile{build_rgb_icc(bt709, "Generic")}), color_primaries::bt709);
	}

	void test_document_holds_gain_map_params()
	{
		gain_map_params params;
		params.hdr_capacity_max = 2.34f;

		image_document doc;
		doc.primary.allocate(2, 2, pixel_format::rgba8, false);
		doc.gain_map = gain_map_data{params, {}};
		QVERIFY(doc.gain_map.has_value());
		QCOMPARE(doc.gain_map->params.hdr_capacity_max, 2.34f);
	}
};

QTEST_GUILESS_MAIN(test_image_buffer)
#include "test_image_buffer.moc"
