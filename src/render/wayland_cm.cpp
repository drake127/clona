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
template <auto DestroyFn> struct wayland_deleter
{
	template <typename T> void operator()(T * ptr) const noexcept
	{
		if (ptr)
			DestroyFn(ptr);
	}
};

template <typename T, auto DestroyFn> using unique_wayland_ptr = std::unique_ptr<T, wayland_deleter<DestroyFn>>;

// Sets bit @p value of @p mask for the wp_color_manager_v1 supported_* events (all enum values are below 32).
void add_supported(uint32_t & mask, uint32_t value) noexcept
{
	if (value < 32)
		mask |= 1u << value;
}

bool is_supported(uint32_t mask, uint32_t value) noexcept
{
	return value < 32 && ((mask >> value) & 1u) != 0;
}

} // namespace

struct wayland_color_manager::impl
{
	// Private event queue for the handshake, so that roundtrips dispatch only our objects and never Qt's events
	// (which Qt delivers synchronously, e.g. expose, and would re-enter the renderer). Declared first: it must
	// outlive every proxy assigned to it.
	unique_wayland_ptr<wl_event_queue, wl_event_queue_destroy> queue;
	unique_wayland_ptr<wp_color_manager_v1, wp_color_manager_v1_destroy> manager;
	unique_wayland_ptr<wp_color_management_surface_v1, wp_color_management_surface_v1_destroy> cm_surface;
	unique_wayland_ptr<wp_color_management_surface_feedback_v1, wp_color_management_surface_feedback_v1_destroy>
	    cm_feedback;
	unique_wayland_ptr<wp_image_description_v1, wp_image_description_v1_destroy> img_desc;

	// Persistent async query state for preferred_changed events (no wl_display_roundtrip in callbacks).
	unique_wayland_ptr<wp_image_description_v1, wp_image_description_v1_destroy> pending_pref;
	unique_wayland_ptr<wp_image_description_info_v1, wp_image_description_info_v1_destroy> pending_info;
	display_luminance pending_lum{};
	bool pending_got_lum = false;
	bool pending_got_target_lum = false;
	bool notify_on_done = false;

	// Capabilities advertised by wp_color_manager_v1 right after binding (bit masks of the protocol enums).
	uint32_t supported_features = 0;
	uint32_t supported_intents = 0;
	uint32_t supported_tfs = 0;
	uint32_t supported_primaries = 0;

	display_luminance display_lum{};
	display_color_backend::event_callback on_event;
	bool attached = false;

