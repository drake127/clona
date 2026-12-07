#include "presenter.h"
#include "device_impl.h"
#include "render_image_impl.h"

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/dither.h>
#include <libplacebo/filters.h>
#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/swapchain.h>
#include <libplacebo/utils/upload.h>
#include <libplacebo/vulkan.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

namespace clona::render
{

using namespace core;

namespace
{

constexpr float clear_gray_linear = 0.0063f;       // ~0.10 in Gamma 2.2 (linear light)
constexpr float active_tile_gray_linear = 0.0177f; // ~0.16 in Gamma 2.2 (linear light)
constexpr float pq_peak_nits = 10000.0f;
static_assert(sdr_white_nits == PL_COLOR_SDR_WHITE, "Clona and libplacebo must agree on the luminance of SDR white");

/// Unbounded linear scRGB (BT.709/sRGB primaries + linear transfer): covers P3, AdobeRGB, ProPhoto, HDR > 1.0.
constexpr pl_color_space scrgb_linear{
    .primaries = PL_COLOR_PRIM_BT_709,
    .transfer = PL_COLOR_TRC_LINEAR,
    .hdr = {},
};

/// Universal libplacebo PRE_OUTPUT hook for Gamut / HDR Overlay.
/// Works for ANY output color space (linear scRGB, BT.2020 Gamma 2.2, BT.2100 PQ, etc.)
/// by using libplacebo's own linearize -> exact primaries-to-sRGB matrix -> delinearize pipeline.
pl_hook_res universal_gamut_overlay_hook(void * /*priv*/, const pl_hook_params * p)
{
	pl_shader sh = p->sh;

	// 1. Linearize from whatever transfer function the output uses (no-op if already LINEAR).
	pl_shader_linearize(sh, &p->color);

	// 2. Compute exact D65 3x3 matrix from the active primaries -> linear sRGB (BT.709).
	const pl_raw_primaries * src_prim =
	    pl_raw_primaries_get(p->color.primaries != PL_COLOR_PRIM_UNKNOWN ? p->color.primaries : PL_COLOR_PRIM_BT_709);
	const pl_raw_primaries * srgb_prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_709);
	const pl_matrix3x3 to_srgb = pl_get_color_mapping_matrix(src_prim, srgb_prim, PL_INTENT_RELATIVE_COLORIMETRIC);

	// Pass matrix rows explicitly as vec3 uniforms to avoid any row/column-major ambiguity.
	const pl_shader_var vars[3] = {
	    {.var = pl_var_vec3("u_r0"), .data = to_srgb.m[0], .dynamic = false},
	    {.var = pl_var_vec3("u_r1"), .data = to_srgb.m[1], .dynamic = false},
	    {.var = pl_var_vec3("u_r2"), .data = to_srgb.m[2], .dynamic = false},
	};

