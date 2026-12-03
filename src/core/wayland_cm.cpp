#include "wayland_cm.h"

#include "color-management-v1-client-protocol.h"
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <print>
#include <unistd.h>

namespace clona
{

namespace
{

// Generic RAII deleter for Wayland proxy objects (wl_registry, wp_color_manager_v1, ...).
template <auto DestroyFn> struct WaylandDeleter
{
	template <typename T> void operator()(T * ptr) const noexcept
	{
		if (ptr) DestroyFn(ptr);
	}
};

template <typename T, auto DestroyFn> using UniqueWaylandPtr = std::unique_ptr<T, WaylandDeleter<DestroyFn>>;

} // namespace

struct WaylandColorManager::Impl
{
	UniqueWaylandPtr<wl_registry, wl_registry_destroy> registry;
	UniqueWaylandPtr<wp_color_manager_v1, wp_color_manager_v1_destroy> manager;
	UniqueWaylandPtr<wp_color_management_surface_v1, wp_color_management_surface_v1_destroy> cmSurface;
	UniqueWaylandPtr<wp_color_management_surface_feedback_v1, wp_color_management_surface_feedback_v1_destroy>
	    cmFeedback;
	UniqueWaylandPtr<wp_image_description_v1, wp_image_description_v1_destroy> imgDesc;

	// Persistent async query state for preferred_changed events (no wl_display_roundtrip in callbacks).
	UniqueWaylandPtr<wp_image_description_v1, wp_image_description_v1_destroy> pendingPref;
	UniqueWaylandPtr<wp_image_description_info_v1, wp_image_description_info_v1_destroy> pendingInfo;
	DisplayLuminance pendingLum{};
	bool pendingGotLum = false;
	bool pendingGotTargetLum = false;
	bool notifyOnDone = false;

	DisplayLuminance displayLum{};
	SurfaceColorSpace activeSpace = SurfaceColorSpace::ScRgbLinear;
	DisplayColorBackend::EventCallback onEvent;
	bool attached = false;

