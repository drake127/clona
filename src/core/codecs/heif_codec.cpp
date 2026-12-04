#include "codec_base.h"

#include <libheif/heif.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace clona::codecs
{

namespace
{

class HeifCodec final : public FormatCodec
{
public:
	bool supportsEncode() const noexcept override { return true; }
	std::expected<ImageProbeInfo, std::string> probe(std::span<const uint8_t> bytes,
	                                                 const QString & /*path*/) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx) return std::unexpected("Failed to allocate heif_context.");
		if (heif_context_read_from_memory_without_copy(ctx.get(), bytes.data(), bytes.size(), nullptr).code !=
		    heif_error_Ok)
		{
			return std::unexpected("Failed to parse HEIF container.");
		}
		heif_image_handle * handle = nullptr;
		if (heif_context_get_primary_image_handle(ctx.get(), &handle).code != heif_error_Ok || !handle)
		{
			return std::unexpected("Failed to get HEIF primary image handle.");
		}
		ImageProbeInfo info{heif_image_handle_get_width(handle), heif_image_handle_get_height(handle), std::nullopt,
		                    "HEIF"};

		const int nAux = heif_image_handle_get_number_of_auxiliary_images(handle, 0);
		if (nAux > 0)
		{
			std::vector<heif_item_id> ids(static_cast<size_t>(nAux));
			heif_image_handle_get_list_of_auxiliary_image_IDs(handle, 0, ids.data(), nAux);
			for (heif_item_id id : ids)
			{
				heif_image_handle * auxH = nullptr;
				if (heif_image_handle_get_auxiliary_image_handle(handle, id, &auxH).code == heif_error_Ok && auxH)
				{
					const char * auxType = nullptr;
					if (heif_image_handle_get_auxiliary_type(auxH, &auxType).code == heif_error_Ok && auxType)
					{
						if (std::strstr(auxType, "hdrgainmap") != nullptr)
						{
							GainMapParams p;
							p.gainMapMax = {2.0f, 2.0f, 2.0f};
							p.hdrCapacityMax = 2.0f;
							info.gainMap = p;
						}
						heif_image_handle_release_auxiliary_type(auxH, &auxType);
					}
					heif_image_handle_release(auxH);
				}
			}
		}
		heif_image_handle_release(handle);
		return info;
	}

	std::expected<ImageDocument, std::string> decode(std::span<const uint8_t> bytes, const QString & /*path*/,
	                                                 int maxDimension, bool decodeGainMap) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx) return std::unexpected("Failed to allocate heif_context.");
		if (heif_context_read_from_memory_without_copy(ctx.get(), bytes.data(), bytes.size(), nullptr).code !=
		    heif_error_Ok)
		{
			return std::unexpected("Failed to read HEIF container.");
		}

		heif_image_handle * handle = nullptr;
		if (heif_context_get_primary_image_handle(ctx.get(), &handle).code != heif_error_Ok || !handle)
		{
			return std::unexpected("Failed to get HEIF primary image handle.");
		}
		std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> hGuard(handle,
		                                                                                heif_image_handle_release);

		const bool hasAlpha = (heif_image_handle_has_alpha_channel(handle) != 0);
		const int bpp = heif_image_handle_get_luma_bits_per_pixel(handle);
		const bool use16 = (bpp > 8);

		heif_image * hImg = nullptr;
		const heif_chroma chroma = use16 ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA;
		if (heif_decode_image(handle, &hImg, heif_colorspace_RGB, chroma, nullptr).code != heif_error_Ok || !hImg)
		{
			return std::unexpected("heif_decode_image failed.");
		}
		std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(hImg, heif_image_release);

		int stride = 0;
		const uint8_t * plane = heif_image_get_plane_readonly(hImg, heif_channel_interleaved, &stride);
		const int w = heif_image_get_width(hImg, heif_channel_interleaved);
		const int h = heif_image_get_height(hImg, heif_channel_interleaved);
		if (!plane || w <= 0 || h <= 0) return std::unexpected("HEIF decoded plane is empty.");

		ImageDocument doc;
		doc.primary.allocate(w, h, use16 ? PixelFormat::Rgba16 : PixelFormat::Rgba8, hasAlpha);
		if (use16)
		{
			const int shift = std::max(0, 16 - bpp);
			for (int y = 0; y < h; ++y)
			{
				const auto * s = reinterpret_cast<const uint16_t *>(plane + static_cast<size_t>(y) * stride);
				auto * d = reinterpret_cast<uint16_t *>(doc.primary.scanLine(y));
				for (int i = 0; i < w * 4; ++i)
					d[i] = static_cast<uint16_t>(s[i] << shift);
			}
		}
		else
		{
			for (int y = 0; y < h; ++y)
			{
				std::memcpy(doc.primary.scanLine(y), plane + static_cast<size_t>(y) * stride,
				            static_cast<size_t>(w) * 4);
			}
		}

		const size_t iccSize = heif_image_handle_get_raw_color_profile_size(handle);
		if (iccSize > 0)
		{
			doc.color.iccProfile.resize(iccSize);
			if (heif_image_handle_get_raw_color_profile(handle, doc.color.iccProfile.data()).code != heif_error_Ok)
			{
				doc.color.iccProfile.clear();
			}
		}
		else
		{
			heif_color_profile_nclx * nclx = nullptr;
			if (heif_image_handle_get_nclx_color_profile(handle, &nclx).code == heif_error_Ok && nclx)
			{
				if (nclx->color_primaries == heif_color_primaries_ITU_R_BT_2020_2_and_2100_0)
				{
					doc.color.primaries = ColorPrimaries::Bt2020;
				}
				else if (nclx->color_primaries == 12)
				{
					doc.color.primaries = ColorPrimaries::DisplayP3;
				}
				heif_nclx_color_profile_free(nclx);
			}
		}
		populateColorDescription(doc.color);

		if (decodeGainMap)
		{
			const int nAux = heif_image_handle_get_number_of_auxiliary_images(handle, 0);
			if (nAux > 0)
			{
				std::vector<heif_item_id> ids(static_cast<size_t>(nAux));
				heif_image_handle_get_list_of_auxiliary_image_IDs(handle, 0, ids.data(), nAux);
				for (heif_item_id id : ids)
				{
					heif_image_handle * auxH = nullptr;
					if (heif_image_handle_get_auxiliary_image_handle(handle, id, &auxH).code == heif_error_Ok && auxH)
					{
						const char * auxType = nullptr;
						bool isGm = false;
						if (heif_image_handle_get_auxiliary_type(auxH, &auxType).code == heif_error_Ok && auxType)
						{
							isGm = (std::strstr(auxType, "hdrgainmap") != nullptr);
							heif_image_handle_release_auxiliary_type(auxH, &auxType);
						}
						if (isGm)
						{
							heif_image * gmHImg = nullptr;
							if (heif_decode_image(auxH, &gmHImg, heif_colorspace_monochrome, heif_chroma_monochrome,
							                      nullptr)
							            .code == heif_error_Ok &&
							    gmHImg)
							{
								int gmStride = 0;
								const uint8_t * gmPlane =
								    heif_image_get_plane_readonly(gmHImg, heif_channel_Y, &gmStride);
								const int gw = heif_image_get_width(gmHImg, heif_channel_Y);
								const int gh = heif_image_get_height(gmHImg, heif_channel_Y);
								if (gmPlane && gw > 0 && gh > 0)
								{
									GainMapData gm;
									gm.params.gainMapMax = {2.0f, 2.0f, 2.0f};
									gm.params.hdrCapacityMax = 2.0f;
									gm.image.allocate(gw, gh, PixelFormat::Gray8, false);
									for (int y = 0; y < gh; ++y)
									{
										std::memcpy(gm.image.scanLine(y), gmPlane + static_cast<size_t>(y) * gmStride,
										            static_cast<size_t>(gw));
									}
									doc.gainMap = std::move(gm);
								}
								heif_image_release(gmHImg);
							}
						}
						heif_image_handle_release(auxH);
					}
				}
			}
		}

		if (maxDimension > 0) doc.primary = doc.primary.downscaleToMaxDim(maxDimension);
		return doc;
	}
	std::expected<void, std::string> encode(const QString & dstPath, const ImageDocument & doc,
	                                        const ExportSettings & settings,
	                                        const PreparedMetadata & meta) const override
	{
		std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
		if (!ctx) return std::unexpected("Failed to allocate heif_context.");

		heif_encoder * encoder = nullptr;
		if (heif_context_get_encoder_for_format(ctx.get(), heif_compression_HEVC, &encoder).code != heif_error_Ok ||
		    !encoder)
		{
			return std::unexpected("No HEVC encoder available in libheif.");
		}
		std::unique_ptr<heif_encoder, decltype(&heif_encoder_release)> encGuard(encoder, heif_encoder_release);

		if (settings.heicLossless)
			heif_encoder_set_lossless(encoder, 1);
		else
			heif_encoder_set_lossy_quality(encoder, std::clamp(settings.heicQuality, 1, 100));

		const ImageBuffer src = doc.primary.convertToRgba8();
		heif_image * hImg = nullptr;
		if (heif_image_create(src.width, src.height, heif_colorspace_RGB,
		                      src.hasAlpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB, &hImg)
		            .code != heif_error_Ok ||
		    !hImg)
		{
			return std::unexpected("heif_image_create failed.");
		}
		std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(hImg, heif_image_release);

		if (heif_image_add_plane(hImg, heif_channel_interleaved, src.width, src.height, 8).code != heif_error_Ok)
		{
			return std::unexpected("heif_image_add_plane failed.");
		}
		int stride = 0;
		uint8_t * dst = heif_image_get_plane(hImg, heif_channel_interleaved, &stride);
		if (src.hasAlpha)
		{
			for (int y = 0; y < src.height; ++y)
			{
				std::memcpy(dst + static_cast<size_t>(y) * stride, src.constScanLine(y),
				            static_cast<size_t>(src.width) * 4);
			}
		}
		else
		{
			const std::vector<uint8_t> rgb = stripAlphaToRgb8(src);
			for (int y = 0; y < src.height; ++y)
			{
				std::memcpy(dst + static_cast<size_t>(y) * stride, rgb.data() + static_cast<size_t>(y) * src.width * 3,
				            static_cast<size_t>(src.width) * 3);
			}
		}

		if (!settings.stripIcc && !doc.color.iccProfile.empty())
		{
			heif_image_set_raw_color_profile(hImg, "prof", doc.color.iccProfile.data(), doc.color.iccProfile.size());
		}

		heif_image_handle * outHandle = nullptr;
		const heif_error encErr = heif_context_encode_image(ctx.get(), hImg, encoder, nullptr, &outHandle);
		if (encErr.code != heif_error_Ok)
		{
			return std::unexpected(std::string("heif_context_encode_image failed: ") +
			                       (encErr.message ? encErr.message : "unknown"));
		}
		if (outHandle)
		{
			if (const auto exifBlob = meta.encodeExifBlob(); !exifBlob.empty())
			{
				heif_context_add_exif_metadata(ctx.get(), outHandle, exifBlob.data(),
				                               static_cast<int>(exifBlob.size()));
			}
			if (const auto xmpBlob = meta.encodeXmpBlob(); !xmpBlob.empty())
			{
				heif_context_add_XMP_metadata(ctx.get(), outHandle, xmpBlob.data(), static_cast<int>(xmpBlob.size()));
			}
			heif_image_handle_release(outHandle);
		}

		const heif_error wrErr = heif_context_write_to_file(ctx.get(), dstPath.toStdString().c_str());
		if (wrErr.code != heif_error_Ok)
		{
			return std::unexpected(std::string("heif_context_write_to_file failed: ") +
			                       (wrErr.message ? wrErr.message : "unknown"));
		}
		return {};
	}
};

} // namespace

const FormatCodec & heifCodec()
{
	static const HeifCodec kInstance;
	return kInstance;
}

} // namespace clona::codecs
