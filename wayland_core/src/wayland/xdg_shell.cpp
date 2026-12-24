#include "../core/core_state.hpp"
#include "xdg-shell-server-protocol.h"

#ifdef __ANDROID__
#include <android/choreographer.h>
#include <android/looper.h>
#endif

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

namespace wc {

struct FrameCallbackNode {
    wl_resource* resource{nullptr};
    wl_list link{};
};

struct XdgShellManager::Impl {
    wl_display* display{nullptr};
    wl_global* compositor_global{nullptr};
    wl_global* wm_base_global{nullptr};
    const DmabufManager* dmabuf{nullptr};
    ExplicitSyncManager* sync_mgr{nullptr};
    WakeupEventFd* wakeup{nullptr};
    XdgShellCallbacks callbacks{};
    void* callback_ctx{nullptr};

    uint32_t width{1920};
    uint32_t height{1080};
    uint32_t next_serial{1};
    uint32_t last_acked_serial{0};
    bool initial_configure_sent{false};
    bool first_frame_sent{false};

    wl_resource* surface_res{nullptr};
    wl_resource* xdg_surface_res{nullptr};
    wl_resource* toplevel_res{nullptr};

    wl_resource* pending_buffer{nullptr};
    bool has_pending_buffer{false};
    wl_listener pending_buffer_destroy_listener{};
    bool pending_buffer_listener_active{false};
    int32_t damage_x{0};
    int32_t damage_y{0};
    int32_t damage_w{0};
    int32_t damage_h{0};
    bool full_damage{true};

    wl_list pending_callbacks{};
    wl_list active_callbacks{};
    wl_event_source* headless_frame_timer{nullptr};
    bool headless_timer_armed{false};

    void notify_surface_mapped(wl_resource* surface) noexcept {
        if (surface != nullptr && callbacks.on_surface_mapped != nullptr) {
            callbacks.on_surface_mapped(callback_ctx, surface);
        }
    }

#ifdef __ANDROID__
    std::mutex vsync_mtx{};
    std::condition_variable vsync_cv{};
    bool vsync_init_done{false};
    std::atomic<bool> vsync_stop{false};
    ALooper* vsync_looper{nullptr};
    AChoreographer* choreographer{nullptr};
    std::thread vsync_thread{};
    std::atomic<bool> vsync_post_requested{false};
    std::atomic<bool> vsync_fired{false};
    std::atomic<uint32_t> vsync_ts_msec{0};
    std::atomic<bool> vsync_armed{false};

    static void on_choreographer_vsync(int64_t frame_time_nanos, void* data) noexcept {
        auto* impl = static_cast<Impl*>(data);
        if (impl == nullptr) {
            return;
        }
        impl->vsync_armed.store(false, std::memory_order_release);
        const uint32_t ts = frame_time_nanos > 0
            ? static_cast<uint32_t>(static_cast<uint64_t>(frame_time_nanos) / 1000000ULL)
            : monotonic_msec();
        impl->vsync_ts_msec.store(ts, std::memory_order_relaxed);
        impl->vsync_fired.store(true, std::memory_order_release);
        if (impl->wakeup != nullptr) {
            impl->wakeup->notify();
        }
    }

    void start_vsync_thread() noexcept {
        if (vsync_thread.joinable()) {
            return;
        }
        vsync_stop.store(false, std::memory_order_release);
        vsync_init_done = false;
        vsync_thread = std::thread([this]() noexcept {
            ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
            if (looper != nullptr) {
                ALooper_acquire(looper);
            }
            AChoreographer* ch = (looper != nullptr) ? AChoreographer_getInstance() : nullptr;
            {
                std::lock_guard<std::mutex> lock(vsync_mtx);
                vsync_looper = looper;
                choreographer = ch;
                vsync_init_done = true;
            }
            vsync_cv.notify_all();

            if (looper == nullptr) {
                return;
            }
            for (;;) {
                if (vsync_stop.load(std::memory_order_acquire)) {
                    break;
                }
                if (vsync_post_requested.exchange(false, std::memory_order_acq_rel) &&
                    !vsync_armed.load(std::memory_order_acquire) && ch != nullptr) {
                    vsync_armed.store(true, std::memory_order_release);
                    AChoreographer_postFrameCallback64(ch, on_choreographer_vsync, this);
                }
                (void)ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
            }
        });

        std::unique_lock<std::mutex> lock(vsync_mtx);
        vsync_cv.wait(lock, [this]() noexcept { return vsync_init_done; });
    }

