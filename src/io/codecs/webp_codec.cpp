#include "codec_base.h"

#include <webp/decode.h>
#include <webp/demux.h>
#include <webp/encode.h>
#include <webp/mux.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace clona::io::codecs
{

using namespace core;

namespace
{

/// EXIF orientation from the container's EXIF chunk, if any.
Orientation webpOrientation(const WebPDemuxer * demux) noexcept
{
	WebPChunkIterator chunk{};
	if (!WebPDemuxGetChunk(demux, "EXIF", 1, &chunk))
		return Orientation::Normal;
	const int value = (chunk.chunk.bytes && chunk.chunk.size > 0)
	                      ? FormatCodec::readExifOrientation({chunk.chunk.bytes, chunk.chunk.size})
	                      : 1;
	WebPDemuxReleaseChunkIterator(&chunk);
	return orientationFromExif(value).value_or(Orientation::Normal);
}

class WebpCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }

	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/) const override
	{
		WebPBitstreamFeatures feat{};
		if (WebPGetFeatures(bytes.data(), bytes.size(), &feat) != VP8_STATUS_OK)
		{
			return std::unexpected("Invalid WebP header.");
		}
		const WebPData wdata{bytes.data(), bytes.size()};
		std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&wdata), WebPDemuxDelete);
		const ImageGeometry geometry{demux ? webpOrientation(demux.get()) : Orientation::Normal, std::nullopt};
		return ImageProbeInfo{geometry.displayWidth(feat.width, feat.height),
		                      geometry.displayHeight(feat.width, feat.height), std::nullopt, "WebP"};
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes,
	                                                 const std::filesystem::path & /*path*/, int maxDimension,
	                                                 bool /*decodeGainMap*/) const override
	{
		WebPData wdata{bytes.data(), bytes.size()};
		std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&wdata), WebPDemuxDelete);
		if (!demux)
			return std::unexpected("WebPDemux failed.");

		const int w = static_cast<int>(WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_WIDTH));
		const int h = static_cast<int>(WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_HEIGHT));
		const uint32_t flags = WebPDemuxGetI(demux.get(), WEBP_FF_FORMAT_FLAGS);

		ImageDocument doc;
		doc.primary.allocate(w, h, PixelFormat::Rgba8, (flags & ALPHA_FLAG) != 0);
		if (!WebPDecodeRGBAInto(bytes.data(), bytes.size(), doc.primary.rawData(), doc.primary.sizeInBytes(),
		                        static_cast<int>(doc.primary.strideBytes)))
		{
			return std::unexpected("WebPDecodeRGBAInto failed.");
		}

		WebPChunkIterator chunk{};
		if (WebPDemuxGetChunk(demux.get(), "ICCP", 1, &chunk))
		{
			if (chunk.chunk.bytes && chunk.chunk.size > 0)
			{
				doc.color = IccProfile{std::vector<uint8_t>(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size)};
			}
			WebPDemuxReleaseChunkIterator(&chunk);
		}
		doc.geometry.orientation = webpOrientation(demux.get());

		if (maxDimension > 0)
			doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
		return doc;
	}

	std::expected<void, std::string> encode(const std::filesystem::path & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		const ImageBuffer src = doc.primary.convertToRgba8();
		uint8_t * webpOut = nullptr;
		size_t webpSize = 0;

		if (settings.webpLossless)
		{
			webpSize = WebPEncodeLosslessRGBA(src.rawData(), src.width, src.height, static_cast<int>(src.strideBytes),
			                                  &webpOut);
		}
		else
		{
			const float q = static_cast<float>(std::clamp(settings.webpQuality, 1, 100));
			webpSize =
			    WebPEncodeRGBA(src.rawData(), src.width, src.height, static_cast<int>(src.strideBytes), q, &webpOut);
		}
		if (!webpOut || webpSize == 0)
			return std::unexpected("WebPEncode failed.");

		std::vector<uint8_t> finalBytes(webpOut, webpOut + webpSize);
		WebPFree(webpOut);

		if (const std::span<const uint8_t> icc = iccBytes(doc.color); !settings.stripIcc && !icc.empty())
		{
			WebPData imgData{finalBytes.data(), finalBytes.size()};
			std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)> mux(WebPMuxCreate(&imgData, 1), WebPMuxDelete);
			if (mux)
			{
				WebPData iccData{icc.data(), icc.size()};
				WebPMuxSetChunk(mux.get(), "ICCP", &iccData, 1);
				WebPData assembled{};
				if (WebPMuxAssemble(mux.get(), &assembled) == WEBP_MUX_OK)
				{
					finalBytes.assign(assembled.bytes, assembled.bytes + assembled.size);
					WebPDataClear(&assembled);
				}
			}
		}

		auto wr = writeWholeFile(dstPath, finalBytes);
		if (!wr)
			return wr;
		writeExiv2MetadataToFile(dstPath, meta);
		return {};
	}
};

} // namespace

const FormatCodec & webpCodec()
{
	static const WebpCodec kInstance;
	return kInstance;
}

} // namespace clona::io::codecs
