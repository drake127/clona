#include "export_settings.h"
#include "image_buffer.h"
#include "image_codec.h"
#include "iso_gain_map.h"
#include "test_helpers_exif.h"
#include "test_helpers_io.h"
#include "test_helpers_render.h"
#include "vulkan_renderer.h"

#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <avif/avif.h>
#include <libheif/heif.h>
#include <libheif/heif_properties.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using namespace clona;
using namespace clona::core;
using namespace clona::io;
using namespace clona::render;
using namespace clona::test_helpers;

constexpr int test_width = 32;
constexpr int test_height = 16;

image_document make_solid_red_doc(bool display_p3_icc, bool with_alpha = false, uint8_t alpha = 255)
{
	image_document doc;
	doc.primary.allocate(test_width, test_height, pixel_format::rgba8, with_alpha);
	for (int y = 0; y < test_height; ++y)
	{
		uint8_t * row = doc.primary.scan_line(y);
		for (int x = 0; x < test_width; ++x)
		{
			row[x * 4 + 0] = 255;
			row[x * 4 + 1] = 0;
			row[x * 4 + 2] = 0;
			row[x * 4 + 3] = with_alpha ? alpha : 255;
		}
	}
	if (display_p3_icc)
		doc.color = icc_profile{create_display_p3_icc()};
	return doc;
}

image_document make_ultra_hdr_red_doc()
{
	image_document doc = make_solid_red_doc(/*displayP3Icc=*/true, false);
	gain_map_data gm;
	gm.image.allocate(test_width, test_height, pixel_format::gray8, false);
	for (int y = 0; y < test_height; ++y)
	{
		uint8_t * row = gm.image.scan_line(y);
		for (int x = 0; x < test_width; ++x)
		{
			row[x] = 255;
		}
	}
	gm.params.gain_map_min = {0.0f, 0.0f, 0.0f};
	gm.params.gain_map_max = {2.0f, 2.0f, 2.0f};
	gm.params.gamma = {1.0f, 1.0f, 1.0f};
	gm.params.offset_sdr = {0.0f, 0.0f, 0.0f};
	gm.params.offset_hdr = {0.0f, 0.0f, 0.0f};
	gm.params.hdr_capacity_min = 0.0f;
	gm.params.hdr_capacity_max = 2.0f;
	gm.params.use_base_color_space = true;
	doc.gain_map = std::move(gm);
	return doc;
}

void render_and_check_red(vulkan_renderer & r, const image_document & doc, bool expect_display_p3,
                          bool apply_gain_map = false)
{
	scoped_gpu_tex prim_tex{r, {}};
	QVERIFY(r.upload_texture(doc.primary, prim_tex.tex));

	scoped_gpu_tex gm_tex{r, {}};
	if (apply_gain_map && doc.gain_map)
	{
		QVERIFY(r.upload_texture(doc.gain_map->image, gm_tex.tex));
	}

	tile_draw tile = tile_with_color(prim_tex.tex, doc.color);
	tile.gain_map_tex = (apply_gain_map && doc.gain_map) ? &gm_tex.tex : nullptr;
	tile.gain_map_params = (apply_gain_map && doc.gain_map) ? &doc.gain_map->params : nullptr;

	image_buffer scrgb;
	const float headroom = apply_gain_map ? 4.0f : 1.0f;
	QVERIFY(render_tile(r, tile, scrgb, display_with_headroom(headroom)));

	const auto px = read_fp16_pixel(scrgb, test_width / 2, test_height / 2);
	const float gain = apply_gain_map ? 4.0f : 1.0f;
	const float alpha_scale =
	    doc.primary.has_alpha()
	        ? (static_cast<float>(doc.primary.const_scan_line(test_height / 2)[(test_width / 2) * 4 + 3]) / 255.0f)
	        : 1.0f;
	const float scale = gain * alpha_scale;
	if (expect_display_p3)
	{
		QVERIFY2(std::abs(px[0] - 1.22494f * scale) < 0.06f * scale && px[1] < -0.02f * scale,
		         qPrintable(QStringLiteral("Expected Display P3 scRGB red (R~%1, G<0), got (%2, %3, %4)")
		                        .arg(1.22494f * scale, 0, 'f', 3)
		                        .arg(px[0], 0, 'f', 3)
		                        .arg(px[1], 0, 'f', 3)
		                        .arg(px[2], 0, 'f', 3)));
	}
	else
	{
		QVERIFY2(std::abs(px[0] - 1.0f * scale) < 0.03f * scale && std::abs(px[1]) < 0.02f * scale &&
		             std::abs(px[2]) < 0.02f * scale,
		         qPrintable(QStringLiteral("Expected sRGB scRGB red (%1, 0, 0), got (%2, %3, %4)")
		                        .arg(scale, 0, 'f', 3)
		                        .arg(px[0], 0, 'f', 3)
		                        .arg(px[1], 0, 'f', 3)
		                        .arg(px[2], 0, 'f', 3)));
	}
}