    void stop_vsync_thread() noexcept {
        ALooper* looper = nullptr;
        {
            std::lock_guard<std::mutex> lock(vsync_mtx);
            vsync_stop.store(true, std::memory_order_release);
            looper = vsync_looper;
            vsync_looper = nullptr;
            choreographer = nullptr;
        }
        if (looper != nullptr) {
            ALooper_wake(looper);
        }
        if (vsync_thread.joinable()) {
            vsync_thread.join();
        }
        if (looper != nullptr) {
            ALooper_release(looper);
        }
        vsync_armed.store(false, std::memory_order_relaxed);
        vsync_post_requested.store(false, std::memory_order_relaxed);
        vsync_fired.store(false, std::memory_order_relaxed);
    }

    void request_vsync(uint32_t fallback_time_msec) noexcept {
        if (wl_list_empty(&active_callbacks) != 0) {
            return;
        }
        ALooper* looper = nullptr;
        bool ready = false;
        {
            std::lock_guard<std::mutex> lock(vsync_mtx);
            looper = vsync_looper;
            ready = (looper != nullptr && choreographer != nullptr &&
                     !vsync_stop.load(std::memory_order_acquire));
        }
        if (!ready) {
            flush_active_callbacks(fallback_time_msec);
            return;
        }
        if (!vsync_post_requested.exchange(true, std::memory_order_acq_rel)) {
            ALooper_wake(looper);
        }
    }
#endif

    static constexpr int kHeadlessFrameIntervalMs = 50;

    static uint32_t monotonic_msec() noexcept {
        struct timespec ts{};
        if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
            return 0U;
        }
        return static_cast<uint32_t>(
            static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
            static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL);
    }

    void disarm_headless_timer() noexcept {
        if (headless_frame_timer != nullptr && headless_timer_armed) {
            (void)wl_event_source_timer_update(headless_frame_timer, 0);
            headless_timer_armed = false;
        }
    }

    void flush_active_callbacks(uint32_t time_msec) noexcept {
        const uint32_t ts = time_msec != 0U ? time_msec : monotonic_msec();
        FrameCallbackNode* node = nullptr;
        FrameCallbackNode* tmp = nullptr;
        wl_list_for_each_safe(node, tmp, &active_callbacks, link) {
            wl_list_remove(&node->link);
            wl_resource* res = node->resource;
            node->resource = nullptr;
            if (res != nullptr) {
                wl_resource_set_user_data(res, nullptr);
                wl_callback_send_done(res, ts);
                wl_resource_destroy(res);
            }
            delete node;
        }
    }

    static int on_headless_frame_timer(void* data) noexcept {
        auto* impl = static_cast<Impl*>(data);
        if (impl == nullptr) {
            return 0;
        }
        impl->headless_timer_armed = false;
        impl->flush_active_callbacks(monotonic_msec());
        return 0;
    }

    Impl() noexcept {
        wl_list_init(&pending_callbacks);
        wl_list_init(&active_callbacks);
    }

    void clear_callback_list(wl_list* list) noexcept {
        FrameCallbackNode* node = nullptr;
        FrameCallbackNode* tmp = nullptr;
        wl_list_for_each_safe(node, tmp, list, link) {
            wl_list_remove(&node->link);
            if (node->resource != nullptr) {
                wl_resource_set_user_data(node->resource, nullptr);
            }
            delete node;
        }
    }

    void send_configure() noexcept {
        if (xdg_surface_res == nullptr || toplevel_res == nullptr) {
            return;
        }
        wl_array states;
        wl_array_init(&states);
        auto* s1 = static_cast<uint32_t*>(wl_array_add(&states, sizeof(uint32_t)));
        auto* s2 = static_cast<uint32_t*>(wl_array_add(&states, sizeof(uint32_t)));
        if (s1 != nullptr && s2 != nullptr) {
            *s1 = XDG_TOPLEVEL_STATE_FULLSCREEN;
            *s2 = XDG_TOPLEVEL_STATE_ACTIVATED;
        }
        xdg_toplevel_send_configure(
            toplevel_res,
            static_cast<int32_t>(width),
            static_cast<int32_t>(height),
            &states);
        wl_array_release(&states);

        uint32_t serial = next_serial++;
        xdg_surface_send_configure(xdg_surface_res, serial);
        initial_configure_sent = true;
    }