	pl_custom_shader cs{};
	cs.description = "clona_universal_gamut_overlay";
	cs.input = PL_SHADER_SIG_COLOR;
	cs.output = PL_SHADER_SIG_COLOR;
	cs.variables = vars;
	cs.num_variables = 3;
	cs.body = R"(
        vec3 srgb = vec3(dot(u_r0, color.rgb), dot(u_r1, color.rgb), dot(u_r2, color.rgb));
        float mn = min(srgb.r, min(srgb.g, srgb.b));
        float mx = max(srgb.r, max(srgb.g, srgb.b));
        float luma = clamp(dot(max(srgb, 0.0), vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
        if (mx > 1.003) {
            color.rgb = vec3(1.0, 0.65, 0.0); // HDR / peak > 1.0 (amber)
        } else if (mn < -0.003) {
            color.rgb = mix(vec3(luma * 0.25), vec3(1.0, 0.04, 0.72), 0.85); // Out-of-sRGB wide gamut (magenta)
        } else {
            color.rgb = vec3(luma * 0.25); // In-gamut sRGB (dimmed neutral grayscale)
        }
    )";
	pl_shader_custom(sh, &cs);

	// 3. Re-encode back into the active output transfer function (Gamma 2.2, PQ, or no-op if LINEAR).
	pl_shader_delinearize(sh, &p->color);

	// TRAP: We mutated p->sh (= img->sh) in-place without changing color, repr, components, or
	// dimensions. Returning PL_HOOK_SIG_COLOR on a non-resizable stage (PL_HOOK_PRE_OUTPUT)
	// causes libplacebo to check `res.sh->output_w != img->w`, which FAILS whenever the upstream
	// pass created a flexible-size shader (output_w == 0, e.g. direct/Nearest sampling) — permanently
	// blacklisting the hook's signature after the first frame! Returning PL_HOOK_SIG_NONE keeps
	// our in-place mutations to img->sh intact without triggering the resize check.
	pl_hook_res res{};
	res.output = PL_HOOK_SIG_NONE;
	return res;
}

constexpr pl_hook universal_gamut_hook{
    .stages = PL_HOOK_PRE_OUTPUT,
    .input = PL_HOOK_SIG_COLOR,
    .priv = nullptr,
    .parameters = nullptr,
    .num_parameters = 0,
    .reset = nullptr,
    .hook = &universal_gamut_overlay_hook,
    .signature = 0x434C4F4E41474D54ULL, // "CLONAGMT"
};

/// Builds still-photo render params shared by live swapchain rendering and offscreen tests.
/// Avoids video-centric presets (sigmoid, deband, temporal peak detect, frame mixer) that corrupt
/// wide-gamut negative scRGB coordinates, HDR peaks > 1.0, or exact linear pixel values.
/// Uses colorimetric gamut mapping (pl_gamut_map_clip) so libplacebo's perceptual 3D-LUT gamut
/// mapper does not desaturate ICC-profiled sRGB / P3 / AdobeRGB / BT.2020 primaries on either
/// the linear scRGB scene or the BT.2020 outputs.
pl_render_params make_still_render_params(downscaler downscaler, bool gamut_overlay) noexcept
{
	static const pl_color_map_params still_color_map_params = []()
	{
		pl_color_map_params p = pl_color_map_default_params;
		p.gamut_mapping = &pl_gamut_map_clip;
		return p;
	}();

	pl_render_params params = pl_render_default_params;
	params.frame_mixer = nullptr;
	params.sigmoid_params = nullptr;
	params.deband_params = nullptr;
	params.peak_detect_params = nullptr;
	params.color_map_params = &still_color_map_params;
	params.downscaler = (downscaler == downscaler::hermite) ? &pl_filter_hermite : &pl_filter_mitchell;
	params.background = PL_CLEAR_COLOR;
	params.border = PL_CLEAR_SKIP;
	static constexpr const pl_hook * gamut_hooks[] = {&universal_gamut_hook};
	if (gamut_overlay)
	{
		params.hooks = gamut_hooks;
		params.num_hooks = 1;
	}
	return params;
}

pl_color_primaries to_placebo(color_primaries primaries) noexcept
{
	switch (primaries)
	{
	case color_primaries::bt709:
		return PL_COLOR_PRIM_BT_709;
	case color_primaries::bt470m:
		return PL_COLOR_PRIM_BT_470M;
	case color_primaries::bt601_625:
		return PL_COLOR_PRIM_BT_601_625;
	case color_primaries::bt601_525:
		return PL_COLOR_PRIM_BT_601_525;
	case color_primaries::bt2020:
		return PL_COLOR_PRIM_BT_2020;
	case color_primaries::dci:
		return PL_COLOR_PRIM_DCI_P3;
	case color_primaries::display_p3:
		return PL_COLOR_PRIM_DISPLAY_P3;
	case color_primaries::ebu3213:
		return PL_COLOR_PRIM_EBU_3213;
	}
	return PL_COLOR_PRIM_BT_709;
}

pl_color_transfer to_placebo(transfer_function transfer) noexcept
{
	switch (transfer)
	{
	case transfer_function::bt709:
		return PL_COLOR_TRC_BT_1886;
	case transfer_function::gamma22:
		return PL_COLOR_TRC_GAMMA22;
	case transfer_function::gamma28:
		return PL_COLOR_TRC_GAMMA28;
	case transfer_function::linear:
		return PL_COLOR_TRC_LINEAR;
	case transfer_function::srgb:
		return PL_COLOR_TRC_SRGB;
	case transfer_function::pq:
		return PL_COLOR_TRC_PQ;
	case transfer_function::hlg:
		return PL_COLOR_TRC_HLG;
	}
	return PL_COLOR_TRC_SRGB;
}

/// A tile placed in a frame: what of its stored pixels is drawn where.
struct tile_draw
{
	const render_image * image = nullptr;
	bool apply_gain_map = false; ///< Weights the gain map of @c image, if it has one, by the display's headroom.
	/// Subpixel crop in stored image pixels (x0 > x1 mirrors), rotated by @c clockwise_turns onto the dst rect.
	float src_x0 = 0.0f, src_y0 = 0.0f, src_x1 = 0.0f, src_y1 = 0.0f;
	int clockwise_turns = 0;
	float dst_x0 = 0.0f, dst_y0 = 0.0f, dst_x1 = 0.0f, dst_y1 = 0.0f; ///< Clipped rect in top-left physical pixels.
	bool nearest_upscale = false;
	visualization vis = visualization::none;
};

/// Where @p t is drawn in a @p frame_w x @p frame_h frame, or nothing when none of it is visible.
std::optional<tile_draw> place(const tile & t, int frame_w, int frame_h) noexcept
{
	if (!t.image)
		return std::nullopt;
	const rect_f shown = image_rect(t);
	const float draw_w = shown.x1 - shown.x0;
	const float draw_h = shown.y1 - shown.y0;
	// The visible part of the tile, then of the image in it.
	const float vis_x0 = std::max(t.rect.x0, 0.0f);
	const float vis_y0 = std::max(t.rect.y0, 0.0f);
	const float vis_x1 = std::min(t.rect.x1, static_cast<float>(frame_w));
	const float vis_y1 = std::min(t.rect.y1, static_cast<float>(frame_h));
	if (draw_w <= 0.0f || draw_h <= 0.0f || vis_x1 <= vis_x0 || vis_y1 <= vis_y0)
		return std::nullopt;
	const float clip_x0 = std::clamp(shown.x0, vis_x0, vis_x1);
	const float clip_x1 = std::clamp(shown.x1, vis_x0, vis_x1);
	const float clip_y0 = std::clamp(shown.y0, vis_y0, vis_y1);
	const float clip_y1 = std::clamp(shown.y1, vis_y0, vis_y1);
	if (clip_x1 <= clip_x0 || clip_y1 <= clip_y0)
		return std::nullopt;

	const image_size stored = t.image->stored_size();
	const image_geometry & geometry = t.image->geometry();
	const image_size shown_size = geometry.display_size(stored);
	const auto w = static_cast<float>(shown_size.width);
	const auto h = static_cast<float>(shown_size.height);
	const rect_f visible{((clip_x0 - shown.x0) / draw_w) * w, ((clip_y0 - shown.y0) / draw_h) * h,
	                     ((clip_x1 - shown.x0) / draw_w) * w, ((clip_y1 - shown.y0) / draw_h) * h};
	const stored_sampling sampling = map_display_rect_to_stored(geometry, stored.width, stored.height, visible);
	return tile_draw{
	    .image = t.image.get(),
	    .apply_gain_map = t.view.gain_map,
	    .src_x0 = sampling.crop.x0,
	    .src_y0 = sampling.crop.y0,
	    .src_x1 = sampling.crop.x1,
	    .src_y1 = sampling.crop.y1,
	    .clockwise_turns = sampling.clockwise_turns,
	    .dst_x0 = clip_x0,
	    .dst_y0 = clip_y0,
	    .dst_x1 = clip_x1,
	    .dst_y1 = clip_y1,
	    .nearest_upscale = upscales_nearest(t),
	    .vis = t.vis,
	};
}

/// The visible ones of @p tiles placed in a @p frame_w x @p frame_h frame.
std::vector<tile_draw> place(std::span<const tile> tiles, int frame_w, int frame_h)
{
	std::vector<tile_draw> placed;
	placed.reserve(tiles.size());
	for (const tile & t : tiles)
	{
		if (std::optional<tile_draw> draw = place(t, frame_w, frame_h))
			placed.push_back(*draw);
	}
	return placed;
}

const render_image::impl & image_of(const tile_draw & tile) noexcept
{
	return internals(*tile.image);
}

/// Describes the color of the tile's texture to libplacebo: its ICC profile, or its parametric description.
void configure_tile_src_color(pl_frame & src_frame, const tile_draw & tile) noexcept
{
	const render_image::impl & image = image_of(tile);
	src_frame.color = pl_color_space_srgb;
	if (const auto * icc = std::get_if<icc_profile>(&image.color))
	{
		src_frame.profile.data = icc->bytes.data();
		src_frame.profile.len = icc->bytes.size();
		src_frame.profile.signature = image.icc_signature;
		return;
	}
	const auto & parametric = std::get<parametric_color>(image.color);
	src_frame.color.primaries = to_placebo(parametric.primaries);
	src_frame.color.transfer = to_placebo(parametric.transfer);
	src_frame.color.hdr.min_luma = parametric.hdr.mastering_min_nits;
	src_frame.color.hdr.max_luma = parametric.hdr.mastering_max_nits;
	src_frame.color.hdr.max_cll = parametric.hdr.max_cll_nits;
	src_frame.color.hdr.max_fall = parametric.hdr.max_fall_nits;
}

/// The color of the output Clona describes to the compositor as @p output.
pl_color_space output_color(const output_description & output) noexcept
{
	pl_color_space color{};
	color.primaries = PL_COLOR_PRIM_BT_2020;
	color.transfer = (output.signal == output_signal::pq) ? PL_COLOR_TRC_PQ : PL_COLOR_TRC_GAMMA22;
	// Clona shows black as the darkest code value and leaves the display's black level to the compositor.
	color.hdr.min_luma = PL_COLOR_HDR_BLACK;
	// With Gamma 2.2 libplacebo encodes max_luma as 1.0, which the compositor shows as SDR white.
	color.hdr.max_luma = output.peak_nits;
	return color;
}

/// Returns true when @p surface offers VK_COLOR_SPACE_PASS_THROUGH_EXT (needs VK_EXT_swapchain_colorspace).
bool surface_supports_pass_through(VkPhysicalDevice phys_device, VkSurfaceKHR surface)
{
	uint32_t count = 0;
	if (vkGetPhysicalDeviceSurfaceFormatsKHR(phys_device, surface, &count, nullptr) != VK_SUCCESS)
		return false;
	std::vector<VkSurfaceFormatKHR> formats(count);
	if (vkGetPhysicalDeviceSurfaceFormatsKHR(phys_device, surface, &count, formats.data()) != VK_SUCCESS)
		return false;
	return std::ranges::any_of(formats, [](const VkSurfaceFormatKHR & f)
	                           { return f.colorSpace == VK_COLOR_SPACE_PASS_THROUGH_EXT; });
}

pl_frame make_tile_src_frame(const tile_draw & tile) noexcept
{
	const image_texture & texture = image_of(tile).primary;
	pl_frame src_frame{};
	src_frame.rotation = tile.clockwise_turns;
	src_frame.num_planes = 1;
	src_frame.planes[0].texture = texture.tex;
	src_frame.planes[0].components = 4;
	for (int c = 0; c < 4; ++c)
		src_frame.planes[0].component_mapping[c] = texture.component_map[c];
	src_frame.repr.sys = PL_COLOR_SYSTEM_RGB;
	src_frame.repr.levels = PL_COLOR_LEVELS_FULL;
	src_frame.repr.alpha = texture.has_alpha ? PL_ALPHA_INDEPENDENT : PL_ALPHA_NONE;
	src_frame.repr.bits.sample_depth = texture.src_bits;
	src_frame.repr.bits.color_depth = texture.src_bits;
	configure_tile_src_color(src_frame, tile);
	return src_frame;
}

/// The color of the scene that Clona composes before adapting it to the display: linear scRGB that keeps all
/// colors of the BT.2020 container (negative outside sRGB), with an ideal black and a peak of @p peak_nits.
pl_color_space scene_color(float peak_nits) noexcept
{
	pl_color_space color = scrgb_linear;
	color.hdr.prim = *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
	color.hdr.min_luma = PL_COLOR_HDR_BLACK;
	color.hdr.max_luma = peak_nits;
	return color;
}

/// A frame of the whole RGBA texture @p tex with @p color, without alpha.
pl_frame texture_frame(pl_tex tex, const pl_color_space & color) noexcept
{
	pl_frame frame{};
	frame.num_planes = 1;
	frame.planes[0].texture = tex;
	frame.planes[0].components = 4;
	for (int c = 0; c < 4; ++c)
		frame.planes[0].component_mapping[c] = c;
	frame.repr.sys = PL_COLOR_SYSTEM_RGB;
	frame.repr.levels = PL_COLOR_LEVELS_FULL;
	frame.repr.alpha = PL_ALPHA_NONE;
	frame.repr.bits.sample_depth = 16;
	frame.repr.bits.color_depth = 16;
	frame.color = color;
	frame.crop = {0.0f, 0.0f, static_cast<float>(tex->params.w), static_cast<float>(tex->params.h)};
	return frame;
}

/// The whole pixels the destination rect of @p tile touches in a @p w x @p h frame (empty when outside).
pl_rect2d tile_pixel_rect(const tile_draw & tile, int w, int h) noexcept
{
	const auto clamp_to = [](float v, int limit) { return std::clamp(static_cast<int>(v), 0, limit); };
	return {clamp_to(std::floor(std::min(tile.dst_x0, tile.dst_x1)), w),
	        clamp_to(std::floor(std::min(tile.dst_y0, tile.dst_y1)), h),
	        clamp_to(std::ceil(std::max(tile.dst_x0, tile.dst_x1)), w),
	        clamp_to(std::ceil(std::max(tile.dst_y0, tile.dst_y1)), h)};
}

/// The weight ISO 21496-1 gives a gain map between its base (0) and alternate rendition (1) on a display with
/// @p display_log2 stops of headroom: the rendition for that headroom, clamped to the headrooms of the two. The XMP
/// hdrgm capacities are ordered as min and max, the ISO headrooms as base and alternate: both span the same range.
float gain_map_weight(const gain_map_params & gp, float display_log2) noexcept
{
	const float low_log2 = std::min(gp.hdr_capacity_min, gp.hdr_capacity_max);
	const float high_log2 = std::max(gp.hdr_capacity_min, gp.hdr_capacity_max);
	const float shown_log2 = std::clamp(display_log2, low_log2, high_log2);
	const float toward_hdr = (high_log2 > low_log2) ? (shown_log2 - low_log2) / (high_log2 - low_log2) : 1.0f;
	return gp.base_is_hdr ? 1.0f - toward_hdr : toward_hdr;
}

/// The peak luminance of the tile's image in nits, from its HDR metadata or the nominal peak of its transfer
/// function. Images with an ICC profile are SDR.
float tile_peak_nits(const tile_draw & tile) noexcept
{
	pl_frame frame{};
	configure_tile_src_color(frame, tile);
	if (frame.profile.len > 0)
		return PL_COLOR_SDR_WHITE;
	float peak = PL_COLOR_SDR_WHITE;
	pl_nominal_luma_params params{};
	params.color = &frame.color;
	params.metadata = PL_HDR_METADATA_ANY;
	params.scaling = PL_HDR_NITS;
	params.out_max = &peak;
	pl_color_space_nominal_luma_ex(&params);
	return peak;
}

bool has_gain_map(const tile_draw & tile) noexcept
{
	return tile.apply_gain_map && image_of(tile).gain_map_params;
}

} // namespace

namespace
{

/// A Vulkan surface, destroyed with the instance it was created on.
struct owned_vk_surface
{
	VkInstance instance = VK_NULL_HANDLE;
	VkSurfaceKHR handle = VK_NULL_HANDLE;

