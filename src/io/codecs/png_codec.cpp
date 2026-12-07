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
#include <string_view>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

struct PngMemReader
{
	std::span<const uint8_t> data;
	size_t pos = 0;
};

void pngReadCallback(png_structp pngPtr, png_bytep outBytes, png_size_t byteCount)
{
	auto * r = static_cast<PngMemReader *>(png_get_io_ptr(pngPtr));
	if (r->pos + byteCount > r->data.size())
	{
		png_error(pngPtr, "Truncated PNG data");
		return;
	}
	std::memcpy(outBytes, r->data.data() + r->pos, byteCount);
	r->pos += byteCount;
}

/// The message of the fatal error libpng reported last.
struct PngErrorText
{
	std::array<char, 256> text{};
};

void pngErrorExit(png_structp png, png_const_charp message)
{
	auto * error = static_cast<PngErrorText *>(png_get_error_ptr(png));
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
bool pngReadHeader(png_structp png, png_infop info, PngMemReader & reader, bool & hasAlpha, int & passes) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;

	png_set_read_fn(png, &reader, pngReadCallback);
	png_read_info(png, info);

	const int bitDepth = png_get_bit_depth(png, info);
	const int colorType = png_get_color_type(png, info);
	hasAlpha = (colorType & PNG_COLOR_MASK_ALPHA) != 0 || png_get_valid(png, info, PNG_INFO_tRNS) != 0;

	if (colorType == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(png);
	if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8)
		png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS))
		png_set_tRNS_to_alpha(png);
	if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
		png_set_gray_to_rgb(png);
	if (!(colorType & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS))
	{
		png_set_filler(png, 0xFFFF, PNG_FILLER_AFTER);
	}
	if (bitDepth == 16)
		png_set_swap(png);
	passes = png_set_interlace_handling(png);

	png_read_update_info(png, info);
	return true;
}

Orientation exifOrientation(std::span<const uint8_t> exif) noexcept
{
	return orientationFromExif(FormatCodec::readExifOrientation(exif)).value_or(Orientation::Normal);
}

/// EXIF orientation from the 'eXIf' chunk, if libpng has read it yet. One placed after the image data is read
/// only by png_read_end().
Orientation pngOrientation(png_structp png, png_infop info) noexcept
{
	png_uint_32 size = 0;
	png_bytep exif = nullptr;
	if (png_get_eXIf_1(png, info, &size, &exif) == 0 || !exif)
		return Orientation::Normal;
	return exifOrientation({exif, size});
}

/// Data of the first chunk of @p type (four letters), found by walking the chunk headers without decoding
/// anything or checking CRCs. Empty when there is none.
std::span<const uint8_t> findPngChunk(std::span<const uint8_t> bytes, std::string_view type) noexcept
{
	size_t pos = 8; // signature
	while (pos + 8 <= bytes.size())
	{
		const png_uint_32 length = png_get_uint_32(bytes.data() + pos);
		if (length > bytes.size() - pos - 8)
			return {};
		const auto * chunkType = bytes.data() + pos + 4;
		if (std::memcmp(chunkType, type.data(), 4) == 0)
			return bytes.subspan(pos + 8, length);
		if (std::memcmp(chunkType, "IEND", 4) == 0 || bytes.size() - pos - 8 - length < 4)
			return {};
		pos += size_t{12} + length;
	}
	return {};
}

/// Records the color chunks Clona does not apply yet. cICP takes precedence over all others, and gAMA and cHRM
/// apply only without iCCP and sRGB; values equal to sRGB's are shown correctly.
void reportUnappliedColorChunks(png_structp png, png_infop info, std::vector<std::string> & ignored)
{
	png_byte primaries = 0;
	png_byte transfer = 0;
	png_byte matrix = 0;
	png_byte fullRange = 0;
	if (png_get_cICP(png, info, &primaries, &transfer, &matrix, &fullRange) != 0)
	{
		ignored.push_back(
		    std::format("cICP color description (primaries {}, transfer function {})", primaries, transfer));
		return;
	}
	if (png_get_valid(png, info, PNG_INFO_iCCP | PNG_INFO_sRGB) != 0)
		return;

	png_fixed_point gamma = 0;
	constexpr png_fixed_point kSrgbGamma = 45455; // 1/2.2, which the PNG specification pairs with sRGB
	if (png_get_gAMA_fixed(png, info, &gamma) != 0 && gamma > 0 && std::abs(gamma - kSrgbGamma) > 100)
	{
		ignored.push_back(std::format("gAMA gamma {:.2f} (shown as sRGB)", 100000.0 / gamma));
	}
	std::array<png_fixed_point, 8> chrm{};
	constexpr std::array<png_fixed_point, 8> kSrgbChrm = {31270, 32900, 64000, 33000, 30000, 60000, 15000, 6000};
	const auto near = [](png_fixed_point a, png_fixed_point b) { return std::abs(a - b) <= 100; };
	const bool hasChrm = png_get_cHRM_fixed(png, info, &chrm[0], &chrm[1], &chrm[2], &chrm[3], &chrm[4], &chrm[5],
	                                        &chrm[6], &chrm[7]) != 0;
	if (hasChrm && !std::ranges::equal(chrm, kSrgbChrm, near))
	{
		ignored.push_back("cHRM chromaticities (shown as sRGB)");
	}
}

