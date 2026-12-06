#include "wayland_cm.h"

#include "color-management-v1-client-protocol.h"
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <unistd.h>
#include <utility>

namespace clona::render
{

namespace
{

// Generic RAII deleter for Wayland proxy objects (wl_registry, wp_color_manager_v1, ...).
template <auto DestroyFn> struct WaylandDeleter
{
	template <typename T> void operator()(T * ptr) const noexcept
	{
		if (ptr)
			DestroyFn(ptr);
	}
};

template <typename T, auto DestroyFn> using UniqueWaylandPtr = std::unique_ptr<T, WaylandDeleter<DestroyFn>>;

// Sets bit @p value of @p mask for the wp_color_manager_v1 supported_* events (all enum values are below 32).
void addSupported(uint32_t & mask, uint32_t value) noexcept
{
	if (value < 32)
		mask |= 1u << value;
}

bool isSupported(uint32_t mask, uint32_t value) noexcept
{
	return value < 32 && ((mask >> value) & 1u) != 0;
}

} // namespace

struct WaylandColorManager::Impl
{
	// Private event queue for the handshake, so that roundtrips dispatch only our objects and never Qt's events
	// (which Qt delivers synchronously, e.g. expose, and would re-enter the renderer). Declared first: it must
	// outlive every proxy assigned to it.
	UniqueWaylandPtr<wl_event_queue, wl_event_queue_destroy> queue;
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

	// Capabilities advertised by wp_color_manager_v1 right after binding (bit masks of the protocol enums).
	uint32_t supportedFeatures = 0;
	uint32_t supportedIntents = 0;
	uint32_t supportedTfs = 0;
	uint32_t supportedPrimaries = 0;

	DisplayLuminance displayLum{};
	DisplayColorBackend::EventCallback onEvent;
	bool attached = false;

	/// Starts an asynchronous query of the compositor's preferred output luminance (SDR vs HDR headroom).
	void startPreferredLuminanceQuery(bool notify)
	{
		if (!cmFeedback)
			return;

		// Cancel any previous in-flight query cleanly before issuing a new one.
		pendingInfo.reset();
		pendingPref.reset();
		pendingLum = {};
		pendingGotLum = false;
		pendingGotTargetLum = false;
		notifyOnDone = notify;

		pendingPref.reset(wp_color_management_surface_feedback_v1_get_preferred_parametric(cmFeedback.get()));
		if (!pendingPref)
			return;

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
				    self->onEvent(DisplayColorEvent{self->displayLum});
			    }
		    },
		    .icc_file =
		        [](void *, wp_image_description_info_v1 *, int32_t fd, uint32_t)
		    {
			    if (fd >= 0)
				    ::close(fd);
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
			    if (refLum > 0)
				    self->pendingLum.referenceNits = static_cast<float>(refLum);
			    if (!self->pendingGotTargetLum)
			    {
				    self->pendingLum.minNits = static_cast<float>(minLum) * 0.0001f;
				    if (maxLum > 0)
					    self->pendingLum.maxNits = static_cast<float>(maxLum);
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
		if (!manager || !display || !surface || cmFeedback)
			return;
		cmFeedback.reset(wp_color_manager_v1_get_surface_feedback(manager.get(), surface));
		if (!cmFeedback)
			return;

		static constexpr wp_color_management_surface_feedback_v1_listener kFeedbackListener{
		    .preferred_changed = [](void * d, wp_color_management_surface_feedback_v1 *, uint32_t)
		    { static_cast<Impl *>(d)->startPreferredLuminanceQuery(/*notify=*/true); },
		    .preferred_changed2 = [](void * d, wp_color_management_surface_feedback_v1 *, uint32_t, uint32_t)
		    { static_cast<Impl *>(d)->startPreferredLuminanceQuery(/*notify=*/true); },
		};
		wp_color_management_surface_feedback_v1_add_listener(cmFeedback.get(), &kFeedbackListener, this);

		// Fetch initial display luminance synchronously before the first frame is presented.
		startPreferredLuminanceQuery(/*notify=*/false);
		wl_display_roundtrip_queue(display, queue.get());

		// Later preferred_changed events go to the default queue, where Qt dispatches them on the GUI thread
		// (queries started from them inherit it). Events already queued stay on our queue, so dispatch them.
		wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(cmFeedback.get()), nullptr);
		if (pendingPref)
			wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(pendingPref.get()), nullptr);
		if (pendingInfo)
			wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(pendingInfo.get()), nullptr);
		wl_display_dispatch_queue_pending(display, queue.get());
	}

	/// Step 1: Enumerate Wayland globals via wl_registry and bind wp_color_manager_v1.
	void bind(wl_display * display)
	{
		if (!display || manager)
			return;

		static constexpr wp_color_manager_v1_listener kManagerListener{
		    .supported_intent = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { addSupported(static_cast<Impl *>(d)->supportedIntents, v); },
		    .supported_feature = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { addSupported(static_cast<Impl *>(d)->supportedFeatures, v); },
		    .supported_tf_named = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { addSupported(static_cast<Impl *>(d)->supportedTfs, v); },
		    .supported_primaries_named = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { addSupported(static_cast<Impl *>(d)->supportedPrimaries, v); },
		    .done = [](void *, wp_color_manager_v1 *) {},
		};

		queue.reset(wl_display_create_queue(display));
		if (!queue)
			return;
		// Objects inherit the queue of the proxy that created them, so creating the registry through a wrapper
		// assigned to our queue puts the manager and everything made from it on our queue too.
		auto * wrapped = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
		if (!wrapped)
			return;
		wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapped), queue.get());
		UniqueWaylandPtr<wl_registry, wl_registry_destroy> registry{wl_display_get_registry(wrapped)};
		wl_proxy_wrapper_destroy(wrapped);
		if (!registry)
			return;

		static constexpr wl_registry_listener kRegListener{
		    .global =
		        [](void * data, wl_registry * reg, uint32_t name, const char * iface, uint32_t ver)
		    {
			    auto * self = static_cast<Impl *>(data);
			    if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0)
			    {
				    self->manager.reset(static_cast<wp_color_manager_v1 *>(
				        wl_registry_bind(reg, name, &wp_color_manager_v1_interface, std::min(ver, 1u))));
				    wp_color_manager_v1_add_listener(self->manager.get(), &kManagerListener, self);
			    }
		    },
		    .global_remove = [](void *, wl_registry *, uint32_t) {},
		};
		wl_registry_add_listener(registry.get(), &kRegListener, this);
		wl_display_roundtrip_queue(display, queue.get());
		// The bound manager stays valid without the registry, whose later events nobody would dispatch.
		registry.reset();
		// The supported_* events (and done) are sent in response to the bind, so they need one more roundtrip.
		if (manager)
			wl_display_roundtrip_queue(display, queue.get());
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