	owned_vk_surface() = default;
	owned_vk_surface(const owned_vk_surface &) = delete;
	owned_vk_surface & operator=(const owned_vk_surface &) = delete;
	~owned_vk_surface()
	{
		if (handle != VK_NULL_HANDLE)
			vkDestroySurfaceKHR(instance, handle, nullptr);
	}
};

} // namespace

struct presenter::impl
{
	impl(std::shared_ptr<device::impl> dev, surface & target)
	    : dev(std::move(dev)), target(target), gpu(this->dev->vk->gpu)
	{
	}
	impl(const impl &) = delete;
	impl & operator=(const impl &) = delete;

	~impl()
	{
		pl_gpu_finish(gpu);
		pl_tex_destroy(gpu, &active_bg_tex);
		pl_tex_destroy(gpu, &scene_tex);
		pl_tex_destroy(gpu, &adapted_tex);
	}

	std::shared_ptr<device::impl> dev; ///< Outlives everything below.
	surface & target;
	pl_gpu gpu;

	// Each object is destroyed before the ones declared above it, which it is built on.
	owned_vk_surface vk_surface;
	placebo_ptr<pl_swapchain, pl_swapchain_destroy> swapchain;
	placebo_ptr<pl_renderer, pl_renderer_destroy> renderer;
	placebo_ptr<pl_dispatch, pl_dispatch_destroy> dispatch;
	pl_tex active_bg_tex = nullptr;
	pl_plane active_bg_plane{};
	// Frame-sized FP16 textures: the scene (see scene_color) and the scene adapted to the display.
	pl_tex scene_tex = nullptr;
	pl_tex adapted_tex = nullptr;

