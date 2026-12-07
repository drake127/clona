#include "image_buffer.h"

#include <lcms2.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace clona::core
{

namespace
{

struct cms_profile_deleter
{
	void operator()(cmsHPROFILE p) const noexcept
	{
		if (p)
			cmsCloseProfile(p);
	}
};

struct cms_transform_deleter
{
	void operator()(cmsHTRANSFORM t) const noexcept
	{
		if (t)
			cmsDeleteTransform(t);
	}
};

using unique_profile = std::unique_ptr<void, cms_profile_deleter>;
using unique_transform = std::unique_ptr<void, cms_transform_deleter>;

float sample_channel_f32(const uint8_t * px, pixel_format fmt, int ch) noexcept
{
	switch (fmt)
	{
	case pixel_format::gray8:
		return (ch == 3) ? 1.0f : (static_cast<float>(px[0]) / 255.0f);
	case pixel_format::rgba8:
		return static_cast<float>(px[ch]) / 255.0f;
	case pixel_format::rgba16:
	{
		uint16_t v = 0;
		std::memcpy(&v, px + ch * 2, 2);
		return static_cast<float>(v) / 65535.0f;
	}
	case pixel_format::rgba16f:
	{
		_Float16 h{};
		std::memcpy(&h, px + ch * 2, 2);
		return static_cast<float>(h);
	}
	}
	return 0.0f;
}

} // namespace

// -----------------------------------------------------------------------------
// image_buffer operations
// -----------------------------------------------------------------------------

image_buffer image_buffer::copy_rect(const pixel_rect & rect) const
{
	const int x0 = std::clamp(rect.x, 0, width_);
	const int y0 = std::clamp(rect.y, 0, height_);
	const int x1 = std::clamp(rect.x + rect.width, x0, width_);
	const int y1 = std::clamp(rect.y + rect.height, y0, height_);
	image_buffer dst;
	if (x1 == x0 || y1 == y0)
		return dst;
	dst.allocate(x1 - x0, y1 - y0, format_, has_alpha_);
	const size_t offset = static_cast<size_t>(x0) * static_cast<size_t>(bpp());
	for (int y = y0; y < y1; ++y)
	{
		std::memcpy(dst.scan_line(y - y0), const_scan_line(y) + offset, dst.stride_bytes());
	}
	return dst;
}

image_buffer image_buffer::downscale_to_fit(int max_width, int max_height) const
{
	if (is_empty() || max_width <= 0 || max_height <= 0 || (width_ <= max_width && height_ <= max_height))
		return *this;

	const double scale = std::min(static_cast<double>(max_width) / width_, static_cast<double>(max_height) / height_);
	const int dst_w = std::max(1, static_cast<int>(std::lround(width_ * scale)));
	const int dst_h = std::max(1, static_cast<int>(std::lround(height_ * scale)));

	// Always produce a clean Rgba8 preview for Browse thumbnails.
	const image_buffer src_rgba = (format_ == pixel_format::rgba8) ? *this : convert_to_rgba8();
	image_buffer dst;
	dst.allocate(dst_w, dst_h, pixel_format::rgba8, src_rgba.has_alpha());

	const double rx = static_cast<double>(width_) / static_cast<double>(dst_w);
	const double ry = static_cast<double>(height_) / static_cast<double>(dst_h);

	for (int y = 0; y < dst_h; ++y)
	{
		const int sy0 = std::clamp(static_cast<int>(std::floor(y * ry)), 0, height_ - 1);
		const int sy1 = std::clamp(static_cast<int>(std::ceil((y + 1) * ry)), sy0 + 1, height_);
		uint8_t * dst_row = dst.scan_line(y);

		for (int x = 0; x < dst_w; ++x)
		{
			const int sx0 = std::clamp(static_cast<int>(std::floor(x * rx)), 0, width_ - 1);
			const int sx1 = std::clamp(static_cast<int>(std::ceil((x + 1) * rx)), sx0 + 1, width_);
			uint32_t acc[4] = {0, 0, 0, 0};
			uint32_t cnt = 0;
			for (int sy = sy0; sy < sy1; ++sy)
			{
				const uint8_t * s_row = src_rgba.const_scan_line(sy);
				for (int sx = sx0; sx < sx1; ++sx)
				{
					const uint8_t * p = s_row + sx * 4;
					acc[0] += p[0];
					acc[1] += p[1];
					acc[2] += p[2];
					acc[3] += p[3];
					++cnt;
				}
			}
			const uint32_t half = cnt / 2;
			uint8_t * d = dst_row + x * 4;
			d[0] = static_cast<uint8_t>((acc[0] + half) / cnt);
			d[1] = static_cast<uint8_t>((acc[1] + half) / cnt);
			d[2] = static_cast<uint8_t>((acc[2] + half) / cnt);
			d[3] = src_rgba.has_alpha() ? static_cast<uint8_t>((acc[3] + half) / cnt) : 255;
		}
	}
	return dst;
}

image_buffer image_buffer::convert_to_rgba8() const
{
	if (is_empty() || format_ == pixel_format::rgba8)
		return *this;
	image_buffer dst;
	dst.allocate(width_, height_, pixel_format::rgba8, has_alpha_);
	const int src_bpp = bpp();
	for (int y = 0; y < height_; ++y)
	{
		const uint8_t * src_row = const_scan_line(y);
		uint8_t * dst_row = dst.scan_line(y);
		for (int x = 0; x < width_; ++x)
		{
			const uint8_t * s = src_row + x * src_bpp;
			uint8_t * d = dst_row + x * 4;
			for (int c = 0; c < 4; ++c)
			{
				const float v = std::clamp(sample_channel_f32(s, format_, c), 0.0f, 1.0f);
				d[c] = static_cast<uint8_t>(std::lround(v * 255.0f));
			}
			if (!has_alpha_)
				d[3] = 255;
		}
	}
	return dst;
}

image_buffer image_buffer::convert_to_rgba16() const
{
	if (is_empty() || format_ == pixel_format::rgba16)
		return *this;
	image_buffer dst;
	dst.allocate(width_, height_, pixel_format::rgba16, has_alpha_);
	const int src_bpp = bpp();
	for (int y = 0; y < height_; ++y)
	{
		const uint8_t * src_row = const_scan_line(y);
		auto * dst_row = reinterpret_cast<uint16_t *>(dst.scan_line(y));
		for (int x = 0; x < width_; ++x)
		{
			const uint8_t * s = src_row + x * src_bpp;
			uint16_t * d = dst_row + x * 4;
			for (int c = 0; c < 4; ++c)
			{
				const float v = std::clamp(sample_channel_f32(s, format_, c), 0.0f, 1.0f);
				d[c] = static_cast<uint16_t>(std::lround(v * 65535.0f));
			}
			if (!has_alpha_)
				d[3] = 65535;
		}
	}
	return dst;
}

image_buffer image_buffer::convert_to_rgba16f() const
{
	if (is_empty() || format_ == pixel_format::rgba16f)
		return *this;
	image_buffer dst;
	dst.allocate(width_, height_, pixel_format::rgba16f, has_alpha_);
	const int src_bpp = bpp();
	std::vector<_Float16> row_half(static_cast<size_t>(width_) * 4);
	for (int y = 0; y < height_; ++y)
	{
		const uint8_t * src_row = const_scan_line(y);
		for (int x = 0; x < width_; ++x)
		{
			const uint8_t * s = src_row + x * src_bpp;
			_Float16 * d = row_half.data() + x * 4;
			for (int c = 0; c < 4; ++c)
			{
				d[c] = static_cast<_Float16>(sample_channel_f32(s, format_, c));
			}
			if (!has_alpha_)
				d[3] = static_cast<_Float16>(1.0f);
		}
		std::memcpy(dst.scan_line(y), row_half.data(), row_half.size() * sizeof(_Float16));
	}
	return dst;
}

// -----------------------------------------------------------------------------
// lcms2 Color Management & Exact ICC -> Linear HDR Reconstruction
// -----------------------------------------------------------------------------

namespace
{

/// The description of the ICC profile @p icc, empty if it has none or is invalid.
std::string describe_icc_profile(std::span<const uint8_t> icc)
{
	if (icc.empty())
		return {};
	unique_profile prof(cmsOpenProfileFromMem(icc.data(), static_cast<cmsUInt32Number>(icc.size())));
	if (!prof)
		return {};

	char buf[256]{};
	const cmsUInt32Number len = cmsGetProfileInfoASCII(prof.get(), cmsInfoDescription, "en", "US", buf, sizeof(buf));
	if (len == 0)
		return {};
	buf[sizeof(buf) - 1] = '\0';
	return std::string(buf);
}

/// The closest of BT.709, Display P3 and BT.2020 to the primaries of the ICC profile @p icc.
color_primaries detect_primaries_from_icc(std::span<const uint8_t> icc)
{
	if (icc.empty())
		return color_primaries::bt709;
	const std::string desc = describe_icc_profile(icc);
	if (desc.find("2020") != std::string::npos || desc.find("Rec2020") != std::string::npos ||
	    desc.find("ProPhoto") != std::string::npos || desc.find("Adobe") != std::string::npos)
	{
		return color_primaries::bt2020;
	}
	if (desc.find("P3") != std::string::npos || desc.find("p3") != std::string::npos)
	{
		return color_primaries::display_p3;
	}
	if (desc.find("sRGB") != std::string::npos || desc.find("srgb") != std::string::npos ||
	    desc.find("709") != std::string::npos)
	{
		return color_primaries::bt709;
	}
	// Check chromaticity by transforming pure primaries into linear BT.709 when description is generic:
	// - BT.709 / sRGB: min_val ≈ 0.0
	// - Display P3:    min_val ≈ -0.225 (green primary)
	// - AdobeRGB:      min_val ≈ -0.398 (green primary)
	// - BT.2020:       min_val ≈ -0.588 (green primary)
	unique_profile src(cmsOpenProfileFromMem(icc.data(), static_cast<cmsUInt32Number>(icc.size())));
	if (!src)
		return color_primaries::bt709;
	constexpr cmsCIExyY d65 = {0.3127, 0.3290, 1.0};
	constexpr cmsCIExyYTRIPLE bt709 = {{0.640, 0.330, 1.0}, {0.300, 0.600, 1.0}, {0.150, 0.060, 1.0}};
	cmsToneCurve * lin_curve = cmsBuildGamma(nullptr, 1.0);
	if (!lin_curve)
		return color_primaries::bt709;
	cmsToneCurve * curves[3] = {lin_curve, lin_curve, lin_curve};
	unique_profile lin_bt709(cmsCreateRGBProfile(&d65, &bt709, curves));
	cmsFreeToneCurve(lin_curve);
	if (!lin_bt709)
		return color_primaries::bt709;
	unique_transform xf(cmsCreateTransform(src.get(), TYPE_RGB_FLT, lin_bt709.get(), TYPE_RGB_FLT,
	                                       INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE));
	if (!xf)
		return color_primaries::bt709;

	const float test_rgb[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
	float out_rgb[9]{};
	cmsDoTransform(xf.get(), test_rgb, out_rgb, 3);
	const float min_val = *std::min_element(out_rgb, out_rgb + 9);
	if (min_val < -0.30f)
		return color_primaries::bt2020;
	if (min_val < -0.05f)
		return color_primaries::display_p3;
	return color_primaries::bt709;
}

} // namespace

namespace
{

std::string primaries_name(color_primaries primaries)
{
	switch (primaries)
	{
	case color_primaries::bt709:
		return "sRGB";
	case color_primaries::bt470m:
		return "BT.470 System M";
	case color_primaries::bt601_625:
		return "BT.601 (625 lines)";
	case color_primaries::bt601_525:
		return "BT.601 (525 lines)";
	case color_primaries::bt2020:
		return "Rec.2020";
	case color_primaries::dci:
		return "DCI-P3";
	case color_primaries::display_p3:
		return "Display P3";
	case color_primaries::ebu3213:
		return "EBU 3213";
	}
	return "sRGB";
}

std::string_view transfer_suffix(transfer_function transfer)
{
	switch (transfer)
	{
	case transfer_function::srgb:
		return "";
	case transfer_function::bt709:
		return " (BT.709)";
	case transfer_function::gamma22:
		return " (Gamma 2.2)";
	case transfer_function::gamma28:
		return " (Gamma 2.8)";
	case transfer_function::linear:
		return " (Linear)";
	case transfer_function::pq:
		return " (PQ)";
	case transfer_function::hlg:
		return " (HLG)";
	}
	return "";
}

} // namespace

color_primaries estimate_primaries(const color_info & color)
{
	const auto * parametric = std::get_if<parametric_color>(&color);
	return parametric ? parametric->primaries : detect_primaries_from_icc(icc_bytes(color));
}

std::string describe_color(const color_info & color)
{
	if (const auto * icc = std::get_if<icc_profile>(&color))
	{
		if (std::string desc = describe_icc_profile(icc->bytes); !desc.empty())
			return desc;
		return primaries_name(detect_primaries_from_icc(icc->bytes));
	}
	const auto & parametric = std::get<parametric_color>(color);
	return primaries_name(parametric.primaries) + std::string(transfer_suffix(parametric.transfer));
}

} // namespace clona::core