    static void on_pending_buffer_destroy(wl_listener* listener, void* /*data*/) noexcept {
        Impl* impl = wl_container_of(listener, impl, pending_buffer_destroy_listener);
        if (impl != nullptr) {
            wl_list_remove(&impl->pending_buffer_destroy_listener.link);
            impl->pending_buffer_listener_active = false;
            impl->pending_buffer = nullptr;
            impl->has_pending_buffer = false;
        }
    }

    void detach_pending_buffer_listener() noexcept {
        if (pending_buffer_listener_active) {
            wl_list_remove(&pending_buffer_destroy_listener.link);
            pending_buffer_listener_active = false;
        }
    }

    static void on_surface_resource_destroy(wl_resource* resource) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl != nullptr && impl->surface_res == resource) {
            impl->detach_pending_buffer_listener();
            impl->surface_res = nullptr;
            impl->pending_buffer = nullptr;
            impl->has_pending_buffer = false;
        }
    }

    static void surface_attach(wl_client* /*client*/,
                               wl_resource* resource,
                               wl_resource* buffer,
                               int32_t /*x*/,
                               int32_t /*y*/) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl == nullptr) {
            return;
        }
        if (resource != impl->surface_res) {
            /* Ignore cursor/auxiliary surfaces so they never clobber the main toplevel. */
            if (buffer != nullptr) {
                wl_buffer_send_release(buffer);
            }
            return;
        }
        impl->detach_pending_buffer_listener();
        impl->pending_buffer = buffer;
        impl->has_pending_buffer = (buffer != nullptr);
        if (buffer != nullptr) {
            impl->pending_buffer_destroy_listener.notify = on_pending_buffer_destroy;
            wl_resource_add_destroy_listener(buffer, &impl->pending_buffer_destroy_listener);
            impl->pending_buffer_listener_active = true;
        }
    }

    static void surface_damage(wl_client* /*client*/,
                               wl_resource* resource,
                               int32_t x,
                               int32_t y,
                               int32_t width,
                               int32_t height) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl == nullptr || resource != impl->surface_res) {
            return;
        }
        impl->damage_x = x;
        impl->damage_y = y;
        impl->damage_w = width;
        impl->damage_h = height;
        impl->full_damage = false;
    }

    static void surface_frame(wl_client* client,
                              wl_resource* resource,
                              uint32_t callback) noexcept;

    static void surface_commit(wl_client* /*client*/, wl_resource* resource) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl == nullptr || resource != impl->surface_res) {
            return;
        }

        if (impl->xdg_surface_res != nullptr && !impl->initial_configure_sent &&
            (!impl->has_pending_buffer || impl->pending_buffer == nullptr)) {
            impl->has_pending_buffer = false;
            impl->send_configure();
            return;
        }

        wl_list_insert_list(impl->active_callbacks.prev, &impl->pending_callbacks);
        wl_list_init(&impl->pending_callbacks);

        if (!impl->has_pending_buffer || impl->pending_buffer == nullptr) {
            if (wl_list_empty(&impl->active_callbacks) == 0) {
                impl->disarm_headless_timer();
#ifdef __ANDROID__
                impl->request_vsync(0);
#else
                impl->flush_active_callbacks(0);
#endif
            }
            return;
        }

        wl_resource* buf_res = impl->pending_buffer;
        impl->detach_pending_buffer_listener();
        impl->pending_buffer = nullptr;
        impl->has_pending_buffer = false;

        DmabufDesc dmabuf_copy{};
        if (impl->dmabuf == nullptr || !impl->dmabuf->copy_buffer_desc(buf_res, dmabuf_copy)) {
            wl_shm_buffer* shm_buf = wl_shm_buffer_get(buf_res);
            if (shm_buf != nullptr) {
                uint32_t w = static_cast<uint32_t>(wl_shm_buffer_get_width(shm_buf));
                uint32_t h = static_cast<uint32_t>(wl_shm_buffer_get_height(shm_buf));
                uint32_t stride = static_cast<uint32_t>(wl_shm_buffer_get_stride(shm_buf));
                uint32_t fmt = wl_shm_buffer_get_format(shm_buf);
                wl_shm_buffer_begin_access(shm_buf);
                const auto* data = static_cast<const uint8_t*>(wl_shm_buffer_get_data(shm_buf));
                if (data != nullptr && impl->callbacks.on_shm_frame != nullptr) {
                    (void)impl->callbacks.on_shm_frame(
                        impl->callback_ctx, data, w, h, stride, fmt);
                }
                wl_shm_buffer_end_access(shm_buf);
                if (!impl->first_frame_sent) {
                    impl->first_frame_sent = true;
                    impl->notify_surface_mapped(resource);
                    if (impl->callbacks.on_first_frame != nullptr) {
                        impl->callbacks.on_first_frame(impl->callback_ctx, w, h);
                    }
                }
            }
            wl_buffer_send_release(buf_res);
            impl->disarm_headless_timer();
#ifdef __ANDROID__
            impl->request_vsync(0);
#else
            impl->flush_active_callbacks(0);
#endif
            return;
        }

        PendingCommit commit{};
        commit.buffer_uid = dmabuf_copy.uid;
        commit.buffer_res = buf_res;
        commit.has_dmabuf = true;
        commit.dmabuf = std::move(dmabuf_copy);
        commit.damage_x = impl->damage_x;
        commit.damage_y = impl->damage_y;
        commit.damage_w = impl->damage_w;
        commit.damage_h = impl->damage_h;
        commit.full_damage = impl->full_damage;
        impl->full_damage = true;

        if (impl->sync_mgr != nullptr) {
            commit.acquire_fence = impl->sync_mgr->take_pending_acquire_fence(resource);
            commit.release_res = impl->sync_mgr->take_pending_release_resource(resource);
        }

        if (!impl->first_frame_sent) {
            impl->first_frame_sent = true;
            commit.is_first_mapped_frame = true;
            impl->notify_surface_mapped(resource);
            if (impl->callbacks.on_first_frame != nullptr) {
                impl->callbacks.on_first_frame(
                    impl->callback_ctx, commit.dmabuf.width, commit.dmabuf.height);
            }
        }

        if (impl->callbacks.on_dmabuf_commit != nullptr) {
            impl->callbacks.on_dmabuf_commit(impl->callback_ctx, std::move(commit));
        } else if (impl->sync_mgr != nullptr) {
            impl->sync_mgr->complete_buffer_release(
                commit.buffer_res, commit.release_res, UniqueFd{});
        } else if (commit.buffer_res != nullptr) {
            wl_buffer_send_release(commit.buffer_res);
        }
    }

    static void compositor_create_surface(wl_client* client,
                                          wl_resource* resource,
                                          uint32_t id) noexcept;

    static void on_toplevel_destroy(wl_resource* resource) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl != nullptr && impl->toplevel_res == resource) {
            impl->toplevel_res = nullptr;
        }
    }

    static void on_xdg_surface_destroy(wl_resource* resource) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl != nullptr && impl->xdg_surface_res == resource) {
            impl->xdg_surface_res = nullptr;
        }
    }

    static void xdg_surface_get_toplevel(wl_client* client,
                                         wl_resource* resource,
                                         uint32_t id) noexcept;

    static void xdg_surface_ack_configure(wl_client* /*client*/,
                                          wl_resource* resource,
                                          uint32_t serial) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl != nullptr) {
            impl->last_acked_serial = serial;
        }
    }

    static void wm_base_get_xdg_surface(wl_client* client,
                                        wl_resource* resource,
                                        uint32_t id,
                                        wl_resource* surface) noexcept;

    static void surface_damage_buffer(wl_client* client, wl_resource* resource,
                                      int32_t x, int32_t y, int32_t w, int32_t h) noexcept {
        surface_damage(client, resource, x, y, w, h);
    }

    static void bind_compositor(wl_client* client, void* data,
                                uint32_t version, uint32_t id) noexcept {
        uint32_t bound = version < 4 ? version : 4;
        wl_resource* res = wl_resource_create(client, &wl_compositor_interface,
                                              static_cast<int>(bound), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kCompositorInterface, data, nullptr);
    }

    static void bind_wm_base(wl_client* client, void* data,
                             uint32_t version, uint32_t id) noexcept {
        uint32_t bound = version < 2 ? version : 2;
        wl_resource* res = wl_resource_create(client, &xdg_wm_base_interface,
                                              static_cast<int>(bound), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kWmBaseInterface, data, nullptr);
    }

    static const struct wl_surface_interface kSurfaceInterface;
    static const struct wl_compositor_interface kCompositorInterface;
    static const struct xdg_surface_interface kXdgSurfaceInterface;
    static const struct xdg_wm_base_interface kWmBaseInterface;
};