	std::optional<output_description> described; ///< Accepted by the surface.
	std::optional<output_description> rejected;  ///< Not requested again until the display changes.

	/// The output frames are encoded for when @p wanted is the one for the display: @p wanted, unless the surface
	/// rejected it and accepted another one before.
	[[nodiscard]] output_description encoded_output(const output_description & wanted) const noexcept
	{
		return (rejected == wanted && described) ? *described : wanted;
	}
	image_size swapchain_size{};
	int fb_width = 1;
	int fb_height = 1;
	int out_bits = 16;
	bool output_rejected = false;

	/// Makes @p tex a @p w x @p h FP16 texture that frames can be composed into, blended onto and copied from.
	bool ensure_frame_tex(pl_tex & tex, int w, int h) noexcept
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = dev->frame_fmt;
		tp.sampleable = true;
		tp.renderable = true;
		tp.blit_src = true;
		tp.blit_dst = true;
		return pl_tex_recreate(gpu, &tex, &tp);
	}

	/// Composes the scene into scene_tex: the cleared background, @p highlight, and @p tiles blended over them in
	/// linear light. Nothing is tone-mapped. Rects are top-left based. Returns whether every tile was drawn.
	bool compose_scene(downscaler downscaler, const highlight_rect & highlight, std::span<const tile_draw> tiles)
	{
		const float clear_rgba[4] = {clear_gray_linear, clear_gray_linear, clear_gray_linear, 1.0f};
		pl_tex_clear(gpu, scene_tex, clear_rgba);
		pl_frame scene = texture_frame(scene_tex, scene_color(pq_peak_nits));

		// Draw subtle background highlight behind the active tile in multi-image view.
		if (highlight.enabled)
		{
			pl_frame bg_src{};
			bg_src.num_planes = 1;
			bg_src.planes[0] = active_bg_plane;
			bg_src.repr.sys = PL_COLOR_SYSTEM_RGB;
			bg_src.repr.levels = PL_COLOR_LEVELS_FULL;
			bg_src.repr.alpha = PL_ALPHA_NONE;
			bg_src.color = scrgb_linear;

			pl_render_params bg_params = pl_render_fast_params;
			bg_params.upscaler = &pl_filter_nearest;
			bg_params.border = PL_CLEAR_SKIP;

			scene.crop = {highlight.x, highlight.y, highlight.x + highlight.w, highlight.y + highlight.h};
			pl_render_image(renderer.get(), &bg_src, &scene, &bg_params);
		}

		pl_render_params base_params = make_still_render_params(downscaler, false);
		// Tiles are blended onto the background in linear light. libplacebo's own background color would be
		// taken as sRGB and scaled to the scene's peak.
		base_params.background = PL_CLEAR_SKIP;
		base_params.blend_params = &pl_alpha_overlay;
		bool all_drawn = true;
		for (const tile_draw & tile : tiles)
		{
			if (!tile.image)
				continue;

			pl_render_params params = base_params;
			params.upscaler = tile.nearest_upscale ? &pl_filter_nearest : &pl_filter_ewa_lanczossharp;

			pl_frame src_frame = make_tile_src_frame(tile);
			src_frame.crop = {tile.src_x0, tile.src_y0, tile.src_x1, tile.src_y1};
			scene.crop = {tile.dst_x0, tile.dst_y0, tile.dst_x1, tile.dst_y1};
			all_drawn = pl_render_image(renderer.get(), &src_frame, &scene, &params) && all_drawn;
		}
		return all_drawn;
	}

