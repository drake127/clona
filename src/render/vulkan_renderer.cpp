#define VK_USE_PLATFORM_WAYLAND_KHR
#include "vulkan_renderer.h"
#include "wayland_cm.h"

#include <libplacebo/cache.h>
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
#include <cstdio>
#include <filesystem>
#include <format>
#include <optional>
#include <print>
#include <string>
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

/// Describes the color of the tile's texture to libplacebo: its ICC profile, or its parametric description.
void configure_tile_src_color(pl_frame & src_frame, const tile_draw & tile) noexcept
{
	src_frame.color = pl_color_space_srgb;
	if (!tile.color)
		return;
	if (const auto * icc = std::get_if<icc_profile>(tile.color))
	{
		src_frame.profile.data = icc->bytes.data();
		src_frame.profile.len = icc->bytes.size();
		src_frame.profile.signature = tile.icc_signature;
		return;
	}
	const auto & parametric = std::get<parametric_color>(*tile.color);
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

/// Describes a Vulkan device for the log as "name (driver, driver info), device type".
std::string describe_device(VkPhysicalDevice phys_device)
{
	VkPhysicalDeviceDriverProperties driver{};
	driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
	VkPhysicalDeviceProperties2 props{};
	props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	props.pNext = &driver;
	vkGetPhysicalDeviceProperties2(phys_device, &props);

	const char * type = "other";
	switch (props.properties.deviceType)
	{
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
		type = "discrete GPU";
		break;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
		type = "integrated GPU";
		break;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
		type = "virtual GPU";
		break;
	case VK_PHYSICAL_DEVICE_TYPE_CPU:
		type = "software";
		break;
	default:
		break;
	}
	return std::format("{} ({}, {}), {}", static_cast<const char *>(props.properties.deviceName),
	                   static_cast<const char *>(driver.driverName), static_cast<const char *>(driver.driverInfo),
	                   type);
}

pl_frame make_tile_src_frame(const tile_draw & tile) noexcept
{
	pl_frame src_frame{};
	src_frame.rotation = tile.clockwise_turns;
	src_frame.num_planes = 1;
	src_frame.planes[0].texture = static_cast<pl_tex>(tile.texture->tex);
	src_frame.planes[0].components = 4;
	for (int c = 0; c < 4; ++c)
		src_frame.planes[0].component_mapping[c] = tile.texture->component_map[c];
	src_frame.repr.sys = PL_COLOR_SYSTEM_RGB;
	src_frame.repr.levels = PL_COLOR_LEVELS_FULL;
	src_frame.repr.alpha = tile.texture->has_alpha ? PL_ALPHA_INDEPENDENT : PL_ALPHA_NONE;
	src_frame.repr.bits.sample_depth = tile.texture->src_bits;
	src_frame.repr.bits.color_depth = tile.texture->src_bits;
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
	return tile.gain_map_tex && *tile.gain_map_tex && tile.gain_map_params;
}

} // namespace

struct vulkan_renderer::impl
{
	wl_display * wayland_display = nullptr;
	wl_surface * wayland_surface = nullptr;
	std::string cache_path;

	pl_log log = nullptr;
	pl_vk_inst inst = nullptr;
	VkSurfaceKHR surface = VK_NULL_HANDLE;
	pl_vulkan vk = nullptr;
	pl_cache cache = nullptr;
	pl_swapchain swapchain = nullptr;
	pl_renderer renderer = nullptr;
	pl_dispatch dispatch = nullptr;
	pl_fmt frame_fmt = nullptr; ///< Of scene_tex and adapted_tex.
	pl_tex active_bg_tex = nullptr;
	pl_plane active_bg_plane{};
	// Frame-sized FP16 textures: the scene (see scene_color) and the scene adapted to the display.
	pl_tex scene_tex = nullptr;
	pl_tex adapted_tex = nullptr;
	wayland_color_manager wlcm;

	bool init_failed = false;
	std::string init_error;
	std::optional<output_description> output; ///< Attached to the surface.
	int last_req_w = 0;
	int last_req_h = 0;
	int fb_width = 1;
	int fb_height = 1;
	int out_bits = 16;