	/// Starts an asynchronous query of the compositor's preferred output luminance (SDR vs HDR headroom).
	void start_preferred_luminance_query(bool notify)
	{
		if (!cm_feedback)
			return;

		// Cancel any previous in-flight query cleanly before issuing a new one.
		pending_info.reset();
		pending_pref.reset();
		pending_lum = {};
		pending_got_lum = false;
		pending_got_target_lum = false;
		notify_on_done = notify;

		pending_pref.reset(wp_color_management_surface_feedback_v1_get_preferred_parametric(cm_feedback.get()));
		if (!pending_pref)
			return;

		// Note: get_information is valid immediately on preferred descriptions returned by feedback.
		pending_info.reset(wp_image_description_v1_get_information(pending_pref.get()));
		if (!pending_info)
		{
			pending_pref.reset();
			return;
		}

		static constexpr wp_image_description_info_v1_listener info_listener{
		    .done =
		        [](void * d, wp_image_description_info_v1 *)
		    {
			    auto * self = static_cast<impl *>(d);
			    const display_luminance next_lum = self->pending_got_lum ? self->pending_lum : display_luminance{};
			    const bool changed = std::abs(next_lum.min_nits - self->display_lum.min_nits) > 1e-4f ||
				                     std::abs(next_lum.max_nits - self->display_lum.max_nits) > 0.5f ||
				                     std::abs(next_lum.reference_nits - self->display_lum.reference_nits) > 0.5f;
			    const bool should_notify = self->notify_on_done && changed;
			    self->display_lum = next_lum;
			    self->pending_info.reset();
			    self->pending_pref.reset();

			    std::println(
			        stderr, "clona: compositor display luminance ref={:.0f} max={:.0f} nits (headroom {:.2f}x)",
			        self->display_lum.reference_nits, self->display_lum.max_nits, self->display_lum.headroom_ratio());

			    if (should_notify && self->on_event)
			    {
				    self->on_event(display_color_event{self->display_lum});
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
		        [](void * d, wp_image_description_info_v1 *, uint32_t min_lum, uint32_t max_lum, uint32_t ref_lum)
		    {
			    auto * self = static_cast<impl *>(d);
			    if (ref_lum > 0)
				    self->pending_lum.reference_nits = static_cast<float>(ref_lum);
			    if (!self->pending_got_target_lum)
			    {
				    self->pending_lum.min_nits = static_cast<float>(min_lum) * 0.0001f;
				    if (max_lum > 0)
					    self->pending_lum.max_nits = static_cast<float>(max_lum);
			    }
			    self->pending_got_lum = true;
		    },
		    .target_primaries = [](void *, wp_image_description_info_v1 *, int32_t, int32_t, int32_t, int32_t, int32_t,
			                       int32_t, int32_t, int32_t) {},
		    .target_luminance =
		        [](void * d, wp_image_description_info_v1 *, uint32_t min_lum, uint32_t max_lum)
		    {
			    auto * self = static_cast<impl *>(d);
			    if (max_lum > 0)
			    {
				    self->pending_lum.min_nits = static_cast<float>(min_lum) * 0.0001f;
				    self->pending_lum.max_nits = static_cast<float>(max_lum);
				    self->pending_got_target_lum = true;
				    self->pending_got_lum = true;
			    }
		    },
		    .target_max_cll = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		    .target_max_fall = [](void *, wp_image_description_info_v1 *, uint32_t) {},
		};
		wp_image_description_info_v1_add_listener(pending_info.get(), &info_listener, this);
	}

	/// Subscribes to live compositor preferred_changed events (HDR toggle, SDR brightness, monitor switch).
	void attach_surface_feedback(wl_display * display, wl_surface * surface)
	{
		if (!manager || !display || !surface || cm_feedback)
			return;
		cm_feedback.reset(wp_color_manager_v1_get_surface_feedback(manager.get(), surface));
		if (!cm_feedback)
			return;

		static constexpr wp_color_management_surface_feedback_v1_listener feedback_listener{
		    .preferred_changed = [](void * d, wp_color_management_surface_feedback_v1 *, uint32_t)
		    { static_cast<impl *>(d)->start_preferred_luminance_query(/*notify=*/true); },
		    .preferred_changed2 = [](void * d, wp_color_management_surface_feedback_v1 *, uint32_t, uint32_t)
		    { static_cast<impl *>(d)->start_preferred_luminance_query(/*notify=*/true); },
		};
		wp_color_management_surface_feedback_v1_add_listener(cm_feedback.get(), &feedback_listener, this);

		// Fetch initial display luminance synchronously before the first frame is presented.
		start_preferred_luminance_query(/*notify=*/false);
		wl_display_roundtrip_queue(display, queue.get());

		// Later preferred_changed events go to the default queue, where Qt dispatches them on the GUI thread
		// (queries started from them inherit it). Events already queued stay on our queue, so dispatch them.
		wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(cm_feedback.get()), nullptr);
		if (pending_pref)
			wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(pending_pref.get()), nullptr);
		if (pending_info)
			wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(pending_info.get()), nullptr);
		wl_display_dispatch_queue_pending(display, queue.get());
	}

	/// Step 1: Enumerate Wayland globals via wl_registry and bind wp_color_manager_v1.
	void bind(wl_display * display)
	{
		if (!display || manager)
			return;

		static constexpr wp_color_manager_v1_listener manager_listener{
		    .supported_intent = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { add_supported(static_cast<impl *>(d)->supported_intents, v); },
		    .supported_feature = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { add_supported(static_cast<impl *>(d)->supported_features, v); },
		    .supported_tf_named = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { add_supported(static_cast<impl *>(d)->supported_tfs, v); },
		    .supported_primaries_named = [](void * d, wp_color_manager_v1 *, uint32_t v)
		    { add_supported(static_cast<impl *>(d)->supported_primaries, v); },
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
		unique_wayland_ptr<wl_registry, wl_registry_destroy> registry{wl_display_get_registry(wrapped)};
		wl_proxy_wrapper_destroy(wrapped);
		if (!registry)
			return;

		static constexpr wl_registry_listener reg_listener{
		    .global =
		        [](void * data, wl_registry * reg, uint32_t name, const char * iface, uint32_t ver)
		    {
			    auto * self = static_cast<impl *>(data);
			    if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0)
			    {
				    self->manager.reset(static_cast<wp_color_manager_v1 *>(
				        wl_registry_bind(reg, name, &wp_color_manager_v1_interface, std::min(ver, 1u))));
				    wp_color_manager_v1_add_listener(self->manager.get(), &manager_listener, self);
			    }
		    },
		    .global_remove = [](void *, wl_registry *, uint32_t) {},
		};
		wl_registry_add_listener(registry.get(), &reg_listener, this);
		wl_display_roundtrip_queue(display, queue.get());
		// The bound manager stays valid without the registry, whose later events nobody would dispatch.
		registry.reset();
		// The supported_* events (and done) are sent in response to the bind, so they need one more roundtrip.
		if (manager)
			wl_display_roundtrip_queue(display, queue.get());
	}
};

