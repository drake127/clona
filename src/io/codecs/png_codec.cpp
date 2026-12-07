#include "codec_base.h"

#include <QScopeGuard>

#include <png.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <new>
#include <span>
#include <string>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

struct png_mem_reader
{
	std::span<const uint8_t> data;
	size_t pos = 0;
};

void png_read_callback(png_structp png_ptr, png_bytep out_bytes, png_size_t byte_count)
{
	auto * r = static_cast<png_mem_reader *>(png_get_io_ptr(png_ptr));
	if (r->pos + byte_count > r->data.size())
	{
		png_error(png_ptr, "Truncated PNG data");
		return;
	}
	std::memcpy(out_bytes, r->data.data() + r->pos, byte_count);
	r->pos += byte_count;
}

/// The message of the fatal error libpng reported last.
struct png_error_text
{
	std::array<char, 256> text{};
};

void png_error_exit(png_structp png, png_const_charp message)
{
	auto * error = static_cast<png_error_text *>(png_get_error_ptr(png));
	std::snprintf(error->text.data(), error->text.size(), "libpng: %s", message ? message : "unknown error");
	png_longjmp(png, 1);
}

// libpng reports fatal errors by longjmp'ing to png_jmpbuf(). In C++ such a jump is undefined behaviour if it skips a
// non-trivial destructor, and locals of the function that called setjmp() which were modified before the jump have
// indeterminate values afterwards. Every libpng step that may fail therefore runs in its own function that arms
// setjmp() itself and has only trivially destructible locals; the caller owns the png/info structs and all buffers
// and releases them on every path (including exceptions).

/// Reads the header and configures RGBA8/RGBA16 output transforms, and the number of passes over the rows that
/// reading the image takes. Returns false on libpng error.
bool read_png_header(png_structp png, png_infop info, png_mem_reader & reader, bool & has_alpha, int & passes) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;

	png_set_read_fn(png, &reader, png_read_callback);
	png_read_info(png, info);

	const int bit_depth = png_get_bit_depth(png, info);
	const int color_type = png_get_color_type(png, info);
	has_alpha = (color_type & PNG_COLOR_MASK_ALPHA) != 0 || png_get_valid(png, info, PNG_INFO_tRNS) != 0;

	if (color_type == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(png);
	if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
		png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS))
		png_set_tRNS_to_alpha(png);
	if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
		png_set_gray_to_rgb(png);
	if (!(color_type & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS))
	{
		png_set_filler(png, 0xFFFF, PNG_FILLER_AFTER);
	}
	if (bit_depth == 16)
		png_set_swap(png);
	passes = png_set_interlace_handling(png);

	png_read_update_info(png, info);
	return true;
}

/// Records the color chunks Clona does not apply yet. cICP takes precedence over all others, and gAMA and cHRM
/// apply only without iCCP and sRGB; values equal to sRGB's are shown correctly.
void report_unapplied_color_chunks(png_structp png, png_infop info, std::vector<std::string> & ignored)
{
	png_byte primaries = 0;
	png_byte transfer = 0;
	png_byte matrix = 0;
	png_byte full_range = 0;
	if (png_get_cICP(png, info, &primaries, &transfer, &matrix, &full_range) != 0)
	{
		ignored.push_back(
		    std::format("cICP color description (primaries {}, transfer function {})", primaries, transfer));
		return;
	}
	if (png_get_valid(png, info, PNG_INFO_iCCP | PNG_INFO_sRGB) != 0)
		return;

	png_fixed_point gamma = 0;
	constexpr png_fixed_point srgb_gamma = 45455; // 1/2.2, which the PNG specification pairs with sRGB
	if (png_get_gAMA_fixed(png, info, &gamma) != 0 && gamma > 0 && std::abs(gamma - srgb_gamma) > 100)
	{
		ignored.push_back(std::format("gAMA gamma {:.2f} (shown as sRGB)", 100000.0 / gamma));
	}
	std::array<png_fixed_point, 8> chrm{};
	constexpr std::array<png_fixed_point, 8> srgb_chrm = {31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000};
	const auto near = [](png_fixed_point a, png_fixed_point b) { return std::abs(a - b) <= 100; };
	const bool has_chrm = png_get_cHRM_fixed(png, info, &chrm[0], &chrm[1], &chrm[2], &chrm[3], &chrm[4], &chrm[5],
	                                         &chrm[6], &chrm[7]) != 0;
	if (has_chrm && !std::ranges::equal(chrm, srgb_chrm, near))
	{
		ignored.push_back("cHRM chromaticities (shown as sRGB)");
	}
}

/// Decodes all rows into caller-owned row pointers, as png_read_image() does, or those before @p stop is requested.
/// Returns false on libpng error.
bool read_png_pixels(png_structp png, png_bytepp rows, png_uint_32 height, int passes,
                     const std::stop_token & stop) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;
	for (int pass = 0; pass < passes; ++pass)
	{
		for (png_uint_32 y = 0; y < height; ++y)
		{
			if (stop.stop_requested())
				return true;
			png_read_row(png, rows[y], nullptr);
		}
	}
	return true;
}

/// Reads the chunks after the image data into @p info. Returns false on libpng error.
bool read_png_end(png_structp png, png_infop info) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;
	png_read_end(png, info);
	return true;
}

