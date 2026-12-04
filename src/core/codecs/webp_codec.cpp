#include "codec_base.h"

#include <webp/decode.h>
#include <webp/demux.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace clona::codecs
{

namespace
{

class WebpCodec final : public FormatCodec
{
public:
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const QString & /*path*/) const override
	{
		WebPBitstreamFeatures feat{};
		if (WebPGetFeatures(bytes.data(), bytes.size(), &feat) != VP8_STATUS_OK)
		{
			return std::unexpected("Invalid WebP header.");
		}
		return ImageProbeInfo{feat.width, feat.height, std::nullopt, "WebP"};
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes, const QString & /*path*/,
	                                                 int maxDimension, bool /*decodeGainMap*/) const override
	{
		WebPData wdata{bytes.data(), bytes.size()};
		std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&wdata), WebPDemuxDelete);
		if (!demux) return std::unexpected("WebPDemux failed.");

		const int w = static_cast<int>(WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_WIDTH));
		const int h = static_cast<int>(WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_HEIGHT));
		const uint32_t flags = WebPDemuxGetI(demux.get(), WEBP_FF_FORMAT_FLAGS);

		ImageDocument doc;
		doc.primary.allocate(w, h, PixelFormat::Rgba8, (flags & ALPHA_FLAG) != 0);
		if (!WebPDecodeRGBAInto(bytes.data(), bytes.size(), doc.primary.rawData(), doc.primary.sizeInBytes(),
		                        doc.primary.strideBytes))
		{
			return std::unexpected("WebPDecodeRGBAInto failed.");
		}

		WebPChunkIterator chunk{};
		if (WebPDemuxGetChunk(demux.get(), "ICCP", 1, &chunk))
		{
			if (chunk.chunk.bytes && chunk.chunk.size > 0)
			{
				doc.color.iccProfile.assign(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size);
			}
			WebPDemuxReleaseChunkIterator(&chunk);
		}
		populateColorDescription(doc.color);

		if (maxDimension > 0) doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
		return doc;
	}
};

} // namespace

const FormatCodec & webpCodec()
{
	static const WebpCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
