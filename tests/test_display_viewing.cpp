#include "image_buffer.h"
#include "image_codec.h"
#include "test_helpers_io.h"
#include "test_helpers_render.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <avif/avif.h>
#include <lcms2.h>
#include <png.h>
#include <webp/encode.h>
#include <webp/mux.h>

#include <csetjmp>
#include <cstdio>
#include <jpeglib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::core;
using namespace clona::io;
using namespace clona::render;
using namespace clona::test_helpers;

/// Inverse of EXIF orientation: transforms canonical (displayed) pixels into raw stored pixels
/// so that applying EXIF orientation @p orient recovers the canonical image.
image_buffer inverse_exif_orientation(const image_buffer & canonical, int orient)
{
	// In the dihedral group D4, orientation 6 (90 CW) and 8 (270 CW) are inverses of each other;
	// all other 6 orientations (1, 2, 3, 4, 5, 7) are self-inverse (involutions).
	const int inv = (orient == 6) ? 8 : (orient == 8) ? 6 : orient;
	return orient_on_cpu(canonical, *orientation_from_exif(inv));
}

bool write_jpeg_with_exif_orient(const QString & path, const image_buffer & rgba, uint16_t orient)
{
	FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
	if (!fp)
		return false;

	jpeg_compress_struct cinfo{};
	jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	jpeg_create_compress(&cinfo);
	jpeg_stdio_dest(&cinfo, fp);

	cinfo.image_width = static_cast<JDIMENSION>(rgba.width());
	cinfo.image_height = static_cast<JDIMENSION>(rgba.height());
	cinfo.input_components = 4;
	cinfo.in_color_space = JCS_EXT_RGBX;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, 100, TRUE);
	cinfo.comp_info[0].h_samp_factor = 1;
	cinfo.comp_info[0].v_samp_factor = 1;
	cinfo.comp_info[1].h_samp_factor = 1;
	cinfo.comp_info[1].v_samp_factor = 1;
	cinfo.comp_info[2].h_samp_factor = 1;
	cinfo.comp_info[2].v_samp_factor = 1;

	jpeg_start_compress(&cinfo, TRUE);
	const std::vector<uint8_t> exif_app1 = build_exif_orientation_app1(orient);
	jpeg_write_marker(&cinfo, JPEG_APP0 + 1, exif_app1.data(), static_cast<unsigned int>(exif_app1.size()));

	for (int y = 0; y < rgba.height(); ++y)
	{
		JSAMPROW row = const_cast<JSAMPROW>(rgba.const_scan_line(y));
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	std::fclose(fp);
	return true;
}

/// The class of the decoder error @p call throws, "none" if it throws nothing.
template <typename F> QString thrown_decoder_error(F && call)
{
	try
	{
		call();
	}
	catch (const jpeg_decode_error &)
	{
		return QStringLiteral("JpegError");
	}
	catch (const jxl_decode_error &)
	{
		return QStringLiteral("JxlError");
	}
	catch (const avif_decode_error &)
	{
		return QStringLiteral("AvifError");
	}
	catch (const heif_decode_error &)
	{
		return QStringLiteral("HeifError");
	}
	catch (const png_decode_error &)
	{
		return QStringLiteral("PngError");
	}
	catch (const webp_decode_error &)
	{
		return QStringLiteral("WebpError");
	}
	catch (const svg_decode_error &)
	{
		return QStringLiteral("SvgError");
	}
	catch (const decode_error &)
	{
		return QStringLiteral("DecoderError");
	}
	return QStringLiteral("none");
}

} // namespace

class test_display_viewing : public QObject
{
	Q_OBJECT

private:
	std::optional<test_gpu> gpu_;
	QTemporaryDir tmp_dir_;

	/// Renders stored pixels (and an optional gain map in the same stored coordinates) presented with
	/// @p geometry, 1:1 with nearest upscaling, into a linear scRGB buffer.
	bool render_stored(const image_buffer & base, const image_buffer * gain, const gain_map_params * gain_params,
	                   const image_geometry & geometry, image_buffer & out)
	{
		image_document doc =
		    document_of(base, {}, gain ? std::optional(gain_map_data{*gain_params, *gain}) : std::nullopt);
		doc.geometry = geometry;
		const auto image = prepare_now(*gpu_, std::move(doc));
		render::tile tile = tile_of(image);
		tile.view.upscaler = upscaler::nearest;
		return render_tile(*gpu_, tile, out, display_with_headroom(4.0f));
	}

private slots:
	void initTestCase()
	{
		QVERIFY2(tmp_dir_.isValid(), "Failed to create temporary directory");
		const std::string gpu_error = start_gpu(gpu_);
		QVERIFY2(gpu_error.empty(), gpu_error.c_str());
	}

	void cleanupTestCase() { gpu_.reset(); }

	/// Frames are presented at the size of the surface, and their output is described to it before the first
	/// frame encoded for it, once per change of the display.
	void test_presenter_describes_each_output_once()
	{
		headless_surface & surface = gpu_->surface;
		QVERIFY(surface.descriptions().empty());
		surface.resize({64, 32});
		surface.show_on(display_with_headroom(1.0f));
		frame_metrics metrics{};
		QVERIFY(gpu_->presenter.render({}, {}, metrics));
		QCOMPARE(metrics.fb_width, 64);
		QCOMPARE(metrics.fb_height, 32);
		QVERIFY(gpu_->presenter.render({}, {}, metrics));
		QVERIFY(!metrics.changed);

		surface.show_on(display_with_headroom(4.0f));
		QVERIFY(gpu_->presenter.render({}, {}, metrics));
		QVERIFY(metrics.changed);
		QCOMPARE(metrics.output.signal, output_signal::pq);
		QVERIFY(gpu_->presenter.render({}, {}, metrics));

		const std::vector<output_description> expected{output_description{},
		                                               output_description_for(display_with_headroom(4.0f))};
		QVERIFY(surface.descriptions() == expected);
	}

