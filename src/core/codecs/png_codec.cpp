#include "codec_base.h"

#include <png.h>

#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <vector>

namespace clona::codecs
{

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

class PngCodec final : public FormatCodec
{
public:
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const QString & /*path*/) const override
	{
		png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png ? png_create_info_struct(png) : nullptr;
		if (!png || !info)
		{
			if (png) png_destroy_read_struct(&png, &info, nullptr);
			return std::unexpected("libpng init failed.");
		}
		if (setjmp(png_jmpbuf(png)))
		{
			png_destroy_read_struct(&png, &info, nullptr);
			return std::unexpected("libpng probe error.");
		}
		PngMemReader reader{bytes, 0};
		png_set_read_fn(png, &reader, pngReadCallback);
		png_read_info(png, info);

		ImageProbeInfo out{static_cast<int>(png_get_image_width(png, info)),
		                   static_cast<int>(png_get_image_height(png, info)), std::nullopt, "PNG"};
		png_destroy_read_struct(&png, &info, nullptr);
		return out;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes, const QString & /*path*/,
	                                                 int maxDimension, bool /*decodeGainMap*/) const override
	{
		png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png ? png_create_info_struct(png) : nullptr;
		if (!png || !info)
		{
			if (png) png_destroy_read_struct(&png, &info, nullptr);
			return std::unexpected("libpng init failed.");
		}
		if (setjmp(png_jmpbuf(png)))
		{
			png_destroy_read_struct(&png, &info, nullptr);
			return std::unexpected("libpng decode error.");
		}

		PngMemReader reader{bytes, 0};
		png_set_read_fn(png, &reader, pngReadCallback);
		png_read_info(png, info);

		const int w = static_cast<int>(png_get_image_width(png, info));
		const int h = static_cast<int>(png_get_image_height(png, info));
		const int bitDepth = png_get_bit_depth(png, info);
		const int colorType = png_get_color_type(png, info);
		const bool hasAlpha = (colorType & PNG_COLOR_MASK_ALPHA) != 0 || png_get_valid(png, info, PNG_INFO_tRNS) != 0;

		if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
		if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
		if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
		if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
		if (!(colorType & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS))
		{
			png_set_filler(png, 0xFFFF, PNG_FILLER_AFTER);
		}
		if (bitDepth == 16) png_set_swap(png);

		png_read_update_info(png, info);

		ImageDocument doc;
		doc.primary.allocate(w, h, (bitDepth == 16) ? PixelFormat::Rgba16 : PixelFormat::Rgba8, hasAlpha);

		std::vector<png_bytep> rows(static_cast<size_t>(h));
		for (int y = 0; y < h; ++y)
			rows[y] = doc.primary.scanLine(y);
		png_read_image(png, rows.data());

		png_charp iccName = nullptr;
		int compType = 0;
		png_bytep iccPtr = nullptr;
		png_uint_32 iccLen = 0;
		if (png_get_iCCP(png, info, &iccName, &compType, &iccPtr, &iccLen) == PNG_INFO_iCCP && iccPtr && iccLen > 0)
		{
			doc.color.iccProfile.assign(iccPtr, iccPtr + iccLen);
		}
		png_destroy_read_struct(&png, &info, nullptr);

		populateColorDescription(doc.color);
		if (maxDimension > 0) doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
		return doc;
	}
};

} // namespace

const FormatCodec & pngCodec()
{
	static const PngCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