/// Writes a gray HEIC with an 'nclx' color description of the code points @p cp and @p tc. Returns an error
/// message, which is "No HEVC encoder" when libheif has none.
std::string write_heic_with_nclx(const QString & path, int cp, int tc)
{
	std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
	heif_encoder * encoder = nullptr;
	if (heif_context_get_encoder_for_format(ctx.get(), heif_compression_HEVC, &encoder).code != heif_error_Ok)
	{
		return "No HEVC encoder";
	}
	std::unique_ptr<heif_encoder, decltype(&heif_encoder_release)> encoder_guard(encoder, heif_encoder_release);
	heif_image * img = nullptr;
	if (heif_image_create(test_width, test_height, heif_colorspace_RGB, heif_chroma_interleaved_RGB, &img).code !=
	    heif_error_Ok)
	{
		return "heif_image_create failed";
	}
	std::unique_ptr<heif_image, decltype(&heif_image_release)> img_guard(img, heif_image_release);
	if (heif_image_add_plane(img, heif_channel_interleaved, test_width, test_height, 8).code != heif_error_Ok)
	{
		return "heif_image_add_plane failed";
	}
	size_t stride = 0;
	uint8_t * plane = heif_image_get_plane2(img, heif_channel_interleaved, &stride);
	for (int y = 0; y < test_height; ++y)
		std::memset(plane + static_cast<size_t>(y) * stride, 128, static_cast<size_t>(test_width) * 3);
	heif_color_profile_nclx * nclx = heif_nclx_color_profile_alloc();
	nclx->color_primaries = static_cast<heif_color_primaries>(cp);
	nclx->transfer_characteristics = static_cast<heif_transfer_characteristics>(tc);
	const heif_error set = heif_image_set_nclx_color_profile(img, nclx);
	heif_nclx_color_profile_free(nclx);
	if (set.code != heif_error_Ok)
		return "heif_image_set_nclx_color_profile failed";
	// libheif writes the image's nclx only when given options.
	std::unique_ptr<heif_encoding_options, decltype(&heif_encoding_options_free)> options(heif_encoding_options_alloc(),
	                                                                                      heif_encoding_options_free);
	if (heif_context_encode_image(ctx.get(), img, encoder, options.get(), nullptr).code != heif_error_Ok)
	{
		return "heif_context_encode_image failed";
	}
	if (heif_context_write_to_file(ctx.get(), path.toLocal8Bit().constData()).code != heif_error_Ok)
	{
		return "heif_context_write_to_file failed";
	}
	return {};
}

} // namespace

class test_codec_roundtrip : public QObject
{
	Q_OBJECT

private:
	vulkan_renderer renderer_;
	QTemporaryDir tmp_dir_;

private slots:
	void initTestCase()
	{
		QVERIFY2(tmp_dir_.isValid(), "Failed to create temporary directory");
		QVERIFY2(renderer_.init_headless(), "No Vulkan device available (a software one such as lavapipe suffices)");
	}

	void cleanupTestCase() { renderer_.shutdown(); }

	void test_format_extensions()
	{
		// The format table is known at compile time.
		static_assert(format_of(export_format::jxl).extensions.front() == "jxl");
		static_assert(format_of(export_format::jpeg).extensions.front() == "jpg");
		static_assert(format_of(export_format::png).extensions.front() == "png");
		static_assert(format_of(export_format::heic).extensions.front() == "heic");
		static_assert(format_of(export_format::avif).extensions.front() == "avif");
		static_assert(format_of(export_format::webp).extensions.front() == "webp");
		static_assert(format_from_extension("JPEG") == export_format::jpeg);
		static_assert(format_from_extension("heif") == export_format::heic);
		static_assert(!format_from_extension("unknown"));
		static_assert(!format_from_extension("svg")); // read, not written
		static_assert(format_of(export_format::jpeg).stores_gain_map && !format_of(export_format::png).stores_gain_map);
	}

	void test_encode_rejects_empty_image()
	{
		image_document empty_doc;
		const QString out_path = tmp_dir_.filePath(QStringLiteral("empty.jpg"));
		QVERIFY_THROWS_EXCEPTION(encode_error,
		                         encode_now(fs_path(out_path), empty_doc, export_format::jpeg, export_settings{}));
	}

	void test_missing_file_reports_the_file_error_data()
	{
		QTest::addColumn<QString>("filename");
		QTest::newRow("PNG") << QStringLiteral("missing.png");
		QTest::newRow("SVG") << QStringLiteral("missing.svg");
	}

	void test_missing_file_reports_the_file_error()
	{
		QFETCH(QString, filename);
		const std::filesystem::path path = fs_path(tmp_dir_.filePath(filename));
		try
		{
			(void)decode_now(path);
			QFAIL("decode() succeeded on a missing file");
		}
		catch (const file_error & e)
		{
			QCOMPARE(e.code(), std::errc::no_such_file_or_directory);
			QCOMPARE(e.path(), path);
		}
	}

	void test_geometry_round_trip_data()
	{
		QTest::addColumn<int>("format");
		QTest::addColumn<int>("orientation");
		const std::pair<const char *, export_format> formats[] = {
		    {"JPEG", export_format::jpeg}, {"JXL", export_format::jxl}, {"HEIC", export_format::heic},
		    {"AVIF", export_format::avif}, {"PNG", export_format::png}, {"WebP", export_format::webp},
		};
		for (const auto & [name, fmt] : formats)
		{
			for (int o = 1; o <= 8; ++o)
			{
				QTest::newRow(qPrintable(QStringLiteral("%1_orient_%2").arg(QLatin1StringView(name)).arg(o)))
				    << static_cast<int>(fmt) << o;
			}
		}
	}

	/// Encoding writes the geometry in the format's own way and decoding returns it unchanged,
	/// together with the stored (not re-oriented) pixels.
	void test_geometry_round_trip()
	{
		QFETCH(int, format);
		QFETCH(int, orientation);
		const auto fmt = static_cast<export_format>(format);

		image_document src;
		src.primary = make_quadrant_rgba8(32, 16);
		src.geometry.orientation = *orientation_from_exif(orientation);

		const QString path = tmp_dir_.filePath(
		    QStringLiteral("geometry_%1.%2")
		        .arg(QTest::currentDataTag(), QString::fromLatin1(format_of(fmt).extensions.front())));
		export_settings cfg{};
		cfg.jpeg_quality = 100;
		cfg.heic_lossless = true;
		cfg.avif_lossless = true;
		const auto enc = encode_file(fs_path(path), src, fmt, cfg);
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
		{
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		}
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(static_cast<int>(dec->geometry.orientation), orientation);
		// Some formats pad the stored pixels and crop them back (HEVC aligns HEIC to its block size), so
		// compare what is presented: the orientation, the cropped size and the pixels inside the crop.
		const pixel_rect shown =
		    dec->geometry.crop.value_or(pixel_rect{0, 0, dec->primary.width(), dec->primary.height()});
		QCOMPARE(shown.width, src.primary.width());
		QCOMPARE(shown.height, src.primary.height());

		const image_buffer got = dec->primary.convert_to_rgba8();
		for (const auto [x, y] : {std::pair{8, 4}, std::pair{24, 4}, std::pair{8, 12}, std::pair{24, 12}})
		{
			for (int c = 0; c < 3; ++c)
			{
				const int expected = src.primary.const_scan_line(y)[x * 4 + c];
				const int actual = got.const_scan_line(shown.y + y)[(shown.x + x) * 4 + c];
				QVERIFY2(std::abs(actual - expected) <= 16,
				         qPrintable(QStringLiteral("(%1,%2) channel %3: got %4, expected %5")
				                        .arg(x)
				                        .arg(y)
				                        .arg(c)
				                        .arg(actual)
				                        .arg(expected)));
			}
		}
	}