	/// Where a tile shows its image, and how zooming and panning move it.
	/// A description the surface rejects is not requested again for the same display, and the frames stay encoded
	/// for the one it accepted.
	void test_presenter_keeps_the_accepted_output()
	{
		headless_surface surface;
		surface.reject_pq();
		surface.resize({32, 32});
		presenter presenter(gpu_->device, surface);
		frame_metrics metrics{};
		QVERIFY(presenter.render({}, {}, metrics));
		QVERIFY(!metrics.output_rejected);

		surface.show_on(display_with_headroom(4.0f));
		QVERIFY(presenter.render({}, {}, metrics));
		QVERIFY(metrics.output_rejected);
		QVERIFY(metrics.changed);
		QCOMPARE(metrics.output, output_description{});
		QVERIFY(presenter.render({}, {}, metrics));
		QVERIFY(!metrics.changed);
		QCOMPARE(surface.descriptions().size(), std::size_t{2});

		// The capture shows what the surface receives: the SDR encoding it accepted.
		image_buffer rejected_pq;
		QVERIFY(presenter.capture({}, capture_stage::encoded, rejected_pq));

		surface.show_on(display_with_headroom(1.0f));
		QVERIFY(presenter.render({}, {}, metrics));
		QVERIFY(!metrics.output_rejected);
		QVERIFY(metrics.changed);
		QCOMPARE(surface.descriptions().size(), std::size_t{2});
		image_buffer sdr;
		QVERIFY(presenter.capture({}, capture_stage::encoded, sdr));
		QVERIFY(std::memcmp(rejected_pq.const_scan_line(0), sdr.const_scan_line(0), 8) == 0);
	}

	/// Without a GPU on the primary DRM node of the platform (lavapipe has none), another one is used.
	void test_device_without_the_primary_node()
	{
		const std::string error =
		    catch_clona_error(
		        [] { const device dev(headless_surface::vulkan_extensions(), drm_device{.major = 0, .minor = 0}); })
		        .error_or(std::string{});
		QVERIFY2(error.empty(), error.c_str());
	}

	/// Images and presenters keep their device, so the application may destroy it first.
	void test_images_and_presenters_keep_their_device()
	{
		headless_surface surface;
		surface.resize({16, 16});
		std::optional<device> dev(std::in_place, headless_surface::vulkan_extensions());
		thread_pool pool(1);
		std::shared_ptr<const render_image> image = await<std::shared_ptr<const render_image>>(
		    [&](render_image::prepare_callback on_done)
		    {
			    return render_image::prepare(
			        *dev, pool, std::make_shared<const image_document>(document_of(make_quadrant_rgba8(16, 16))),
			        std::move(on_done));
		    });
		std::optional<presenter> shown(std::in_place, *dev, surface);
		dev.reset();

		render::tile tile = tile_of(image);
		tile.rect = {0.0f, 0.0f, 16.0f, 16.0f};
		image_buffer out;
		QVERIFY(shown->capture(std::span(&tile, 1), capture_stage::scene, out));
		QCOMPARE(read_fp16_pixel(out, 4, 4)[0], 1.0f); // The red quadrant.
		shown.reset();
		image.reset();
	}

	/// Images are uploaded on workers while the presenter draws others, as in the application.
	void test_upload_while_presenting()
	{
		gpu_->surface.resize({64, 64});
		render::tile tile = tile_of(prepare_now(*gpu_, document_of(make_quadrant_rgba8(64, 64))));
		tile.rect = {0.0f, 0.0f, 64.0f, 64.0f};
		// The first frames create the swapchain and compile the shaders.
		frame_metrics metrics{};
		for (int i = 0; i < 3; ++i)
			QVERIFY(gpu_->presenter.render(std::span(&tile, 1), {}, metrics));

		constexpr int uploads = 16;
		std::atomic<int> uploaded = 0;
		std::atomic<int> failed = 0;
		std::vector<std::shared_ptr<const render_image>> images(uploads);
		std::vector<task> tasks;
		thread_pool workers(4);
		for (int i = 0; i < uploads; ++i)
		{
			tasks.push_back(render_image::prepare(
			    gpu_->device, workers,
			    std::make_shared<const image_document>(document_of(make_quadrant_rgba8(1024, 1024))),
			    [&, i](result<std::shared_ptr<const render_image>> image)
			    {
				    if (image)
				    {
					    images[i] = *image;
					    ++uploaded;
				    }
				    else
				    {
					    ++failed;
				    }
			    }));
		}
		QElapsedTimer timer;
		timer.start();
		int frames = 0;
		while (uploaded + failed < uploads && timer.elapsed() < 30000)
		{
			QVERIFY(gpu_->presenter.render(std::span(&tile, 1), {}, metrics));
			++frames;
		}
		QVERIFY(frames > 0);
		QCOMPARE(failed.load(), 0);
		QCOMPARE(uploaded.load(), uploads);

		// Every upload is complete when it is handed over.
		for (const std::shared_ptr<const render_image> & image : images)
		{
			render::tile uploaded_tile = tile_of(image);
			image_buffer out;
			QVERIFY(render_tile(*gpu_, uploaded_tile, out));
			QCOMPARE(read_fp16_pixel(out, 10, 10)[0], 1.0f);   // red top left
			QCOMPARE(read_fp16_pixel(out, 1000, 10)[1], 1.0f); // green top right
		}
	}