namespace {

void on_frame_callback_destroy(wl_resource* resource) noexcept {
    auto* node = static_cast<FrameCallbackNode*>(wl_resource_get_user_data(resource));
    if (node != nullptr) {
        wl_list_remove(&node->link);
        delete node;
    }
}

void region_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}
void region_add(wl_client* /*client*/, wl_resource* /*resource*/,
                int32_t /*x*/, int32_t /*y*/, int32_t /*w*/, int32_t /*h*/) noexcept {}
void region_subtract(wl_client* /*client*/, wl_resource* /*resource*/,
                     int32_t /*x*/, int32_t /*y*/, int32_t /*w*/, int32_t /*h*/) noexcept {}

const struct wl_region_interface kRegionInterface = {
    region_destroy,
    region_add,
    region_subtract,
};

void surface_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}
void surface_set_opaque_region(wl_client* /*client*/, wl_resource* /*resource*/,
                               wl_resource* /*region*/) noexcept {}
void surface_set_input_region(wl_client* /*client*/, wl_resource* /*resource*/,
                              wl_resource* /*region*/) noexcept {}
void surface_set_buffer_transform(wl_client* /*client*/, wl_resource* /*resource*/,
                                  int32_t /*transform*/) noexcept {}
void surface_set_buffer_scale(wl_client* /*client*/, wl_resource* /*resource*/,
                              int32_t /*scale*/) noexcept {}
