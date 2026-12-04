#define VK_USE_PLATFORM_WAYLAND_KHR
#include "vulkan_renderer.h"
#include "wayland_cm.h"

#include <libplacebo/cache.h>
#include <libplacebo/colorspace.h>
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
#include <cstdio>
#include <filesystem>
#include <print>

namespace clona
{

namespace
{

constexpr float kClearGrayLinear = 0.0063f;      // ~0.10 in Gamma 2.2 (linear light)
constexpr float kActiveTileGrayLinear = 0.0177f; // ~0.16 in Gamma 2.2 (linear light)
constexpr float kClearGrayGamma22 = 0.10f;
constexpr float kActiveTileGrayGamma22 = 0.16f;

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

/// Configures source frame colorimetry (embedded ICC profile, linear primaries + HDR peak, or SDR primaries).
void configureTileSrcColor(pl_frame & srcFrame, const TileDraw & tile) noexcept
{
	if (tile.iccProfile && !tile.iccProfile->isEmpty())
	{
		srcFrame.color = pl_color_space_srgb;
		srcFrame.profile.data = tile.iccProfile->constData();
		srcFrame.profile.len = static_cast<size_t>(tile.iccProfile->size());
		srcFrame.profile.signature = tile.iccSignature;
	}
	else if (tile.srcIsLinear)
	{
		switch (tile.srcPrimaries)
		{
		case ColorPrimaries::DisplayP3:
			srcFrame.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
			break;
		case ColorPrimaries::Bt2020:
			srcFrame.color.primaries = PL_COLOR_PRIM_BT_2020;
			break;
		case ColorPrimaries::Bt709:
		case ColorPrimaries::Unknown:
		default:
			srcFrame.color.primaries = PL_COLOR_PRIM_BT_709;
			break;
		}
		srcFrame.color.transfer = PL_COLOR_TRC_LINEAR;
		if (tile.hdrPeakScale > 1.01f)
		{
			// Report true HDR signal peak so libplacebo tone-maps smoothly to SDR displays
			// and passes full dynamic range through on HDR displays.
			srcFrame.color.hdr.max_luma = PL_COLOR_SDR_WHITE * tile.hdrPeakScale;
		}
	}
	else
	{
		srcFrame.color = pl_color_space_srgb;
		if (tile.srcPrimaries == ColorPrimaries::DisplayP3)
			srcFrame.color.primaries = PL_COLOR_PRIM_DISPLAY_P3;
		else if (tile.srcPrimaries == ColorPrimaries::Bt2020)
			srcFrame.color.primaries = PL_COLOR_PRIM_BT_2020;
	}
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
	pl_tex activeBgTex = nullptr;
	pl_plane activeBgPlane{};
	WaylandColorManager wlcm;

	bool initFailed = false;
	bool cmAttempted = false;
	bool isScRgbFloat = false;
	int lastReqW = 0;
	int lastReqH = 0;
	int fbWidth = 1;
	int fbHeight = 1;
	int outBits = 16;
	float displayHeadroom = 1.0f;

	void destroy() noexcept
	{
		if (vk)
		{
			pl_gpu_finish(vk->gpu);
			pl_tex_destroy(vk->gpu, &activeBgTex);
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

void VulkanRenderer::setDisplayColorEventCallback(DisplayColorBackend::EventCallback cb)
{
	if (!m_impl) return;
	m_impl->wlcm.setEventCallback(std::move(cb));
}

void VulkanRenderer::shutdown() noexcept
{
	if (m_impl) m_impl->destroy();
}

uint64_t VulkanRenderer::computeIccSignature(const QByteArray & icc) noexcept
{
	if (icc.isEmpty()) return 0;
	pl_icc_profile prof{icc.constData(), static_cast<size_t>(icc.size()), 0};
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

	// Step 1: Create libplacebo logger and Vulkan instance with Wayland WSI extensions.
	// VK_EXT_swapchain_colorspace is omitted so Mesa WSI does not conflict with WaylandColorManager.
	pl_log_params logParams = pl_log_default_params;
	logParams.log_cb = pl_log_color;
	logParams.log_level = PL_LOG_WARN;
	m_impl->log = pl_log_create(PL_API_VER, &logParams);

	static constexpr const char * kReqExts[] = {
	    VK_KHR_SURFACE_EXTENSION_NAME,
	    VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,
	};
	pl_vk_inst_params instParams = pl_vk_inst_default_params;
	instParams.extensions = kReqExts;
	instParams.num_extensions = static_cast<int>(std::size(kReqExts));
	m_impl->inst = pl_vk_inst_create(m_impl->log, &instParams);
	if (!m_impl->inst)
	{
		std::println(stderr, "clona: failed to create Vulkan instance");
		m_impl->initFailed = true;
		return false;
	}

	// Step 2: Bind Vulkan VkSurfaceKHR directly to Qt's Wayland wl_surface.
	VkWaylandSurfaceCreateInfoKHR surfInfo{};
	surfInfo.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
	surfInfo.display = wlDisplay;
	surfInfo.surface = wlSurface;
	if (vkCreateWaylandSurfaceKHR(m_impl->inst->instance, &surfInfo, nullptr, &m_impl->surface) != VK_SUCCESS)
	{
		std::println(stderr, "clona: vkCreateWaylandSurfaceKHR failed");
		m_impl->destroy();
		m_impl->initFailed = true;
		return false;
	}

	// Step 3: Create libplacebo Vulkan device (async transfer/compute + VK_KHR_swapchain).
	pl_vulkan_params vkParams = pl_vulkan_default_params;
	vkParams.instance = m_impl->inst->instance;
	vkParams.get_proc_addr = m_impl->inst->get_proc_addr;
	vkParams.surface = m_impl->surface;
	m_impl->vk = pl_vulkan_create(m_impl->log, &vkParams);
	if (!m_impl->vk)
	{
		std::println(stderr, "clona: failed to create libplacebo Vulkan device");
		m_impl->destroy();
		m_impl->initFailed = true;
		return false;
	}

	// Step 4: Attach persistent disk cache for compiled SPIR-V shaders and 65^3 GPU ICC 3D LUTs.
	pl_cache_params cacheParams = pl_cache_default_params;
	cacheParams.log = m_impl->log;
	m_impl->cache = pl_cache_create(&cacheParams);
	if (m_impl->cache)
	{
		if (!cacheFilePath.empty())
		{
			if (FILE * f = std::fopen(cacheFilePath.c_str(), "rb"))
			{
				pl_cache_load_file(m_impl->cache, f);
				std::fclose(f);
			}
		}
		pl_gpu_set_cache(m_impl->vk->gpu, m_impl->cache);
	}

	// Step 5: Create 16-bit floating-point Vulkan swapchain (FP16 scRGB), falling back to 10-bit/8-bit.
	pl_vulkan_swapchain_params swParams{};
	swParams.surface = m_impl->surface;
	swParams.present_mode = VK_PRESENT_MODE_FIFO_KHR;
	swParams.swapchain_depth = 3;
	swParams.color_bits = 16;
	swParams.alpha_bits = 0;
	m_impl->swapchain = pl_vulkan_create_swapchain(m_impl->vk, &swParams);
	if (!m_impl->swapchain)
	{
		std::println(stderr, "clona: failed to create Vulkan swapchain");
		m_impl->destroy();
		m_impl->initFailed = true;
		return false;
	}

	// Step 6: Create libplacebo renderer and 1x1 highlight texture.
	m_impl->renderer = pl_renderer_create(m_impl->log, m_impl->vk->gpu);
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

	pl_log_params logParams = pl_log_default_params;
	logParams.log_cb = pl_log_color;
	logParams.log_level = PL_LOG_WARN;
	m_impl->log = pl_log_create(PL_API_VER, &logParams);

	pl_vk_inst_params instParams = pl_vk_inst_default_params;
	m_impl->inst = pl_vk_inst_create(m_impl->log, &instParams);
	if (!m_impl->inst)
	{
		std::println(stderr, "clona: failed to create headless Vulkan instance");
		m_impl->destroy();
		m_impl->initFailed = true;
		return false;
	}

	pl_vulkan_params vkParams = pl_vulkan_default_params;
	vkParams.instance = m_impl->inst->instance;
	vkParams.get_proc_addr = m_impl->inst->get_proc_addr;
	vkParams.allow_software = true;
	m_impl->vk = pl_vulkan_create(m_impl->log, &vkParams);
	if (!m_impl->vk)
	{
		std::println(stderr, "clona: failed to create headless libplacebo Vulkan device");
		m_impl->destroy();
		m_impl->initFailed = true;
		return false;
	}

	if (!cacheFilePath.empty())
	{
		pl_cache_params cacheParams = pl_cache_default_params;
		cacheParams.log = m_impl->log;
		m_impl->cache = pl_cache_create(&cacheParams);
		if (m_impl->cache)
		{
			if (FILE * f = std::fopen(cacheFilePath.c_str(), "rb"))
			{
				pl_cache_load_file(m_impl->cache, f);
				std::fclose(f);
			}
			pl_gpu_set_cache(m_impl->vk->gpu, m_impl->cache);
		}
	}

	m_impl->renderer = pl_renderer_create(m_impl->log, m_impl->vk->gpu);
	m_impl->isScRgbFloat = true;
	return m_impl->renderer != nullptr;
}

bool VulkanRenderer::uploadTexture(const ImageBuffer & img, GpuTexture & inOut)
{
	if (!m_impl->vk || img.isEmpty()) return false;

	pl_plane_data data{};
	data.width = img.width;
	data.height = img.height;
	data.row_stride = static_cast<size_t>(img.strideBytes);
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

	pl_frame dstFrame{};
	pl_frame_from_swapchain(&dstFrame, &swFrame);
	dstFrame.color = m_impl->isScRgbFloat ? kScRgbLinear : kDisplayP3Gamma22;
	if (m_impl->isScRgbFloat)
	{
		// TRAP: scRGB uses BT.709 as its *encoding* primaries, but carries an unbounded wide-gamut
		// signal via negative RGB values (Display P3 / AdobeRGB / BT.2020). Leaving dst.hdr.prim
		// unset causes libplacebo to default the target gamut to BT.709 and perceptually compress
		// Display P3 / wide-gamut sources (e.g. linear Ultra HDR) down into sRGB!
		dstFrame.color.hdr.prim = *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
	}
	dstFrame.color.hdr.min_luma = dispLum.minNits;
	dstFrame.color.hdr.max_luma = PL_COLOR_SDR_WHITE * headroom;

	const float clearGray = m_impl->isScRgbFloat ? kClearGrayLinear : kClearGrayGamma22;
	const float activeGray = m_impl->isScRgbFloat ? kActiveTileGrayLinear : kActiveTileGrayGamma22;
	const float clearRgba[4] = {clearGray, clearGray, clearGray, 1.0f};
	pl_frame_clear_rgba(m_impl->vk->gpu, &dstFrame, clearRgba);

	// Draw subtle background highlight behind the active tile in multi-image view.
	if (highlight.enabled && m_impl->activeBgTex)
	{
		pl_frame bgSrc{};
		bgSrc.num_planes = 1;
		bgSrc.planes[0] = m_impl->activeBgPlane;
		bgSrc.repr.sys = PL_COLOR_SYSTEM_RGB;
		bgSrc.repr.levels = PL_COLOR_LEVELS_FULL;
		bgSrc.repr.alpha = PL_ALPHA_NONE;
		bgSrc.color = kScRgbLinear;

		pl_render_params bgParams = pl_render_fast_params;
		bgParams.upscaler = &pl_filter_nearest;
		bgParams.border = PL_CLEAR_SKIP;

		dstFrame.crop = swFrame.flipped ? pl_rect2df{highlight.x, totalH - highlight.y, highlight.x + highlight.w,
		                                             totalH - (highlight.y + highlight.h)}
		                                : pl_rect2df{highlight.x, highlight.y, highlight.x + highlight.w,
		                                             highlight.y + highlight.h};
		pl_render_image(m_impl->renderer, &bgSrc, &dstFrame, &bgParams);
	}

	const pl_render_params baseParams = makeStillRenderParams(downscaler, gamutOverlay);

	for (const TileDraw & tile : tiles)
	{
		if (!tile.texture || !*tile.texture) continue;

		pl_render_params params = baseParams;
		params.upscaler = tile.nearestUpscale ? &pl_filter_nearest : &pl_filter_ewa_lanczossharp;
		const float bg = tile.isActiveTile ? activeGray : clearGray;
		params.background_color[0] = bg;
		params.background_color[1] = bg;
		params.background_color[2] = bg;

		pl_frame srcFrame{};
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
		srcFrame.crop = {tile.srcX0, tile.srcY0, tile.srcX1, tile.srcY1};

		dstFrame.crop = swFrame.flipped ? pl_rect2df{tile.dstX0, totalH - tile.dstY0, tile.dstX1, totalH - tile.dstY1}
		                                : pl_rect2df{tile.dstX0, tile.dstY0, tile.dstX1, tile.dstY1};

		pl_render_image(m_impl->renderer, &srcFrame, &dstFrame, &params);
	}

	if (pl_swapchain_submit_frame(m_impl->swapchain))
	{
		pl_swapchain_swap_buffers(m_impl->swapchain);
		return true;
	}
	return false;
}

bool VulkanRenderer::renderToScRgbFp16(const TileDraw & tile, ImageBuffer & outFp16, float displayHeadroom,
                                       bool gamutOverlay, int dstW, int dstH, Downscaler downscaler,
                                       SurfaceColorSpace targetSpace)
{
	if (!m_impl->renderer || !m_impl->vk || !tile.texture || !*tile.texture) return false;

	const int srcW = tile.texture->width;
	const int srcH = tile.texture->height;
	const int w = (dstW > 0) ? dstW : srcW;
	const int h = (dstH > 0) ? dstH : srcH;
	if (srcW <= 0 || srcH <= 0 || w <= 0 || h <= 0) return false;

	pl_gpu gpu = m_impl->vk->gpu;
	pl_fmt fp16Fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 16,
	                             static_cast<pl_fmt_caps>(PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
	if (!fp16Fmt) return false;

	pl_tex_params tp{};
	tp.w = w;
	tp.h = h;
	tp.format = fp16Fmt;
	tp.renderable = true;
	tp.host_readable = true;
	pl_tex dstTex = pl_tex_create(gpu, &tp);
	if (!dstTex) return false;

	pl_frame srcFrame{};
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
	srcFrame.crop = {0.0f, 0.0f, static_cast<float>(srcW), static_cast<float>(srcH)};
	configureTileSrcColor(srcFrame, tile);

	const bool isScRgb = (targetSpace == SurfaceColorSpace::ScRgbLinear);
	pl_frame dstFrame{};
	dstFrame.num_planes = 1;
	dstFrame.planes[0].texture = dstTex;
	dstFrame.planes[0].components = 4;
	dstFrame.planes[0].component_mapping[0] = 0;
	dstFrame.planes[0].component_mapping[1] = 1;
	dstFrame.planes[0].component_mapping[2] = 2;
	dstFrame.planes[0].component_mapping[3] = 3;
	dstFrame.repr.sys = PL_COLOR_SYSTEM_RGB;
	dstFrame.repr.levels = PL_COLOR_LEVELS_FULL;
	dstFrame.repr.alpha = PL_ALPHA_NONE;
	dstFrame.repr.bits.sample_depth = 16;
	dstFrame.repr.bits.color_depth = 16;
	dstFrame.color = isScRgb ? kScRgbLinear : kDisplayP3Gamma22;
	if (isScRgb)
	{
		dstFrame.color.hdr.prim = *pl_raw_primaries_get(PL_COLOR_PRIM_BT_2020);
	}
	dstFrame.color.hdr.min_luma = 0.0f;
	dstFrame.color.hdr.max_luma = PL_COLOR_SDR_WHITE * std::max(displayHeadroom, 1.0f);
	dstFrame.crop = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)};

	pl_render_params params = makeStillRenderParams(downscaler, gamutOverlay);
	params.upscaler = tile.nearestUpscale ? &pl_filter_nearest : &pl_filter_ewa_lanczossharp;

	const bool rendered = pl_render_image(m_impl->renderer, &srcFrame, &dstFrame, &params);

	bool downloaded = false;
	if (rendered)
	{
		outFp16.allocate(w, h, PixelFormat::Rgba16F, tile.texture->hasAlpha);
		pl_tex_transfer_params xfer{};
		xfer.tex = dstTex;
		xfer.row_pitch = static_cast<size_t>(outFp16.strideBytes);
		xfer.ptr = outFp16.rawData();
		downloaded = pl_tex_download(gpu, &xfer);
	}

	pl_tex_destroy(gpu, &dstTex);
	return rendered && downloaded;
}

} // namespace clona