	/// Starts an asynchronous query of the compositor's preferred output luminance (SDR vs HDR headroom).
	void startPreferredLuminanceQuery(bool notify)
	{
		if (!cmFeedback) return;

		// Cancel any previous in-flight query cleanly before issuing a new one.
		pendingInfo.reset();
		pendingPref.reset();
		pendingLum = {};
		pendingGotLum = false;
		pendingGotTargetLum = false;
		notifyOnDone = notify;

		pendingPref.reset(wp_color_management_surface_feedback_v1_get_preferred_parametric(cmFeedback.get()));
		if (!pendingPref) return;

		// Note: get_information is valid immediately on preferred descriptions returned by feedback.
		pendingInfo.reset(wp_image_description_v1_get_information(pendingPref.get()));
		if (!pendingInfo)
		{
			pendingPref.reset();
			return;
		}

		static constexpr wp_image_description_info_v1_listener kInfoListener{
		    .done =
		        [](void * d, wp_image_description_info_v1 *)
		    {
			    auto * self = static_cast<Impl *>(d);
			    const DisplayLuminance nextLum = self->pendingGotLum ? self->pendingLum : DisplayLuminance{};
			    const bool changed = std::abs(nextLum.minNits - self->displayLum.minNits) > 1e-4f ||
				                     std::abs(nextLum.maxNits - self->displayLum.maxNits) > 0.5f ||
				                     std::abs(nextLum.referenceNits - self->displayLum.referenceNits) > 0.5f;
			    const bool shouldNotify = self->notifyOnDone && changed;
			    self->displayLum = nextLum;
			    self->pendingInfo.reset();
			    self->pendingPref.reset();

			    std::println(
			        stderr, "clona: compositor display luminance ref={:.0f} max={:.0f} nits (headroom {:.2f}x)",
			        self->displayLum.referenceNits, self->displayLum.maxNits, self->displayLum.headroomRatio());

			    if (shouldNotify && self->onEvent)
			    {
				    self->onEvent(DisplayColorEvent{self->displayLum, self->activeSpace});
			    }
		    },
		    .icc_file =
		        [](void *, wp_image_description_info_v1 *, int32_t fd, uint32_t)
		    {
			    if (fd >= 0) ::close(fd);
		    },
		    .primaries = [](void *, wp_image_description_info_v1 *, int32_t, int32_t, int32_t, int32_t, int32_t,
			                int32_t, int32_t, int32_t) {},
		    .primaries_named = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		    .tf_power = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		    .tf_named = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		    .luminances =
		        [](void * d, wp_image_description_info_v1 *, uint32_t minLum, uint32_t maxLum, uint32_t refLum)
		    {
			    auto * self = static_cast<Impl *>(d);
			    if (refLum > 0) self->pendingLum.referenceNits = static_cast<float>(refLum);
			    if (!self->pendingGotTargetLum)
			    {
				    self->pendingLum.minNits = static_cast<float>(minLum) * 0.0001f;
				    if (maxLum > 0) self->pendingLum.maxNits = static_cast<float>(maxLum);
			    }
			    self->pendingGotLum = true;
		    },
		    .target_primaries = [](void *, wp_image_description_info_v1 *, int32_t, int32_t, int32_t, int32_t, int32_t,
			                       int32_t, int32_t, int32_t) {},
		    .target_luminance =
		        [](void * d, wp_image_description_info_v1 *, uint32_t minLum, uint32_t maxLum)
		    {
			    auto * self = static_cast<Impl *>(d);
			    if (maxLum > 0)
			    {
				    self->pendingLum.minNits = static_cast<float>(minLum) * 0.0001f;
				    self->pendingLum.maxNits = static_cast<float>(maxLum);
				    self->pendingGotTargetLum = true;
				    self->pendingGotLum = true;
			    }
		    },
		    .target_max_cll = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		    .target_max_fall = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		};
		wp_image_description_info_v1_add_listener(pendingInfo.get(), &kInfoListener, this);
	}

	/// Subscribes to live compositor preferred_changed events (HDR toggle, SDR brightness, monitor switch).
	void attachSurfaceFeedback(wl_display * display, wl_surface * surface)
	{
		if (!manager || !display || !surface || cmFeedback) return;
		cmFeedback.reset(wp_color_manager_v1_get_surface_feedback(manager.get(), surface));
		if (!cmFeedback) return;

		static constexpr wp_color_management_surface_feedback_v1_listener kFeedbackListener{
		    .preferred_changed = [](void * d, wp_color_management_surface_feedback_v1 *, uint32_t)
		    { static_cast<Impl *>(d)->startPreferredLuminanceQuery(/*notify=*/true); },
		    .preferred_changed2 = [](void * d, wp_color_management_surface_feedback_v1 *, uint32_t, uint32_t)
		    { static_cast<Impl *>(d)->startPreferredLuminanceQuery(/*notify=*/true); },
		};
		wp_color_management_surface_feedback_v1_add_listener(cmFeedback.get(), &kFeedbackListener, this);

		// Fetch initial display luminance synchronously before the first frame is presented.
		startPreferredLuminanceQuery(/*notify=*/false);
		wl_display_roundtrip(display);
	}

	/// Step 1: Enumerate Wayland globals via wl_registry and bind wp_color_manager_v1.
	void bind(wl_display * display)
	{
		if (!display || manager) return;

		registry.reset(wl_display_get_registry(display));
		static constexpr wl_registry_listener kRegListener{
		    .global =
		        [](void * data, wl_registry * reg, uint32_t name, const char * iface, uint32_t ver)
		    {
			    auto * self = static_cast<Impl *>(data);
			    if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0)
			    {
				    self->manager.reset(static_cast<wp_color_manager_v1 *>(
				        wl_registry_bind(reg, name, &wp_color_manager_v1_interface, std::min(ver, 1u))));
			    }
		    },
		    .global_remove = [](void *, wl_registry *, uint32_t) {},
		};
		wl_registry_add_listener(registry.get(), &kRegListener, this);
		wl_display_roundtrip(display);
	}
};