void surface_offset(wl_client* /*client*/, wl_resource* /*resource*/,
                    int32_t /*x*/, int32_t /*y*/) noexcept {}

void compositor_create_region(wl_client* client,
                              wl_resource* resource,
                              uint32_t id) noexcept {
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* reg = wl_resource_create(client, &wl_region_interface,
                                          static_cast<int>(ver), id);
    if (reg == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(reg, &kRegionInterface, nullptr, nullptr);
}

void toplevel_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}
void toplevel_noop_res(wl_client* /*client*/, wl_resource* /*resource*/,
                       wl_resource* /*other*/) noexcept {}
void toplevel_noop_str(wl_client* /*client*/, wl_resource* /*resource*/,
                       const char* /*str*/) noexcept {}
void toplevel_show_window_menu(wl_client* /*client*/, wl_resource* /*resource*/,
                               wl_resource* /*seat*/, uint32_t /*serial*/,
                               int32_t /*x*/, int32_t /*y*/) noexcept {}
void toplevel_move(wl_client* /*client*/, wl_resource* /*resource*/,
                   wl_resource* /*seat*/, uint32_t /*serial*/) noexcept {}
void toplevel_resize(wl_client* /*client*/, wl_resource* /*resource*/,
                     wl_resource* /*seat*/, uint32_t /*serial*/,
                     uint32_t /*edges*/) noexcept {}
void toplevel_set_size(wl_client* /*client*/, wl_resource* /*resource*/,
                       int32_t /*w*/, int32_t /*h*/) noexcept {}
void toplevel_noop(wl_client* /*client*/, wl_resource* /*resource*/) noexcept {}

const struct xdg_toplevel_interface kToplevelInterface = {
    toplevel_destroy,
    toplevel_noop_res,
    toplevel_noop_str,
    toplevel_noop_str,
    toplevel_show_window_menu,
    toplevel_move,
    toplevel_resize,
    toplevel_set_size,
    toplevel_set_size,
    toplevel_noop,
    toplevel_noop,
    toplevel_noop_res,
    toplevel_noop,
    toplevel_noop,
};

void xdg_surface_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}
void xdg_surface_get_popup(wl_client* client, wl_resource* /*resource*/,
                           uint32_t /*id*/, wl_resource* /*parent*/,
                           wl_resource* /*positioner*/) noexcept {
    wl_client_post_no_memory(client);
}
void xdg_surface_set_window_geometry(wl_client* /*client*/, wl_resource* /*resource*/,
                                     int32_t /*x*/, int32_t /*y*/,
                                     int32_t /*w*/, int32_t /*h*/) noexcept {}