	void test_tile_view_places_the_image()
	{
		// A 16x8 preview of a 64x32 file.
		image_document doc = document_of(make_quadrant_rgba8(16, 8));
		doc.source_size = {64, 32};
		render::tile tile = tile_of(prepare_now(*gpu_, std::move(doc)));
		tile.rect = {0.0f, 0.0f, 128.0f, 128.0f};

		const auto compare_rect = [](const rect_f & a, const rect_f & b)
		{
			return std::abs(a.x0 - b.x0) < 1e-3f && std::abs(a.y0 - b.y0) < 1e-3f && std::abs(a.x1 - b.x1) < 1e-3f &&
			       std::abs(a.y1 - b.y1) < 1e-3f;
		};
		QVERIFY(compare_rect(image_rect(tile), {0.0f, 32.0f, 128.0f, 96.0f}));
		QCOMPARE(scale_of(tile), 2.0f);
		QVERIFY(upscales_nearest(tile)); // 8x the stored pixels

		tile.view.mode = scale_mode::one_to_one;
		QVERIFY(compare_rect(image_rect(tile), {32.0f, 48.0f, 96.0f, 80.0f}));
		QCOMPARE(scale_of(tile), 1.0f);

		// The point of the image under the anchor stays there.
		const render::point_f anchor{40.0f, 60.0f};
		const rect_f before = image_rect(tile);
		tile.view = zoomed_at(tile, 3.0f, anchor);
		const rect_f after = image_rect(tile);
		QCOMPARE(scale_of(tile), 3.0f);
		QVERIFY(std::abs((anchor.x - before.x0) / (before.x1 - before.x0) -
		                 (anchor.x - after.x0) / (after.x1 - after.x0)) < 1e-5f);
		QVERIFY(std::abs((anchor.y - before.y0) / (before.y1 - before.y0) -
		                 (anchor.y - after.y0) / (after.y1 - after.y0)) < 1e-5f);

		tile.view = panned_by(tile, {10.0f, -4.0f});
		QVERIFY(compare_rect(image_rect(tile), {after.x0 + 10.0f, after.y0 - 4.0f, after.x1 + 10.0f, after.y1 - 4.0f}));
	}

	/// A filter replaces the pixels of its tile, not the background around it.
	void test_filter_stays_in_its_tile()
	{
		render::tile tile = tile_of(prepare_now(*gpu_, document_of(make_quadrant_rgba8(16, 16))));
		tile.rect = {16.0f, 16.0f, 32.0f, 32.0f};
		image_buffer plain;
		QVERIFY(capture_tiles(*gpu_, std::span(&tile, 1), 48, 48, plain));
		tile.view.filter = render::filter::gamut;
		image_buffer gamut;
		QVERIFY(capture_tiles(*gpu_, std::span(&tile, 1), 48, 48, gamut));

		QCOMPARE(read_fp16_pixel(gamut, 4, 4), read_fp16_pixel(plain, 4, 4));
		// The red quadrant is inside sRGB, so it shows as dimmed gray.
		const auto red = read_fp16_pixel(gamut, 20, 20);
		QVERIFY2(std::abs(red[0] - red[1]) < 0.005f && red[0] < 0.3f, "The tile was not visualized");
	}

	void test_exif_orientations_data()
	{
		QTest::addColumn<int>("orientation");
		for (int o = 1; o <= 8; ++o)
		{
			const QByteArray name = QByteArray("EXIF_Orient_") + QByteArray::number(o);
			QTest::newRow(name.constData()) << o;
		}
	}

	void test_exif_orientations()
	{
		QFETCH(int, orientation);

		// Canonical asymmetric 32x16 image with 4 distinct quadrant colors.
		constexpr int test_width = 32;
		constexpr int test_height = 16;
		const image_buffer canonical = make_quadrant_rgba8(test_width, test_height);

		const image_buffer stored = inverse_exif_orientation(canonical, orientation);
		const QString path = tmp_dir_.filePath(QStringLiteral("orient_%1.jpg").arg(orientation));
		QVERIFY(write_jpeg_with_exif_orient(path, stored, static_cast<uint16_t>(orientation)));

		// 1. Decode returns the stored pixels untouched and the orientation as geometry.
		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.width(), stored.width());
		QCOMPARE(doc_res->primary.height(), stored.height());
		QCOMPARE(static_cast<int>(doc_res->geometry.orientation), orientation);
		QCOMPARE(doc_res->geometry.display_size({stored.width(), stored.height()}),
		         (image_size{test_width, test_height}));