	void test_heif_geometry_matches_libheif_data()
	{
		QTest::addColumn<int>("orientation");
		for (int o = 1; o <= 8; ++o)
			QTest::newRow(qPrintable(QStringLiteral("orient_%1").arg(o))) << o;
	}

	/// libheif writes the orientation as 'irot'/'imir' and pads the image to the HEVC block size with a
	/// 'clap'. The stored pixels presented with the decoded geometry must equal libheif's own transformed
	/// decode, and exporting to a format without crop support writes just the presented region.
	void test_heif_geometry_matches_libheif()
	{
		QFETCH(int, orientation);

		image_document src;
		src.primary = make_quadrant_rgba8(32, 16);
		src.geometry.orientation = *orientation_from_exif(orientation);
		const QString path = tmp_dir_.filePath(QStringLiteral("libheif_%1.heic").arg(orientation));
		export_settings cfg{};
		cfg.heic_lossless = true;
		const auto enc = encode_file(fs_path(path), src, export_format::heic, cfg);
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
		{
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		}
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY2(dec->geometry.crop.has_value(), "Expected the encoder's padding 'clap'");
		const image_buffer presented = present_on_cpu(dec->primary.convert_to_rgba8(), dec->geometry);

		// Reference: libheif applying the transformations itself.
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		QVERIFY(heif_context_read_from_file(ctx.get(), path.toLocal8Bit().constData(), nullptr).code == heif_error_Ok);
		heif_image_handle * handle = nullptr;
		QVERIFY(heif_context_get_primary_image_handle(ctx.get(), &handle).code == heif_error_Ok);
		std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> handle_guard(
		    handle, heif_image_handle_release);
		heif_image * img = nullptr;
		QVERIFY(heif_decode_image(handle, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGBA, nullptr).code ==
		        heif_error_Ok);
		std::unique_ptr<heif_image, decltype(&heif_image_release)> img_guard(img, heif_image_release);
		int stride = 0;
		const uint8_t * plane = heif_image_get_plane_readonly(img, heif_channel_interleaved, &stride);
		QCOMPARE(presented.width(), heif_image_get_width(img, heif_channel_interleaved));
		QCOMPARE(presented.height(), heif_image_get_height(img, heif_channel_interleaved));
		for (int y = 0; y < presented.height(); ++y)
		{
			QVERIFY2(std::memcmp(presented.const_scan_line(y), plane + static_cast<size_t>(y) * stride,
			                     static_cast<size_t>(presented.width()) * 4) == 0,
			         qPrintable(QStringLiteral("Row %1 differs from libheif's transformed decode").arg(y)));
		}

		// JPEG cannot store a crop: exporting writes the presented region and keeps the orientation.
		const QString jpeg_path = tmp_dir_.filePath(QStringLiteral("libheif_%1.jpg").arg(orientation));
		export_settings jpeg_cfg{};
		jpeg_cfg.jpeg_quality = 100;
		const auto reenc = encode_file(fs_path(jpeg_path), *dec, export_format::jpeg, jpeg_cfg);
		QVERIFY2(reenc.has_value(), reenc.has_value() ? "" : reenc.error().c_str());
		const auto jpeg = decode_file(fs_path(jpeg_path));
		QVERIFY2(jpeg.has_value(), jpeg.has_value() ? "" : jpeg.error().c_str());
		QCOMPARE(jpeg->primary.width(), dec->geometry.crop->width);
		QCOMPARE(jpeg->primary.height(), dec->geometry.crop->height);
		QVERIFY(!jpeg->geometry.crop.has_value());
		QCOMPARE(static_cast<int>(jpeg->geometry.orientation), orientation);
	}

