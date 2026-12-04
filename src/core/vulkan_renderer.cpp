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

namespace clona
{

namespace
{

constexpr float kClearGrayLinear = 0.0063f;      // ~0.10 in Gamma 2.2 (linear light)
constexpr float kActiveTileGrayLinear = 0.0177f; // ~0.16 in Gamma 2.2 (linear light)
constexpr float kPqPeakNits = 10000.0f;

/// Unbounded linear scRGB (BT.709/sRGB primaries + linear transfer): covers P3, AdobeRGB, ProPhoto, HDR > 1.0.
constexpr pl_color_space kScRgbLinear{
    .primaries = PL_COLOR_PRIM_BT_709,
    .transfer = PL_COLOR_TRC_LINEAR,
    .hdr = {},
};

/// Fallback color space for integer 10-bit/8-bit swapchains (Display P3 + pure Gamma 2.2).
constexpr pl_color_space kDisplayP3Gamma22{
    .primaries = PL_COLOR_PRIM_DISPLAY_P3,
    .transfer = PL_COLOR_TRC_GAMMA22,
    .hdr = {},
};

/// Universal libplacebo PRE_OUTPUT hook for Gamut / HDR Overlay.
/// Works for ANY output color space (FP16 linear scRGB, Display P3 Gamma 2.2, BT.2020 PQ, etc.)
/// by using libplacebo's own linearize -> exact primaries-to-sRGB matrix -> delinearize pipeline.
pl_hook_res universalGamutOverlayHook(void * /*priv*/, const pl_hook_params * p)
{
	pl_shader sh = p->sh;

	// 1. Linearize from whatever transfer function the output uses (no-op if already LINEAR).
	pl_shader_linearize(sh, &p->color);

	// 2. Compute exact D65 3x3 matrix from the active primaries -> linear sRGB (BT.709).
	const pl_raw_primaries * srcPrim =
	    pl_raw_primaries_get(p->color.primaries != PL_COLOR_PRIM_UNKNOWN ? p->color.primaries : PL_COLOR_PRIM_BT_709);
	const pl_raw_primaries * srgbPrim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_709);
	const pl_matrix3x3 toSrgb = pl_get_color_mapping_matrix(srcPrim, srgbPrim, PL_INTENT_RELATIVE_COLORIMETRIC);

