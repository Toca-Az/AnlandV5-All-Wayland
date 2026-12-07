#include "../core/core_state.hpp"
#include "linux-explicit-synchronization-unstable-v1-server-protocol.h"

#include <algorithm>
#include <new>
#include <poll.h>
#include <utility>
#include <vector>

namespace wc {

struct ExplicitSyncManager::Impl {
    struct ReleaseWatch {
        Impl* impl{nullptr};
        wl_resource* buffer_res{nullptr};
        wl_listener buffer_destroy_listener{};
        bool listener_active{false};
        UniqueFd release_fd{};
        wl_event_source* source{nullptr};

        void detach_listener() noexcept {
            if (listener_active) {
                wl_list_remove(&buffer_destroy_listener.link);
                listener_active = false;
            }
        }
    };
    wl_display* display{nullptr};
    wl_event_loop* loop{nullptr};
    wc_core* core{nullptr};
    wl_global* sync_global{nullptr};

    wl_resource* pending_surface{nullptr};
    UniqueFd pending_acquire_fence{};
    wl_resource* pending_release_res{nullptr};

    bool has_pending_commit{false};
    PendingCommit pending_commit{};
    wl_event_source* acquire_source{nullptr};

    std::vector<ReleaseWatch*> release_watches{};

    void release_old_pending() noexcept {
        if (acquire_source != nullptr) {
            wl_event_source_remove(acquire_source);
            acquire_source = nullptr;
        }
        if (!has_pending_commit) {
            return;
        }
        if (pending_commit.release_res != nullptr) {
            zwp_linux_buffer_release_v1_send_immediate_release(
                pending_commit.release_res);
            wl_resource_destroy(pending_commit.release_res);
            pending_commit.release_res = nullptr;
        } else if (pending_commit.buffer_res != nullptr) {
            wl_buffer_send_release(pending_commit.buffer_res);
        }
        pending_commit = PendingCommit{};
        has_pending_commit = false;
    }

    void render_pending_commit() noexcept {
        if (acquire_source != nullptr) {
            wl_event_source_remove(acquire_source);
            acquire_source = nullptr;
        }
        if (!has_pending_commit) {
            return;
        }
        PendingCommit commit = std::move(pending_commit);
        has_pending_commit = false;

        UniqueFd out_release_fence{};
        if (core != nullptr && commit.dmabuf != nullptr) {
            (void)core->renderer.render_frame(
                *commit.dmabuf,
                commit.damage_x,
                commit.damage_y,
                commit.damage_w,
                commit.damage_h,
                commit.full_damage,
                out_release_fence);
        }

        if (commit.release_res != nullptr) {
            if (out_release_fence.valid()) {
                zwp_linux_buffer_release_v1_send_fenced_release(
                    commit.release_res, out_release_fence.get());
            } else {
                zwp_linux_buffer_release_v1_send_immediate_release(
                    commit.release_res);
            }
            wl_resource_destroy(commit.release_res);
        } else if (commit.buffer_res != nullptr) {
            if (out_release_fence.valid()) {
                add_release_watch(commit.buffer_res, std::move(out_release_fence));
            } else {
                wl_buffer_send_release(commit.buffer_res);
            }
        }

        if (core != nullptr) {
            core->xdg_mgr.notify_frame_presented(0);
        }
    }

    void add_release_watch(wl_resource* buffer_res, UniqueFd release_fd) noexcept;

    static int on_acquire_fence_ready(int /*fd*/, uint32_t /*mask*/, void* data) noexcept {
        auto* impl = static_cast<Impl*>(data);
        if (impl != nullptr) {
            impl->render_pending_commit();
        }
        return 0;
    }

    static void on_watched_buffer_destroy(wl_listener* listener, void* /*data*/) noexcept {
        ReleaseWatch* watch = wl_container_of(listener, watch, buffer_destroy_listener);
        if (watch != nullptr) {
            wl_list_remove(&watch->buffer_destroy_listener.link);
            watch->listener_active = false;
            watch->buffer_res = nullptr;
        }
    }