	/// Applies the gain map of @p tile with @p weight (ISO 21496-1) to its pixels @p rect of the scene, writing
	/// them to adapted_tex. The gain map multiplies the base in its own primaries.
	void apply_gain_map(const tile_draw & tile, const pl_rect2d & rect, float weight)
	{
		const render_image::impl & image = image_of(tile);
		const gain_map_params & gp = *image.gain_map_params;
		const pl_raw_primaries * scene_prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_709);
		const pl_raw_primaries * work_prim = pl_raw_primaries_get(
		    (image.gain_map_primaries == color_primaries::bt2020) ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_DISPLAY_P3);
		const pl_matrix3x3 to_work =
		    pl_get_color_mapping_matrix(scene_prim, work_prim, PL_INTENT_RELATIVE_COLORIMETRIC);
		const pl_matrix3x3 from_work =
		    pl_get_color_mapping_matrix(work_prim, scene_prim, PL_INTENT_RELATIVE_COLORIMETRIC);

		const float src_size[2] = {static_cast<float>(image.primary.width), static_cast<float>(image.primary.height)};
		const float dst_origin[2] = {tile.dst_x0, tile.dst_y0};
		const float dst_size[2] = {std::max(tile.dst_x1 - tile.dst_x0, 1.0f),
		                           std::max(tile.dst_y1 - tile.dst_y0, 1.0f)};
		const float scene_size[2] = {static_cast<float>(scene_tex->params.w), static_cast<float>(scene_tex->params.h)};
		const float src_crop[4] = {tile.src_x0, tile.src_y0, tile.src_x1, tile.src_y1};
		const float gm_min[3] = {gp.gain_map_min[0], gp.gain_map_min[1], gp.gain_map_min[2]};
		const float gm_max[3] = {gp.gain_map_max[0], gp.gain_map_max[1], gp.gain_map_max[2]};
		const float inv_gamma[3] = {1.0f / std::max(gp.gamma[0], 0.01f), 1.0f / std::max(gp.gamma[1], 0.01f),
		                            1.0f / std::max(gp.gamma[2], 0.01f)};
		const float off_sdr[3] = {gp.offset_sdr[0], gp.offset_sdr[1], gp.offset_sdr[2]};
		const float off_hdr[3] = {gp.offset_hdr[0], gp.offset_hdr[1], gp.offset_hdr[2]};
		const float gm_mono = (image.gain_map.component_map[1] < 0) ? 1.0f : 0.0f;