wayland_color_manager::wayland_color_manager() : impl_(std::make_unique<impl>()) {}
wayland_color_manager::~wayland_color_manager() = default;
wayland_color_manager::wayland_color_manager(wayland_color_manager &&) noexcept = default;
wayland_color_manager & wayland_color_manager::operator=(wayland_color_manager &&) noexcept = default;

bool wayland_color_manager::is_attached() const noexcept
{
	return impl_->attached;
}
display_luminance wayland_color_manager::luminance() const noexcept
{
	return impl_->display_lum;
}

void wayland_color_manager::reset() noexcept
{
	if (!impl_)
		return;
	// The old state is destroyed in reverse member order, so the event queue goes last, after its proxies.
	const impl old = std::exchange(*impl_, impl{});
}

void wayland_color_manager::set_event_callback(event_callback cb)
{
	impl_->on_event = std::move(cb);
}

std::string wayland_color_manager::missing_support(wl_display * display)
{
	impl_->bind(display);
	if (!impl_->manager)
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
	require(is_supported(impl_->supported_features, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC), "parametric");
	require(is_supported(impl_->supported_primaries, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020), "primaries bt2020");
	require(is_supported(impl_->supported_tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22),
	        "transfer function gamma22");
	require(is_supported(impl_->supported_tfs, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ),
	        "transfer function st2084_pq");
	require(is_supported(impl_->supported_intents, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE),
	        "render intent relative");
	return missing;
}

void wayland_color_manager::track_surface(wl_display * display, wl_surface * surface)
{
	if (!display || !surface || impl_->cm_surface || !missing_support(display).empty())
		return;

	// Step 2: Wrap the Qt-owned wl_surface once and subscribe to live compositor luminance feedback.
	impl_->cm_surface.reset(wp_color_manager_v1_get_surface(impl_->manager.get(), surface));
	impl_->attach_surface_feedback(display, surface);
}

bool wayland_color_manager::attach(wl_display * display, wl_surface * surface, const output_description & output)
{
	if (!display || !surface)
		return false;

	if (const std::string missing = missing_support(display); !missing.empty())
	{
		std::println(stderr, "clona: compositor color management lacks {}", missing);
		return false;
	}
	track_surface(display, surface);

	// Step 3: Build a parametric image description of the output. PQ keeps its default luminances (SDR white at
	// 203 nits); its MaxCLL tells the compositor that the output stays within the display.
	const bool is_pq = (output.signal == output_signal::pq);
	const std::string label =
	    is_pq ? std::format("BT.2100 PQ, MaxCLL {:.0f} nits", output.peak_nits) : std::string("BT.2020 Gamma 2.2");
	auto * creator = wp_color_manager_v1_create_parametric_creator(impl_->manager.get());
	wp_image_description_creator_params_v1_set_primaries_named(creator, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
	wp_image_description_creator_params_v1_set_tf_named(creator, is_pq ? WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ
	                                                                   : WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
	if (is_pq)
		wp_image_description_creator_params_v1_set_max_cll(creator, static_cast<uint32_t>(output.peak_nits));
	unique_wayland_ptr<wp_image_description_v1, wp_image_description_v1_destroy> desc{
	    wp_image_description_creator_params_v1_create(creator)};

	// Step 4: Wait for the compositor to validate the image description asynchronously.
	struct wait_state
	{
		bool ready = false;
		bool failed = false;
	} state;

	static constexpr wp_image_description_v1_listener desc_listener{
	    .failed =
	        [](void * data, wp_image_description_v1 *, uint32_t cause, const char * msg)
	    {
		    std::println(stderr, "clona: image description failed ({}): {}", cause, msg ? msg : "unknown");
		    static_cast<wait_state *>(data)->failed = true;
	    },
	    .ready = [](void * data, wp_image_description_v1 *, uint32_t)
	    { static_cast<wait_state *>(data)->ready = true; },
	    .ready2 = nullptr,
	};
	wp_image_description_v1_add_listener(desc.get(), &desc_listener, &state);
	wl_display_roundtrip_queue(display, impl_->queue.get());

	// Step 5: Attach the validated image description with Relative Colorimetric intent. It applies from the next
	// commit, which presents the first frame encoded for it.
	if (state.ready && !state.failed)
	{
		impl_->img_desc = std::move(desc);
		wp_color_management_surface_v1_set_image_description(impl_->cm_surface.get(), impl_->img_desc.get(),
		                                                     WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);
		impl_->attached = true;
		std::println(stderr, "clona: attached wp_color_management_v1 ({}, Relative)", label);
		return true;
	}
	return false;
}

} // namespace clona::render