void wm_base_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}
void wm_base_create_positioner(wl_client* client, wl_resource* /*resource*/,
                               uint32_t /*id*/) noexcept {
    wl_client_post_no_memory(client);
}
void wm_base_pong(wl_client* /*client*/, wl_resource* /*resource*/,
                  uint32_t /*serial*/) noexcept {}

}  // namespace

const struct wl_surface_interface XdgShellManager::Impl::kSurfaceInterface = {
    surface_destroy,
    Impl::surface_attach,
    Impl::surface_damage,
    Impl::surface_frame,
    surface_set_opaque_region,
    surface_set_input_region,
    Impl::surface_commit,
    surface_set_buffer_transform,
    surface_set_buffer_scale,
    Impl::surface_damage_buffer,
    surface_offset,
};

const struct wl_compositor_interface XdgShellManager::Impl::kCompositorInterface = {
    Impl::compositor_create_surface,
    compositor_create_region,
};

const struct xdg_surface_interface XdgShellManager::Impl::kXdgSurfaceInterface = {
    xdg_surface_destroy,
    Impl::xdg_surface_get_toplevel,
    xdg_surface_get_popup,
    xdg_surface_set_window_geometry,
    Impl::xdg_surface_ack_configure,
};

const struct xdg_wm_base_interface XdgShellManager::Impl::kWmBaseInterface = {
    wm_base_destroy,
    wm_base_create_positioner,
    Impl::wm_base_get_xdg_surface,
    wm_base_pong,
};