    static int on_release_fence_ready(int /*fd*/, uint32_t /*mask*/, void* data) noexcept {
        auto* watch = static_cast<ReleaseWatch*>(data);
        if (watch == nullptr) {
            return 0;
        }
        Impl* impl = watch->impl;
        if (watch->source != nullptr) {
            wl_event_source_remove(watch->source);
            watch->source = nullptr;
        }
        watch->detach_listener();
        if (watch->buffer_res != nullptr) {
            wl_buffer_send_release(watch->buffer_res);
        }
        if (impl != nullptr) {
            auto it = std::find(impl->release_watches.begin(),
                                impl->release_watches.end(), watch);
            if (it != impl->release_watches.end()) {
                impl->release_watches.erase(it);
            }
        }
        delete watch;
        return 0;
    }

    static void surface_sync_set_acquire_fence(wl_client* /*client*/,
                                               wl_resource* resource,
                                               int32_t fd) noexcept {
        UniqueFd owned_fd(fd);
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (impl != nullptr) {
            impl->pending_acquire_fence = std::move(owned_fd);
        }
    }

    static void surface_sync_get_release(wl_client* client,
                                         wl_resource* resource,
                                         uint32_t id) noexcept {
        auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
        uint32_t ver = wl_resource_get_version(resource);
        wl_resource* rel = wl_resource_create(
            client, &zwp_linux_buffer_release_v1_interface, static_cast<int>(ver), id);
        if (rel == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(rel, nullptr, nullptr, nullptr);
        if (impl != nullptr) {
            impl->pending_release_res = rel;
        }
    }

    static void explicit_sync_get_synchronization(wl_client* client,
                                                  wl_resource* resource,
                                                  uint32_t id,
                                                  wl_resource* surface) noexcept;

    static void bind_explicit_sync(wl_client* client,
                                   void* data,
                                   uint32_t version,
                                   uint32_t id) noexcept {
        uint32_t bound = version < 2 ? version : 2;
        wl_resource* res = wl_resource_create(
            client, &zwp_linux_explicit_synchronization_v1_interface,
            static_cast<int>(bound), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kExplicitSyncInterface, data, nullptr);
    }

    static const struct zwp_linux_surface_synchronization_v1_interface kSurfaceSyncInterface;
    static const struct zwp_linux_explicit_synchronization_v1_interface kExplicitSyncInterface;
};

namespace {

void surface_sync_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}

void explicit_sync_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}

}  // namespace

const struct zwp_linux_surface_synchronization_v1_interface
    ExplicitSyncManager::Impl::kSurfaceSyncInterface = {
        surface_sync_destroy,
        Impl::surface_sync_set_acquire_fence,
        Impl::surface_sync_get_release,
};

const struct zwp_linux_explicit_synchronization_v1_interface
    ExplicitSyncManager::Impl::kExplicitSyncInterface = {
        explicit_sync_destroy,
        Impl::explicit_sync_get_synchronization,
};