	/// AVIF transformations apply in the order MIAF requires: 'clap' on the stored pixels, then 'irot', then
	/// 'imir'.
	void test_avif_crop_and_orientation()
	{
		const image_buffer stored = make_quadrant_rgba8(32, 16);
		std::unique_ptr<avifImage, decltype(&avifImageDestroy)> img(
		    avifImageCreate(32, 16, 8, AVIF_PIXEL_FORMAT_YUV444), avifImageDestroy);
		QVERIFY(img);
		avifRGBImage rgb{};
		avifRGBImageSetDefaults(&rgb, img.get());
		rgb.format = AVIF_RGB_FORMAT_RGBA;
		rgb.pixels = const_cast<uint8_t *>(stored.raw_data());
		rgb.rowBytes = static_cast<uint32_t>(stored.stride_bytes());
		QCOMPARE(avifImageRGBToYUV(img.get(), &rgb), AVIF_RESULT_OK);

		const avifCropRect rect{8, 4, 16, 8};
		avifDiagnostics diag{};
		QVERIFY(avifCleanApertureBoxFromCropRect(&img->clap, &rect, 32, 16, &diag));
		img->irot.angle = 1; // 90° anti-clockwise
		img->imir.axis = 1;  // then exchange left and right
		img->transformFlags = AVIF_TRANSFORM_CLAP | AVIF_TRANSFORM_IROT | AVIF_TRANSFORM_IMIR;

		std::unique_ptr<avifEncoder, decltype(&avifEncoderDestroy)> encoder(avifEncoderCreate(), avifEncoderDestroy);
		QVERIFY(encoder);
		encoder->quality = AVIF_QUALITY_LOSSLESS;
		avifRWData out = AVIF_DATA_EMPTY;
		QCOMPARE(avifEncoderWrite(encoder.get(), img.get(), &out), AVIF_RESULT_OK);
		const QString path = tmp_dir_.filePath(QStringLiteral("clap_irot_imir.avif"));
		const bool written = write_bytes_file(path, std::span<const uint8_t>(out.data, out.size));
		avifRWDataFree(&out);
		QVERIFY(written);

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.width(), 32);
		QCOMPARE(dec->primary.height(), 16);
		QVERIFY(dec->geometry.crop.has_value());
		QCOMPARE(dec->geometry.crop->x, 8);
		QCOMPARE(dec->geometry.crop->y, 4);
		QCOMPARE(dec->geometry.crop->width, 16);
		QCOMPARE(dec->geometry.crop->height, 8);
		// Rotating 90° anti-clockwise moves the top-left corner to the bottom left, mirroring left-right then to
		// the bottom right: the top-left and bottom-right corners swap, a transverse.
		QCOMPARE(static_cast<int>(dec->geometry.orientation), static_cast<int>(orientation::transverse));