WaylandColorManager::WaylandColorManager() : m_impl(std::make_unique<Impl>()) {}
WaylandColorManager::~WaylandColorManager() = default;
WaylandColorManager::WaylandColorManager(WaylandColorManager &&) noexcept = default;
WaylandColorManager & WaylandColorManager::operator=(WaylandColorManager &&) noexcept = default;

bool WaylandColorManager::isAttached() const noexcept
{
	return m_impl->attached;
}
DisplayLuminance WaylandColorManager::displayLuminance() const noexcept
{
	return m_impl->displayLum;
}

void WaylandColorManager::setEventCallback(EventCallback cb)
{
	m_impl->onEvent = std::move(cb);
}

bool WaylandColorManager::attach(wl_display * display, wl_surface * surface, SurfaceColorSpace cs)
{
	if (!display || !surface) return false;

	m_impl->bind(display);
	if (!m_impl->manager)
	{
		std::println(stderr, "clona: compositor does not expose wp_color_manager_v1");
		return false;
	}

	// Step 2: Wrap the Qt-owned wl_surface once and subscribe to live compositor luminance feedback.
	if (!m_impl->cmSurface)
	{
		m_impl->cmSurface.reset(wp_color_manager_v1_get_surface(m_impl->manager.get(), surface));
		m_impl->attachSurfaceFeedback(display, surface);
	}

	// Step 3: Build a parametric image description matching the requested surface space.
	const bool isScRgb = (cs == SurfaceColorSpace::ScRgbLinear);
	const uint32_t primaries = isScRgb ? WP_COLOR_MANAGER_V1_PRIMARIES_SRGB : WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3;
	const uint32_t tf =
	    isScRgb ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22;
	const char * label = isScRgb ? "scRGB (sRGB, ext_linear)" : "Display P3 (Gamma 2.2)";

	auto * creator = wp_color_manager_v1_create_parametric_creator(m_impl->manager.get());
	wp_image_description_creator_params_v1_set_primaries_named(creator, primaries);
	wp_image_description_creator_params_v1_set_tf_named(creator, tf);
	UniqueWaylandPtr<wp_image_description_v1, wp_image_description_v1_destroy> desc{
	    wp_image_description_creator_params_v1_create(creator)};

	// Step 4: Wait for the compositor to validate the image description asynchronously.
	struct WaitState
	{
		bool ready = false;
		bool failed = false;
	} state;

	static constexpr wp_image_description_v1_listener kDescListener{
	    .failed =
	        [](void * data, wp_image_description_v1 *, uint32_t cause, const char * msg)
	    {
		    std::println(stderr, "clona: image description failed ({}): {}", cause, msg ? msg : "unknown");
		    static_cast<WaitState *>(data)->failed = true;
	    },
	    .ready = [](void * data, wp_image_description_v1 *, uint32_t) { static_cast<WaitState *>(data)->ready = true; },
	    .ready2 = nullptr,
	};
	wp_image_description_v1_add_listener(desc.get(), &kDescListener, &state);
	wl_display_roundtrip(display);

	// Step 5: Attach the validated image description with Relative Colorimetric intent and commit.
	if (state.ready && !state.failed)
	{
		m_impl->imgDesc = std::move(desc);
		m_impl->activeSpace = cs;
		wp_color_management_surface_v1_set_image_description(m_impl->cmSurface.get(), m_impl->imgDesc.get(),
		                                                     WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);
		wl_surface_commit(surface);
		m_impl->attached = true;
		std::println(stderr, "clona: attached wp_color_management_v1 ({}, Relative)", label);
		return true;
	}
	return false;
}

} // namespace clona
