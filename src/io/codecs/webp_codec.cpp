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

class webp_codec_impl final : public format_codec
{
public:
	image_document decode(std::span<const uint8_t> bytes, const std::filesystem::path & /*path*/,
	                      const image_metadata & metadata, const std::optional<image_region> & /*region*/,
	                      std::stop_token /*stop*/) const override
	{
		WebPData wdata{bytes.data(), bytes.size()};
		std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&wdata), WebPDemuxDelete);
		if (!demux)
			throw webp_decode_error("libwebp cannot read the container.", VP8_STATUS_BITSTREAM_ERROR);

		const int w = static_cast<int>(WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_WIDTH));
		const int h = static_cast<int>(WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_HEIGHT));
		const uint32_t flags = WebPDemuxGetI(demux.get(), WEBP_FF_FORMAT_FLAGS);

		image_document doc;
		doc.primary.allocate(w, h, pixel_format::rgba8, (flags & ALPHA_FLAG) != 0);
		if (!WebPDecodeRGBAInto(bytes.data(), bytes.size(), doc.primary.raw_data(), doc.primary.size_in_bytes(),
		                        static_cast<int>(doc.primary.stride_bytes())))
		{
			throw webp_decode_error("libwebp cannot decode the image.", VP8_STATUS_BITSTREAM_ERROR);
		}

		WebPChunkIterator chunk{};
		if (WebPDemuxGetChunk(demux.get(), "ICCP", 1, &chunk))
		{
			if (chunk.chunk.bytes && chunk.chunk.size > 0)
			{
				doc.color = icc_profile{std::vector<uint8_t>(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size)};
			}
			WebPDemuxReleaseChunkIterator(&chunk);
		}
		doc.geometry.orientation = metadata.exif().orientation.value_or(orientation::normal);
		return doc;
	}

	void encode(const std::filesystem::path & dst_path, const image_document & doc, const export_settings & settings,
	            const prepared_metadata & meta) const override
	{
		const image_buffer src = doc.primary.convert_to_rgba8();
		uint8_t * webp_out = nullptr;
		size_t webp_size = 0;

		if (settings.webp_lossless)
		{
			webp_size = WebPEncodeLosslessRGBA(src.raw_data(), src.width(), src.height(),
			                                   static_cast<int>(src.stride_bytes()), &webp_out);
		}
		else
		{
			const float q = static_cast<float>(std::clamp(settings.webp_quality, 1, 100));
			webp_size = WebPEncodeRGBA(src.raw_data(), src.width(), src.height(), static_cast<int>(src.stride_bytes()),
			                           q, &webp_out);
		}
		if (!webp_out || webp_size == 0)
			throw encode_error("WebPEncode failed.");

		std::vector<uint8_t> final_bytes(webp_out, webp_out + webp_size);
		WebPFree(webp_out);

		if (const std::span<const uint8_t> icc = icc_bytes(doc.color); !settings.strip_icc && !icc.empty())
		{
			WebPData img_data{final_bytes.data(), final_bytes.size()};
			std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)> mux(WebPMuxCreate(&img_data, 1), WebPMuxDelete);
			if (mux)
			{
				WebPData icc_data{icc.data(), icc.size()};
				WebPMuxSetChunk(mux.get(), "ICCP", &icc_data, 1);
				WebPData assembled{};
				if (WebPMuxAssemble(mux.get(), &assembled) == WEBP_MUX_OK)
				{
					final_bytes.assign(assembled.bytes, assembled.bytes + assembled.size);
					WebPDataClear(&assembled);
				}
			}
		}

		write_whole_file(dst_path, final_bytes);
		write_exiv2_metadata_to_file(dst_path, meta);
	}
};

} // namespace

const format_codec & webp_codec()
{
	static const webp_codec_impl instance;
	return instance;
}

} // namespace clona::io::codecs