/// Writes @p src as an RGB(A) 8/16-bit PNG to @p fp. @p row_buf must hold one output row. Returns false on libpng
/// error.
bool write_png_image(png_structp png, png_infop info, FILE * fp, const image_buffer & src, bool use16, bool has_alpha,
                     std::span<const uint8_t> icc, uint8_t * row_buf) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;

	png_init_io(png, fp);
	png_set_compression_level(png, 9);
	png_set_IHDR(png, info, static_cast<png_uint_32>(src.width()), static_cast<png_uint_32>(src.height()),
	             use16 ? 16 : 8, has_alpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
	             PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	if (!icc.empty())
	{
		png_set_iCCP(png, info, "ICC Profile", PNG_COMPRESSION_TYPE_BASE, icc.data(),
		             static_cast<png_uint_32>(icc.size()));
	}
	png_write_info(png, info);

	for (int y = 0; y < src.height(); ++y)
	{
		if (use16)
		{
			const int ch = has_alpha ? 4 : 3;
			const auto * s = reinterpret_cast<const uint16_t *>(src.const_scan_line(y));
			for (int x = 0; x < src.width(); ++x)
			{
				for (int c = 0; c < ch; ++c)
				{
					const uint16_t v = s[x * 4 + c];
					row_buf[(x * ch + c) * 2 + 0] = static_cast<uint8_t>(v >> 8);
					row_buf[(x * ch + c) * 2 + 1] = static_cast<uint8_t>(v & 0xFF);
				}
			}
			png_write_row(png, row_buf);
		}
		else if (has_alpha)
		{
			png_write_row(png, src.const_scan_line(y));
		}
		else
		{
			const uint8_t * s = src.const_scan_line(y);
			for (int x = 0; x < src.width(); ++x)
			{
				row_buf[x * 3 + 0] = s[x * 4 + 0];
				row_buf[x * 3 + 1] = s[x * 4 + 1];
				row_buf[x * 3 + 2] = s[x * 4 + 2];
			}
			png_write_row(png, row_buf);
		}
	}
	png_write_end(png, info);
	return true;
}

class png_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/,
	                      const image_metadata & metadata, const std::optional<image_region> & /*region*/,
	                      std::stop_token stop) const override
	{
		png_error_text error;
		png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &error, png_error_exit, nullptr);
		png_infop info = png ? png_create_info_struct(png) : nullptr;
		const auto cleanup = qScopeGuard([&png, &info] { png_destroy_read_struct(&png, &info, nullptr); });
		if (!png || !info)
			throw std::bad_alloc();

		png_mem_reader reader{bytes, 0};
		bool has_alpha = false;
		int passes = 1;
		if (!read_png_header(png, info, reader, has_alpha, passes))
			throw png_decode_error(error.text.data());

		const int w = static_cast<int>(png_get_image_width(png, info));
		const int h = static_cast<int>(png_get_image_height(png, info));
		const int bit_depth = png_get_bit_depth(png, info);

		image_document doc;
		doc.primary.allocate(w, h, (bit_depth == 16) ? pixel_format::rgba16 : pixel_format::rgba8, has_alpha);

		std::vector<png_bytep> rows(static_cast<size_t>(h));
		for (int y = 0; y < h; ++y)
			rows[y] = doc.primary.scan_line(y);
		if (!read_png_pixels(png, rows.data(), static_cast<png_uint_32>(h), passes, stop))
			throw png_decode_error(error.text.data());
		throw_if_stopped(stop);
		// The pixels are complete, so damage after them costs only the chunks there.
		if (!read_png_end(png, info))
			doc.ignored.push_back("damaged data after the image");
		doc.geometry.orientation = metadata.exif().orientation.value_or(orientation::normal);

		png_charp icc_name = nullptr;
		int comp_type = 0;
		png_bytep icc_ptr = nullptr;
		png_uint_32 icc_len = 0;
		if (png_get_iCCP(png, info, &icc_name, &comp_type, &icc_ptr, &icc_len) == PNG_INFO_iCCP && icc_ptr &&
		    icc_len > 0)
		{
			doc.color = icc_profile{std::vector<uint8_t>(icc_ptr, icc_ptr + icc_len)};
		}
		report_unapplied_color_chunks(png, info, doc.ignored);
		return doc;
	}

	void encode(const std::filesystem::path & dst_path, const image_document & doc, const export_settings & settings,
	            const prepared_metadata & meta) const override
	{
		const bool use16 = (doc.primary.format() != pixel_format::rgba8 && doc.primary.format() != pixel_format::gray8);
		const bool has_alpha = doc.primary.has_alpha();
		const image_buffer src = use16 ? doc.primary.convert_to_rgba16() : doc.primary.convert_to_rgba8();
		// Scratch row for 16-bit byte swapping / alpha stripping, allocated before the setjmp step.
		std::vector<uint8_t> row_buf(static_cast<size_t>(src.width()) * (has_alpha ? 4 : 3) * (use16 ? 2 : 1));
		const std::span<const uint8_t> icc = settings.strip_icc ? std::span<const uint8_t>{} : icc_bytes(doc.color);

		{
			errno = 0;
			FILE * fp = std::fopen(dst_path.c_str(), "wb");
			const int open_errno = errno;
			png_structp png = fp ? png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr) : nullptr;
			png_infop info = png ? png_create_info_struct(png) : nullptr;
			const auto cleanup = qScopeGuard(
			    [&fp, &png, &info]
			    {
				    png_destroy_write_struct(&png, &info);
				    if (fp)
					    std::fclose(fp);
			    });
			if (!fp)
				throw file_error("Cannot create", dst_path, std::error_code(open_errno, std::generic_category()));
			if (!png || !info)
				throw std::bad_alloc();

			if (!write_png_image(png, info, fp, src, use16, has_alpha, icc, row_buf.data()))
				throw encode_error("libpng cannot write the image.");
		} // Closes the file before Exiv2 reopens it.

		write_exiv2_metadata_to_file(dst_path, meta);
	}
};

} // namespace

const format_codec & png_codec()
{
	static const png_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
