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
    struct SurfaceSyncState {
        Impl* impl{nullptr};
        wl_resource* surface_res{nullptr};
        wl_resource* sync_res{nullptr};
        TrackedWlResource surface_guard{};
        UniqueFd pending_acquire_fence{};
        TrackedWlResource pending_release_guard{};
    };

    wl_display* display{nullptr};
    wl_event_loop* loop{nullptr};
    CommitReadyFn on_commit_ready{nullptr};
    void* callback_ctx{nullptr};
    wl_global* sync_global{nullptr};

    std::vector<SurfaceSyncState*> surface_states{};

    bool has_pending_commit{false};
    PendingCommit pending_commit{};
    TrackedWlResource pending_commit_buf_guard{};
    TrackedWlResource pending_commit_rel_guard{};
    wl_event_source* acquire_source{nullptr};

    std::vector<ReleaseWatch*> release_watches{};

    SurfaceSyncState* find_surface_state(wl_resource* surface_res) noexcept {
        for (SurfaceSyncState* st : surface_states) {
            if (st != nullptr && st->surface_res == surface_res) {
                return st;
            }
        }
        return nullptr;
    }

    static void on_tracked_surface_destroy(void* ctx, wl_resource* /*res*/) noexcept {
        auto* st = static_cast<SurfaceSyncState*>(ctx);
        if (st == nullptr) {
            return;
        }
        /* Keep SurfaceSyncState alive until sync_res itself is destroyed so
         * requests sent on an orphaned zwp_linux_surface_synchronization_v1
         * report NO_SURFACE instead of triggering use-after-free. */
        st->surface_res = nullptr;
        st->pending_release_guard.reset();
        st->pending_acquire_fence.reset();
    }

    static void on_sync_resource_destroy(wl_resource* resource) noexcept {
        auto* st = static_cast<SurfaceSyncState*>(wl_resource_get_user_data(resource));
        if (st == nullptr) {
            return;
        }
        Impl* owner = st->impl;
        st->sync_res = nullptr;
        st->surface_res = nullptr;
        st->surface_guard.reset();
        st->pending_release_guard.reset();
        st->pending_acquire_fence.reset();
        if (owner != nullptr) {
            auto it = std::remove(
                owner->surface_states.begin(), owner->surface_states.end(), st);
            owner->surface_states.erase(it, owner->surface_states.end());
        }
        delete st;
    }

    static void on_pending_commit_buf_destroy(void* ctx, wl_resource* /*res*/) noexcept {
        auto* impl = static_cast<Impl*>(ctx);
        if (impl != nullptr) {
            impl->pending_commit.buffer_res = nullptr;
        }
    }

    static void on_pending_commit_rel_destroy(void* ctx, wl_resource* /*res*/) noexcept {
        auto* impl = static_cast<Impl*>(ctx);
        if (impl != nullptr) {
            impl->pending_commit.release_res = nullptr;
        }
    }

    void release_old_pending() noexcept {
        if (acquire_source != nullptr) {
            wl_event_source_remove(acquire_source);
            acquire_source = nullptr;
        }
        pending_commit_buf_guard.reset();
        pending_commit_rel_guard.reset();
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
        wl_resource* cb = nullptr;
        wl_resource* tmp = nullptr;
        wl_resource_for_each_safe(cb, tmp, &pending_commit.frame_callbacks) {
            wl_list_remove(wl_resource_get_link(cb));
            wl_resource_destroy(cb);
        }
        pending_commit = PendingCommit{};
        has_pending_commit = false;
    }

    void flush_pending_commit() noexcept {
        if (acquire_source != nullptr) {
            wl_event_source_remove(acquire_source);
            acquire_source = nullptr;
        }
        pending_commit_buf_guard.reset();
        pending_commit_rel_guard.reset();
        if (!has_pending_commit) {
            return;
        }
        PendingCommit commit = std::move(pending_commit);
        pending_commit = PendingCommit{};
        has_pending_commit = false;

        if (on_commit_ready != nullptr) {
            on_commit_ready(callback_ctx, std::move(commit));
        } else if (commit.release_res != nullptr) {
            zwp_linux_buffer_release_v1_send_immediate_release(commit.release_res);
            wl_resource_destroy(commit.release_res);
        } else if (commit.buffer_res != nullptr) {
            wl_buffer_send_release(commit.buffer_res);
        }
    }

    void add_release_watch(wl_resource* buffer_res, UniqueFd release_fd) noexcept;

    static int on_acquire_fence_ready(int /*fd*/, uint32_t /*mask*/, void* data) noexcept {
        auto* impl = static_cast<Impl*>(data);
        if (impl != nullptr) {
            impl->flush_pending_commit();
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
        auto* st = static_cast<SurfaceSyncState*>(wl_resource_get_user_data(resource));
        if (st == nullptr || st->surface_res == nullptr) {
            wl_resource_post_error(
                resource, ZWP_LINUX_SURFACE_SYNCHRONIZATION_V1_ERROR_NO_SURFACE,
                "wl_surface was already destroyed");
            return;
        }
        st->pending_acquire_fence = std::move(owned_fd);
    }

    static void surface_sync_get_release(wl_client* client,
                                         wl_resource* resource,
                                         uint32_t id) noexcept {
        auto* st = static_cast<SurfaceSyncState*>(wl_resource_get_user_data(resource));
        if (st == nullptr || st->surface_res == nullptr) {
            wl_resource_post_error(
                resource, ZWP_LINUX_SURFACE_SYNCHRONIZATION_V1_ERROR_NO_SURFACE,
                "wl_surface was already destroyed");
            return;
        }
        uint32_t ver = wl_resource_get_version(resource);
        wl_resource* rel = wl_resource_create(
            client, &zwp_linux_buffer_release_v1_interface, static_cast<int>(ver), id);
        if (rel == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(rel, nullptr, nullptr, nullptr);
        st->pending_release_guard.set(rel);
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
    if (impl != nullptr && surface != nullptr &&
        impl->find_surface_state(surface) != nullptr) {
        wl_resource_post_error(
            resource,
            ZWP_LINUX_EXPLICIT_SYNCHRONIZATION_V1_ERROR_SYNCHRONIZATION_EXISTS,
            "wl_surface already has a synchronization object");
        return;
    }
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* sync_res = wl_resource_create(
        client, &zwp_linux_surface_synchronization_v1_interface,
        static_cast<int>(ver), id);
    if (sync_res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    SurfaceSyncState* st = nullptr;
    if (impl != nullptr && surface != nullptr) {
        constexpr size_t kMaxSyncSurfaces = 256U;
        if (impl->surface_states.size() >= kMaxSyncSurfaces) {
            wl_resource_destroy(sync_res);
            wl_client_post_no_memory(client);
            return;
        }
        st = new (std::nothrow) SurfaceSyncState();
        if (st == nullptr) {
            wl_resource_destroy(sync_res);
            wl_client_post_no_memory(client);
            return;
        }
        st->impl = impl;
        st->surface_res = surface;
        st->sync_res = sync_res;
        st->surface_guard.set(
            surface, Impl::on_tracked_surface_destroy, st);
        impl->surface_states.push_back(st);
    }
    wl_resource_set_implementation(
        sync_res, &kSurfaceSyncInterface, st, Impl::on_sync_resource_destroy);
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
    constexpr size_t kMaxReleaseWatches = 64U;
    while (release_watches.size() >= kMaxReleaseWatches) {
        ReleaseWatch* oldest = release_watches.front();
        release_watches.erase(release_watches.begin());
        if (oldest != nullptr) {
            if (oldest->source != nullptr) {
                wl_event_source_remove(oldest->source);
                oldest->source = nullptr;
            }
            oldest->detach_listener();
            if (oldest->buffer_res != nullptr) {
                wl_buffer_send_release(oldest->buffer_res);
            }
            delete oldest;
        }
    }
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
                               CommitReadyFn on_commit_ready,
                               void* ctx) noexcept {
    if (display == nullptr || loop == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->loop = loop;
    impl->on_commit_ready = on_commit_ready;
    impl->callback_ctx = ctx;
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

UniqueFd ExplicitSyncManager::take_pending_acquire_fence(
    wl_resource* surface_res) noexcept {
    if (impl_ == nullptr || surface_res == nullptr) {
        return UniqueFd{};
    }
    Impl::SurfaceSyncState* st = impl_->find_surface_state(surface_res);
    if (st == nullptr) {
        return UniqueFd{};
    }
    return std::move(st->pending_acquire_fence);
}

wl_resource* ExplicitSyncManager::take_pending_release_resource(
    wl_resource* surface_res) noexcept {
    if (impl_ == nullptr || surface_res == nullptr) {
        return nullptr;
    }
    Impl::SurfaceSyncState* st = impl_->find_surface_state(surface_res);
    if (st == nullptr) {
        return nullptr;
    }
    wl_resource* res = st->pending_release_guard.res;
    st->pending_release_guard.reset();
    return res;
}

void ExplicitSyncManager::defer_until_acquire_ready(PendingCommit&& commit) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->release_old_pending();
    impl_->pending_commit = std::move(commit);
    impl_->has_pending_commit = true;
    impl_->pending_commit_buf_guard.set(
        impl_->pending_commit.buffer_res, Impl::on_pending_commit_buf_destroy, impl_);
    impl_->pending_commit_rel_guard.set(
        impl_->pending_commit.release_res, Impl::on_pending_commit_rel_destroy, impl_);

    if (!impl_->pending_commit.acquire_fence.valid()) {
        impl_->flush_pending_commit();
        return;
    }

    struct pollfd pfd{};
    pfd.fd = impl_->pending_commit.acquire_fence.get();
    pfd.events = POLLIN;
    if (::poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0) {
        impl_->flush_pending_commit();
        return;
    }

    impl_->acquire_source = wl_event_loop_add_fd(
        impl_->loop,
        impl_->pending_commit.acquire_fence.get(),
        WL_EVENT_READABLE,
        ExplicitSyncManager::Impl::on_acquire_fence_ready,
        impl_);
    if (impl_->acquire_source == nullptr) {
        impl_->flush_pending_commit();
    }
}

void ExplicitSyncManager::cancel_pending() noexcept {
    if (impl_ != nullptr) {
        impl_->release_old_pending();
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
    for (Impl::SurfaceSyncState* st : impl_->surface_states) {
        if (st != nullptr) {
            if (st->sync_res != nullptr) {
                wl_resource_set_user_data(st->sync_res, nullptr);
                st->sync_res = nullptr;
            }
            st->surface_guard.reset();
            st->pending_release_guard.reset();
            st->pending_acquire_fence.reset();
            delete st;
        }
    }
    impl_->surface_states.clear();
    impl_->pending_commit_buf_guard.reset();
    impl_->pending_commit_rel_guard.reset();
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