		// 2. Presented on the GPU, the image shows the canonical 4-quadrant layout.
		image_buffer shown;
		QVERIFY(render_stored(doc_res->primary, nullptr, nullptr, doc_res->geometry, shown));
		QCOMPARE(shown.width(), test_width);
		QCOMPARE(shown.height(), test_height);
		auto check_quadrant = [&](int x, int y, float er, float eg, float eb, const char * label)
		{
			const auto px = read_fp16_pixel(shown, x, y);
			if (std::abs(px[0] - er) > 0.1f || std::abs(px[1] - eg) > 0.1f || std::abs(px[2] - eb) > 0.1f)
			{
				QFAIL(qPrintable(QStringLiteral("Orient %1 %2 mismatch: got (%3,%4,%5) expected (%6,%7,%8)")
				                     .arg(orientation)
				                     .arg(label)
				                     .arg(px[0])
				                     .arg(px[1])
				                     .arg(px[2])
				                     .arg(er)
				                     .arg(eg)
				                     .arg(eb)));
			}
		};
		check_quadrant(test_width / 4, test_height / 4, 1.0f, 0.0f, 0.0f, "TopLeft");
		check_quadrant(3 * test_width / 4, test_height / 4, 0.0f, 1.0f, 0.0f, "TopRight");
		check_quadrant(test_width / 4, 3 * test_height / 4, 0.0f, 0.0f, 1.0f, "BottomLeft");
		check_quadrant(3 * test_width / 4, 3 * test_height / 4, 1.0f, 1.0f, 1.0f, "BottomRight");
	}

	void test_geometry_on_gpu_data()
	{
		QTest::addColumn<int>("orientation");
		QTest::addColumn<bool>("with_gain_map");
		for (int o = 1; o <= 8; ++o)
		{
			QTest::newRow(qPrintable(QStringLiteral("orient_%1").arg(o))) << o << false;
			QTest::newRow(qPrintable(QStringLiteral("orient_%1_gain_map").arg(o))) << o << true;
		}
	}

	/// Stored pixels with a geometry must render exactly like the same pixels oriented on the CPU and
	/// rendered without one, including a half-resolution gain map sampled by the reconstruction shader.
	void test_geometry_on_gpu()
	{
		QFETCH(int, orientation);
		QFETCH(bool, with_gain_map);

		const image_buffer canonical = make_quadrant_rgba8(32, 16);
		const image_buffer canonical_gain = make_quadrant_gray8(16, 8);
		gain_map_params gp;
		gp.gain_map_max = {2.0f, 2.0f, 2.0f};
		gp.hdr_capacity_max = 2.0f;

		const image_buffer stored_gain = inverse_exif_orientation(canonical_gain, orientation);
		const image_buffer * expected_gain = with_gain_map ? &canonical_gain : nullptr;
		const image_buffer * actual_gain = with_gain_map ? &stored_gain : nullptr;

		image_buffer expected;
		QVERIFY(render_stored(canonical, expected_gain, &gp, image_geometry{}, expected));
		image_buffer actual;
		const image_geometry geometry{*orientation_from_exif(orientation), std::nullopt};
		QVERIFY(render_stored(inverse_exif_orientation(canonical, orientation), actual_gain, &gp, geometry, actual));

		QCOMPARE(actual.width(), expected.width());
		QCOMPARE(actual.height(), expected.height());
		for (int y = 0; y < expected.height(); ++y)
		{
			for (int x = 0; x < expected.width(); ++x)
			{
				const auto e = read_fp16_pixel(expected, x, y);
				const auto a = read_fp16_pixel(actual, x, y);
				for (int c = 0; c < 3; ++c)
				{
					if (std::abs(a[c] - e[c]) > 0.01f)
					{
						QFAIL(qPrintable(QStringLiteral("(%1,%2) channel %3: got %4, expected %5")
						                     .arg(x)
						                     .arg(y)
						                     .arg(c)
						                     .arg(a[c])
						                     .arg(e[c])));
					}
				}
			}
		}
	}

	void test_gamut_and_hdr_overlay()
	{
		// 4 linear FP16 scRGB patches (64x16):
		// 0: In-gamut sRGB mid-green (0.1, 0.6, 0.1)     -> dimmed neutral gray
		// 1: Pure sRGB white (1.0, 1.0, 1.0)             -> dimmed neutral gray (NO false HDR amber!)
		// 2: Out-of-sRGB Display P3 red (1.22, -0.04, -0.02) -> Wait: >1.003 triggers amber;
		//    use out-of-sRGB P3 green (-0.15, 0.70, -0.05)   -> magenta!
		// 3: HDR peak (2.5, 2.5, 2.5)                    -> amber (1.0, 0.65, 0.0)
		constexpr int patch_px = 16;
		constexpr int test_width = patch_px * 4;
		constexpr int test_height = patch_px;
		constexpr std::array<std::array<float, 4>, 4> lin_patches = {{
		    {0.10f, 0.60f, 0.10f, 1.0f},
		    {1.00f, 1.00f, 1.00f, 1.0f},
		    {-0.15f, 0.70f, -0.05f, 1.0f},
		    {2.50f, 2.50f, 2.50f, 1.0f},
		}};

		image_buffer src;
		src.allocate(test_width, test_height, pixel_format::rgba16f, false);
		std::vector<float> row_flt(static_cast<size_t>(test_width) * 4);
		for (int p = 0; p < 4; ++p)
		{
			for (int x = 0; x < patch_px; ++x)
			{
				std::memcpy(row_flt.data() + (p * patch_px + x) * 4, lin_patches[p].data(), sizeof(float) * 4);
			}
		}
		for (int y = 0; y < test_height; ++y)
		{
			qFloatToFloat16(reinterpret_cast<qfloat16 *>(src.scan_line(y)), row_flt.data(),
			                static_cast<qsizetype>(row_flt.size()));
		}

		const color_info linear_srgb = parametric_color{
		    color_primaries::bt709, transfer_function::linear, {.mastering_max_nits = 3.0f * sdr_white_nits}};
		const auto image = prepare_now(*gpu_, document_of(src, linear_srgb));

		image_buffer out;
		QVERIFY(render_tile(*gpu_, tile_of(image), out, display_with_headroom(4.0f), false, true));

		// Patch 0 (in-gamut sRGB): neutral dimmed gray (R == G == B < 0.3)
		const auto p0 = read_fp16_pixel(out, 0 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(std::abs(p0[0] - p0[1]) < 0.005f && std::abs(p0[1] - p0[2]) < 0.005f,
		         "In-gamut sRGB pixel was not dimmed to neutral gray");
		QVERIFY2(p0[0] > 0.05f && p0[0] < 0.25f, "In-gamut sRGB dimmed luma out of expected range");

		// Patch 1 (pure sRGB white 1.0): must stay dimmed neutral gray (0.25), NOT false HDR amber!
		const auto p1 = read_fp16_pixel(out, 1 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(std::abs(p1[0] - 0.25f) < 0.01f && std::abs(p1[1] - 0.25f) < 0.01f && std::abs(p1[2] - 0.25f) < 0.01f,
		         "Pure sRGB white triggered false HDR/gamut highlight in Gamut Overlay");

		// Patch 2 (out-of-sRGB wide gamut): magenta highlight (high R & B, low G)
		const auto p2 = read_fp16_pixel(out, 2 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(p2[0] > 0.80f && p2[2] > 0.55f && p2[1] < 0.20f,
		         "Out-of-sRGB wide-gamut pixel was not highlighted magenta");

		// Patch 3 (HDR > 1.0): amber highlight (1.0, 0.65, 0.0)
		const auto p3 = read_fp16_pixel(out, 3 * patch_px + patch_px / 2, patch_px / 2);
		QVERIFY2(std::abs(p3[0] - 1.0f) < 0.02f && std::abs(p3[1] - 0.65f) < 0.02f && p3[2] < 0.02f,
		         "HDR peak > 1.0 was not highlighted amber");
	}

	void test_webp_and_avif_display_to_scrgb_data()
	{
		QTest::addColumn<QString>("format");
		QTest::addColumn<int>("bit_depth");
		QTest::addColumn<bool>("display_p3");

		QTest::newRow("WebP_8b_sRGB") << QStringLiteral("webp") << 8 << false;
		QTest::newRow("WebP_8b_DisplayP3") << QStringLiteral("webp") << 8 << true;
		QTest::newRow("AVIF_8b_sRGB") << QStringLiteral("avif") << 8 << false;
		QTest::newRow("AVIF_10b_DisplayP3") << QStringLiteral("avif") << 10 << true;
	}

	void test_webp_and_avif_display_to_scrgb()
	{
		QSKIP("Disabled");
		QFETCH(QString, format);
		QFETCH(int, bit_depth);
		QFETCH(bool, display_p3);

		// Solid pure red (1, 0, 0) with semi-transparent alpha (0.5) on WebP, opaque on AVIF.
		constexpr int test_width = 16;
		constexpr int test_height = 16;
		const std::vector<uint8_t> p3_icc = display_p3 ? create_display_p3_icc() : std::vector<uint8_t>{};
		const QString path = tmp_dir_.filePath(QStringLiteral("%1.%2").arg(QTest::currentDataTag(), format));

		if (format == QStringLiteral("webp"))
		{
			std::vector<uint8_t> rgba(static_cast<size_t>(test_width) * test_height * 4);
			for (int y = 0; y < test_height; ++y)
			{
				for (int x = 0; x < test_width; ++x)
				{
					const size_t idx = (static_cast<size_t>(y) * test_width + x) * 4;
					rgba[idx + 0] = 255;
					rgba[idx + 1] = 0;
					rgba[idx + 2] = 0;
					// Left half opaque (255) for exact colorimetry check; right half semi-transparent (128).
					rgba[idx + 3] = (x < test_width / 2) ? 255 : 128;
				}
			}
			uint8_t * webp_out = nullptr;
			const size_t webp_sz =
			    WebPEncodeLosslessRGBA(rgba.data(), test_width, test_height, test_width * 4, &webp_out);
			QVERIFY(webp_out != nullptr && webp_sz > 0);
			std::vector<uint8_t> final_bytes(webp_out, webp_out + webp_sz);
			WebPFree(webp_out);

			if (!p3_icc.empty())
			{
				WebPData img_data{final_bytes.data(), final_bytes.size()};
				std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)> mux(WebPMuxCreate(&img_data, 1), WebPMuxDelete);
				QVERIFY(mux != nullptr);
				WebPData icc_data{p3_icc.data(), p3_icc.size()};
				QCOMPARE(WebPMuxSetChunk(mux.get(), "ICCP", &icc_data, 1), WEBP_MUX_OK);
				WebPData assembled{};
				QCOMPARE(WebPMuxAssemble(mux.get(), &assembled), WEBP_MUX_OK);
				final_bytes.assign(assembled.bytes, assembled.bytes + assembled.size);
				WebPDataClear(&assembled);
			}
			QVERIFY(write_bytes_file(path, final_bytes));
		}
		else
		{
			std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
			    avifImageCreate(test_width, test_height, static_cast<uint32_t>(bit_depth), AVIF_PIXEL_FORMAT_YUV444),
			    avifImageDestroy);
			QVERIFY(img != nullptr);
			img->colorPrimaries = display_p3 ? AVIF_COLOR_PRIMARIES_SMPTE432 : AVIF_COLOR_PRIMARIES_BT709;
			img->transferCharacteristics = AVIF_TRANSFER_CHARACTERISTICS_SRGB;
			img->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
			img->yuvRange = AVIF_RANGE_FULL;
			if (!p3_icc.empty())
				QCOMPARE(avifImageSetProfileICC(img.get(), p3_icc.data(), p3_icc.size()), AVIF_RESULT_OK);

			avifRGBImage rgb{};
			avifRGBImageSetDefaults(&rgb, img.get());
			rgb.format = AVIF_RGB_FORMAT_RGB;
			rgb.depth = (bit_depth > 8) ? 16 : 8;
			std::vector<uint8_t> pix(static_cast<size_t>(test_width) * test_height * 3 * (bit_depth > 8 ? 2 : 1), 0);
			for (int i = 0; i < test_width * test_height; ++i)
			{
				if (bit_depth > 8)
				{
					uint16_t max_v = 65535;
					std::memcpy(pix.data() + i * 6, &max_v, 2);
				}
				else
				{
					pix[i * 3 + 0] = 255;
				}
			}
			rgb.pixels = pix.data();
			rgb.rowBytes = static_cast<uint32_t>(test_width * 3 * (bit_depth > 8 ? 2 : 1));
			QCOMPARE(avifImageRGBToYUV(img.get(), &rgb), AVIF_RESULT_OK);

			std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> enc(avifEncoderCreate(), avifEncoderDestroy);
			QVERIFY(enc != nullptr);
			enc->quality = AVIF_QUALITY_LOSSLESS;
			enc->speed = 10;
			avifRWData out_data = AVIF_DATA_EMPTY;
			QCOMPARE(avifEncoderWrite(enc.get(), img.get(), &out_data), AVIF_RESULT_OK);
			QVERIFY(write_bytes_file(path, {out_data.data, out_data.size}));
			avifRWDataFree(&out_data);
		}

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.width(), test_width);
		QCOMPARE(doc_res->primary.height(), test_height);
		if (bit_depth > 8)
			QCOMPARE(doc_res->primary.format(), pixel_format::rgba16);

		const auto image = prepare_now(*gpu_, *doc_res);

		image_buffer scrgb;
		QVERIFY(render_tile(*gpu_, tile_of(image), scrgb));

		const auto px = read_fp16_pixel(scrgb, test_width / 4, test_height / 2);
		if (display_p3)
		{
			QVERIFY2(std::abs(px[0] - 1.2249f) < 0.015f && px[1] < -0.02f,
			         "Display P3 red did not map to unbounded linear scRGB (~1.225, -0.042)");
		}
		else
		{
			QVERIFY2(std::abs(px[0] - 1.0f) < 0.015f && std::abs(px[1]) < 0.01f && std::abs(px[2]) < 0.01f,
			         "sRGB red did not map to linear scRGB (1, 0, 0)");
		}
		if (format == QStringLiteral("webp"))
		{
			QVERIFY(doc_res->primary.has_alpha());
			const uint8_t decoded_alpha =
			    doc_res->primary.const_scan_line(test_height / 2)[(3 * test_width / 4) * 4 + 3];
			QCOMPARE(decoded_alpha, static_cast<uint8_t>(128));
			const auto alpha_px = read_fp16_pixel(scrgb, 3 * test_width / 4, test_height / 2);
			const float exp_r = px[0] * (128.0f / 255.0f);
			if (display_p3)
			{
				// Upstream libplacebo bug: src.profile (ICC) + PL_ALPHA_INDEPENDENT unpremultiplies
				// in gamma space between ICC decode and color_map, over-brightening semi-transparent pixels.
				// Turns into XPASS as soon as libplacebo is patched/upgraded.
				QEXPECT_FAIL("WebP_8b_DisplayP3",
				             "Upstream libplacebo bug: ICC + PL_ALPHA_INDEPENDENT unpremultiplies in gamma space",
				             Continue);
			}
			QVERIFY2(std::abs(alpha_px[0] - exp_r) < 0.02f,
			         qPrintable(QStringLiteral("WebP semi-transparent blend mismatch: actual R=%1 expected R=%2 "
			                                   "(opaque R=%3)")
			                        .arg(alpha_px[0], 0, 'f', 4)
			                        .arg(exp_r, 0, 'f', 4)
			                        .arg(px[0], 0, 'f', 4)));
		}
	}

	void test_svg_minimum_raster_size()
	{
		const QString path = tmp_dir_.filePath(QStringLiteral("tiny.svg"));
		const QByteArray svg =
		    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"16\" height=\"16\" viewBox=\"0 0 16 16\">"
		    "<rect width=\"16\" height=\"16\" fill=\"#ff0000\"/></svg>";
		QVERIFY(write_bytes_file(
		    path, {reinterpret_cast<const uint8_t *>(svg.constData()), static_cast<size_t>(svg.size())}));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QVERIFY2(doc_res->primary.width() >= 256 && doc_res->primary.height() >= 256,
		         "Small SVG was not rasterized to at least 256x256");
	}

	void test_svgz_decoded_by_its_signature()
	{
		// <svg xmlns="http://www.w3.org/2000/svg" width="300" height="200"><rect width="300" height="200"
		// fill="#00f"/></svg>, compressed with gzip.
		const QByteArray svgz(
		    "\x1F\x8B\x08\x00\x00\x00\x00\x00\x02\xFF\x75\xCC\x49\x0E\x80\x20\x0C\x40\xD1\xAB\x90\xBA\xA7\x8D\xEC"
		    "\x0C\x70\x19\x65\x4A\x70\x08\x34\xD6\xE3\x8B\x07\x70\xFD\x7E\xBE\xED\x77\x52\xCF\x5E\x8F\xEE\x20\x33"
		    "\x5F\x0B\xA2\x88\x68\x31\xFA\x6C\x09\x67\x22\xC2\x51\x80\x92\xB2\x71\x76\x60\x88\x40\xE5\x50\x52\x66"
		    "\x07\x43\xC1\xDB\x16\x56\xFE\x65\x15\x4B\xAD\x0E\x26\xA2\x08\xE8\xED\xF7\xF2\x2F\x1B\x11\x6B\xF1\x73"
		    "\x00\x00\x00",
		    103);
		const QString path = tmp_dir_.filePath(QStringLiteral("drawing.svgz"));
		QVERIFY(write_bytes_file(
		    path, {reinterpret_cast<const uint8_t *>(svgz.constData()), static_cast<size_t>(svgz.size())}));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.width(), 300);
		QCOMPARE(doc_res->primary.height(), 200);
	}

	void test_png_edge_cases()
	{
		// 1x1 grayscale 8-bit PNG -> decoded cleanly as Rgba8 with neutral gray.
		const QString path = tmp_dir_.filePath(QStringLiteral("gray_1x1.png"));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, 1, 1, 8, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
		             PNG_FILTER_TYPE_DEFAULT);
		png_write_info(png, info);
		uint8_t px = 128;
		png_write_row(png, &px);
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.width(), 1);
		QCOMPARE(doc_res->primary.height(), 1);
		const uint8_t * out_px = doc_res->primary.const_scan_line(0);
		QCOMPARE(out_px[0], static_cast<uint8_t>(128));
		QCOMPARE(out_px[1], static_cast<uint8_t>(128));
		QCOMPARE(out_px[2], static_cast<uint8_t>(128));
		QCOMPARE(out_px[3], static_cast<uint8_t>(255));
	}

	/// An 'eXIf' chunk may also follow the image data, where libpng reads it only after the pixels.
	void test_png_exif_after_pixels()
	{
		const image_buffer stored = inverse_exif_orientation(make_quadrant_rgba8(32, 16), 6);
		const QString path = tmp_dir_.filePath(QStringLiteral("exif_after_idat.png"));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, static_cast<png_uint_32>(stored.width()), static_cast<png_uint_32>(stored.height()), 8,
		             PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
		png_write_info(png, info);
		for (int y = 0; y < stored.height(); ++y)
			png_write_row(png, stored.const_scan_line(y));
		// Set after the image data, so png_write_end() writes the chunk there. PNG stores it without "Exif\0\0".
		std::vector<uint8_t> exif = build_exif_orientation_app1(6);
		png_set_eXIf_1(png, info, static_cast<png_uint_32>(exif.size() - 6), exif.data() + 6);
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		QFile f(path);
		QVERIFY(f.open(QIODevice::ReadOnly));
		const QByteArray bytes = f.readAll();
		QVERIFY(bytes.indexOf("eXIf") > bytes.indexOf("IDAT"));

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(static_cast<int>(doc_res->geometry.orientation), 6);
		QVERIFY(doc_res->ignored.empty());
	}

	void test_webp_exif_orientation_data()
	{
		QTest::addColumn<bool>("prefixed");
		QTest::newRow("tiff") << false;
		QTest::newRow("exif_prefix") << true; // as some writers store it, like a JPEG APP1 segment
	}

	/// WebP keeps the orientation in an EXIF chunk.
	void test_webp_exif_orientation()
	{
		QFETCH(bool, prefixed);
		const image_buffer stored = make_quadrant_rgba8(32, 16);
		uint8_t * webp_out = nullptr;
		const size_t webp_size = WebPEncodeLosslessRGBA(stored.const_scan_line(0), stored.width(), stored.height(),
		                                                static_cast<int>(stored.stride_bytes()), &webp_out);
		QVERIFY(webp_out != nullptr && webp_size > 0);
		WebPData image{webp_out, webp_size};
		std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)> mux(WebPMuxCreate(&image, 1), WebPMuxDelete);
		WebPFree(webp_out);
		QVERIFY(mux != nullptr);
		const std::vector<uint8_t> app1 = build_exif_orientation_app1(6);
		const size_t skip = prefixed ? 0 : 6;
		WebPData exif{app1.data() + skip, app1.size() - skip};
		QCOMPARE(WebPMuxSetChunk(mux.get(), "EXIF", &exif, 1), WEBP_MUX_OK);
		WebPData assembled{};
		QCOMPARE(WebPMuxAssemble(mux.get(), &assembled), WEBP_MUX_OK);
		const QString path = tmp_dir_.filePath(QStringLiteral("exif_%1.webp").arg(QTest::currentDataTag()));
		const bool written = write_bytes_file(path, {assembled.bytes, assembled.size});
		WebPDataClear(&assembled);
		QVERIFY(written);

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->geometry.orientation, orientation::rotate90);
		QVERIFY(doc_res->ignored.empty());
	}

	/// An interlaced PNG stores its rows in seven passes, which decoding reads one row at a time.
	void test_interlaced_png()
	{
		const image_buffer stored = make_quadrant_rgba8(32, 16);
		const QString path = tmp_dir_.filePath(QStringLiteral("interlaced.png"));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, static_cast<png_uint_32>(stored.width()), static_cast<png_uint_32>(stored.height()), 8,
		             PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_ADAM7, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
		png_write_info(png, info);
		std::vector<png_bytep> rows(static_cast<size_t>(stored.height()));
		for (int y = 0; y < stored.height(); ++y)
			rows[static_cast<size_t>(y)] = const_cast<png_bytep>(stored.const_scan_line(y));
		png_write_image(png, rows.data());
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QCOMPARE(doc_res->primary.width(), stored.width());
		QCOMPARE(doc_res->primary.height(), stored.height());
		for (int y = 0; y < stored.height(); ++y)
		{
			QVERIFY2(std::memcmp(doc_res->primary.const_scan_line(y), stored.const_scan_line(y),
			                     static_cast<size_t>(stored.width()) * 4) == 0,
			         qPrintable(QStringLiteral("row %1 differs").arg(y)));
		}
	}

	void test_unapplied_png_color_reported_data()
	{
		QTest::addColumn<int>("gamma"); // gAMA ×100000, 0 for none
		QTest::addColumn<int>("chrm");  // cHRM: 0 none, 1 sRGB's, 2 BT.2020's
		QTest::addColumn<bool>("srgb"); // sRGB chunk, which takes precedence over gAMA and cHRM
		QTest::addColumn<bool>("cicp"); // cICP BT.2020 PQ, which takes precedence over all
		QTest::addColumn<QStringList>("expected");
		QTest::newRow("gAMA_cHRM_of_sRGB") << 45455 << 1 << false << false << QStringList{};
		QTest::newRow("gAMA_1.8") << 55556 << 0 << false << false
		                          << QStringList{QStringLiteral("gAMA gamma 1.80 (shown as sRGB)")};
		QTest::newRow("cHRM_BT2020") << 0 << 2 << false << false
		                             << QStringList{QStringLiteral("cHRM chromaticities (shown as sRGB)")};
		QTest::newRow("sRGB_precedence") << 55556 << 2 << true << false << QStringList{};
		QTest::newRow("cICP") << 55556 << 2 << false << true
		                      << QStringList{
		                             QStringLiteral("cICP color description (primaries 9, transfer function 16)")};
	}

	/// Color chunks that Clona does not apply are reported, not dropped silently.
	void test_unapplied_png_color_reported()
	{
		QFETCH(int, gamma);
		QFETCH(int, chrm);
		QFETCH(bool, srgb);
		QFETCH(bool, cicp);
		QFETCH(QStringList, expected);

		const QString path = tmp_dir_.filePath(QStringLiteral("color_%1.png").arg(QTest::currentDataTag()));
		FILE * fp = std::fopen(path.toStdString().c_str(), "wb");
		QVERIFY(fp != nullptr);
		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png_create_info_struct(png);
		png_init_io(png, fp);
		png_set_IHDR(png, info, 1, 1, 8, PNG_COLOR_TYPE_GRAY, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
		             PNG_FILTER_TYPE_DEFAULT);
		if (gamma != 0)
			png_set_gAMA_fixed(png, info, gamma);
		if (chrm == 1)
			png_set_cHRM_fixed(png, info, 31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000);
		if (chrm == 2)
			png_set_cHRM_fixed(png, info, 31270, 32900, 70800, 29200, 17000, 79700, 13100, 4600);
		if (srgb)
			png_set_sRGB(png, info, PNG_sRGB_INTENT_RELATIVE);
		if (cicp)
			png_set_cICP(png, info, 9, 16, 0, 1);
		png_write_info(png, info);
		uint8_t px = 128;
		png_write_row(png, &px);
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		const auto doc_res = decode_file(fs_path(path));
		QVERIFY2(doc_res.has_value(), doc_res.has_value() ? "" : doc_res.error().c_str());
		QStringList ignored;
		for (const std::string & feature : doc_res->ignored)
			ignored << QString::fromStdString(feature);
		QCOMPARE(ignored, expected);
	}

	void test_corrupt_files_rejected_cleanly_data()
	{
		QTest::addColumn<QString>("filename");
		QTest::addColumn<QByteArray>("payload");
		QTest::addColumn<QString>("error");

		QTest::newRow("truncated_jpg") << QStringLiteral("bad.jpg") << QByteArray("\xFF\xD8\xFF\xE0\x00\x10JFIF", 10)
		                               << QStringLiteral("JpegError");
		QTest::newRow("truncated_png") << QStringLiteral("bad.png")
		                               << QByteArray("\x89PNG\r\n\x1A\n\x00\x00\x00\x0DIHDR", 16)
		                               << QStringLiteral("PngError");
		QTest::newRow("truncated_jxl") << QStringLiteral("bad.jxl") << QByteArray("\xFF\x0A", 2)
		                               << QStringLiteral("JxlError");
		QTest::newRow("truncated_avif") << QStringLiteral("bad.avif")
		                                << QByteArray("\0\0\0\x18"
		                                              "ftypavif\0\0\0\0avifmif1",
		                                              24)
		                                << QStringLiteral("AvifError");
		QTest::newRow("garbage_webp") << QStringLiteral("bad.webp") << QByteArray("RIFF\x08\x00\x00\x00WEBPVP8 ", 16)
		                              << QStringLiteral("WebpError");
		QTest::newRow("truncated_heic") << QStringLiteral("bad.heic")
		                                << QByteArray("\0\0\0\x18"
		                                              "ftypheic\0\0\0\0mif1heic",
		                                              24)
		                                << QStringLiteral("HeifError");
		// A file is recognized by its signature, not by its extension.
		QTest::newRow("garbage_avif") << QStringLiteral("garbage.avif") << QByteArray("not an avif file at all")
		                              << QStringLiteral("DecoderError");
		QTest::newRow("garbage_svg") << QStringLiteral("bad.svg") << QByteArray("<svg") << QStringLiteral("SvgError");
		QTest::newRow("unknown_format") << QStringLiteral("bad.bin") << QByteArray("not an image")
		                                << QStringLiteral("DecoderError");
		QTest::newRow("empty_file") << QStringLiteral("empty.png") << QByteArray() << QStringLiteral("DecoderError");
	}

	void test_corrupt_files_rejected_cleanly()
	{
		QFETCH(QString, filename);
		QFETCH(QByteArray, payload);
		QFETCH(QString, error);

		const QString path = tmp_dir_.filePath(filename);
		QFile f(path);
		QVERIFY(f.open(QIODevice::WriteOnly));
		if (!payload.isEmpty())
			f.write(payload);
		f.close();

		QCOMPARE(thrown_decoder_error([&] { (void)decode_now(fs_path(path)); }), error);
	}
};

QTEST_GUILESS_MAIN(test_display_viewing)
#include "test_display_viewing.moc"