		// The destination shows the source crop rotated by clockwise_turns; map normalized destination
		// coordinates back into normalized crop coordinates (a clockwise turn maps (u, v) to (1 - v, u)).
		static constexpr float uv_rows[4][2][3] = {
		    {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}},
		    {{0.0f, 1.0f, 0.0f}, {-1.0f, 0.0f, 1.0f}},
		    {{-1.0f, 0.0f, 1.0f}, {0.0f, -1.0f, 1.0f}},
		    {{0.0f, -1.0f, 1.0f}, {1.0f, 0.0f, 0.0f}},
		};
		const int turns = ((tile.clockwise_turns % 4) + 4) % 4;

		pl_shader_desc descs[2]{};
		descs[0].desc.name = "u_scene";
		descs[0].desc.type = PL_DESC_SAMPLED_TEX;
		descs[0].binding.object = scene_tex;
		descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;

		descs[1].desc.name = "u_gm";
		descs[1].desc.type = PL_DESC_SAMPLED_TEX;
		descs[1].binding.object = image.gain_map.tex;
		descs[1].binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
		descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP;

		const pl_shader_var vars[] = {
		    {.var = pl_var_vec3("u_uvU"), .data = uv_rows[turns][0], .dynamic = false},
		    {.var = pl_var_vec3("u_uvV"), .data = uv_rows[turns][1], .dynamic = false},
		    {.var = pl_var_vec2("u_srcSize"), .data = src_size, .dynamic = false},
		    {.var = pl_var_vec2("u_dstOrigin"), .data = dst_origin, .dynamic = false},
		    {.var = pl_var_vec2("u_dstSize"), .data = dst_size, .dynamic = false},
		    {.var = pl_var_vec2("u_sceneSize"), .data = scene_size, .dynamic = false},
		    {.var = pl_var_vec4("u_srcCrop"), .data = src_crop, .dynamic = false},
		    {.var = pl_var_vec3("u_gmMin"), .data = gm_min, .dynamic = false},
		    {.var = pl_var_vec3("u_gmMax"), .data = gm_max, .dynamic = false},
		    {.var = pl_var_vec3("u_invGamma"), .data = inv_gamma, .dynamic = false},
		    {.var = pl_var_vec3("u_offSdr"), .data = off_sdr, .dynamic = false},
		    {.var = pl_var_vec3("u_offHdr"), .data = off_hdr, .dynamic = false},
		    {.var = pl_var_float("u_weight"), .data = &weight, .dynamic = false},
		    {.var = pl_var_float("u_gmMono"), .data = &gm_mono, .dynamic = false},
		    {.var = pl_var_vec3("u_toWork0"), .data = to_work.m[0], .dynamic = false},
		    {.var = pl_var_vec3("u_toWork1"), .data = to_work.m[1], .dynamic = false},
		    {.var = pl_var_vec3("u_toWork2"), .data = to_work.m[2], .dynamic = false},
		    {.var = pl_var_vec3("u_fromWork0"), .data = from_work.m[0], .dynamic = false},
		    {.var = pl_var_vec3("u_fromWork1"), .data = from_work.m[1], .dynamic = false},
		    {.var = pl_var_vec3("u_fromWork2"), .data = from_work.m[2], .dynamic = false},
		};

		pl_shader sh = pl_dispatch_begin(dispatch.get());
		pl_custom_shader cs{};
		cs.description = "clona_gpu_gain_map";
		cs.input = PL_SHADER_SIG_NONE;
		cs.output = PL_SHADER_SIG_COLOR;
		cs.descriptors = descs;
		cs.num_descriptors = 2;
		cs.variables = vars;
		cs.num_variables = static_cast<int>(std::size(vars));
		cs.body = R"(
            vec4 base = texture(u_scene, gl_FragCoord.xy / u_sceneSize);
            vec2 t = (gl_FragCoord.xy - u_dstOrigin) / u_dstSize;
            vec2 uv = vec2(dot(u_uvU, vec3(t, 1.0)), dot(u_uvV, vec3(t, 1.0)));
            vec2 s = mix(u_srcCrop.xy, u_srcCrop.zw, uv);
            vec2 gmUv = clamp(s / u_srcSize, 0.0, 1.0);
            vec4 gs = texture(u_gm, gmUv);
            vec3 gmVal = (u_gmMono > 0.5) ? vec3(gs.r) : gs.rgb;
            vec3 logG = u_gmMin + pow(max(gmVal, vec3(0.0)), u_invGamma) * (u_gmMax - u_gmMin);
            vec3 gain = exp2(u_weight * logG);
            vec3 work = vec3(dot(u_toWork0, base.rgb), dot(u_toWork1, base.rgb), dot(u_toWork2, base.rgb));
            vec3 hdr = max((work + u_offSdr) * gain - u_offHdr, vec3(0.0));
            color = vec4(dot(u_fromWork0, hdr), dot(u_fromWork1, hdr), dot(u_fromWork2, hdr), base.a);
        )";
		pl_shader_custom(sh, &cs);

		pl_dispatch_params dp{};
		dp.shader = &sh;
		dp.target = adapted_tex;
		dp.rect = rect;
		pl_dispatch_finish(dispatch.get(), &dp);
	}

	/// Tone-maps the pixels @p rect of the scene from @p peak_nits to @p display_peak_nits into adapted_tex.
	bool tone_map_rect(const pl_rect2d & rect, float peak_nits, float display_peak_nits)
	{
		const pl_rect2df crop{static_cast<float>(rect.x0), static_cast<float>(rect.y0), static_cast<float>(rect.x1),
		                      static_cast<float>(rect.y1)};
		pl_frame src = texture_frame(scene_tex, scene_color(peak_nits));
		src.crop = crop;
		pl_frame dst = texture_frame(adapted_tex, scene_color(display_peak_nits));
		dst.crop = crop;
		pl_render_params params = make_still_render_params(downscaler::hermite, false);
		params.upscaler = &pl_filter_nearest;
		params.background = PL_CLEAR_SKIP;
		return pl_render_image(renderer.get(), &src, &dst, &params);
	}

	/// Adapts the scene to a display peaking at @p display_peak_nits: gain maps are applied with the weight of its
	/// headroom, and other tiles brighter than its peak are tone-mapped to it, each tile on its own. Returns the
	/// texture to show, the scene itself when no tile needs adapting (SDR images, gain maps at weight 0), or null on
	/// failure.
	pl_tex adapt_to_display(float display_peak_nits, std::span<const tile_draw> tiles, bool & all_drawn)
	{
		const int w = scene_tex->params.w;
		const int h = scene_tex->params.h;
		const float headroom = display_peak_nits / PL_COLOR_SDR_WHITE;
		bool adapting = false;
		const auto start_adapting = [&]
		{
			if (adapting)
				return true;
			if (!ensure_frame_tex(adapted_tex, w, h))
				return false;
			pl_tex_blit_params blit{};
			blit.src = scene_tex;
			blit.dst = adapted_tex;
			pl_tex_blit(gpu, &blit);
			adapting = true;
			return true;
		};

		for (const tile_draw & tile : tiles)
		{
			if (!tile.image)
				continue;
			const pl_rect2d rect = tile_pixel_rect(tile, w, h);
			if (rect.x1 <= rect.x0 || rect.y1 <= rect.y0)
				continue;
			if (has_gain_map(tile))
			{
				// The weighted rendition stays within the display's headroom.
				const float weight = gain_map_weight(*image_of(tile).gain_map_params, std::log2(headroom));
				if (weight <= 0.0f)
					continue;
				if (!start_adapting())
					return nullptr;
				apply_gain_map(tile, rect, weight);
				continue;
			}
			const float peak_nits = tile_peak_nits(tile);
			if (peak_nits <= display_peak_nits * 1.001f)
				continue;
			if (!start_adapting())
				return nullptr;
			all_drawn = tone_map_rect(rect, peak_nits, display_peak_nits) && all_drawn;
		}
		return adapting ? adapted_tex : scene_tex;
	}

	/// Composes @p tiles into the scene, adapts it to a display peaking at @p display_peak_nits (if any) and draws the
	/// result into the whole @p target, which has the color it is described with and is stored bottom-up when
	/// @p flipped. Without a display, @p target gets the scene itself. Returns whether every tile was drawn.
	bool compose_frame(pl_frame & target, bool flipped, std::optional<float> display_peak_nits, downscaler downscaler,
	                   const highlight_rect & highlight, std::span<const tile_draw> tiles)
	{
		const int w = target.planes[0].texture->params.w;
		const int h = target.planes[0].texture->params.h;
		if (!ensure_frame_tex(scene_tex, w, h))
			return false;

		bool all_drawn = compose_scene(downscaler, highlight, tiles);
		pl_tex shown = scene_tex;
		float shown_peak_nits = pq_peak_nits;
		if (display_peak_nits)
		{
			shown = adapt_to_display(*display_peak_nits, tiles, all_drawn);
			if (!shown)
				return false;
			shown_peak_nits = *display_peak_nits;
		}

		pl_frame src = texture_frame(shown, scene_color(shown_peak_nits));
		const auto draw = [&](const pl_rect2d & rect, bool gamut_overlay)
		{
			pl_render_params params = make_still_render_params(downscaler, gamut_overlay);
			params.upscaler = &pl_filter_nearest;
			const auto x0 = static_cast<float>(rect.x0);
			const auto y0 = static_cast<float>(rect.y0);
			const auto x1 = static_cast<float>(rect.x1);
			const auto y1 = static_cast<float>(rect.y1);
			src.crop = {x0, y0, x1, y1};
			target.crop = flipped ? pl_rect2df{x0, static_cast<float>(h) - y0, x1, static_cast<float>(h) - y1}
			                      : pl_rect2df{x0, y0, x1, y1};
			return pl_render_image(renderer.get(), &src, &target, &params);
		};
		all_drawn = draw({0, 0, w, h}, false) && all_drawn;
		// Visualizations replace the pixels of their tiles, not the background around them.
		for (const tile_draw & tile : tiles)
		{
			const pl_rect2d rect = tile_pixel_rect(tile, w, h);
			if (tile.vis == visualization::gamut && rect.x1 > rect.x0 && rect.y1 > rect.y0)
				all_drawn = draw(rect, true) && all_drawn;
		}
		return all_drawn;
	}
};