		QCOMPARE(dec->geometry.display_width(dec->primary.width(), dec->primary.height()), 8);
		QCOMPARE(dec->geometry.display_height(dec->primary.width(), dec->primary.height()), 16);
	}

	void test_jpeg_color_space_round_trip_data()
	{
		QTest::addColumn<bool>("display_p3");
		QTest::newRow("JPEG_sRGB") << false;
		QTest::newRow("JPEG_DisplayP3") << true;
	}

	void test_jpeg_color_space_round_trip()
	{
		QFETCH(bool, display_p3);
		QVERIFY(format_of(export_format::jpeg).stores_gain_map);

		const image_document src = make_solid_red_doc(display_p3);
		const QString path = tmp_dir_.filePath(QStringLiteral("%1.jpg").arg(QTest::currentDataTag()));
		export_settings cfg{};
		cfg.jpeg_quality = 100;
		cfg.jpeg_progressive = false;

		const auto enc = encode_file(fs_path(path), src, export_format::jpeg, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(estimate_primaries(dec->color), display_p3 ? color_primaries::display_p3 : color_primaries::bt709);
		render_and_check_red(renderer_, *dec, display_p3);
	}

	void test_jpeg_ultra_hdr_gain_map_round_trip()
	{
		const image_document src = make_ultra_hdr_red_doc();
		const QString path = tmp_dir_.filePath(QStringLiteral("uhdr_roundtrip.jpg"));
		export_settings cfg{};
		cfg.jpeg_quality = 100;

		const auto enc = encode_file(fs_path(path), src, export_format::jpeg, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gain_map.has_value());
		QCOMPARE(estimate_primaries(dec->color), color_primaries::display_p3);
		render_and_check_red(renderer_, *dec, /*expectDisplayP3=*/true, /*applyGainMap=*/true);
	}

	void test_region_fits_displayed_image_data()
	{
		QTest::addColumn<int>("format");
		QTest::newRow("JPEG") << static_cast<int>(export_format::jpeg); // reduced by libjpeg
		QTest::newRow("PNG") << static_cast<int>(export_format::png);
		QTest::newRow("WebP") << static_cast<int>(export_format::webp);
	}

	/// The region is given as displayed: a 32x16 image turned upright is 16x32, so it fits into 8x16 at half its
	/// size. The document keeps the size of the image in the file.
	void test_region_fits_displayed_image()
	{
		QFETCH(int, format);
		const auto fmt = static_cast<export_format>(format);
		image_document src;
		src.primary = make_quadrant_rgba8(32, 16);
		src.geometry.orientation = orientation::rotate90;
		const QString path = tmp_dir_.filePath(
		    QStringLiteral("region_%1.%2")
		        .arg(QTest::currentDataTag(), QString::fromLatin1(format_of(fmt).extensions.front())));
		const auto enc = encode_file(fs_path(path), src, fmt, export_settings{});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path), image_region{{8, 16}});
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->geometry.orientation, orientation::rotate90);
		QCOMPARE(dec->primary.width(), 16);
		QCOMPARE(dec->primary.height(), 8);
		QCOMPARE(dec->source_size, (image_size{32, 16}));

		QVERIFY_THROWS_EXCEPTION(std::invalid_argument, (void)decode_now(fs_path(path), image_region{{0, 16}}));
	}

	void test_exif_info()
	{
		const image_metadata metadata(build_exif(false), {}, {});
		const exif_info & exif = metadata.exif();
		QCOMPARE(exif.make, std::string("Clona"));
		QCOMPARE(exif.model, std::string("Test Camera"));
		QCOMPARE(exif.software, std::string("Clona Tests"));
		QCOMPARE(exif.lens, std::string("50mm F1.8"));
		QCOMPARE(exif.captured, std::string("2026:12:07 10:20:30"));
		QVERIFY(exif.exposure_time && std::abs(*exif.exposure_time - 1.0 / 250.0) < 1e-12);
		QCOMPARE(exif.f_number, std::optional(2.8f));
		QCOMPARE(exif.focal_length, std::optional(50.0f));
		QCOMPARE(exif.focal_length_35mm, std::optional(75));
		QCOMPARE(exif.iso, std::optional(400u));
		QVERIFY(exif.exposure_bias && std::abs(*exif.exposure_bias + 1.0f / 3.0f) < 1e-6f);
	}

	/// Aperture and exposure time are derived from their APEX values when the plain tags are missing.
	void test_exif_info_from_apex()
	{
		const image_metadata metadata(build_exif(true), {}, {});
		QCOMPARE(metadata.exif().exposure_time, std::optional(1.0 / 256.0));
		QVERIFY(metadata.exif().f_number && std::abs(*metadata.exif().f_number - 2.828f) < 1e-3f);
	}

	void test_unparsable_exif_throws()
	{
		QVERIFY_THROWS_EXCEPTION(metadata_error, image_metadata(std::vector<uint8_t>{'n', 'o', 'n', 'e'}, {}, {}));
	}

	void test_metadata_round_trip_data()
	{
		QTest::addColumn<int>("format");
		QTest::addColumn<bool>("gain_map");
		const std::pair<const char *, export_format> formats[] = {
		    {"JPEG", export_format::jpeg}, {"JXL", export_format::jxl}, {"HEIC", export_format::heic},
		    {"AVIF", export_format::avif}, {"PNG", export_format::png}, {"WebP", export_format::webp},
		};
		for (const auto & [name, fmt] : formats)
			QTest::newRow(name) << static_cast<int>(fmt) << false;
		// Ultra HDR describes its gain map in XMP besides the image's own metadata.
		QTest::newRow("JPEG_gain_map") << static_cast<int>(export_format::jpeg) << true;
	}

	/// The metadata of a document is written with it and read back when it is decoded.
	void test_metadata_round_trip()
	{
		QFETCH(int, format);
		QFETCH(bool, gain_map);
		const auto fmt = static_cast<export_format>(format);
		image_document src = gain_map ? make_ultra_hdr_red_doc() : make_solid_red_doc(false);
		src.metadata =
		    image_metadata(build_exif(false),
			               "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF "
			               "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"><rdf:Description "
			               "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" xmp:Rating=\"4\"/></rdf:RDF></x:xmpmeta>",
			               {});
		const QString path = tmp_dir_.filePath(
		    QStringLiteral("metadata_%1.%2")
		        .arg(QTest::currentDataTag(), QString::fromLatin1(format_of(fmt).extensions.front())));
		const auto enc = encode_file(fs_path(path), src, fmt, export_settings{});
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY2(dec->ignored.empty(), dec->ignored.empty() ? "" : dec->ignored.front().c_str());
		QCOMPARE(dec->metadata.exif().model, std::string("Test Camera"));
		QVERIFY(dec->metadata.exif().exposure_time &&
		        std::abs(*dec->metadata.exif().exposure_time - 1.0 / 250.0) < 1e-12);
		QVERIFY(dec->metadata.xmp_packet().find("Rating") != std::string_view::npos);
		if (gain_map)
		{
			QVERIFY(dec->gain_map.has_value());
			QVERIFY(dec->metadata.xmp_packet().find("hdrgm:Version") != std::string_view::npos);
			QVERIFY(dec->metadata.xmp_packet().find("GainMap") != std::string_view::npos);
		}

		export_settings strip;
		strip.strip_exif = true;
		const auto stripped = encode_file(fs_path(path), src, fmt, strip);
		QVERIFY2(stripped.has_value(), stripped.has_value() ? "" : stripped.error().c_str());
		const auto bare = decode_file(fs_path(path));
		QVERIFY2(bare.has_value(), bare.has_value() ? "" : bare.error().c_str());
		QVERIFY(bare->metadata.exif().model.empty());
		QVERIFY(bare->metadata.xmp_packet().find("Rating") == std::string_view::npos);
	}

	void test_format_without_gain_map_refuses_to_drop_it_data()
	{
		QTest::addColumn<int>("format");
		QTest::newRow("HEIC") << static_cast<int>(export_format::heic);
		QTest::newRow("PNG") << static_cast<int>(export_format::png);
		QTest::newRow("WebP") << static_cast<int>(export_format::webp);
	}

	/// A format that cannot store a gain map does not lose it silently: encoding fails unless asked to drop it.
	void test_format_without_gain_map_refuses_to_drop_it()
	{
		QFETCH(int, format);
		const auto fmt = static_cast<export_format>(format);
		QVERIFY(!format_of(fmt).stores_gain_map);
		const image_document src = make_ultra_hdr_red_doc();
		const QString path = tmp_dir_.filePath(
		    QStringLiteral("drop_gain_map.%1").arg(QString::fromLatin1(format_of(fmt).extensions.front())));
		QVERIFY_THROWS_EXCEPTION(encode_error, encode_now(fs_path(path), src, fmt, export_settings{}));
		QVERIFY(!QFile::exists(path));

		export_settings drop;
		drop.drop_gain_map = true;
		const auto enc = encode_file(fs_path(path), src, fmt, drop);
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());
		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(!dec->gain_map.has_value());
	}

	/// A preview carries its gain map, reduced to the size of the preview.
	void test_preview_scales_gain_map()
	{
		const QString path = tmp_dir_.filePath(QStringLiteral("uhdr_preview.jpg"));
		const auto enc = encode_file(fs_path(path), make_ultra_hdr_red_doc(), export_format::jpeg, export_settings{});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path), image_region{{10, 10}});
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gain_map.has_value());
		QCOMPARE(std::max(dec->primary.width(), dec->primary.height()), 10);
		QVERIFY(std::max(dec->gain_map->image.width(), dec->gain_map->image.height()) <= 10);
	}

	/// A gain map that libjpeg cannot decode leaves the image and is recorded as ignored.
	void test_jpeg_unreadable_gain_map_metadata_is_reported()
	{
		const QString path = tmp_dir_.filePath(QStringLiteral("uhdr_unreadable_gain_map.jpg"));
		const auto enc = encode_file(fs_path(path), make_ultra_hdr_red_doc(), export_format::jpeg, export_settings{});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		// Hide the gain map's ISO 21496-1 segment and make its XMP segment longer than the file, which Exiv2 rejects.
		QFile f(path);
		QVERIFY(f.open(QIODevice::ReadWrite));
		QByteArray bytes = f.readAll();
		const std::span<const uint8_t> file(reinterpret_cast<const uint8_t *>(bytes.constData()),
		                                    static_cast<size_t>(bytes.size()));
		const auto secondary = parse_jpeg_mpf_secondary(file);
		QVERIFY(secondary.has_value());
		const qsizetype gain_map_start = secondary->data() - file.data();
		const qsizetype iso = bytes.indexOf("urn:iso:std:iso:ts:21496:-1", gain_map_start);
		QVERIFY(iso > gain_map_start);
		bytes[iso] = 'X';
		const qsizetype xmp = bytes.indexOf("http://ns.adobe.com/xap/1.0/", gain_map_start);
		QVERIFY(xmp > gain_map_start + 4);
		QCOMPARE(bytes.mid(xmp - 4, 2), QByteArray("\xFF\xE1", 2));
		bytes[xmp - 2] = '\xFF';
		bytes[xmp - 1] = '\xFF';
		QVERIFY(f.seek(0));
		QCOMPARE(f.write(bytes), bytes.size());
		f.close();

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(!dec->gain_map.has_value());
		QVERIFY(std::ranges::any_of(dec->ignored, [](const std::string & feature)
		                            { return feature.starts_with("gain map whose metadata Exiv2 cannot read"); }));
	}

	/// Exiv2 only logs XMP it cannot parse; reading reports it and an export refuses to drop it.
	void test_unparsable_xmp_is_reported_and_not_dropped()
	{
		image_document src = make_solid_red_doc(false);
		src.metadata = image_metadata({}, "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF", {});
		const QString path = tmp_dir_.filePath(QStringLiteral("unparsable_xmp.jpg"));
		QVERIFY_THROWS_EXCEPTION(encode_error, encode_now(fs_path(path), src, export_format::jpeg, export_settings{}));

		export_settings strip;
		strip.strip_exif = true;
		const auto enc = encode_file(fs_path(path), src, export_format::jpeg, strip);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		// Append an XMP segment with the packet after the start of image.
		QFile f(path);
		QVERIFY(f.open(QIODevice::ReadWrite));
		QByteArray bytes = f.readAll();
		const QByteArray payload =
		    QByteArray("http://ns.adobe.com/xap/1.0/", 29) + QByteArray(src.metadata.xmp_packet());
		QByteArray segment("\xFF\xE1", 2);
		segment.append(static_cast<char>((payload.size() + 2) >> 8));
		segment.append(static_cast<char>((payload.size() + 2) & 0xFF));
		segment.append(payload);
		bytes.insert(2, segment);
		QVERIFY(f.seek(0));
		QCOMPARE(f.write(bytes), bytes.size());
		f.close();

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(std::ranges::find(dec->ignored, "XMP metadata that cannot be parsed") != dec->ignored.end());
	}

	void test_jpeg_undecodable_gain_map_is_reported()
	{
		const QString path = tmp_dir_.filePath(QStringLiteral("uhdr_broken_gain_map.jpg"));
		const auto enc = encode_file(fs_path(path), make_ultra_hdr_red_doc(), export_format::jpeg, export_settings{});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		// Erase the gain map image from its frame header on; its metadata before it stays readable.
		QFile f(path);
		QVERIFY(f.open(QIODevice::ReadWrite));
		QByteArray bytes = f.readAll();
		const std::span<const uint8_t> file(reinterpret_cast<const uint8_t *>(bytes.constData()),
		                                    static_cast<size_t>(bytes.size()));
		const auto secondary = parse_jpeg_mpf_secondary(file);
		QVERIFY(secondary.has_value());
		const qsizetype gain_map_start = secondary->data() - file.data();
		const qsizetype frame_header = bytes.indexOf(QByteArrayView("\xFF\xC0", 2), gain_map_start);
		QVERIFY(frame_header > gain_map_start);
		std::fill(bytes.begin() + frame_header, bytes.end(), '\0');
		QVERIFY(f.seek(0));
		QCOMPARE(f.write(bytes), bytes.size());
		f.close();

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(!dec->gain_map.has_value());
		QVERIFY(std::ranges::any_of(dec->ignored, [](const std::string & feature)
		                            { return feature.starts_with("gain map that cannot be decoded"); }));
	}

	void test_png_color_space_round_trip_data()
	{
		QTest::addColumn<bool>("display_p3");
		QTest::addColumn<bool>("use_16bit");
		QTest::addColumn<bool>("with_alpha");
		QTest::newRow("PNG_8b_sRGB_Alpha") << false << false << true;
		QTest::newRow("PNG_16b_DisplayP3") << true << true << false;
	}

	void test_png_color_space_round_trip()
	{
		QFETCH(bool, display_p3);
		QFETCH(bool, use_16bit);
		QFETCH(bool, with_alpha);

		image_document src = make_solid_red_doc(display_p3, with_alpha, 128);
		if (use_16bit)
			src.primary = src.primary.convert_to_rgba16();

		const QString path = tmp_dir_.filePath(QStringLiteral("%1.png").arg(QTest::currentDataTag()));
		const auto enc = encode_file(fs_path(path), src, export_format::png, export_settings{});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.format(), use_16bit ? pixel_format::rgba16 : pixel_format::rgba8);
		QCOMPARE(dec->primary.has_alpha(), with_alpha);
		QCOMPARE(estimate_primaries(dec->color), display_p3 ? color_primaries::display_p3 : color_primaries::bt709);
		if (with_alpha)
		{
			QCOMPARE(dec->primary.const_scan_line(test_height / 2)[(test_width / 2) * 4 + 3],
			         static_cast<uint8_t>(128));
		}
		render_and_check_red(renderer_, *dec, display_p3);
	}

	/// File names are bytes on Linux: one that is not valid UTF-8 has to reach the file system unchanged.
	void test_non_utf8_file_name()
	{
		const std::filesystem::path path = fs_path(tmp_dir_.path()) / "non-utf8-\xff\xfe.png";
		const auto enc = encode_file(path, make_solid_red_doc(false, false, 255), export_format::png, {});
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());
		QVERIFY(std::filesystem::exists(path));

		const auto dec = decode_file(path);
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.width(), test_width);
	}

	void test_webp_color_space_round_trip_data()
	{
		QTest::addColumn<bool>("display_p3");
		QTest::addColumn<bool>("with_alpha");
		QTest::newRow("WebP_Lossless_sRGB_Alpha") << false << true;
		QTest::newRow("WebP_Lossless_DisplayP3") << true << false;
	}

	void test_webp_color_space_round_trip()
	{
		QFETCH(bool, display_p3);
		QFETCH(bool, with_alpha);

		const image_document src = make_solid_red_doc(display_p3, with_alpha, 128);
		const QString path = tmp_dir_.filePath(QStringLiteral("%1.webp").arg(QTest::currentDataTag()));
		export_settings cfg{};
		cfg.webp_lossless = true;

		const auto enc = encode_file(fs_path(path), src, export_format::webp, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(estimate_primaries(dec->color), display_p3 ? color_primaries::display_p3 : color_primaries::bt709);
		const uint8_t * px = dec->primary.const_scan_line(test_height / 2) + (test_width / 2) * 4;
		QCOMPARE(px[0], static_cast<uint8_t>(255));
		QCOMPARE(px[1], static_cast<uint8_t>(0));
		QCOMPARE(px[2], static_cast<uint8_t>(0));
		QCOMPARE(px[3], static_cast<uint8_t>(with_alpha ? 128 : 255));
		render_and_check_red(renderer_, *dec, display_p3);
	}

	void test_jxl_color_space_round_trip_data()
	{
		QTest::addColumn<bool>("display_p3");
		QTest::addColumn<bool>("use_16bit");
		QTest::newRow("JXL_Lossless_8b_sRGB") << false << false;
		QTest::newRow("JXL_Lossless_16b_DisplayP3") << true << true;
	}

	void test_jxl_color_space_round_trip()
	{
		QFETCH(bool, display_p3);
		QFETCH(bool, use_16bit);
		QVERIFY(format_of(export_format::jxl).stores_gain_map);

		image_document src = make_solid_red_doc(display_p3);
		if (use_16bit)
			src.primary = src.primary.convert_to_rgba16();

		const QString path = tmp_dir_.filePath(QStringLiteral("%1.jxl").arg(QTest::currentDataTag()));
		export_settings cfg{};
		cfg.jxl_lossless = true;
		const auto enc = encode_file(fs_path(path), src, export_format::jxl, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(estimate_primaries(dec->color), display_p3 ? color_primaries::display_p3 : color_primaries::bt709);
		render_and_check_red(renderer_, *dec, display_p3);
	}

	void test_jxl_linear_fp16_hdr_round_trip()
	{
		// Linear Display P3 HDR red (3.0, 0, 0) must survive a lossy FP16 encode without ICC.
		image_document src;
		src.primary.allocate(test_width, test_height, pixel_format::rgba16f, false);
		const float row_flt[4] = {3.0f, 0.0f, 0.0f, 1.0f};
		for (int y = 0; y < test_height; ++y)
		{
			auto * row = reinterpret_cast<qfloat16 *>(src.primary.scan_line(y));
			for (int x = 0; x < test_width; ++x)
			{
				qFloatToFloat16(row + x * 4, row_flt, 4);
			}
		}
		src.color = parametric_color{color_primaries::display_p3, transfer_function::linear, {}};

		const QString path = tmp_dir_.filePath(QStringLiteral("hdr_fp16.jxl"));
		export_settings cfg{};
		cfg.jxl_lossless = false;
		cfg.jxl_quality = 100;
		const auto enc = encode_file(fs_path(path), src, export_format::jxl, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(dec->primary.format(), pixel_format::rgba16f);
		QCOMPARE(dec->color, src.color);

		scoped_gpu_tex tex{renderer_, {}};
		QVERIFY(renderer_.upload_texture(dec->primary, tex.tex));
		const tile_draw tile = tile_with_color(tex.tex, dec->color);

		// The scene keeps the decoded HDR values whatever their peak.
		image_buffer scrgb;
		QVERIFY(render_tile(renderer_, tile, scrgb));
		const auto px = read_fp16_pixel(scrgb, test_width / 2, test_height / 2);
		QVERIFY2(std::abs(px[0] - 3.0f * 1.22494f) < 0.1f && px[1] < -0.1f,
		         "Linear FP16 Display P3 HDR red did not survive JXL round-trip into unbounded scRGB");
	}

	void test_jxl_gain_map_round_trip()
	{
		const image_document src = make_ultra_hdr_red_doc();
		const QString path = tmp_dir_.filePath(QStringLiteral("gainmap_roundtrip.jxl"));
		export_settings cfg{};
		cfg.jxl_lossless = true;
		const auto enc = encode_file(fs_path(path), src, export_format::jxl, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gain_map.has_value());
		QCOMPARE(estimate_primaries(dec->color), color_primaries::display_p3);
		render_and_check_red(renderer_, *dec, /*expectDisplayP3=*/true, /*applyGainMap=*/true);
	}

	void test_avif_color_space_round_trip_data()
	{
		QTest::addColumn<bool>("display_p3");
		QTest::newRow("AVIF_Lossless_8b_sRGB") << false;
		QTest::newRow("AVIF_Lossless_8b_DisplayP3") << true;
	}

	void test_avif_color_space_round_trip()
	{
		QFETCH(bool, display_p3);
		QVERIFY(format_of(export_format::avif).stores_gain_map);

		const image_document src = make_solid_red_doc(display_p3);
		const QString path = tmp_dir_.filePath(QStringLiteral("%1.avif").arg(QTest::currentDataTag()));
		export_settings cfg{};
		cfg.avif_lossless = true;
		const auto enc = encode_file(fs_path(path), src, export_format::avif, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(estimate_primaries(dec->color), display_p3 ? color_primaries::display_p3 : color_primaries::bt709);
		QVERIFY(dec->ignored.empty());
		render_and_check_red(renderer_, *dec, display_p3);
	}

	void test_avif_gain_map_round_trip()
	{
		const image_document src = make_ultra_hdr_red_doc();
		const QString path = tmp_dir_.filePath(QStringLiteral("gainmap_roundtrip.avif"));
		export_settings cfg{};
		cfg.avif_lossless = true;
		const auto enc = encode_file(fs_path(path), src, export_format::avif, cfg);
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QVERIFY(dec->gain_map.has_value());
		QCOMPARE(estimate_primaries(dec->color), color_primaries::display_p3);
		render_and_check_red(renderer_, *dec, /*expectDisplayP3=*/true, /*applyGainMap=*/true);
	}

	void test_heic_color_space_round_trip_data()
	{
		QTest::addColumn<bool>("display_p3");
		QTest::newRow("HEIC_Lossless_8b_sRGB") << false;
		QTest::newRow("HEIC_Lossless_8b_DisplayP3") << true;
	}

	void test_heic_color_space_round_trip()
	{
		QFETCH(bool, display_p3);

		const image_document src = make_solid_red_doc(display_p3);
		const QString path = tmp_dir_.filePath(QStringLiteral("%1.heic").arg(QTest::currentDataTag()));
		export_settings cfg{};
		cfg.heic_lossless = true;
		const auto enc = encode_file(fs_path(path), src, export_format::heic, cfg);
		if (!enc.has_value() && enc.error().find("No HEVC encoder") != std::string::npos)
		{
			QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
		}
		QVERIFY2(enc.has_value(), enc.has_value() ? "" : enc.error().c_str());

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		QCOMPARE(estimate_primaries(dec->color), display_p3 ? color_primaries::display_p3 : color_primaries::bt709);
		QVERIFY(dec->ignored.empty());
		render_and_check_red(renderer_, *dec, display_p3);
	}

	void test_cicp_color_data()
	{
		QTest::addColumn<bool>("heic");
		QTest::addColumn<int>("primaries");
		QTest::addColumn<int>("transfer");
		QTest::addColumn<int>("expected_primaries");
		QTest::addColumn<int>("expected_transfer");
		QTest::addColumn<QStringList>("expected_ignored");
		for (const bool heic : {false, true})
		{
			const auto row = [heic](const char * name, int prim, int tf, color_primaries exp_prim,
			                        transfer_function exp_tf, QStringList exp_ignored = {})
			{
				QTest::newRow(qPrintable(QStringLiteral("%1_%2").arg(heic ? "HEIC" : "AVIF", name)))
				    << heic << prim << tf << static_cast<int>(exp_prim) << static_cast<int>(exp_tf) << exp_ignored;
			};
			row("sRGB", 1, 13, color_primaries::bt709, transfer_function::srgb);
			row("P3_linear", 12, 8, color_primaries::display_p3, transfer_function::linear);
			row("BT2020_PQ", 9, 16, color_primaries::bt2020, transfer_function::pq);
			row("DCI_HLG", 11, 18, color_primaries::dci, transfer_function::hlg);
			row("BT601_BT601", 6, 6, color_primaries::bt601_525, transfer_function::bt709);
			row("unspecified", 2, 2, color_primaries::bt709, transfer_function::srgb);
			row("XYZ_ST428", 10, 17, color_primaries::bt709, transfer_function::srgb,
			    {QStringLiteral("color primaries 10 (shown as sRGB)"),
			     QStringLiteral("transfer function 17 (shown as sRGB)")});
		}
	}

	/// A color description by CICP code points is applied, and what Clona cannot display is reported, not dropped
	/// silently.
	void test_cicp_color()
	{
		QFETCH(bool, heic);
		QFETCH(int, primaries);
		QFETCH(int, transfer);
		QFETCH(int, expected_primaries);
		QFETCH(int, expected_transfer);
		QFETCH(QStringList, expected_ignored);

		const QString path = tmp_dir_.filePath(
		    QStringLiteral("cicp_%1.%2")
		        .arg(QTest::currentDataTag(), heic ? QStringLiteral("heic") : QStringLiteral("avif")));
		if (heic)
		{
			const std::string err = write_heic_with_nclx(path, primaries, transfer);
			if (err == "No HEVC encoder")
				QSKIP("libheif has no HEVC encoder plugin (e.g. x265) available.");
			QVERIFY2(err.empty(), err.c_str());
		}
		else
		{
			const std::vector<uint16_t> gray(static_cast<size_t>(test_width) * test_height * 3, 0x8080);
			QVERIFY(write_avif_cicp(path, test_width, test_height, 8, static_cast<avifColorPrimaries>(primaries),
			                        static_cast<avifTransferCharacteristics>(transfer), gray));
		}

		const auto dec = decode_file(fs_path(path));
		QVERIFY2(dec.has_value(), dec.has_value() ? "" : dec.error().c_str());
		const auto * parametric = std::get_if<parametric_color>(&dec->color);
		QVERIFY(parametric);
		QStringList ignored;
		for (const std::string & feature : dec->ignored)
			ignored << QString::fromStdString(feature);
		QCOMPARE(ignored, expected_ignored);
		QCOMPARE(static_cast<int>(parametric->primaries), expected_primaries);
		QCOMPARE(static_cast<int>(parametric->transfer), expected_transfer);
	}
};

QTEST_GUILESS_MAIN(test_codec_roundtrip)
#include "test_codec_roundtrip.moc"