void WaylandColorManager::reset() noexcept
{
	if (!m_impl)
		return;
	// The old state is destroyed in reverse member order, so the event queue goes last, after its proxies.
	const Impl old = std::exchange(*m_impl, Impl{});
}

void WaylandColorManager::setEventCallback(EventCallback cb)
{
	m_impl->onEvent = std::move(cb);
}

std::string WaylandColorManager::missingSupport(wl_display * display)
{
	m_impl->bind(display);
	if (!m_impl->manager)
		return "wp_color_manager_v1";

	std::string missing;
	const auto require = [&missing](bool supported, const char * name)
	{
		if (supported)
			return;
		if (!missing.empty())
			missing += ", ";
		missing += name;
	};
	// Everything attach() and the surface feedback request for the SDR and the PQ output.
	require(isSupported(m_impl->supportedFeatures, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC), "parametric");
	require(isSupported(m_impl->supportedPrimaries, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020), "primaries bt2020");
	require(isSupported(m_impl->supportedTfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22),
	        "transfer function gamma22");
	require(isSupported(m_impl->supportedTfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ),
	        "transfer function st2084_pq");
	require(isSupported(m_impl->supportedIntents, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE),
	        "render intent relative");
	return missing;
}

void WaylandColorManager::trackSurface(wl_display * display, wl_surface * surface)
{
	if (!display || !surface || m_impl->cmSurface || !missingSupport(display).empty())
		return;

	// Step 2: Wrap the Qt-owned wl_surface once and subscribe to live compositor luminance feedback.
	m_impl->cmSurface.reset(wp_color_manager_v1_get_surface(m_impl->manager.get(), surface));
	m_impl->attachSurfaceFeedback(display, surface);
}

bool WaylandColorManager::attach(wl_display * display, wl_surface * surface, const OutputDescription & output)
{
	if (!display || !surface)
		return false;

	if (const std::string missing = missingSupport(display); !missing.empty())
	{
		std::println(stderr, "clona: compositor color management lacks {}", missing);
		return false;
	}
	trackSurface(display, surface);

	// Step 3: Build a parametric image description of the output. PQ keeps its default luminances (SDR white at
	// 203 nits); its MaxCLL tells the compositor that the output stays within the display.
	const bool isPq = (output.signal == OutputSignal::Pq);
	const std::string label =
	    isPq ? std::format("BT.2100 PQ, MaxCLL {:.0f} nits", output.peakNits) : std::string("BT.2020 Gamma 2.2");
	auto * creator = wp_color_manager_v1_create_parametric_creator(m_impl->manager.get());
	wp_image_description_creator_params_v1_set_primaries_named(creator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
	wp_image_description_creator_params_v1_set_tf_named(creator, isPq ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ
	                                                                  : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
	if (isPq)
		wp_image_description_creator_params_v1_set_max_cll(creator, static_cast<uint32_t>(output.peakNits));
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
	wl_display_roundtrip_queue(display, m_impl->queue.get());

	// Step 5: Attach the validated image description with Relative Colorimetric intent. It applies from the next
	// commit, which presents the first frame encoded for it.
	if (state.ready && !state.failed)
	{
		m_impl->imgDesc = std::move(desc);
		wp_color_management_surface_v1_set_image_description(m_impl->cmSurface.get(), m_impl->imgDesc.get(),
		                                                     WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);
		m_impl->attached = true;
		std::println(stderr, "clona: attached wp_color_management_v1 ({}, Relative)", label);
		return true;
	}
	return false;
}

} // namespace clona::render