presenter::presenter(device & dev, surface & target) : impl_(std::make_unique<impl>(dev.impl_, target))
{
	const pl_vulkan vk = dev.impl_->vk.get();
	impl_->vk_surface.instance = dev.impl_->inst->instance;
	impl_->vk_surface.handle = target.create_vk_surface(impl_->vk_surface.instance);
	const VkSurfaceKHR vk_surface = impl_->vk_surface.handle;
	if (vk_surface == VK_NULL_HANDLE)
		throw render_error("Failed to create the Vulkan surface.");

	// The device was chosen without the surface; the swapchain presents from its graphics queue.
	VkBool32 can_present = VK_FALSE;
	if (vkGetPhysicalDeviceSurfaceSupportKHR(vk->phys_device, vk->queue_graphics.index, vk_surface, &can_present) !=
	        VK_SUCCESS ||
	    !can_present)
	{
		throw render_error("The Vulkan device cannot present to the surface.");
	}

	// The surface may describe the frames itself (on Wayland with its own wp_color_management_surface_v1). With any
	// swapchain color space other than PASS_THROUGH, Mesa's WSI for Wayland creates its own one for the same
	// wl_surface (e.g. to tag sRGB on compositors advertising the sRGB transfer function), and a second one is a
	// fatal protocol error (surface_exists).
	if (target.requires_pass_through() && !surface_supports_pass_through(vk->phys_device, vk_surface))
	{
		throw render_error("The Vulkan surface does not offer VK_COLOR_SPACE_PASS_THROUGH_EXT "
		                   "(required to describe the frames ourselves).");
	}

	// A 16-bit Vulkan swapchain, falling back to 10-bit/8-bit. libplacebo prefers integer formats, which suit the
	// Gamma 2.2 and PQ outputs.
	pl_vulkan_swapchain_params sw_params{};
	sw_params.surface = vk_surface;
	sw_params.present_mode = VK_PRESENT_MODE_FIFO_KHR;
	sw_params.swapchain_depth = 3;
	sw_params.color_bits = 16;
	sw_params.alpha_bits = 0;
	impl_->swapchain.reset(pl_vulkan_create_swapchain(vk, &sw_params));
	if (!impl_->swapchain)
		throw render_error("Failed to create a Vulkan swapchain.");
	// An empty color space requests VK_COLOR_SPACE_PASS_THROUGH_EXT (applied before the first VkSwapchainKHR).
	constexpr pl_color_space pass_through{};
	pl_swapchain_colorspace_hint(impl_->swapchain.get(), &pass_through);

	impl_->renderer.reset(pl_renderer_create(dev.impl_->log.get(), impl_->gpu));
	impl_->dispatch.reset(pl_dispatch_create(dev.impl_->log.get(), impl_->gpu));
	if (!impl_->renderer || !impl_->dispatch)
		throw render_error("Failed to create the libplacebo renderer.");

	// The 1x1 texture of the highlight.
	const float px[4] = {active_tile_gray_linear, active_tile_gray_linear, active_tile_gray_linear, 1.0f};
	pl_plane_data bg_data{};
	bg_data.type = PL_FMT_FLOAT;
	bg_data.width = 1;
	bg_data.height = 1;
	bg_data.pixel_stride = 16;
	bg_data.component_size[0] = bg_data.component_size[1] = bg_data.component_size[2] = bg_data.component_size[3] = 32;
	bg_data.component_map[0] = 0;
	bg_data.component_map[1] = 1;
	bg_data.component_map[2] = 2;
	bg_data.component_map[3] = 3;
	bg_data.pixels = px;
	if (!pl_upload_plane(impl_->gpu, &impl_->active_bg_plane, &impl_->active_bg_tex, &bg_data))
		throw render_error("Failed to upload the highlight texture.");
}