void XdgShellManager::Impl::surface_frame(wl_client* client,
                                          wl_resource* resource,
                                          uint32_t callback) noexcept {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
    if (impl == nullptr) {
        return;
    }
    wl_resource* cb_res = wl_resource_create(client, &wl_callback_interface, 1, callback);
    if (cb_res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    auto* node = new (std::nothrow) FrameCallbackNode();
    if (node == nullptr) {
        wl_resource_destroy(cb_res);
        wl_client_post_no_memory(client);
        return;
    }
    node->resource = cb_res;
    wl_list_insert(impl->pending_callbacks.prev, &node->link);
    wl_resource_set_implementation(cb_res, nullptr, node, on_frame_callback_destroy);
}

void XdgShellManager::Impl::compositor_create_surface(wl_client* client,
                                                      wl_resource* resource,
                                                      uint32_t id) noexcept {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
    if (impl == nullptr) {
        return;
    }
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* surf = wl_resource_create(client, &wl_surface_interface,
                                           static_cast<int>(ver), id);
    if (surf == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surf, &kSurfaceInterface, impl,
                                   Impl::on_surface_resource_destroy);
}

void XdgShellManager::Impl::xdg_surface_get_toplevel(wl_client* client,
                                                     wl_resource* resource,
                                                     uint32_t id) noexcept {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
    if (impl == nullptr) {
        return;
    }
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* top = wl_resource_create(client, &xdg_toplevel_interface,
                                          static_cast<int>(ver), id);
    if (top == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(top, &kToplevelInterface, impl,
                                   Impl::on_toplevel_destroy);
    impl->toplevel_res = top;
    impl->notify_surface_mapped(impl->surface_res);
}

void XdgShellManager::Impl::wm_base_get_xdg_surface(wl_client* client,
                                                    wl_resource* resource,
                                                    uint32_t id,
                                                    wl_resource* surface) noexcept {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
    if (impl == nullptr) {
        return;
    }
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* xdg_surf = wl_resource_create(client, &xdg_surface_interface,
                                               static_cast<int>(ver), id);
    if (xdg_surf == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(xdg_surf, &kXdgSurfaceInterface, impl,
                                   Impl::on_xdg_surface_destroy);
    impl->surface_res = surface;
    impl->xdg_surface_res = xdg_surf;
    impl->initial_configure_sent = false;
    impl->first_frame_sent = false;
}

XdgShellManager::~XdgShellManager() noexcept {
    if (impl_ != nullptr) {
#ifdef __ANDROID__
        impl_->stop_vsync_thread();
#endif
        if (impl_->headless_frame_timer != nullptr) {
            wl_event_source_remove(impl_->headless_frame_timer);
            impl_->headless_frame_timer = nullptr;
            impl_->headless_timer_armed = false;
        }
        impl_->clear_callback_list(&impl_->pending_callbacks);
        impl_->clear_callback_list(&impl_->active_callbacks);
        if (impl_->wm_base_global != nullptr) {
            wl_global_destroy(impl_->wm_base_global);
        }
        if (impl_->compositor_global != nullptr) {
            wl_global_destroy(impl_->compositor_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool XdgShellManager::init(wl_display* display,
                           const DmabufManager* dmabuf,
                           ExplicitSyncManager* sync_mgr,
                           WakeupEventFd* wakeup,
                           XdgShellCallbacks callbacks,
                           void* ctx,
                           uint32_t width,
                           uint32_t height) noexcept {
    if (display == nullptr || dmabuf == nullptr || sync_mgr == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->dmabuf = dmabuf;
    impl->sync_mgr = sync_mgr;
    impl->wakeup = wakeup;
    impl->callbacks = callbacks;
    impl->callback_ctx = ctx;
    impl->width = width;
    impl->height = height;

    impl->compositor_global = wl_global_create(
        display, &wl_compositor_interface, 4, impl, Impl::bind_compositor);
    impl->wm_base_global = wl_global_create(
        display, &xdg_wm_base_interface, 2, impl, Impl::bind_wm_base);
    if (impl->compositor_global == nullptr || impl->wm_base_global == nullptr) {
        if (impl->wm_base_global != nullptr) {
            wl_global_destroy(impl->wm_base_global);
        }
        if (impl->compositor_global != nullptr) {
            wl_global_destroy(impl->compositor_global);
        }
        delete impl;
        return false;
    }
    impl_ = impl;
#ifdef __ANDROID__
    impl_->start_vsync_thread();
#endif
    return true;
}

void XdgShellManager::request_resize(uint32_t width, uint32_t height) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->width = width;
    impl_->height = height;
    impl_->send_configure();
}

void XdgShellManager::notify_frame_presented(uint32_t time_msec) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    const bool headless =
        (impl_->callbacks.has_output_window != nullptr &&
         !impl_->callbacks.has_output_window(impl_->callback_ctx));
    if (headless) {
        if (wl_list_empty(&impl_->active_callbacks) != 0) {
            return;
        }
        if (impl_->headless_timer_armed) {
            return;
        }
        if (impl_->headless_frame_timer == nullptr && impl_->display != nullptr) {
            wl_event_loop* loop = wl_display_get_event_loop(impl_->display);
            if (loop != nullptr) {
                impl_->headless_frame_timer = wl_event_loop_add_timer(
                    loop, Impl::on_headless_frame_timer, impl_);
            }
        }
        if (impl_->headless_frame_timer != nullptr &&
            wl_event_source_timer_update(
                impl_->headless_frame_timer, Impl::kHeadlessFrameIntervalMs) == 0) {
            impl_->headless_timer_armed = true;
            return;
        }
    }
    impl_->disarm_headless_timer();
#ifdef __ANDROID__
    impl_->request_vsync(time_msec);
#else
    impl_->flush_active_callbacks(time_msec);
#endif
}

void XdgShellManager::on_vsync_wakeup() noexcept {
#ifdef __ANDROID__
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->vsync_fired.exchange(false, std::memory_order_acq_rel)) {
        impl_->flush_active_callbacks(impl_->vsync_ts_msec.load(std::memory_order_relaxed));
    }
#endif
}

void XdgShellManager::on_window_attached() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->disarm_headless_timer();
    impl_->flush_active_callbacks(Impl::monotonic_msec());
}

void XdgShellManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->disarm_headless_timer();
    impl_->detach_pending_buffer_listener();
    impl_->clear_callback_list(&impl_->pending_callbacks);
    impl_->clear_callback_list(&impl_->active_callbacks);
    impl_->surface_res = nullptr;
    impl_->xdg_surface_res = nullptr;
    impl_->toplevel_res = nullptr;
    impl_->pending_buffer = nullptr;
    impl_->has_pending_buffer = false;
    impl_->initial_configure_sent = false;
    impl_->first_frame_sent = false;
}

}  // namespace wc
