#include "image_buffer.h"

#include <algorithm>
#include <cstring>

namespace clona
{

namespace
{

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

} // namespace clona