void ExplicitSyncManager::Impl::explicit_sync_get_synchronization(
    wl_client* client,
    wl_resource* resource,
    uint32_t id,
    wl_resource* surface) noexcept {
    auto* impl = static_cast<Impl*>(wl_resource_get_user_data(resource));
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* sync_res = wl_resource_create(
        client, &zwp_linux_surface_synchronization_v1_interface,
        static_cast<int>(ver), id);
    if (sync_res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    if (impl != nullptr) {
        impl->pending_surface = surface;
    }
    wl_resource_set_implementation(sync_res, &kSurfaceSyncInterface, impl, nullptr);
}

void ExplicitSyncManager::Impl::add_release_watch(
    wl_resource* buffer_res, UniqueFd release_fd) noexcept {
    if (loop == nullptr || buffer_res == nullptr || !release_fd.valid()) {
        if (buffer_res != nullptr) {
            wl_buffer_send_release(buffer_res);
        }
        return;
    }
    auto* watch = new (std::nothrow) ReleaseWatch();
    if (watch == nullptr) {
        wl_buffer_send_release(buffer_res);
        return;
    }
    watch->impl = this;
    watch->buffer_res = buffer_res;
    watch->release_fd = std::move(release_fd);
    watch->source = wl_event_loop_add_fd(
        loop, watch->release_fd.get(), WL_EVENT_READABLE,
        Impl::on_release_fence_ready, watch);
    if (watch->source == nullptr) {
        delete watch;
        wl_buffer_send_release(buffer_res);
        return;
    }
    watch->buffer_destroy_listener.notify = Impl::on_watched_buffer_destroy;
    wl_resource_add_destroy_listener(buffer_res, &watch->buffer_destroy_listener);
    watch->listener_active = true;
    release_watches.push_back(watch);
}

ExplicitSyncManager::~ExplicitSyncManager() noexcept {
    if (impl_ != nullptr) {
        on_client_disconnected();
        if (impl_->sync_global != nullptr) {
            wl_global_destroy(impl_->sync_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool ExplicitSyncManager::init(wl_display* display,
                               wl_event_loop* loop,
                               wc_core* core) noexcept {
    if (display == nullptr || loop == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->loop = loop;
    impl->core = core;
    impl->sync_global = wl_global_create(
        display, &zwp_linux_explicit_synchronization_v1_interface,
        2, impl, Impl::bind_explicit_sync);
    if (impl->sync_global == nullptr) {
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

void ExplicitSyncManager::set_pending_acquire_fence(
    wl_resource* surface_res, UniqueFd fence) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->pending_surface = surface_res;
    impl_->pending_acquire_fence = std::move(fence);
}

UniqueFd ExplicitSyncManager::take_pending_acquire_fence(
    wl_resource* /*surface_res*/) noexcept {
    if (impl_ == nullptr) {
        return UniqueFd{};
    }
    return std::move(impl_->pending_acquire_fence);
}

void ExplicitSyncManager::set_pending_release_resource(
    wl_resource* surface_res, wl_resource* release_res) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->pending_surface = surface_res;
    impl_->pending_release_res = release_res;
}

wl_resource* ExplicitSyncManager::take_pending_release_resource(
    wl_resource* /*surface_res*/) noexcept {
    if (impl_ == nullptr) {
        return nullptr;
    }
    wl_resource* res = impl_->pending_release_res;
    impl_->pending_release_res = nullptr;
    return res;
}

void ExplicitSyncManager::submit_frame(PendingCommit&& commit) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (impl_->core != nullptr && commit.dmabuf != nullptr) {
        if (impl_->core->renderer.try_direct_scanout(commit)) {
            impl_->release_old_pending();
            impl_->core->xdg_mgr.notify_frame_presented(0);
            return;
        }
    }
    impl_->release_old_pending();
    impl_->pending_commit = std::move(commit);
    impl_->has_pending_commit = true;

    if (!impl_->pending_commit.acquire_fence.valid()) {
        impl_->render_pending_commit();
        return;
    }

    struct pollfd pfd{};
    pfd.fd = impl_->pending_commit.acquire_fence.get();
    pfd.events = POLLIN;
    if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0) {
        impl_->render_pending_commit();
        return;
    }

    impl_->acquire_source = wl_event_loop_add_fd(
        impl_->loop,
        impl_->pending_commit.acquire_fence.get(),
        WL_EVENT_READABLE,
        ExplicitSyncManager::Impl::on_acquire_fence_ready,
        impl_);
    if (impl_->acquire_source == nullptr) {
        impl_->render_pending_commit();
    }
}

void ExplicitSyncManager::watch_release_fence(
    wl_resource* buffer_res, UniqueFd release_fd) noexcept {
    if (impl_ != nullptr) {
        impl_->add_release_watch(buffer_res, std::move(release_fd));
    }
}

void ExplicitSyncManager::complete_buffer_release(
    wl_resource* buffer_res,
    wl_resource* release_res,
    UniqueFd release_fd) noexcept {
    if (release_res != nullptr) {
        if (release_fd.valid()) {
            zwp_linux_buffer_release_v1_send_fenced_release(
                release_res, release_fd.get());
        } else {
            zwp_linux_buffer_release_v1_send_immediate_release(release_res);
        }
        wl_resource_destroy(release_res);
        return;
    }
    if (buffer_res != nullptr) {
        if (release_fd.valid() && impl_ != nullptr) {
            impl_->add_release_watch(buffer_res, std::move(release_fd));
        } else {
            wl_buffer_send_release(buffer_res);
        }
    }
}

void ExplicitSyncManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->pending_acquire_fence.reset();
    impl_->pending_release_res = nullptr;
    impl_->pending_surface = nullptr;
    if (impl_->acquire_source != nullptr) {
        wl_event_source_remove(impl_->acquire_source);
        impl_->acquire_source = nullptr;
    }
    impl_->pending_commit = PendingCommit{};
    impl_->has_pending_commit = false;

    for (Impl::ReleaseWatch* watch : impl_->release_watches) {
        if (watch != nullptr) {
            watch->detach_listener();
            if (watch->source != nullptr) {
                wl_event_source_remove(watch->source);
            }
            delete watch;
        }
    }
    impl_->release_watches.clear();
}

}  // namespace wc