presenter::~presenter() = default;

bool presenter::render(std::span<const tile> tiles, const frame_options & options, frame_metrics & out_metrics)
{
	const pl_swapchain swapchain = impl_->swapchain.get();
	const image_size size = impl_->target.size();
	if (size != impl_->swapchain_size || pl_vulkan_swapchain_suboptimal(swapchain))
	{
		int w = size.width;
		int h = size.height;
		if (!pl_swapchain_resize(swapchain, &w, &h))
			return false;
		impl_->swapchain_size = size;
	}

	pl_swapchain_frame sw_frame{};
	if (!pl_swapchain_start_frame(swapchain, &sw_frame))
		return false;

	const int total_w = sw_frame.fbo->params.w;
	const int total_h = sw_frame.fbo->params.h;
	const pl_fmt fmt = sw_frame.fbo->params.format;
	const int out_bits = fmt ? fmt->component_depth[0] : 8;

	// Describe the output for the display the surface is shown on from this frame on, which is encoded for it.
	const output_description wanted = output_description_for(impl_->target.display());
	bool output_changed = false;
	if (wanted != impl_->described && wanted != impl_->rejected)
	{
		if (impl_->target.describe(wanted))
		{
			impl_->described = wanted;
			impl_->rejected.reset();
			output_changed = true;
		}
		else
		{
			impl_->rejected = wanted;
		}
	}
	const output_description output = impl_->encoded_output(wanted);

	const bool output_rejected = (impl_->rejected == wanted);
	const bool changed = (total_w != impl_->fb_width || total_h != impl_->fb_height || out_bits != impl_->out_bits ||
	                      output_changed || output_rejected != impl_->output_rejected);
	impl_->fb_width = total_w;
	impl_->fb_height = total_h;
	impl_->out_bits = out_bits;
	impl_->output_rejected = output_rejected;
	out_metrics = {total_w, total_h, out_bits, output, output_rejected, changed};

	pl_frame dst_frame{};
	pl_frame_from_swapchain(&dst_frame, &sw_frame);
	dst_frame.color = output_color(output);
	impl_->compose_frame(dst_frame, sw_frame.flipped, output.peak_nits, options.downscaler, options.highlight,
	                     place(tiles, total_w, total_h));

	if (pl_swapchain_submit_frame(swapchain))
	{
		pl_swapchain_swap_buffers(swapchain);
		return true;
	}
	return false;
}

bool presenter::capture(std::span<const tile> tiles, capture_stage stage, image_buffer & out,
                        const frame_options & options)
{
	const image_size size = impl_->target.size();
	if (size.width <= 0 || size.height <= 0)
		return false;

	// The encoded output is what a 16-bit swapchain gets; the scene and the adapted image are 16-bit float.
	const bool encoded = (stage == capture_stage::encoded);
	const pl_gpu gpu = impl_->gpu;
	const pl_fmt fmt = pl_find_fmt(gpu, encoded ? PL_FMT_UNORM : PL_FMT_FLOAT, 4, 16, 16,
	                               static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
	if (!fmt)
		return false;

	pl_tex_params tp{};
	tp.w = size.width;
	tp.h = size.height;
	tp.format = fmt;
	tp.renderable = true;
	tp.host_readable = true;
	pl_tex dst_tex = pl_tex_create(gpu, &tp);
	if (!dst_tex)
		return false;

	std::optional<float> display_peak_nits;
	pl_frame dst_frame = texture_frame(dst_tex, scene_color(pq_peak_nits));
	if (stage != capture_stage::scene)
	{
		const output_description output = impl_->encoded_output(output_description_for(impl_->target.display()));
		display_peak_nits = output.peak_nits;
		dst_frame.color = encoded ? output_color(output) : scene_color(output.peak_nits);
	}
	const bool rendered = impl_->compose_frame(dst_frame, false, display_peak_nits, options.downscaler,
	                                           options.highlight, place(tiles, size.width, size.height));

	bool downloaded = false;
	if (rendered)
	{
		out.allocate(size.width, size.height, encoded ? pixel_format::rgba16 : pixel_format::rgba16f, false);
		pl_tex_transfer_params xfer{};
		xfer.tex = dst_tex;
		xfer.row_pitch = out.stride_bytes();
		xfer.ptr = out.raw_data();
		downloaded = pl_tex_download(gpu, &xfer);
	}

	pl_tex_destroy(gpu, &dst_tex);
	return rendered && downloaded;
}

} // namespace clona::render
