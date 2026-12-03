#include "image_buffer.h"

#include <QFloat16>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace clona
{

namespace
{

float sampleChannelF32(const uint8_t * px, PixelFormat fmt, int ch) noexcept
{
	switch (fmt)
	{
	case PixelFormat::Gray8:
		return (ch == 3) ? 1.0f : (static_cast<float>(px[0]) / 255.0f);
	case PixelFormat::Rgba8:
		return static_cast<float>(px[ch]) / 255.0f;
	case PixelFormat::Rgba16:
	{
		uint16_t v = 0;
		std::memcpy(&v, px + ch * 2, 2);
		return static_cast<float>(v) / 65535.0f;
	}
	case PixelFormat::Rgba16F:
	{
		qfloat16 h{};
		std::memcpy(&h, px + ch * 2, 2);
		float f = 0.0f;
		qFloatFromFloat16(&f, &h, 1);
		return f;
	}
	case PixelFormat::Rgba32F:
	{
		float f = 0.0f;
		std::memcpy(&f, px + ch * 4, 4);
		return f;
	}
	}
	return 0.0f;
}

ImageBuffer applyQuarterTurnsAndFlip(const ImageBuffer & src, int cwTurns, bool flipH, bool flipV)
{
	if (src.isEmpty()) return {};
	cwTurns = ((cwTurns % 4) + 4) % 4;
	if (cwTurns == 0 && !flipH && !flipV) return src;

	const int sw = src.width;
	const int sh = src.height;
	const int dw = (cwTurns % 2 == 1) ? sh : sw;
	const int dh = (cwTurns % 2 == 1) ? sw : sh;
	const int bpp = src.bpp();

	ImageBuffer dst;
	dst.allocate(dw, dh, src.format, src.hasAlpha);

	// 32x32 cache-blocked copy avoids L1/L2 cache thrashing on 90/270-degree portrait transposes.
	constexpr int kTile = 32;
	for (int ty = 0; ty < dh; ty += kTile)
	{
		const int yEnd = std::min(ty + kTile, dh);
		for (int tx = 0; tx < dw; tx += kTile)
		{
			const int xEnd = std::min(tx + kTile, dw);
			for (int dy = ty; dy < yEnd; ++dy)
			{
				uint8_t * dstRow = dst.scanLine(dy);
				for (int dx = tx; dx < xEnd; ++dx)
				{
					int ix = dx;
					int iy = dy;
					switch (cwTurns)
					{
					case 1:
						ix = dy;
						iy = sh - 1 - dx;
						break;
					case 2:
						ix = sw - 1 - dx;
						iy = sh - 1 - dy;
						break;
					case 3:
						ix = sw - 1 - dy;
						iy = dx;
						break;
					default:
						break;
					}
					if (flipH) ix = sw - 1 - ix;
					if (flipV) iy = sh - 1 - iy;
					if (bpp == 4)
					{
						reinterpret_cast<uint32_t *>(dstRow)[dx] =
						    reinterpret_cast<const uint32_t *>(src.constScanLine(iy))[ix];
					}
					else if (bpp == 8)
					{
						reinterpret_cast<uint64_t *>(dstRow)[dx] =
						    reinterpret_cast<const uint64_t *>(src.constScanLine(iy))[ix];
					}
					else if (bpp == 1)
					{
						dstRow[dx] = src.constScanLine(iy)[ix];
					}
					else
					{
						std::memcpy(dstRow + dx * bpp, src.constScanLine(iy) + ix * bpp, static_cast<size_t>(bpp));
					}
				}
			}
		}
	}
	return dst;
}

} // namespace

ImageBuffer ImageBuffer::applyExifOrientation(int orientation) const
{
	switch (orientation)
	{
	case 2: // Flip H
		return applyQuarterTurnsAndFlip(*this, 0, true, false);
	case 3: // 180
		return applyQuarterTurnsAndFlip(*this, 2, false, false);
	case 4: // Flip V
		return applyQuarterTurnsAndFlip(*this, 0, false, true);
	case 5: // Transpose (Flip H + 90 CCW = Flip H + 270 CW)
		return applyQuarterTurnsAndFlip(*this, 3, true, false);
	case 6: // 90 CW
		return applyQuarterTurnsAndFlip(*this, 1, false, false);
	case 7: // Transverse (Flip H + 90 CW)
		return applyQuarterTurnsAndFlip(*this, 1, true, false);
	case 8: // 270 CW (90 CCW)
		return applyQuarterTurnsAndFlip(*this, 3, false, false);
	case 1:
	default:
		return *this;
	}
}

ImageBuffer ImageBuffer::downscaleToMaxDim(int maxDimension) const
{
	if (isEmpty() || maxDimension <= 0) return *this;
	const int longest = std::max(width, height);
	if (longest <= maxDimension) return *this;

	const double scale = static_cast<double>(maxDimension) / static_cast<double>(longest);
	const int dstW = std::max(1, static_cast<int>(std::lround(width * scale)));
	const int dstH = std::max(1, static_cast<int>(std::lround(height * scale)));

	// Always produce a clean Rgba8 preview for Browse thumbnails.
	const ImageBuffer srcRgba = (format == PixelFormat::Rgba8) ? *this : convertToRgba8();
	ImageBuffer dst;
	dst.allocate(dstW, dstH, PixelFormat::Rgba8, srcRgba.hasAlpha);

	const double rx = static_cast<double>(width) / static_cast<double>(dstW);
	const double ry = static_cast<double>(height) / static_cast<double>(dstH);

	for (int y = 0; y < dstH; ++y)
	{
		const int sy0 = std::clamp(static_cast<int>(std::floor(y * ry)), 0, height - 1);
		const int sy1 = std::clamp(static_cast<int>(std::ceil((y + 1) * ry)), sy0 + 1, height);
		uint8_t * dstRow = dst.scanLine(y);

		for (int x = 0; x < dstW; ++x)
		{
			const int sx0 = std::clamp(static_cast<int>(std::floor(x * rx)), 0, width - 1);
			const int sx1 = std::clamp(static_cast<int>(std::ceil((x + 1) * rx)), sx0 + 1, width);
			uint32_t acc[4] = {0, 0, 0, 0};
			uint32_t cnt = 0;
			for (int sy = sy0; sy < sy1; ++sy)
			{
				const uint8_t * sRow = srcRgba.constScanLine(sy);
				for (int sx = sx0; sx < sx1; ++sx)
				{
					const uint8_t * p = sRow + sx * 4;
					acc[0] += p[0];
					acc[1] += p[1];
					acc[2] += p[2];
					acc[3] += p[3];
					++cnt;
				}
			}
			const uint32_t half = cnt / 2;
			uint8_t * d = dstRow + x * 4;
			d[0] = static_cast<uint8_t>((acc[0] + half) / cnt);
			d[1] = static_cast<uint8_t>((acc[1] + half) / cnt);
			d[2] = static_cast<uint8_t>((acc[2] + half) / cnt);
			d[3] = srcRgba.hasAlpha ? static_cast<uint8_t>((acc[3] + half) / cnt) : 255;
		}
	}
	return dst;
}

ImageBuffer ImageBuffer::convertToRgba8() const
{
	if (isEmpty() || format == PixelFormat::Rgba8) return *this;
	ImageBuffer dst;
	dst.allocate(width, height, PixelFormat::Rgba8, hasAlpha);
	const int srcBpp = bpp();
	for (int y = 0; y < height; ++y)
	{
		const uint8_t * srcRow = constScanLine(y);
		uint8_t * dstRow = dst.scanLine(y);
		for (int x = 0; x < width; ++x)
		{
			const uint8_t * s = srcRow + x * srcBpp;
			uint8_t * d = dstRow + x * 4;
			for (int c = 0; c < 4; ++c)
			{
				const float v = std::clamp(sampleChannelF32(s, format, c), 0.0f, 1.0f);
				d[c] = static_cast<uint8_t>(std::lround(v * 255.0f));
			}
			if (!hasAlpha) d[3] = 255;
		}
	}
	return dst;
}

ImageBuffer ImageBuffer::convertToRgba16() const
{
	if (isEmpty() || format == PixelFormat::Rgba16) return *this;
	ImageBuffer dst;
	dst.allocate(width, height, PixelFormat::Rgba16, hasAlpha);
	const int srcBpp = bpp();
	for (int y = 0; y < height; ++y)
	{
		const uint8_t * srcRow = constScanLine(y);
		auto * dstRow = reinterpret_cast<uint16_t *>(dst.scanLine(y));
		for (int x = 0; x < width; ++x)
		{
			const uint8_t * s = srcRow + x * srcBpp;
			uint16_t * d = dstRow + x * 4;
			for (int c = 0; c < 4; ++c)
			{
				const float v = std::clamp(sampleChannelF32(s, format, c), 0.0f, 1.0f);
				d[c] = static_cast<uint16_t>(std::lround(v * 65535.0f));
			}
			if (!hasAlpha) d[3] = 65535;
		}
	}
	return dst;
}

ImageBuffer ImageBuffer::convertToRgba16F() const
{
	if (isEmpty() || format == PixelFormat::Rgba16F) return *this;
	ImageBuffer dst;
	dst.allocate(width, height, PixelFormat::Rgba16F, hasAlpha);
	const int srcBpp = bpp();
	std::vector<float> rowFlt(static_cast<size_t>(width) * 4);
	for (int y = 0; y < height; ++y)
	{
		const uint8_t * srcRow = constScanLine(y);
		for (int x = 0; x < width; ++x)
		{
			const uint8_t * s = srcRow + x * srcBpp;
			float * d = rowFlt.data() + x * 4;
			for (int c = 0; c < 4; ++c)
			{
				d[c] = sampleChannelF32(s, format, c);
			}
			if (!hasAlpha) d[3] = 1.0f;
		}
		qFloatToFloat16(reinterpret_cast<qfloat16 *>(dst.scanLine(y)), rowFlt.data(),
		                static_cast<qsizetype>(rowFlt.size()));
	}
	return dst;
}

ImageBuffer ImageBuffer::convertToGray8() const
{
	if (isEmpty() || format == PixelFormat::Gray8) return *this;
	ImageBuffer dst;
	dst.allocate(width, height, PixelFormat::Gray8, false);
	const int srcBpp = bpp();
	for (int y = 0; y < height; ++y)
	{
		const uint8_t * srcRow = constScanLine(y);
		uint8_t * dstRow = dst.scanLine(y);
		for (int x = 0; x < width; ++x)
		{
			const uint8_t * s = srcRow + x * srcBpp;
			const float r = std::clamp(sampleChannelF32(s, format, 0), 0.0f, 1.0f);
			const float g = std::clamp(sampleChannelF32(s, format, 1), 0.0f, 1.0f);
			const float b = std::clamp(sampleChannelF32(s, format, 2), 0.0f, 1.0f);
			const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
			dstRow[x] = static_cast<uint8_t>(std::lround(luma * 255.0f));
		}
	}
	return dst;
}

} // namespace clona
