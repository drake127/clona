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
	bool supportsEncode() const noexcept override { return true; }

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

	std::expected<void, std::string> encode(const QString & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		FILE * fp = std::fopen(dstPath.toStdString().c_str(), "wb");
		if (!fp) return std::unexpected("Failed to open PNG output file.");

		png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop info = png ? png_create_info_struct(png) : nullptr;
		if (!png || !info)
		{
			if (png) png_destroy_write_struct(&png, &info);
			std::fclose(fp);
			return std::unexpected("libpng write init failed.");
		}
		if (setjmp(png_jmpbuf(png)))
		{
			png_destroy_write_struct(&png, &info);
			std::fclose(fp);
			return std::unexpected("libpng write error.");
		}

		png_init_io(png, fp);
		png_set_compression_level(png, 9);

		const bool use16 = (doc.primary.format != PixelFormat::Rgba8 && doc.primary.format != PixelFormat::Gray8);
		const bool hasAlpha = doc.primary.hasAlpha;
		const ImageBuffer src = use16 ? doc.primary.convertToRgba16() : doc.primary.convertToRgba8();

		png_set_IHDR(png, info, static_cast<png_uint_32>(src.width), static_cast<png_uint_32>(src.height),
		             use16 ? 16 : 8, hasAlpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
		             PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);

		if (!settings.stripIcc && !doc.color.iccProfile.empty())
		{
			png_set_iCCP(png, info, "ICC Profile", PNG_COMPRESSION_TYPE_BASE, doc.color.iccProfile.data(),
			             static_cast<png_uint_32>(doc.color.iccProfile.size()));
		}
		png_write_info(png, info);

		std::vector<uint8_t> rowBuf;
		for (int y = 0; y < src.height; ++y)
		{
			if (use16)
			{
				const int ch = hasAlpha ? 4 : 3;
				rowBuf.resize(static_cast<size_t>(src.width) * ch * 2);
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
				png_write_row(png, rowBuf.data());
			}
			else if (hasAlpha)
			{
				png_write_row(png, const_cast<png_bytep>(src.constScanLine(y)));
			}
			else
			{
				rowBuf.resize(static_cast<size_t>(src.width) * 3);
				const uint8_t * s = src.constScanLine(y);
				for (int x = 0; x < src.width; ++x)
				{
					rowBuf[x * 3 + 0] = s[x * 4 + 0];
					rowBuf[x * 3 + 1] = s[x * 4 + 1];
					rowBuf[x * 3 + 2] = s[x * 4 + 2];
				}
				png_write_row(png, rowBuf.data());
			}
		}
		png_write_end(png, info);
		png_destroy_write_struct(&png, &info);
		std::fclose(fp);

		writeExiv2MetadataToFile(dstPath, meta);
		return {};
	}
};

} // namespace

const FormatCodec & pngCodec()
{
	static const PngCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