	// Pass matrix rows explicitly as vec3 uniforms to avoid any row/column-major ambiguity.
	const pl_shader_var vars[3] = {
	    {.var = pl_var_vec3("u_r0"), .data = toSrgb.m[0], .dynamic = false},
	    {.var = pl_var_vec3("u_r1"), .data = toSrgb.m[1], .dynamic = false},
	    {.var = pl_var_vec3("u_r2"), .data = toSrgb.m[2], .dynamic = false},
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

constexpr pl_hook kUniversalGamutHook{
    .stages = PL_HOOK_PRE_OUTPUT,
    .input = PL_HOOK_SIG_COLOR,
    .priv = nullptr,
    .parameters = nullptr,
    .num_parameters = 0,
    .reset = nullptr,
    .hook = &universalGamutOverlayHook,
    .signature = 0x434C4F4E41474D54ULL, // "CLONAGMT"
};

/// Builds still-photo render params shared by live swapchain rendering and offscreen tests.
/// Avoids video-centric presets (sigmoid, deband, temporal peak detect, frame mixer) that corrupt
/// wide-gamut negative scRGB coordinates, HDR peaks > 1.0, or exact linear pixel values.
/// Uses colorimetric gamut mapping (pl_gamut_map_clip) so libplacebo's perceptual 3D-LUT gamut
/// mapper does not desaturate ICC-profiled sRGB / P3 / AdobeRGB / BT.2020 primaries on either
/// unbounded FP16 linear scRGB or fallback Display P3 Gamma 2.2 targets.
pl_render_params makeStillRenderParams(Downscaler downscaler, bool gamutOverlay) noexcept
{
	static const pl_color_map_params kStillColorMapParams = []()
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
	params.color_map_params = &kStillColorMapParams;
	params.downscaler = (downscaler == Downscaler::Hermite) ? &pl_filter_hermite : &pl_filter_mitchell;
	params.background = PL_CLEAR_COLOR;
	params.border = PL_CLEAR_SKIP;
	static constexpr const pl_hook * kGamutHooks[] = {&kUniversalGamutHook};
	if (gamutOverlay)
	{
		params.hooks = kGamutHooks;
		params.num_hooks = 1;
	}
	return params;
}

pl_color_primaries toPlacebo(ColorPrimaries primaries) noexcept
{
	switch (primaries)
	{
	case ColorPrimaries::Bt709:
		return PL_COLOR_PRIM_BT_709;
	case ColorPrimaries::Bt470M:
		return PL_COLOR_PRIM_BT_470M;
	case ColorPrimaries::Bt601_625:
		return PL_COLOR_PRIM_BT_601_625;
	case ColorPrimaries::Bt601_525:
		return PL_COLOR_PRIM_BT_601_525;
	case ColorPrimaries::Bt2020:
		return PL_COLOR_PRIM_BT_2020;
	case ColorPrimaries::Dci:
		return PL_COLOR_PRIM_DCI_P3;
	case ColorPrimaries::DisplayP3:
		return PL_COLOR_PRIM_DISPLAY_P3;
	case ColorPrimaries::Ebu3213:
		return PL_COLOR_PRIM_EBU_3213;
	}
	return PL_COLOR_PRIM_BT_709;
}

pl_color_transfer toPlacebo(TransferFunction transfer) noexcept
{
	switch (transfer)
	{
	case TransferFunction::Bt709:
		return PL_COLOR_TRC_BT_1886;
	case TransferFunction::Gamma22:
		return PL_COLOR_TRC_GAMMA22;
	case TransferFunction::Gamma28:
		return PL_COLOR_TRC_GAMMA28;
	case TransferFunction::Linear:
		return PL_COLOR_TRC_LINEAR;
	case TransferFunction::Srgb:
		return PL_COLOR_TRC_SRGB;
	case TransferFunction::Pq:
		return PL_COLOR_TRC_PQ;
	case TransferFunction::Hlg:
		return PL_COLOR_TRC_HLG;
	}
	return PL_COLOR_TRC_SRGB;
}

/// Describes the color of the tile's texture to libplacebo: its ICC profile, or its parametric description.
void configureTileSrcColor(pl_frame & srcFrame, const TileDraw & tile) noexcept
{
	srcFrame.color = pl_color_space_srgb;
	if (!tile.color) return;
	if (const auto * icc = std::get_if<IccProfile>(tile.color))
	{
		srcFrame.profile.data = icc->bytes.data();
		srcFrame.profile.len = icc->bytes.size();
		srcFrame.profile.signature = tile.iccSignature;
		return;
	}
	const auto & parametric = std::get<ParametricColor>(*tile.color);
	srcFrame.color.primaries = toPlacebo(parametric.primaries);
	srcFrame.color.transfer = toPlacebo(parametric.transfer);
	srcFrame.color.hdr.min_luma = parametric.hdr.masteringMinNits;
	srcFrame.color.hdr.max_luma = parametric.hdr.masteringMaxNits;
	srcFrame.color.hdr.max_cll = parametric.hdr.maxCllNits;
	srcFrame.color.hdr.max_fall = parametric.hdr.maxFallNits;
}

/// The target color space of the output Clona describes to the compositor as @p space, on a display with @p lum.
pl_color_space outputColorSpace(SurfaceColorSpace space, const DisplayLuminance & lum) noexcept
{
	const bool isScRgb = (space == SurfaceColorSpace::ScRgbLinear);
	pl_color_space color = isScRgb ? kScRgbLinear : kDisplayP3Gamma22;
	if (isScRgb)
	{
		// TRAP: scRGB uses BT.709 as its *encoding* primaries, but carries an unbounded wide-gamut
		// signal via negative RGB values (Display P3 / AdobeRGB / BT.2020). Leaving hdr.prim
		// unset causes libplacebo to default the target gamut to BT.709 and perceptually compress
		// Display P3 / wide-gamut sources (e.g. linear Ultra HDR) down into sRGB!
		color.hdr.prim = *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
	}
	// Clona shows black as the darkest code value and leaves the display's black level to the compositor.
	color.hdr.min_luma = PL_COLOR_HDR_BLACK;
	// Only the linear target can go above SDR white. With Gamma 2.2 libplacebo encodes max_luma as 1.0, while the
	// compositor shows 1.0 as reference white, so any headroom there would only darken SDR images.
	color.hdr.max_luma = PL_COLOR_SDR_WHITE * (isScRgb ? lum.headroomRatio() : 1.0f);
	return color;
}

/// Returns true when @p surface offers VK_COLOR_SPACE_PASS_THROUGH_EXT (needs VK_EXT_swapchain_colorspace).
bool surfaceSupportsPassThrough(VkPhysicalDevice physDevice, VkSurfaceKHR surface)
{
	uint32_t count = 0;
	if (vkGetPhysicalDeviceSurfaceFormatsKHR(physDevice, surface, &count, nullptr) != VK_SUCCESS) return false;
	std::vector<VkSurfaceFormatKHR> formats(count);
	if (vkGetPhysicalDeviceSurfaceFormatsKHR(physDevice, surface, &count, formats.data()) != VK_SUCCESS) return false;
	return std::ranges::any_of(formats, [](const VkSurfaceFormatKHR & f)
	                           { return f.colorSpace == VK_COLOR_SPACE_PASS_THROUGH_EXT; });
}

/// Describes a Vulkan device for the log as "name (driver, driver info), device type".
std::string describeDevice(VkPhysicalDevice physDevice)
{
	VkPhysicalDeviceDriverProperties driver{};
	driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
	VkPhysicalDeviceProperties2 props{};
	props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
	props.pNext = &driver;
	vkGetPhysicalDeviceProperties2(physDevice, &props);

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

pl_frame makeTileSrcFrame(const TileDraw & tile) noexcept
{
	pl_frame srcFrame{};
	srcFrame.rotation = tile.clockwiseTurns;
	srcFrame.num_planes = 1;
	srcFrame.planes[0].texture = static_cast<pl_tex>(tile.texture->tex);
	srcFrame.planes[0].components = 4;
	for (int c = 0; c < 4; ++c)
		srcFrame.planes[0].component_mapping[c] = tile.texture->componentMap[c];
	srcFrame.repr.sys = PL_COLOR_SYSTEM_RGB;
	srcFrame.repr.levels = PL_COLOR_LEVELS_FULL;
	srcFrame.repr.alpha = tile.texture->hasAlpha ? PL_ALPHA_INDEPENDENT : PL_ALPHA_NONE;
	srcFrame.repr.bits.sample_depth = tile.texture->srcBits;
	srcFrame.repr.bits.color_depth = tile.texture->srcBits;
	configureTileSrcColor(srcFrame, tile);
	return srcFrame;
}

/// The color of the scene that Clona composes before adapting it to the display: linear scRGB that keeps all
/// colors of the BT.2020 container (negative outside sRGB), with an ideal black and a peak of @p peakNits.
pl_color_space sceneColor(float peakNits) noexcept
{
	pl_color_space color = kScRgbLinear;
	color.hdr.prim = *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
	color.hdr.min_luma = PL_COLOR_HDR_BLACK;
	color.hdr.max_luma = peakNits;
	return color;
}

/// A frame of the whole RGBA texture @p tex with @p color, without alpha.
pl_frame textureFrame(pl_tex tex, const pl_color_space & color) noexcept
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
pl_rect2d tilePixelRect(const TileDraw & tile, int w, int h) noexcept
{
	const auto clampTo = [](float v, int limit) { return std::clamp(static_cast<int>(v), 0, limit); };
	return {clampTo(std::floor(std::min(tile.dstX0, tile.dstX1)), w),
	        clampTo(std::floor(std::min(tile.dstY0, tile.dstY1)), h),
	        clampTo(std::ceil(std::max(tile.dstX0, tile.dstX1)), w),
	        clampTo(std::ceil(std::max(tile.dstY0, tile.dstY1)), h)};
}

/// The weight ISO 21496-1 gives a gain map between its base (0) and alternate rendition (1) on a display with
/// @p displayLog2 stops of headroom: the rendition for that headroom, clamped to the headrooms of the two. The XMP
/// hdrgm capacities are ordered as min and max, the ISO headrooms as base and alternate: both span the same range.
float gainMapWeight(const GainMapParams & gp, float displayLog2) noexcept
{
	const float lowLog2 = std::min(gp.hdrCapacityMin, gp.hdrCapacityMax);
	const float highLog2 = std::max(gp.hdrCapacityMin, gp.hdrCapacityMax);
	const float shownLog2 = std::clamp(displayLog2, lowLog2, highLog2);
	const float towardHdr = (highLog2 > lowLog2) ? (shownLog2 - lowLog2) / (highLog2 - lowLog2) : 1.0f;
	return gp.baseIsHdr ? 1.0f - towardHdr : towardHdr;
}

/// The peak luminance of the tile's image in nits, from its HDR metadata or the nominal peak of its transfer
/// function. Images with an ICC profile are SDR.
float tilePeakNits(const TileDraw & tile) noexcept
{
	pl_frame frame{};
	configureTileSrcColor(frame, tile);
	if (frame.profile.len > 0) return PL_COLOR_SDR_WHITE;
	float peak = PL_COLOR_SDR_WHITE;
	pl_nominal_luma_params params{};
	params.color = &frame.color;
	params.metadata = PL_HDR_METADATA_ANY;
	params.scaling = PL_HDR_NITS;
	params.out_max = &peak;
	pl_color_space_nominal_luma_ex(&params);
	return peak;
}

bool hasGainMap(const TileDraw & tile) noexcept
{
	return tile.gainMapTex && *tile.gainMapTex && tile.gainMapParams;
}

} // namespace

struct VulkanRenderer::Impl
{
	wl_display * wlDisplay = nullptr;
	wl_surface * wlSurface = nullptr;
	std::string cachePath;

	pl_log log = nullptr;
	pl_vk_inst inst = nullptr;
	VkSurfaceKHR surface = VK_NULL_HANDLE;
	pl_vulkan vk = nullptr;
	pl_cache cache = nullptr;
	pl_swapchain swapchain = nullptr;
	pl_renderer renderer = nullptr;
	pl_dispatch dispatch = nullptr;
	pl_tex activeBgTex = nullptr;
	pl_plane activeBgPlane{};
	// Frame-sized FP16 textures: the scene (see sceneColor) and the scene adapted to the display.
	pl_tex sceneTex = nullptr;
	pl_tex adaptedTex = nullptr;
	WaylandColorManager wlcm;

	bool initFailed = false;
	std::string initError;
	bool cmAttempted = false;
	bool isScRgbFloat = false;
	int lastReqW = 0;
	int lastReqH = 0;
	int fbWidth = 1;
	int fbHeight = 1;
	int outBits = 16;
	float displayHeadroom = 1.0f;

	void initLog() noexcept
	{
		pl_log_params logParams = pl_log_default_params;
		logParams.log_cb = pl_log_color;
		logParams.log_level = PL_LOG_WARN;
		log = pl_log_create(PL_API_VER, &logParams);
	}

	/// Logs @p reason, releases everything created so far and makes further init attempts fail.
	bool fail(std::string reason)
	{
		std::println(stderr, "clona: {}", reason);
		destroy();
		initError = std::move(reason);
		initFailed = true;
		return false;
	}

	/// Creates the libplacebo device (presenting to @p presentSurface, if any), its shader cache, renderer and
	/// dispatch. Which device is used is up to the Vulkan loader and libplacebo's ranking, which prefers hardware
	/// GPUs over software ones such as lavapipe.
	bool createDevice(VkSurfaceKHR presentSurface)
	{
		pl_vulkan_params vkParams = pl_vulkan_default_params;
		vkParams.instance = inst->instance;
		vkParams.get_proc_addr = inst->get_proc_addr;
		vkParams.surface = presentSurface;
		vkParams.allow_software = true;
		vk = pl_vulkan_create(log, &vkParams);
		if (!vk) return fail("Failed to create a Vulkan device.");
		std::println(stderr, "clona: Vulkan device {}", describeDevice(vk->phys_device));

		// Persistent disk cache for compiled SPIR-V shaders and 65^3 GPU ICC 3D LUTs.
		initCache();
		renderer = pl_renderer_create(log, vk->gpu);
		dispatch = pl_dispatch_create(log, vk->gpu);
		if (!renderer || !dispatch) return fail("Failed to create the libplacebo renderer.");
		return true;
	}

	void initCache() noexcept
	{
		pl_cache_params cacheParams = pl_cache_default_params;
		cacheParams.log = log;
		cache = pl_cache_create(&cacheParams);
		if (!cache) return;
		if (!cachePath.empty())
		{
			if (FILE * f = std::fopen(cachePath.c_str(), "rb"))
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
		cmAttempted = false;
		isScRgbFloat = false;
		lastReqW = 0;
		lastReqH = 0;
		if (vk)
		{
			pl_gpu_finish(vk->gpu);
			pl_tex_destroy(vk->gpu, &activeBgTex);
			pl_tex_destroy(vk->gpu, &sceneTex);
			pl_tex_destroy(vk->gpu, &adaptedTex);
			if (cache && !cachePath.empty())
			{
				std::error_code ec;
				std::filesystem::create_directories(std::filesystem::path(cachePath).parent_path(), ec);
				if (FILE * f = std::fopen(cachePath.c_str(), "wb"))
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
	bool ensureFrameTex(pl_tex & tex, int w, int h) noexcept
	{
		pl_fmt fmt = pl_find_fmt(vk->gpu, PL_FMT_FLOAT, 4, 16, 16,
		                         static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_SAMPLEABLE |
		                                                  PL_FMT_CAP_BLENDABLE | PL_FMT_CAP_BLITTABLE));
		if (!fmt) return false;
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.renderable = true;
		tp.blit_src = true;
		tp.blit_dst = true;
		return pl_tex_recreate(vk->gpu, &tex, &tp);
	}

	/// Composes the scene into sceneTex: the cleared background, @p highlight, and @p tiles blended over them in
	/// linear light. Nothing is tone-mapped. Rects are top-left based. Returns whether every tile was drawn.
	bool composeScene(Downscaler downscaler, const HighlightRect & highlight, std::span<const TileDraw> tiles)
	{
		const float clearRgba[4] = {kClearGrayLinear, kClearGrayLinear, kClearGrayLinear, 1.0f};
		pl_tex_clear(vk->gpu, sceneTex, clearRgba);
		pl_frame scene = textureFrame(sceneTex, sceneColor(kPqPeakNits));

		// Draw subtle background highlight behind the active tile in multi-image view.
		if (highlight.enabled && activeBgTex)
		{
			pl_frame bgSrc{};
			bgSrc.num_planes = 1;
			bgSrc.planes[0] = activeBgPlane;
			bgSrc.repr.sys = PL_COLOR_SYSTEM_RGB;
			bgSrc.repr.levels = PL_COLOR_LEVELS_FULL;
			bgSrc.repr.alpha = PL_ALPHA_NONE;
			bgSrc.color = kScRgbLinear;

			pl_render_params bgParams = pl_render_fast_params;
			bgParams.upscaler = &pl_filter_nearest;
			bgParams.border = PL_CLEAR_SKIP;

			scene.crop = {highlight.x, highlight.y, highlight.x + highlight.w, highlight.y + highlight.h};
			pl_render_image(renderer, &bgSrc, &scene, &bgParams);
		}

		pl_render_params baseParams = makeStillRenderParams(downscaler, false);
		// Tiles are blended onto the background in linear light. libplacebo's own background color would be
		// taken as sRGB and scaled to the scene's peak.
		baseParams.background = PL_CLEAR_SKIP;
		baseParams.blend_params = &pl_alpha_overlay;
		bool allDrawn = true;
		for (const TileDraw & tile : tiles)
		{
			if (!tile.texture || !*tile.texture) continue;

			pl_render_params params = baseParams;
			params.upscaler = tile.nearestUpscale ? &pl_filter_nearest : &pl_filter_ewa_lanczossharp;

			pl_frame srcFrame = makeTileSrcFrame(tile);
			srcFrame.crop = {tile.srcX0, tile.srcY0, tile.srcX1, tile.srcY1};
			scene.crop = {tile.dstX0, tile.dstY0, tile.dstX1, tile.dstY1};
			allDrawn = pl_render_image(renderer, &srcFrame, &scene, &params) && allDrawn;
		}
		return allDrawn;
	}

	/// Applies the gain map of @p tile with @p weight (ISO 21496-1) to its pixels @p rect of the scene, writing
	/// them to adaptedTex. The gain map multiplies the base in its own primaries.
	void applyGainMap(const TileDraw & tile, const pl_rect2d & rect, float weight)
	{
		const GainMapParams & gp = *tile.gainMapParams;
		const pl_raw_primaries * scenePrim = pl_raw_primaries_get(PL_COLOR_PRIM_BT_709);
		const pl_raw_primaries * workPrim = pl_raw_primaries_get(
		    (tile.gainMapPrimaries == ColorPrimaries::Bt2020) ? PL_COLOR_PRIM_BT_2020 : PL_COLOR_PRIM_DISPLAY_P3);
		const pl_matrix3x3 toWork = pl_get_color_mapping_matrix(scenePrim, workPrim, PL_INTENT_RELATIVE_COLORIMETRIC);
		const pl_matrix3x3 fromWork = pl_get_color_mapping_matrix(workPrim, scenePrim, PL_INTENT_RELATIVE_COLORIMETRIC);

		const float srcSize[2] = {static_cast<float>(tile.texture->width), static_cast<float>(tile.texture->height)};
		const float dstOrigin[2] = {tile.dstX0, tile.dstY0};
		const float dstSize[2] = {std::max(tile.dstX1 - tile.dstX0, 1.0f), std::max(tile.dstY1 - tile.dstY0, 1.0f)};
		const float sceneSize[2] = {static_cast<float>(sceneTex->params.w), static_cast<float>(sceneTex->params.h)};
		const float srcCrop[4] = {tile.srcX0, tile.srcY0, tile.srcX1, tile.srcY1};
		const float gmMin[3] = {gp.gainMapMin[0], gp.gainMapMin[1], gp.gainMapMin[2]};
		const float gmMax[3] = {gp.gainMapMax[0], gp.gainMapMax[1], gp.gainMapMax[2]};
		const float invGamma[3] = {1.0f / std::max(gp.gamma[0], 0.01f), 1.0f / std::max(gp.gamma[1], 0.01f),
		                           1.0f / std::max(gp.gamma[2], 0.01f)};
		const float offSdr[3] = {gp.offsetSdr[0], gp.offsetSdr[1], gp.offsetSdr[2]};
		const float offHdr[3] = {gp.offsetHdr[0], gp.offsetHdr[1], gp.offsetHdr[2]};
		const float gmMono = (tile.gainMapTex->componentMap[1] < 0) ? 1.0f : 0.0f;

		// The destination shows the source crop rotated by clockwiseTurns; map normalized destination
		// coordinates back into normalized crop coordinates (a clockwise turn maps (u, v) to (1 - v, u)).
		static constexpr float kUvRows[4][2][3] = {
		    {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}},
		    {{0.0f, 1.0f, 0.0f}, {-1.0f, 0.0f, 1.0f}},
		    {{-1.0f, 0.0f, 1.0f}, {0.0f, -1.0f, 1.0f}},
		    {{0.0f, -1.0f, 1.0f}, {1.0f, 0.0f, 0.0f}},
		};
		const int turns = ((tile.clockwiseTurns % 4) + 4) % 4;

		pl_shader_desc descs[2]{};
		descs[0].desc.name = "u_scene";
		descs[0].desc.type = PL_DESC_SAMPLED_TEX;
		descs[0].binding.object = sceneTex;
		descs[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;

		descs[1].desc.name = "u_gm";
		descs[1].desc.type = PL_DESC_SAMPLED_TEX;
		descs[1].binding.object = static_cast<pl_tex>(tile.gainMapTex->tex);
		descs[1].binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
		descs[1].binding.address_mode = PL_TEX_ADDRESS_CLAMP;

		const pl_shader_var vars[] = {
		    {.var = pl_var_vec3("u_uvU"), .data = kUvRows[turns][0], .dynamic = false},
		    {.var = pl_var_vec3("u_uvV"), .data = kUvRows[turns][1], .dynamic = false},
		    {.var = pl_var_vec2("u_srcSize"), .data = srcSize, .dynamic = false},
		    {.var = pl_var_vec2("u_dstOrigin"), .data = dstOrigin, .dynamic = false},
		    {.var = pl_var_vec2("u_dstSize"), .data = dstSize, .dynamic = false},
		    {.var = pl_var_vec2("u_sceneSize"), .data = sceneSize, .dynamic = false},
		    {.var = pl_var_vec4("u_srcCrop"), .data = srcCrop, .dynamic = false},
		    {.var = pl_var_vec3("u_gmMin"), .data = gmMin, .dynamic = false},
		    {.var = pl_var_vec3("u_gmMax"), .data = gmMax, .dynamic = false},
		    {.var = pl_var_vec3("u_invGamma"), .data = invGamma, .dynamic = false},
		    {.var = pl_var_vec3("u_offSdr"), .data = offSdr, .dynamic = false},
		    {.var = pl_var_vec3("u_offHdr"), .data = offHdr, .dynamic = false},
		    {.var = pl_var_float("u_weight"), .data = &weight, .dynamic = false},
		    {.var = pl_var_float("u_gmMono"), .data = &gmMono, .dynamic = false},
		    {.var = pl_var_vec3("u_toWork0"), .data = toWork.m[0], .dynamic = false},
		    {.var = pl_var_vec3("u_toWork1"), .data = toWork.m[1], .dynamic = false},
		    {.var = pl_var_vec3("u_toWork2"), .data = toWork.m[2], .dynamic = false},
		    {.var = pl_var_vec3("u_fromWork0"), .data = fromWork.m[0], .dynamic = false},
		    {.var = pl_var_vec3("u_fromWork1"), .data = fromWork.m[1], .dynamic = false},
		    {.var = pl_var_vec3("u_fromWork2"), .data = fromWork.m[2], .dynamic = false},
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
		dp.target = adaptedTex;
		dp.rect = rect;
		pl_dispatch_finish(dispatch, &dp);
	}

	/// Tone-maps the pixels @p rect of the scene from @p peakNits to @p displayPeakNits into adaptedTex.
	bool toneMapRect(const pl_rect2d & rect, float peakNits, float displayPeakNits)
	{
		const pl_rect2df crop{static_cast<float>(rect.x0), static_cast<float>(rect.y0), static_cast<float>(rect.x1),
		                      static_cast<float>(rect.y1)};
		pl_frame src = textureFrame(sceneTex, sceneColor(peakNits));
		src.crop = crop;
		pl_frame dst = textureFrame(adaptedTex, sceneColor(displayPeakNits));
		dst.crop = crop;
		pl_render_params params = makeStillRenderParams(Downscaler::Hermite, false);
		params.upscaler = &pl_filter_nearest;
		params.background = PL_CLEAR_SKIP;
		return pl_render_image(renderer, &src, &dst, &params);
	}

	/// Adapts the scene to @p display: gain maps are applied with the weight of its headroom, and other tiles brighter
	/// than its peak are tone-mapped to it, each tile on its own. Returns the texture to show, the scene itself when
	/// no tile needs adapting (SDR images, gain maps at weight 0), or null on failure.
	pl_tex adaptToDisplay(const DisplayLuminance & display, std::span<const TileDraw> tiles, bool & allDrawn)
	{
		const int w = sceneTex->params.w;
		const int h = sceneTex->params.h;
		const float headroom = display.headroomRatio();
		const float displayPeakNits = PL_COLOR_SDR_WHITE * headroom;
		bool adapting = false;
		const auto startAdapting = [&]
		{
			if (adapting) return true;
			if (!ensureFrameTex(adaptedTex, w, h)) return false;
			pl_tex_blit_params blit{};
			blit.src = sceneTex;
			blit.dst = adaptedTex;
			pl_tex_blit(vk->gpu, &blit);
			adapting = true;
			return true;
		};

		for (const TileDraw & tile : tiles)
		{
			if (!tile.texture || !*tile.texture) continue;
			const pl_rect2d rect = tilePixelRect(tile, w, h);
			if (rect.x1 <= rect.x0 || rect.y1 <= rect.y0) continue;
			if (hasGainMap(tile))
			{
				// The weighted rendition stays within the display's headroom.
				const float weight = gainMapWeight(*tile.gainMapParams, std::log2(headroom));
				if (weight <= 0.0f) continue;
				if (!startAdapting()) return nullptr;
				applyGainMap(tile, rect, weight);
				continue;
			}
			const float peakNits = tilePeakNits(tile);
			if (peakNits <= displayPeakNits * 1.001f) continue;
			if (!startAdapting()) return nullptr;
			allDrawn = toneMapRect(rect, peakNits, displayPeakNits) && allDrawn;
		}
		return adapting ? adaptedTex : sceneTex;
	}

	/// Composes @p tiles into the scene, adapts it to @p display (if any) and draws the result into the whole
	/// @p target, which has the color it is described with and is stored bottom-up when @p flipped. Without a
	/// display, @p target gets the scene itself. Returns whether every tile was drawn.
	bool composeFrame(pl_frame & target, bool flipped, const std::optional<DisplayLuminance> & display,
	                  Downscaler downscaler, bool gamutOverlay, const HighlightRect & highlight,
	                  std::span<const TileDraw> tiles)
	{
		const int w = target.planes[0].texture->params.w;
		const int h = target.planes[0].texture->params.h;
		if (!dispatch || !ensureFrameTex(sceneTex, w, h)) return false;

		bool allDrawn = composeScene(downscaler, highlight, tiles);
		pl_tex shown = sceneTex;
		float shownPeakNits = kPqPeakNits;
		if (display)
		{
			shown = adaptToDisplay(*display, tiles, allDrawn);
			if (!shown) return false;
			shownPeakNits = PL_COLOR_SDR_WHITE * display->headroomRatio();
		}

		const pl_frame src = textureFrame(shown, sceneColor(shownPeakNits));
		pl_render_params params = makeStillRenderParams(downscaler, gamutOverlay);
		params.upscaler = &pl_filter_nearest;
		target.crop = flipped ? pl_rect2df{0.0f, static_cast<float>(h), static_cast<float>(w), 0.0f}
		                      : pl_rect2df{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};
		return pl_render_image(renderer, &src, &target, &params) && allDrawn;
	}
};

VulkanRenderer::VulkanRenderer() : m_impl(std::make_unique<Impl>()) {}
VulkanRenderer::~VulkanRenderer()
{
	shutdown();
}

bool VulkanRenderer::isReady() const noexcept
{
	return m_impl && m_impl->renderer != nullptr;
}
bool VulkanRenderer::initFailed() const noexcept
{
	return m_impl && m_impl->initFailed;
}

std::string VulkanRenderer::initError() const
{
	return m_impl ? m_impl->initError : std::string{};
}

void VulkanRenderer::setDisplayColorEventCallback(DisplayColorBackend::EventCallback cb)
{
	if (!m_impl) return;
	m_impl->wlcm.setEventCallback(std::move(cb));
}

void VulkanRenderer::shutdown() noexcept
{
	if (m_impl) m_impl->destroy();
}

uint64_t VulkanRenderer::computeIccSignature(std::span<const uint8_t> icc) noexcept
{
	if (icc.empty()) return 0;
	pl_icc_profile prof{icc.data(), icc.size(), 0};
	pl_icc_profile_compute_signature(&prof);
	return prof.signature;
}

const char * VulkanRenderer::libplaceboVersion() noexcept
{
	return PL_VERSION;
}

bool VulkanRenderer::init(wl_display * wlDisplay, wl_surface * wlSurface, const std::string & cacheFilePath)
{
	if (m_impl->renderer) return true;
	if (m_impl->initFailed || !wlDisplay || !wlSurface) return false;

	m_impl->wlDisplay = wlDisplay;
	m_impl->wlSurface = wlSurface;
	m_impl->cachePath = cacheFilePath;

	const auto fail = [this](std::string reason) { return m_impl->fail(std::move(reason)); };

	// Step 0: The Display P3 output path must be expressible in the compositor's wp_color_management_v1.
	// Checking up front keeps unsupported requests (fatal protocol errors) from ever being sent.
	if (const std::string missing = m_impl->wlcm.missingSupport(wlDisplay, SurfaceColorSpace::DisplayP3Gamma22);
	    !missing.empty())
	{
		return fail("The compositor's color management (wp_color_management_v1) does not support: " + missing);
	}

	// Step 1: Create libplacebo logger and Vulkan instance with Wayland WSI extensions.
	// VK_EXT_swapchain_colorspace exposes VK_COLOR_SPACE_PASS_THROUGH_EXT, which keeps the WSI out of
	// wp_color_management_v1 (see Step 4).
	m_impl->initLog();

	static constexpr const char * kReqExts[] = {
	    VK_KHR_SURFACE_EXTENSION_NAME,
	    VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
	};
	static constexpr const char * kOptExts[] = {
	    VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
	};
	pl_vk_inst_params instParams = pl_vk_inst_default_params;
	instParams.extensions = kReqExts;
	instParams.num_extensions = static_cast<int>(std::size(kReqExts));
	instParams.opt_extensions = kOptExts;
	instParams.num_opt_extensions = static_cast<int>(std::size(kOptExts));
	m_impl->inst = pl_vk_inst_create(m_impl->log, &instParams);
	if (!m_impl->inst) return fail("Failed to create a Vulkan instance.");

	// Step 2: Bind Vulkan VkSurfaceKHR directly to Qt's Wayland wl_surface.
	VkWaylandSurfaceCreateInfoKHR surfInfo{};
	surfInfo.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
	surfInfo.display = wlDisplay;
	surfInfo.surface = wlSurface;
	if (vkCreateWaylandSurfaceKHR(m_impl->inst->instance, &surfInfo, nullptr, &m_impl->surface) != VK_SUCCESS)
	{
		return fail("vkCreateWaylandSurfaceKHR failed.");
	}

	// Step 3: Create the libplacebo Vulkan device that can present to the surface, with its cache and renderer.
	if (!m_impl->createDevice(m_impl->surface)) return false;

	// Step 4: WaylandColorManager owns the surface's wp_color_management_surface_v1. With any swapchain color space
	// other than PASS_THROUGH, Mesa's WSI creates its own one for the same wl_surface (e.g. to tag sRGB on compositors
	// advertising the sRGB transfer function), and a second one is a fatal protocol error (surface_exists).
	if (!surfaceSupportsPassThrough(m_impl->vk->phys_device, m_impl->surface))
	{
		return fail("The Vulkan surface does not offer VK_COLOR_SPACE_PASS_THROUGH_EXT "
		            "(required to manage Wayland color management ourselves).");
	}

	// Step 5: Create 16-bit floating-point Vulkan swapchain (FP16 scRGB), falling back to 10-bit/8-bit.
	pl_vulkan_swapchain_params swParams{};
	swParams.surface = m_impl->surface;
	swParams.present_mode = VK_PRESENT_MODE_FIFO_KHR;
	swParams.swapchain_depth = 3;
	swParams.color_bits = 16;
	swParams.alpha_bits = 0;
	m_impl->swapchain = pl_vulkan_create_swapchain(m_impl->vk, &swParams);
	if (!m_impl->swapchain) return fail("Failed to create a Vulkan swapchain.");
	// An empty color space requests VK_COLOR_SPACE_PASS_THROUGH_EXT (applied before the first VkSwapchainKHR).
	constexpr pl_color_space kPassThrough{};
	pl_swapchain_colorspace_hint(m_impl->swapchain, &kPassThrough);

	// Step 6: Create the 1x1 highlight texture.
	const float px[4] = {kActiveTileGrayLinear, kActiveTileGrayLinear, kActiveTileGrayLinear, 1.0f};
	pl_plane_data bgData{};
	bgData.type = PL_FMT_FLOAT;
	bgData.width = 1;
	bgData.height = 1;
	bgData.pixel_stride = 16;
	bgData.component_size[0] = bgData.component_size[1] = bgData.component_size[2] = bgData.component_size[3] = 32;
	bgData.component_map[0] = 0;
	bgData.component_map[1] = 1;
	bgData.component_map[2] = 2;
	bgData.component_map[3] = 3;
	bgData.pixels = px;
	pl_upload_plane(m_impl->vk->gpu, &m_impl->activeBgPlane, &m_impl->activeBgTex, &bgData);

	std::println(stderr, "clona: Vulkan + libplacebo renderer initialized");
	return true;
}

bool VulkanRenderer::initHeadless(const std::string & cacheFilePath)
{
	if (m_impl->renderer) return true;
	if (m_impl->initFailed) return false;

	m_impl->cachePath = cacheFilePath;

	m_impl->initLog();

	pl_vk_inst_params instParams = pl_vk_inst_default_params;
	m_impl->inst = pl_vk_inst_create(m_impl->log, &instParams);
	if (!m_impl->inst) return m_impl->fail("Failed to create a Vulkan instance.");

	return m_impl->createDevice(VK_NULL_HANDLE);
}

bool VulkanRenderer::uploadTexture(const ImageBuffer & img, GpuTexture & inOut)
{
	if (!m_impl->vk || img.isEmpty()) return false;

	pl_plane_data data{};
	data.width = img.width;
	data.height = img.height;
	data.row_stride = img.strideBytes;
	data.pixels = img.rawData();

	int bits = 8;
	int numComp = 4;
	switch (img.format)
	{
	case PixelFormat::Gray8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 1;
		bits = 8;
		numComp = 1;
		break;
	case PixelFormat::Rgba8:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 4;
		bits = 8;
		break;
	case PixelFormat::Rgba16:
		data.type = PL_FMT_UNORM;
		data.pixel_stride = 8;
		bits = 16;
		break;
	case PixelFormat::Rgba16F:
		data.type = PL_FMT_FLOAT;
		data.pixel_stride = 8;
		bits = 16;
		break;
	case PixelFormat::Rgba32F:
		data.type = PL_FMT_FLOAT;
		data.pixel_stride = 16;
		bits = 32;
		break;
	default:
		std::println(stderr, "clona: unsupported ImageBuffer format {}", static_cast<int>(img.format));
		return false;
	}

	for (int c = 0; c < 4; ++c)
	{
		data.component_size[c] = (c < numComp) ? bits : 0;
		data.component_map[c] = (c < numComp) ? c : -1;
	}

	pl_tex tex = static_cast<pl_tex>(inOut.tex);
	pl_plane plane{};
	if (!pl_upload_plane(m_impl->vk->gpu, &plane, &tex, &data))
	{
		std::println(stderr, "clona: pl_upload_plane failed");
		return false;
	}

	inOut.tex = const_cast<void *>(static_cast<const void *>(tex));
	inOut.width = img.width;
	inOut.height = img.height;
	inOut.srcBits = bits;
	inOut.hasAlpha = img.hasAlpha;
	for (int c = 0; c < 4; ++c)
		inOut.componentMap[c] = plane.component_mapping[c];
	return true;
}

void VulkanRenderer::destroyTexture(GpuTexture & tex) noexcept
{
	if (m_impl && m_impl->vk && tex.tex)
	{
		pl_tex t = static_cast<pl_tex>(tex.tex);
		pl_tex_destroy(m_impl->vk->gpu, &t);
	}
	tex = {};
}

bool VulkanRenderer::renderFrame(int reqW, int reqH, Downscaler downscaler, bool gamutOverlay,
                                 const HighlightRect & highlight, std::span<const TileDraw> tiles,
                                 FrameMetrics & outMetrics)
{
	if (!m_impl->renderer || !m_impl->swapchain) return false;

	if (reqW != m_impl->lastReqW || reqH != m_impl->lastReqH || pl_vulkan_swapchain_suboptimal(m_impl->swapchain))
	{
		if (!pl_swapchain_resize(m_impl->swapchain, &reqW, &reqH)) return false;
		m_impl->lastReqW = reqW;
		m_impl->lastReqH = reqH;
	}

	pl_swapchain_frame swFrame{};
	if (!pl_swapchain_start_frame(m_impl->swapchain, &swFrame)) return false;

	const int totalW = swFrame.fbo->params.w;
	const int totalH = swFrame.fbo->params.h;
	const bool isFloat = swFrame.fbo->params.format && (swFrame.fbo->params.format->type == PL_FMT_FLOAT);
	const int outBits =
	    swFrame.color_repr.bits.color_depth > 0 ? swFrame.color_repr.bits.color_depth : (isFloat ? 16 : 10);

	// Attach Wayland wp_color_management_v1 once on first frame matching actual swapchain format.
	bool modeChanged = false;
	if (!m_impl->cmAttempted)
	{
		m_impl->cmAttempted = true;
		const bool attachedScRgb =
		    isFloat && m_impl->wlcm.attach(m_impl->wlDisplay, m_impl->wlSurface, SurfaceColorSpace::ScRgbLinear);
		if (attachedScRgb)
		{
			m_impl->isScRgbFloat = true;
		}
		else
		{
			m_impl->wlcm.attach(m_impl->wlDisplay, m_impl->wlSurface, SurfaceColorSpace::DisplayP3Gamma22);
			m_impl->isScRgbFloat = false;
		}
		modeChanged = true;
	}

	const DisplayLuminance dispLum = m_impl->wlcm.displayLuminance();
	const float headroom = dispLum.headroomRatio();
	const bool changed = (totalW != m_impl->fbWidth || totalH != m_impl->fbHeight || outBits != m_impl->outBits ||
	                      modeChanged || std::abs(headroom - m_impl->displayHeadroom) > 0.01f);
	m_impl->fbWidth = totalW;
	m_impl->fbHeight = totalH;
	m_impl->outBits = outBits;
	m_impl->displayHeadroom = headroom;
	outMetrics = {totalW, totalH, outBits, m_impl->isScRgbFloat, headroom, changed};

	const SurfaceColorSpace space =
	    m_impl->isScRgbFloat ? SurfaceColorSpace::ScRgbLinear : SurfaceColorSpace::DisplayP3Gamma22;
	pl_frame dstFrame{};
	pl_frame_from_swapchain(&dstFrame, &swFrame);
	dstFrame.color = outputColorSpace(space, dispLum);
	// The Display P3 output is SDR, so it shows the image adapted to an SDR display.
	const DisplayLuminance shownOn = m_impl->isScRgbFloat ? dispLum : DisplayLuminance{};
	m_impl->composeFrame(dstFrame, swFrame.flipped, shownOn, downscaler, gamutOverlay, highlight, tiles);

	if (pl_swapchain_submit_frame(m_impl->swapchain))
	{
		pl_swapchain_swap_buffers(m_impl->swapchain);
		return true;
	}
	return false;
}

bool VulkanRenderer::renderOffscreen(std::span<const TileDraw> tiles, int width, int height, ImageBuffer & out,
                                     const std::optional<DisplayLuminance> & display, bool encodeOutput,
                                     Downscaler downscaler, bool gamutOverlay)
{
	if (!m_impl->renderer || !m_impl->vk || width <= 0 || height <= 0 || (encodeOutput && !display)) return false;

	pl_gpu gpu = m_impl->vk->gpu;
	pl_fmt fp16Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16,
	                             static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
	if (!fp16Fmt) return false;

	pl_tex_params tp{};
	tp.w = width;
	tp.h = height;
	tp.format = fp16Fmt;
	tp.renderable = true;
	tp.host_readable = true;
	pl_tex dstTex = pl_tex_create(gpu, &tp);
	if (!dstTex) return false;

	std::optional<DisplayLuminance> shownOn = display;
	pl_frame dstFrame =
	    textureFrame(dstTex, sceneColor(display ? PL_COLOR_SDR_WHITE * display->headroomRatio() : kPqPeakNits));
	if (encodeOutput)
	{
		// What the compositor receives: the Display P3 output, which is SDR (see renderFrame).
		shownOn = DisplayLuminance{};
		dstFrame.color = outputColorSpace(SurfaceColorSpace::DisplayP3Gamma22, *shownOn);
	}
	const bool rendered = m_impl->composeFrame(dstFrame, false, shownOn, downscaler, gamutOverlay, {}, tiles);

	bool downloaded = false;
	if (rendered)
	{
		out.allocate(width, height, PixelFormat::Rgba16F, false);
		pl_tex_transfer_params xfer{};
		xfer.tex = dstTex;
		xfer.row_pitch = out.strideBytes;
		xfer.ptr = out.rawData();
		downloaded = pl_tex_download(gpu, &xfer);
	}

	pl_tex_destroy(gpu, &dstTex);
	return rendered && downloaded;
}

} // namespace clona