/// Decodes all rows into caller-owned row pointers, as png_read_image() does, or those before @p stop is requested.
/// Returns false on libpng error.
bool pngReadPixels(png_structp png, png_bytepp rows, png_uint_32 height, int passes,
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
bool pngReadEnd(png_structp png, png_infop info) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;
	png_read_end(png, info);
	return true;
}

/// Writes @p src as an RGB(A) 8/16-bit PNG to @p fp. @p rowBuf must hold one output row. Returns false on libpng error.
bool pngWriteImage(png_structp png, png_infop info, FILE * fp, const ImageBuffer & src, bool use16, bool hasAlpha,
                   std::span<const uint8_t> icc, uint8_t * rowBuf) noexcept
{
	if (setjmp(png_jmpbuf(png)))
		return false;

	png_init_io(png, fp);
	png_set_compression_level(png, 9);
	png_set_IHDR(png, info, static_cast<png_uint_32>(src.width), static_cast<png_uint_32>(src.height), use16 ? 16 : 8,
	             hasAlpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
	             PNG_FILTER_TYPE_DEFAULT);
	if (!icc.empty())
	{
		png_set_iCCP(png, info, "ICC Profile", PNG_COMPRESSION_TYPE_BASE, icc.data(),
		             static_cast<png_uint_32>(icc.size()));
	}
	png_write_info(png, info);

	for (int y = 0; y < src.height; ++y)
	{
		if (use16)
		{
			const int ch = hasAlpha ? 4 : 3;
			const auto * s = reinterpret_cast<const uint16_t *>(src.constScanLine(y));
			for (int x = 0; x < src.width; ++x)
			{
				for (int c = 0; c < ch; ++c)
				{
					const uint16_t v = s[x * 4 + c];
					rowBuf[(x * ch + c) * 2 + 0] = static_cast<uint8_t>(v >> 8);
					rowBuf[(x * ch + c) * 2 + 1] = static_cast<uint8_t>(v & 0xFF);
				}
			}
			png_write_row(png, rowBuf);
		}
		else if (hasAlpha)
		{
			png_write_row(png, src.constScanLine(y));
		}
		else
		{
			const uint8_t * s = src.constScanLine(y);
			for (int x = 0; x < src.width; ++x)
			{
				rowBuf[x * 3 + 0] = s[x * 4 + 0];
				rowBuf[x * 3 + 1] = s[x * 4 + 1];
				rowBuf[x * 3 + 2] = s[x * 4 + 2];
			}
			png_write_row(png, rowBuf);
		}
	}
	png_write_end(png, info);
	return true;
}

class PngCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }

	ImageProbeInfo probe(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/) const override
	{
		PngErrorText error;
		png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &error, pngErrorExit, nullptr);
		png_infop info = png ? png_create_info_struct(png) : nullptr;
		if (!png || !info)
		{
			if (png)
				png_destroy_read_struct(&png, &info, nullptr);
			throw std::bad_alloc();
		}
		if (setjmp(png_jmpbuf(png)))
		{
			png_destroy_read_struct(&png, &info, nullptr);
			throw PngError(error.text.data());
		}
		PngMemReader reader{bytes, 0};
		png_set_read_fn(png, &reader, pngReadCallback);
		png_read_info(png, info);

		// libpng reads an 'eXIf' after the image data only together with the pixels, so look for it directly.
		const Orientation orientation = png_get_valid(png, info, PNG_INFO_eXIf) != 0
		                                    ? pngOrientation(png, info)
		                                    : exifOrientation(findPngChunk(bytes, "eXIf"));
		const ImageGeometry geometry{orientation, std::nullopt};
		const int w = static_cast<int>(png_get_image_width(png, info));
		const int h = static_cast<int>(png_get_image_height(png, info));
		ImageProbeInfo out{geometry.displayWidth(w, h), geometry.displayHeight(w, h), std::nullopt, "PNG"};
		png_destroy_read_struct(&png, &info, nullptr);
		return out;
	}

	ImageDocument decode(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/, int maxDimension,
	                     std::stop_token stop) const override
	{
		PngErrorText error;
		png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &error, pngErrorExit, nullptr);
		png_infop info = png ? png_create_info_struct(png) : nullptr;
		const auto cleanup = qScopeGuard([&png, &info] { png_destroy_read_struct(&png, &info, nullptr); });
		if (!png || !info)
			throw std::bad_alloc();

		PngMemReader reader{bytes, 0};
		bool hasAlpha = false;
		int passes = 1;
		if (!pngReadHeader(png, info, reader, hasAlpha, passes))
			throw PngError(error.text.data());

		const int w = static_cast<int>(png_get_image_width(png, info));
		const int h = static_cast<int>(png_get_image_height(png, info));
		const int bitDepth = png_get_bit_depth(png, info);

		ImageDocument doc;
		doc.primary.allocate(w, h, (bitDepth == 16) ? PixelFormat::Rgba16 : PixelFormat::Rgba8, hasAlpha);

		std::vector<png_bytep> rows(static_cast<size_t>(h));
		for (int y = 0; y < h; ++y)
			rows[y] = doc.primary.scanLine(y);
		if (!pngReadPixels(png, rows.data(), static_cast<png_uint_32>(h), passes, stop))
			throw PngError(error.text.data());
		throwIfStopped(stop);
		// The pixels are complete, so damage after them costs only the chunks there.
		if (!pngReadEnd(png, info))
			doc.ignored.push_back("damaged data after the image");
		doc.geometry.orientation = pngOrientation(png, info);

		png_charp iccName = nullptr;
		int compType = 0;
		png_bytep iccPtr = nullptr;
		png_uint_32 iccLen = 0;
		if (png_get_iCCP(png, info, &iccName, &compType, &iccPtr, &iccLen) == PNG_INFO_iCCP && iccPtr && iccLen > 0)
		{
			doc.color = IccProfile{std::vector<uint8_t>(iccPtr, iccPtr + iccLen)};
		}
		reportUnappliedColorChunks(png, info, doc.ignored);

		if (maxDimension > 0)
			doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
		return doc;
	}

	void encode(const std::filesystem::path & dstPath, const ImageDocument & doc, const ExportSettings & settings,
	            const PreparedMetadata & meta) const override
	{
		const bool use16 = (doc.primary.format != PixelFormat::Rgba8 && doc.primary.format != PixelFormat::Gray8);
		const bool hasAlpha = doc.primary.hasAlpha;
		const ImageBuffer src = use16 ? doc.primary.convertToRgba16() : doc.primary.convertToRgba8();
		// Scratch row for 16-bit byte swapping / alpha stripping, allocated before the setjmp step.
		std::vector<uint8_t> rowBuf(static_cast<size_t>(src.width) * (hasAlpha ? 4 : 3) * (use16 ? 2 : 1));
		const std::span<const uint8_t> icc = settings.stripIcc ? std::span<const uint8_t>{} : iccBytes(doc.color);

		{
			errno = 0;
			FILE * fp = std::fopen(dstPath.c_str(), "wb");
			const int openErrno = errno;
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
				throw FileError("Cannot create", dstPath, std::error_code(openErrno, std::generic_category()));
			if (!png || !info)
				throw std::bad_alloc();

			if (!pngWriteImage(png, info, fp, src, use16, hasAlpha, icc, rowBuf.data()))
				throw EncoderError("libpng cannot write the image.");
		} // Closes the file before Exiv2 reopens it.

		writeExiv2MetadataToFile(dstPath, meta);
	}
};

} // namespace

const FormatCodec & pngCodec()
{
	static const PngCodec kInstance;
	return kInstance;
}

} // namespace clona::io::codecs