	void init_log() noexcept
	{
		pl_log_params log_params = pl_log_default_params;
		log_params.log_cb = pl_log_color;
		log_params.log_level = PL_LOG_WARN;
		log = pl_log_create(PL_API_VER, &log_params);
	}

	/// Logs @p reason, releases everything created so far and makes further init attempts fail.
	bool fail(std::string reason)
	{
		std::println(stderr, "clona: {}", reason);
		destroy();
		init_error = std::move(reason);
		init_failed = true;
		return false;
	}

	/// Creates the libplacebo device (presenting to @p present_surface, if any), its shader cache, renderer and
	/// dispatch. Which device is used is up to the Vulkan loader and libplacebo's ranking, which prefers hardware
	/// GPUs over software ones such as lavapipe.
	bool create_device(VkSurfaceKHR present_surface)
	{
		pl_vulkan_params vk_params = pl_vulkan_default_params;
		vk_params.instance = inst->instance;
		vk_params.get_proc_addr = inst->get_proc_addr;
		vk_params.surface = present_surface;
		vk_params.allow_software = true;
		vk = pl_vulkan_create(log, &vk_params);
		if (!vk)
			return fail("Failed to create a Vulkan device.");
		std::println(stderr, "clona: Vulkan device {}", describe_device(vk->phys_device));

		// Persistent disk cache for compiled SPIR-V shaders and 65^3 GPU ICC 3D LUTs.
		init_cache();
		renderer = pl_renderer_create(log, vk->gpu);
		dispatch = pl_dispatch_create(log, vk->gpu);
		if (!renderer || !dispatch)
			return fail("Failed to create the libplacebo renderer.");
		frame_fmt = pl_find_fmt(vk->gpu, PL_FMT_FLOAT, 4, 16, 16,
		                        static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE |
		                                                 PL_FMT_CAP_BLENDABLE | PL_FMT_CAP_BLITTABLE));
		if (!frame_fmt)
			return fail("The Vulkan device cannot compose frames in a half-float texture.");
		return true;
	}

	void init_cache() noexcept
	{
		pl_cache_params cache_params = pl_cache_default_params;
		cache_params.log = log;
		cache = pl_cache_create(&cache_params);
		if (!cache)
			return;
		if (!cache_path.empty())
		{
			if (FILE * f = std::fopen(cache_path.c_str(), "rb"))
			{
				pl_cache_load_file(cache, f);
				std::fclose(f);
			}
		}
		pl_gpu_set_cache(vk->gpu, cache);
	}

	void destroy() noexcept
	{
		// The color management objects tag the wl_surface, which may be destroyed right after this.
		wlcm.reset();
		output.reset();
		last_req_w = 0;
		last_req_h = 0;
		if (vk)
		{
			pl_gpu_finish(vk->gpu);
			pl_tex_destroy(vk->gpu, &active_bg_tex);
			pl_tex_destroy(vk->gpu, &scene_tex);
			pl_tex_destroy(vk->gpu, &adapted_tex);
			if (cache && !cache_path.empty())
			{
				std::error_code ec;
				std::filesystem::create_directories(std::filesystem::path(cache_path).parent_path(), ec);
				if (FILE * f = std::fopen(cache_path.c_str(), "wb"))
				{
					pl_cache_save_file(cache, f);
					std::fclose(f);
				}
			}
		}
		pl_dispatch_destroy(&dispatch);
		pl_renderer_destroy(&renderer);
		pl_swapchain_destroy(&swapchain);
		pl_vulkan_destroy(&vk);
		pl_cache_destroy(&cache);
		if (surface != VK_NULL_HANDLE && inst)
		{
			vkDestroySurfaceKHR(inst->instance, surface, nullptr);
			surface = VK_NULL_HANDLE;
		}
		pl_vk_inst_destroy(&inst);
		pl_log_destroy(&log);
	}

	/// Makes @p tex a @p w x @p h FP16 texture that frames can be composed into, blended onto and copied from.
	bool ensure_frame_tex(pl_tex & tex, int w, int h) noexcept
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = frame_fmt;
		tp.sampleable = true;
		tp.renderable = true;
		tp.blit_src = true;
		tp.blit_dst = true;
		return pl_tex_recreate(vk->gpu, &tex, &tp);
	}

	/// Composes the scene into scene_tex: the cleared background, @p highlight, and @p tiles blended over them in
	/// linear light. Nothing is tone-mapped. Rects are top-left based. Returns whether every tile was drawn.
	bool compose_scene(downscaler downscaler, const highlight_rect & highlight, std::span<const tile_draw> tiles)
	{
		const float clear_rgba[4] = {clear_gray_linear, clear_gray_linear, clear_gray_linear, 1.0f};
		pl_tex_clear(vk->gpu, scene_tex, clear_rgba);
		pl_frame scene = texture_frame(scene_tex, scene_color(pq_peak_nits));

		// Draw subtle background highlight behind the active tile in multi-image view.
		if (highlight.enabled && active_bg_tex)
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
			pl_render_image(renderer, &bg_src, &scene, &bg_params);
		}

		pl_render_params base_params = make_still_render_params(downscaler, false);
		// Tiles are blended onto the background in linear light. libplacebo's own background color would be
		// taken as sRGB and scaled to the scene's peak.
		base_params.background = PL_CLEAR_SKIP;
		base_params.blend_params = &pl_alpha_overlay;
		bool all_drawn = true;
		for (const tile_draw & tile : tiles)
		{
			if (!tile.texture || !*tile.texture)
				continue;

			pl_render_params params = base_params;
			params.upscaler = tile.nearest_upscale ? &pl_filter_nearest : &pl_filter_ewa_lanczossharp;

			pl_frame src_frame = make_tile_src_frame(tile);
			src_frame.crop = {tile.src_x0, tile.src_y0, tile.src_x1, tile.src_y1};
			scene.crop = {tile.dst_x0, tile.dst_y0, tile.dst_x1, tile.dst_y1};
			all_drawn = pl_render_image(renderer, &src_frame, &scene, &params) && all_drawn;
		}
		return all_drawn;
	}

	/// Applies the gain map of @p tile with @p weight (ISO 21496-1) to its pixels @p rect of the scene, writing
	/// them to adapted_tex. The gain map multiplies the base in its own primaries.
	void apply_gain_map(const tile_draw & tile, const pl_rect2d & rect, float weight)
	{
		const gain_map_params & gp = *tile.gain_map_params;
		const pl_raw_primaries * scene_prim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_709);
		const pl_raw_primaries * work_prim = pl_raw_primaries_get(
		    (tile.gain_map_primaries == color_primaries::bt2020) ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_DISPLAY_P3);
		const pl_matrix3x3 to_work =
		    pl_get_color_mapping_matrix(scene_prim, work_prim, PL_INTENT_RELATIVE_COLORIMETRIC);
		const pl_matrix3x3 from_work =
		    pl_get_color_mapping_matrix(work_prim, scene_prim, PL_INTENT_RELATIVE_COLORIMETRIC);

		const float src_size[2] = {static_cast<float>(tile.texture->width), static_cast<float>(tile.texture->height)};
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
		const float gm_mono = (tile.gain_map_tex->component_map[1] < 0) ? 1.0f : 0.0f;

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
		descs[1].binding.object = static_cast<pl_tex>(tile.gain_map_tex->tex);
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

		pl_shader sh = pl_dispatch_begin(dispatch);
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
		pl_dispatch_finish(dispatch, &dp);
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
		return pl_render_image(renderer, &src, &dst, &params);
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
			pl_tex_blit(vk->gpu, &blit);
			adapting = true;
			return true;
		};

		for (const tile_draw & tile : tiles)
		{
			if (!tile.texture || !*tile.texture)
				continue;
			const pl_rect2d rect = tile_pixel_rect(tile, w, h);
			if (rect.x1 <= rect.x0 || rect.y1 <= rect.y0)
				continue;
			if (has_gain_map(tile))
			{
				// The weighted rendition stays within the display's headroom.
				const float weight = gain_map_weight(*tile.gain_map_params, std::log2(headroom));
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
	                   bool gamut_overlay, const highlight_rect & highlight, std::span<const tile_draw> tiles)
	{
		const int w = target.planes[0].texture->params.w;
		const int h = target.planes[0].texture->params.h;
		if (!dispatch || !ensure_frame_tex(scene_tex, w, h))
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

		const pl_frame src = texture_frame(shown, scene_color(shown_peak_nits));
		pl_render_params params = make_still_render_params(downscaler, gamut_overlay);
		params.upscaler = &pl_filter_nearest;
		target.crop = flipped ? pl_rect2df{0.0f, static_cast<float>(h), static_cast<float>(w), 0.0f}
		                      : pl_rect2df{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
		return pl_render_image(renderer, &src, &target, &params) && all_drawn;
	}
};

vulkan_renderer::vulkan_renderer() : impl_(std::make_unique<impl>()) {}
vulkan_renderer::~vulkan_renderer()
{
	shutdown();
}

bool vulkan_renderer::is_ready() const noexcept
{
	return impl_ && impl_->renderer != nullptr;
}
bool vulkan_renderer::init_failed() const noexcept
{
	return impl_ && impl_->init_failed;
}

std::string vulkan_renderer::init_error() const
{
	return impl_ ? impl_->init_error : std::string{};
}

void vulkan_renderer::set_display_color_event_callback(display_color_backend::event_callback cb)
{
	if (!impl_)
		return;
	impl_->wlcm.set_event_callback(std::move(cb));
}

void vulkan_renderer::shutdown() noexcept
{
	if (impl_)
		impl_->destroy();
}

uint64_t vulkan_renderer::compute_icc_signature(std::span<const uint8_t> icc) noexcept
{
	if (icc.empty())
		return 0;
	pl_icc_profile prof{icc.data(), icc.size(), 0};
	pl_icc_profile_compute_signature(&prof);
	return prof.signature;
}

bool vulkan_renderer::init(wl_display * wayland_display, wl_surface * wayland_surface,
                           const std::string & cache_file_path)
{
	if (impl_->renderer)
		return true;
	if (impl_->init_failed || !wayland_display || !wayland_surface)
		return false;

	impl_->wayland_display = wayland_display;
	impl_->wayland_surface = wayland_surface;
	impl_->cache_path = cache_file_path;

	const auto fail = [this](std::string reason) { return impl_->fail(std::move(reason)); };

	// Step 0: The outputs must be expressible in the compositor's wp_color_management_v1.
	// Checking up front keeps unsupported requests (fatal protocol errors) from ever being sent.
	if (const std::string missing = impl_->wlcm.missing_support(wayland_display); !missing.empty())
	{
		return fail("The compositor's color management (wp_color_management_v1) does not support: " + missing);
	}

	// Step 1: Create libplacebo logger and Vulkan instance with Wayland WSI extensions.
	// VK_EXT_swapchain_colorspace exposes VK_COLOR_SPACE_PASS_THROUGH_EXT, which keeps the WSI out of
	// wp_color_management_v1 (see Step 4).
	impl_->init_log();

	static constexpr const char * req_exts[] = {
	    VK_KHR_SURFACE_EXTENSION_NAME,
	    VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
	};
	static constexpr const char * opt_exts[] = {
	    VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
	};
	pl_vk_inst_params inst_params = pl_vk_inst_default_params;
	inst_params.extensions = req_exts;
	inst_params.num_extensions = static_cast<int>(std::size(req_exts));
	inst_params.opt_extensions = opt_exts;
	inst_params.num_opt_extensions = static_cast<int>(std::size(opt_exts));
	impl_->inst = pl_vk_inst_create(impl_->log, &inst_params);
	if (!impl_->inst)
		return fail("Failed to create a Vulkan instance.");

	// Step 2: Bind Vulkan VkSurfaceKHR directly to Qt's Wayland wl_surface.
	VkWaylandSurfaceCreateInfoKHR surf_info{};
	surf_info.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
	surf_info.display = wayland_display;
	surf_info.surface = wayland_surface;
	if (vkCreateWaylandSurfaceKHR(impl_->inst->instance, &surf_info, nullptr, &impl_->surface) != VK_SUCCESS)
	{
		return fail("vkCreateWaylandSurfaceKHR failed.");
	}

	// Step 3: Create the libplacebo Vulkan device that can present to the surface, with its cache and renderer.
	if (!impl_->create_device(impl_->surface))
		return false;

	// Step 4: wayland_color_manager owns the surface's wp_color_management_surface_v1. With any swapchain color space
	// other than PASS_THROUGH, Mesa's WSI creates its own one for the same wl_surface (e.g. to tag sRGB on compositors
	// advertising the sRGB transfer function), and a second one is a fatal protocol error (surface_exists).
	if (!surface_supports_pass_through(impl_->vk->phys_device, impl_->surface))
	{
		return fail("The Vulkan surface does not offer VK_COLOR_SPACE_PASS_THROUGH_EXT "
		            "(required to manage Wayland color management ourselves).");
	}

	// Step 5: Create a 16-bit Vulkan swapchain, falling back to 10-bit/8-bit. libplacebo prefers integer formats,
	// which suit the Gamma 2.2 and PQ outputs.
	pl_vulkan_swapchain_params sw_params{};
	sw_params.surface = impl_->surface;
	sw_params.present_mode = VK_PRESENT_MODE_FIFO_KHR;
	sw_params.swapchain_depth = 3;
	sw_params.color_bits = 16;
	sw_params.alpha_bits = 0;
	impl_->swapchain = pl_vulkan_create_swapchain(impl_->vk, &sw_params);
	if (!impl_->swapchain)
		return fail("Failed to create a Vulkan swapchain.");
	// An empty color space requests VK_COLOR_SPACE_PASS_THROUGH_EXT (applied before the first VkSwapchainKHR).
	constexpr pl_color_space pass_through{};
	pl_swapchain_colorspace_hint(impl_->swapchain, &pass_through);

	// Step 6: Create the 1x1 highlight texture.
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
	pl_upload_plane(impl_->vk->gpu, &impl_->active_bg_plane, &impl_->active_bg_tex, &bg_data);

	std::println(stderr, "clona: Vulkan + libplacebo renderer initialized");
	return true;
}

bool vulkan_renderer::init_headless(const std::string & cache_file_path)
{
	if (impl_->renderer)
		return true;
	if (impl_->init_failed)
		return false;

	impl_->cache_path = cache_file_path;

	impl_->init_log();

	pl_vk_inst_params inst_params = pl_vk_inst_default_params;
	impl_->inst = pl_vk_inst_create(impl_->log, &inst_params);
	if (!impl_->inst)
		return impl_->fail("Failed to create a Vulkan instance.");

	return impl_->create_device(VK_NULL_HANDLE);
}

bool vulkan_renderer::upload_texture(const image_buffer & img, gpu_texture & in_out)
{
	if (!impl_->vk || img.is_empty())
		return false;

	pl_plane_data data{};
	data.width = img.width();
	data.height = img.height();
	data.row_stride = img.stride_bytes();
	data.pixels = img.raw_data();

	int bits = 8;
	int num_comp = 4;
	switch (img.format())
	{
	case pixel_format::gray8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 1;
		bits = 8;
		num_comp = 1;
		break;
	case pixel_format::rgba8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 4;
		bits = 8;
		break;
	case pixel_format::rgba16:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 8;
		bits = 16;
		break;
	case pixel_format::rgba16f:
		data.type = PL_FMT_FLOAT;
		data.pixel_stride = 8;
		bits = 16;
		break;
	default:
		std::println(stderr, "clona: unsupported pixel format {}", static_cast<int>(img.format()));
		return false;
	}

	for (int c = 0; c < 4; ++c)
	{
		data.component_size[c] = (c < num_comp) ? bits : 0;
		data.component_map[c] = (c < num_comp) ? c : -1;
	}

	pl_tex tex = static_cast<pl_tex>(in_out.tex);
	pl_plane plane{};
	if (!pl_upload_plane(impl_->vk->gpu, &plane, &tex, &data))
	{
		std::println(stderr, "clona: pl_upload_plane failed");
		return false;
	}

	in_out.tex = const_cast<void *>(static_cast<const void *>(tex));
	in_out.width = img.width();
	in_out.height = img.height();
	in_out.src_bits = bits;
	in_out.has_alpha = img.has_alpha();
	for (int c = 0; c < 4; ++c)
		in_out.component_map[c] = plane.component_mapping[c];
	return true;
}

void vulkan_renderer::destroy_texture(gpu_texture & tex) noexcept
{
	if (impl_ && impl_->vk && tex.tex)
	{
		pl_tex t = static_cast<pl_tex>(tex.tex);
		pl_tex_destroy(impl_->vk->gpu, &t);
	}
	tex = {};
}

bool vulkan_renderer::render_frame(int req_w, int req_h, downscaler downscaler, bool gamut_overlay,
                                   const highlight_rect & highlight, std::span<const tile_draw> tiles,
                                   frame_metrics & out_metrics)
{
	if (!impl_->renderer || !impl_->swapchain)
		return false;

	if (req_w != impl_->last_req_w || req_h != impl_->last_req_h || pl_vulkan_swapchain_suboptimal(impl_->swapchain))
	{
		if (!pl_swapchain_resize(impl_->swapchain, &req_w, &req_h))
			return false;
		impl_->last_req_w = req_w;
		impl_->last_req_h = req_h;
	}

	pl_swapchain_frame sw_frame{};
	if (!pl_swapchain_start_frame(impl_->swapchain, &sw_frame))
		return false;

	const int total_w = sw_frame.fbo->params.w;
	const int total_h = sw_frame.fbo->params.h;
	const pl_fmt fmt = sw_frame.fbo->params.format;
	const int out_bits = fmt ? fmt->component_depth[0] : 8;

	// Describe the output for the display the compositor prefers for the surface, from the next commit on, which
	// presents the frame encoded for it.
	impl_->wlcm.track_surface(impl_->wayland_display, impl_->wayland_surface);
	const display_luminance disp_lum = impl_->wlcm.luminance();
	const output_description output = output_description_for(disp_lum);
	const bool output_changed = (impl_->output != output);
	if (output_changed)
	{
		impl_->wlcm.attach(impl_->wayland_display, impl_->wayland_surface, output);
		impl_->output = output;
	}

	const bool changed =
	    (total_w != impl_->fb_width || total_h != impl_->fb_height || out_bits != impl_->out_bits || output_changed);
	impl_->fb_width = total_w;
	impl_->fb_height = total_h;
	impl_->out_bits = out_bits;
	out_metrics = {total_w, total_h, out_bits, output, changed};

	pl_frame dst_frame{};
	pl_frame_from_swapchain(&dst_frame, &sw_frame);
	dst_frame.color = output_color(output);
	impl_->compose_frame(dst_frame, sw_frame.flipped, output.peak_nits, downscaler, gamut_overlay, highlight, tiles);

	if (pl_swapchain_submit_frame(impl_->swapchain))
	{
		pl_swapchain_swap_buffers(impl_->swapchain);
		return true;
	}
	return false;
}

bool vulkan_renderer::render_offscreen(std::span<const tile_draw> tiles, int width, int height, image_buffer & out,
                                       const std::optional<display_luminance> & display, bool encode_output,
                                       downscaler downscaler, bool gamut_overlay)
{
	if (!impl_->renderer || !impl_->vk || width <= 0 || height <= 0 || (encode_output && !display))
		return false;

	// The encoded output is what a 16-bit swapchain gets; the scene and the adapted image are 16-bit float.
	pl_gpu gpu = impl_->vk->gpu;
	pl_fmt fmt = pl_find_fmt(gpu, encode_output ? PL_FMT_UNORM : PL_FMT_FLOAT, 4, 16, 16,
	                         static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
	if (!fmt)
		return false;

	pl_tex_params tp{};
	tp.w = width;
	tp.h = height;
	tp.format = fmt;
	tp.renderable = true;
	tp.host_readable = true;
	pl_tex dst_tex = pl_tex_create(gpu, &tp);
	if (!dst_tex)
		return false;

	std::optional<float> display_peak_nits;
	pl_frame dst_frame = texture_frame(dst_tex, scene_color(pq_peak_nits));
	if (display)
	{
		const output_description output = output_description_for(*display);
		display_peak_nits = output.peak_nits;
		dst_frame.color = encode_output ? output_color(output) : scene_color(output.peak_nits);
	}
	const bool rendered =
	    impl_->compose_frame(dst_frame, false, display_peak_nits, downscaler, gamut_overlay, {}, tiles);

	bool downloaded = false;
	if (rendered)
	{
		out.allocate(width, height, encode_output ? pixel_format::rgba16 : pixel_format::rgba16f, false);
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
