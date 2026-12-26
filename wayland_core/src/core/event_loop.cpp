#include "core_state.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

struct wc_fd_watch {
    wc_core* core{nullptr};
    int fd{-1};
    uint32_t mask{0};
    wc_fd_callback_t cb{nullptr};
    void* userdata{nullptr};
    wl_event_source* source{nullptr};
};

namespace {

uint32_t to_wl_mask(uint32_t mask) noexcept {
    uint32_t wl_mask = 0U;
    if ((mask & WC_EVENT_READABLE) != 0U) {
        wl_mask |= WL_EVENT_READABLE;
    }
    if ((mask & WC_EVENT_WRITABLE) != 0U) {
        wl_mask |= WL_EVENT_WRITABLE;
    }
    return wl_mask;
}

uint32_t from_wl_mask(uint32_t wl_mask) noexcept {
    uint32_t mask = 0U;
    if ((wl_mask & WL_EVENT_READABLE) != 0U) {
        mask |= WC_EVENT_READABLE;
    }
    if ((wl_mask & WL_EVENT_WRITABLE) != 0U) {
        mask |= WC_EVENT_WRITABLE;
    }
    if ((wl_mask & WL_EVENT_HANGUP) != 0U) {
        mask |= WC_EVENT_HANGUP;
    }
    if ((wl_mask & WL_EVENT_ERROR) != 0U) {
        mask |= WC_EVENT_ERROR;
    }
    return mask;
}

int on_fd_watch_event(int fd, uint32_t wl_mask, void* data) noexcept {
    auto* watch = static_cast<wc_fd_watch*>(data);
    if (watch != nullptr && watch->cb != nullptr) {
        watch->cb(fd, from_wl_mask(wl_mask), watch->userdata);
    }
    return 0;
}

wc_status_t attach_fd_watch(wc_core* core, wc_fd_watch* watch) noexcept {
    if (core == nullptr || core->loop == nullptr || watch == nullptr || watch->fd < 0) {
        return WC_ERR_INVALID_ARG;
    }
    if (watch->source == nullptr) {
        watch->source = wl_event_loop_add_fd(
            core->loop, watch->fd, to_wl_mask(watch->mask),
            on_fd_watch_event, watch);
        if (watch->source == nullptr) {
            return WC_ERR_IO;
        }
    }
    if (std::find(core->fd_watches.begin(), core->fd_watches.end(), watch) ==
        core->fd_watches.end()) {
        core->fd_watches.push_back(watch);
    }
    return WC_OK;
}

wc_status_t update_fd_watch(wc_fd_watch* watch, uint32_t mask) noexcept {
    if (watch == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    watch->mask = mask;
    if (watch->source != nullptr) {
        if (wl_event_source_fd_update(watch->source, to_wl_mask(mask)) < 0) {
            return WC_ERR_IO;
        }
    }
    return WC_OK;
}

void detach_fd_watch(wc_core* core, wc_fd_watch* watch) noexcept {
    if (watch == nullptr) {
        return;
    }
    if (watch->source != nullptr) {
        wl_event_source_remove(watch->source);
        watch->source = nullptr;
    }
    if (core != nullptr) {
        auto it = std::remove(core->fd_watches.begin(), core->fd_watches.end(), watch);
        core->fd_watches.erase(it, core->fd_watches.end());
    }
    delete watch;
}

void on_output_resource_destroy(wl_resource* resource) noexcept {
    auto* core = static_cast<wc_core*>(wl_resource_get_user_data(resource));
    if (core != nullptr) {
        auto it = std::remove(core->output_resources.begin(),
                              core->output_resources.end(), resource);
        core->output_resources.erase(it, core->output_resources.end());
    }
}

void output_release(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}

const struct wl_output_interface kOutputInterface = {
    output_release,
};

void send_output_state(wc_core* core, wl_resource* resource) noexcept {
    if (core == nullptr || resource == nullptr) {
        return;
    }
    wl_output_send_geometry(
        resource,
        0,
        0,
        core->config.physical_width_mm,
        core->config.physical_height_mm,
        WL_OUTPUT_SUBPIXEL_UNKNOWN,
        "Wayshim",
        "VirtualDisplay",
        WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(
        resource,
        WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        static_cast<int32_t>(core->output_metrics.width.load(std::memory_order_relaxed)),
        static_cast<int32_t>(core->output_metrics.height.load(std::memory_order_relaxed)),
        static_cast<int32_t>(core->output_refresh_mhz));
    if (wl_resource_get_version(resource) >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        const uint32_t raw_s = core->output_metrics.scale_120.load(std::memory_order_relaxed);
        const uint32_t s120 = raw_s > 0U ? raw_s : 120U;
        const int32_t int_scale = static_cast<int32_t>((s120 + 60U) / 120U);
        wl_output_send_scale(resource, int_scale > 0 ? int_scale : 1);
    }
    if (wl_resource_get_version(resource) >= WL_OUTPUT_DONE_SINCE_VERSION) {
        wl_output_send_done(resource);
    }
}

void bind_output(wl_client* client,
                 void* data,
                 uint32_t version,
                 uint32_t id) noexcept {
    auto* core = static_cast<wc_core*>(data);
    if (core == nullptr) {
        return;
    }
    uint32_t bound_version = version < 4 ? version : 4;
    wl_resource* resource = wl_resource_create(client, &wl_output_interface,
                                               static_cast<int>(bound_version), id);
    if (resource == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &kOutputInterface, core,
                                   on_output_resource_destroy);
    core->output_resources.push_back(resource);
    send_output_state(core, resource);
}

void subsurface_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}

void subsurface_set_position(wl_client* /*client*/,
                             wl_resource* /*resource*/,
                             int32_t /*x*/,
                             int32_t /*y*/) noexcept {}

void subsurface_place_above(wl_client* /*client*/,
                            wl_resource* /*resource*/,
                            wl_resource* /*sibling*/) noexcept {}

void subsurface_place_below(wl_client* /*client*/,
                            wl_resource* /*resource*/,
                            wl_resource* /*sibling*/) noexcept {}

void subsurface_set_sync(wl_client* /*client*/, wl_resource* /*resource*/) noexcept {}

void subsurface_set_desync(wl_client* /*client*/, wl_resource* /*resource*/) noexcept {}

const struct wl_subsurface_interface kSubsurfaceInterface = {
    subsurface_destroy,
    subsurface_set_position,
    subsurface_place_above,
    subsurface_place_below,
    subsurface_set_sync,
    subsurface_set_desync,
};

void subcompositor_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
    wl_resource_destroy(resource);
}

void subcompositor_get_subsurface(wl_client* client,
                                  wl_resource* resource,
                                  uint32_t id,
                                  wl_resource* /*surface*/,
                                  wl_resource* /*parent*/) noexcept {
    wl_resource* sub = wl_resource_create(client, &wl_subsurface_interface,
                                          wl_resource_get_version(resource), id);
    if (sub == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(sub, &kSubsurfaceInterface, nullptr, nullptr);
}

const struct wl_subcompositor_interface kSubcompositorInterface = {
    subcompositor_destroy,
    subcompositor_get_subsurface,
};

void bind_subcompositor(wl_client* client,
                        void* data,
                        uint32_t version,
                        uint32_t id) noexcept {
    uint32_t bound_version = version < 1 ? version : 1;
    wl_resource* resource = wl_resource_create(client, &wl_subcompositor_interface,
                                               static_cast<int>(bound_version), id);
    if (resource == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &kSubcompositorInterface, data, nullptr);
}

void on_client_destroy(wl_listener* listener, void* /*data*/) noexcept {
    wc_core* core = wl_container_of(listener, core, client_destroy_listener);
    if (core == nullptr) {
        return;
    }
    uint64_t session_id = core->active_session_id;
    core->active_client = nullptr;
    core->active_session_id = 0;
    core->active_client_pid.store(-1, std::memory_order_release);
    core->output_resources.clear();

    core->viewport_mgr.on_client_disconnected();
    core->text_input_mgr.on_client_disconnected();
    core->data_device_mgr.on_client_disconnected();
    core->tablet_mgr.on_client_disconnected();
    core->seat_mgr.on_client_disconnected();
    core->sync_mgr.on_client_disconnected();
    core->xdg_mgr.on_client_disconnected();
    core->dmabuf_mgr.on_client_disconnected();
    core->renderer.on_client_disconnected();
    core->renderer.purge_all_images();

    if (core->config.callbacks.on_client_disconnected != nullptr) {
        wc_disconnect_reason_t reason =
            core->stop_requested.load(std::memory_order_acquire)
                ? WC_DISCONNECT_SERVER_STOP
                : WC_DISCONNECT_EOF;
        core->config.callbacks.on_client_disconnected(
            core->config.userdata, session_id, reason);
    }
}

void attach_active_client(wc_core* core, wl_client* client) noexcept {
    if (core == nullptr || client == nullptr || core->active_client == client) {
        return;
    }
    if (core->active_client != nullptr) {
        wl_list_remove(&core->client_destroy_listener.link);
        wl_client_destroy(core->active_client);
        core->active_client = nullptr;
    }
    core->active_client = client;
    core->active_session_id = core->next_session_id++;

    pid_t pid = -1;
    uid_t uid = 0;
    gid_t gid = 0;
    wl_client_get_credentials(client, &pid, &uid, &gid);
    core->active_client_pid.store(static_cast<int32_t>(pid), std::memory_order_release);

    wl_list_init(&core->client_destroy_listener.link);
    core->client_destroy_listener.notify = on_client_destroy;
    wl_client_add_destroy_listener(client, &core->client_destroy_listener);

    if (core->config.callbacks.on_client_connected != nullptr) {
        core->config.callbacks.on_client_connected(
            core->config.userdata, core->active_session_id);
    }
}

void on_client_created(wl_listener* listener, void* data) noexcept {
    wc_core* core = wl_container_of(listener, core, client_created_listener);
    auto* client = static_cast<wl_client*>(data);
    attach_active_client(core, client);
}

void handle_adopt_client_fd(wc_core* core, int client_fd) noexcept {
    if (client_fd < 0) {
        return;
    }
    (void)wc::UniqueFd::configure_fd(client_fd, true);
    wl_client* client = wl_client_create(core->display, client_fd);
    if (client == nullptr) {
        ::close(client_fd);
        return;
    }
    attach_active_client(core, client);
}

void process_commands(wc_core* core) noexcept {
    wc::CoreCommand cmd{};
    while (core->cmd_ring.pop(cmd)) {
        switch (cmd.type) {
            case wc::CoreCommandType::kSetNativeWindow: {
                wc_status_t st = core->renderer.set_window(
                    cmd.window, cmd.width, cmd.height);
                if (st == WC_OK && cmd.window != nullptr) {
                    core->xdg_mgr.on_window_attached();
                }
                if (cmd.sync != nullptr) {
                    cmd.sync->complete(st);
                }
                break;
            }
            case wc::CoreCommandType::kSetSurfaceControl: {
                wc_status_t st = core->renderer.set_surface_control(
                    cmd.surface_control, cmd.window,
                    cmd.width, cmd.height,
                    cmd.dst_width, cmd.dst_height,
                    cmd.refresh_mhz, cmd.hdr_enabled);
                if (st == WC_OK &&
                    (cmd.window != nullptr || cmd.surface_control != nullptr)) {
                    core->xdg_mgr.on_window_attached();
                }
                if (cmd.sync != nullptr) {
                    cmd.sync->complete(st);
                }
                break;
            }
            case wc::CoreCommandType::kResizeOutput: {
                core->output_metrics.width.store(cmd.width, std::memory_order_relaxed);
                core->output_metrics.height.store(cmd.height, std::memory_order_relaxed);
                core->output_refresh_mhz = cmd.refresh_mhz;
                for (wl_resource* res : core->output_resources) {
                    send_output_state(core, res);
                }
                core->renderer.notify_output_resize(
                    cmd.width, cmd.height, cmd.refresh_mhz);
                const uint32_t s120 = core->output_metrics.scale_120.load(std::memory_order_relaxed);
                core->xdg_mgr.request_resize(
                    wc::OutputMetrics::logical_dim(cmd.width, s120),
                    wc::OutputMetrics::logical_dim(cmd.height, s120));
                break;
            }
            case wc::CoreCommandType::kSetOutputViewport: {
                core->renderer.set_output_viewport(cmd.dst_width, cmd.dst_height);
                break;
            }
            case wc::CoreCommandType::kSetOutputScale: {
                core->output_metrics.scale_120.store(cmd.width, std::memory_order_relaxed);
                core->viewport_mgr.set_preferred_scale(cmd.width);
                for (wl_resource* res : core->output_resources) {
                    send_output_state(core, res);
                }
                const uint32_t out_w = core->output_metrics.width.load(std::memory_order_relaxed);
                const uint32_t out_h = core->output_metrics.height.load(std::memory_order_relaxed);
                core->xdg_mgr.request_resize(
                    wc::OutputMetrics::logical_dim(out_w, cmd.width),
                    wc::OutputMetrics::logical_dim(out_h, cmd.width));
                break;
            }
            case wc::CoreCommandType::kAdoptClientFd: {
                handle_adopt_client_fd(core, cmd.client_fd);
                break;
            }
            case wc::CoreCommandType::kResetInput: {
                core->seat_mgr.reset_input_state();
                core->tablet_mgr.reset_input_state();
                break;
            }
            case wc::CoreCommandType::kDisconnectClient: {
                if (core->active_client != nullptr) {
                    wl_client_destroy(core->active_client);
                }
                break;
            }
            case wc::CoreCommandType::kStop: {
                core->stop_requested.store(true, std::memory_order_release);
                break;
            }
            case wc::CoreCommandType::kWatchFd: {
                wc_status_t st = attach_fd_watch(core, cmd.fd_watch);
                if (cmd.sync != nullptr) {
                    cmd.sync->complete(st);
                }
                break;
            }
            case wc::CoreCommandType::kUpdateWatchFd: {
                wc_status_t st = update_fd_watch(cmd.fd_watch, cmd.width);
                if (cmd.sync != nullptr) {
                    cmd.sync->complete(st);
                }
                break;
            }
            case wc::CoreCommandType::kUnwatchFd: {
                detach_fd_watch(core, cmd.fd_watch);
                if (cmd.sync != nullptr) {
                    cmd.sync->complete(WC_OK);
                }
                break;
            }
        }
    }
}

void process_inputs(wc_core* core) noexcept {
    while (const wc_input_event_t* ev = core->input_ring.front()) {
        if (ev->type == WC_INPUT_TABLET_FRAME) {
            if (core->tablet_mgr.has_bound_seat()) {
                core->tablet_mgr.handle_tablet_frame(*ev);
            }
            /* Nested compositors may bind zwp_tablet_seat_v2
             * without routing tablet events to the desktop pointer; always mirror
             * hover/tip/buttons through wl_pointer so stylus works reliably. */
            core->seat_mgr.handle_input(*ev);
        } else {
            core->seat_mgr.handle_input(*ev);
            if (ev->type == WC_INPUT_FOCUS) {
                core->text_input_mgr.set_window_focus(ev->u.focus.focused != 0);
            }
        }
        core->input_ring.pop_front();
    }
}

void process_text_payloads(wc_core* core) noexcept {
    std::vector<wc::PendingTextPayload> batch{};
    {
        std::lock_guard<std::mutex> lock(core->text_queue_mtx);
        if (core->text_queue.empty()) {
            return;
        }
        batch.swap(core->text_queue);
    }
    for (auto& item : batch) {
        if (item.kind == wc::TextPayloadKind::kClipboard) {
            core->data_device_mgr.set_host_clipboard(std::move(item.utf8));
        } else if (item.kind == wc::TextPayloadKind::kTextInput) {
            core->text_input_mgr.commit_utf8(item.utf8);
        }
    }
}

int on_wakeup_event(int /*fd*/, uint32_t /*mask*/, void* data) noexcept {
    auto* core = static_cast<wc_core*>(data);
    if (core == nullptr) {
        return 0;
    }
    (void)core->wakeup.drain();
    core->renderer.drain_scanout_releases(&core->sync_mgr);
    core->xdg_mgr.on_vsync_wakeup();
    process_commands(core);
    process_inputs(core);
    process_text_payloads(core);
    return 0;
}

void handle_alloc_client_request(wc_core* core, int cfd) noexcept {
    uint64_t req_bytes = 0;
    ssize_t n = ::recv(cfd, &req_bytes, sizeof(req_bytes), MSG_DONTWAIT);
    if (n != static_cast<ssize_t>(sizeof(req_bytes)) || req_bytes == 0u) {
        return;
    }
    wc::UniqueFd exp_fd{};
    uint64_t actual_bytes = 0;
    if (!core->renderer.export_shared_dmabuf(req_bytes, exp_fd, actual_bytes) ||
        !exp_fd.valid()) {
        uint64_t zero = 0;
        (void)::send(cfd, &zero, sizeof(zero), MSG_DONTWAIT | MSG_NOSIGNAL);
        return;
    }

    struct iovec iov{};
    iov.iov_base = &actual_bytes;
    iov.iov_len = sizeof(actual_bytes);
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cmsg_buf{};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.buf;
    msg.msg_controllen = sizeof(cmsg_buf.buf);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    int raw_fd = exp_fd.get();
    std::memcpy(CMSG_DATA(cmsg), &raw_fd, sizeof(int));

    (void)::sendmsg(cfd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
}

int on_alloc_client_readable(int /*fd*/, uint32_t /*mask*/, void* data) noexcept {
    auto* sess = static_cast<AllocClientSession*>(data);
    if (sess == nullptr) {
        return 0;
    }
    if (sess->source != nullptr) {
        wl_event_source_remove(sess->source);
        sess->source = nullptr;
    }
    if (sess->core != nullptr) {
        auto& sessions = sess->core->alloc_sessions;
        auto it = std::remove(sessions.begin(), sessions.end(), sess);
        sessions.erase(it, sessions.end());
        if (sess->fd.valid()) {
            handle_alloc_client_request(sess->core, sess->fd.get());
        }
    }
    delete sess;
    return 0;
}

int on_alloc_listen_event(int listen_fd, uint32_t /*mask*/, void* data) noexcept {
    auto* core = static_cast<wc_core*>(data);
    if (core == nullptr || listen_fd < 0) {
        return 0;
    }
    for (;;) {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        (void)wc::UniqueFd::configure_fd(cfd, true);
        wc::UniqueFd owned_cfd(cfd);

        uint64_t peek_val = 0;
        ssize_t pn = ::recv(owned_cfd.get(), &peek_val, sizeof(peek_val),
                            MSG_PEEK | MSG_DONTWAIT);
        if (pn == static_cast<ssize_t>(sizeof(peek_val))) {
            handle_alloc_client_request(core, owned_cfd.get());
            continue;
        }
        if (pn < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && core->loop != nullptr) {
            constexpr size_t kMaxAllocSessions = 16U;
            if (core->alloc_sessions.size() < kMaxAllocSessions) {
                auto* sess = new (std::nothrow) AllocClientSession();
                if (sess != nullptr) {
                    sess->core = core;
                    sess->fd = std::move(owned_cfd);
                    sess->source = wl_event_loop_add_fd(
                        core->loop, sess->fd.get(),
                        WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
                        on_alloc_client_readable, sess);
                    if (sess->source == nullptr) {
                        delete sess;
                    } else {
                        core->alloc_sessions.push_back(sess);
                    }
                }
            }
        }
    }
    return 0;
}

void setup_alloc_socket(wc_core* core) noexcept {
    if (core == nullptr || core->socket_path.empty() || !core->renderer.can_export_dmabuf()) {
        return;
    }
    std::string path = core->socket_path + ".alloc";
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        return;
    }
    (void)::unlink(path.c_str());

    int sfd = ::socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (sfd < 0) {
        return;
    }
    (void)wc::UniqueFd::configure_fd(sfd, true);
    wc::UniqueFd listen_fd(sfd);

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1u);
    if (::bind(listen_fd.get(), reinterpret_cast<const struct sockaddr*>(&addr),
               sizeof(addr)) < 0) {
        return;
    }
    (void)::chmod(path.c_str(), 0666);
    if (::listen(listen_fd.get(), 8) < 0) {
        (void)::unlink(path.c_str());
        return;
    }
    core->alloc_socket_path = std::move(path);
    core->alloc_listen_fd = std::move(listen_fd);
}

void cancel_command(wc_core* core, wc::CoreCommand& cmd) noexcept {
    switch (cmd.type) {
        case wc::CoreCommandType::kAdoptClientFd:
            if (cmd.client_fd >= 0) {
                ::close(cmd.client_fd);
                cmd.client_fd = -1;
            }
            break;
        case wc::CoreCommandType::kWatchFd:
            /* Ownership remains with wc_watch_fd() until push_sync_command() returns WC_OK. */
            cmd.fd_watch = nullptr;
            break;
        case wc::CoreCommandType::kUnwatchFd:
            if (cmd.fd_watch != nullptr) {
                detach_fd_watch(core, cmd.fd_watch);
                cmd.fd_watch = nullptr;
            }
            break;
        case wc::CoreCommandType::kUpdateWatchFd:
            cmd.fd_watch = nullptr;
            break;
        case wc::CoreCommandType::kSetNativeWindow:
        case wc::CoreCommandType::kSetSurfaceControl:
        case wc::CoreCommandType::kResizeOutput:
        case wc::CoreCommandType::kSetOutputViewport:
        case wc::CoreCommandType::kSetOutputScale:
        case wc::CoreCommandType::kResetInput:
        case wc::CoreCommandType::kDisconnectClient:
        case wc::CoreCommandType::kStop:
            break;
    }
    if (cmd.sync != nullptr) {
        cmd.sync->complete(WC_ERR_STATE);
        cmd.sync = nullptr;
    }
}

void event_loop_thread_main(wc_core* core) noexcept {
    core->loop_thread_id.store(std::this_thread::get_id(), std::memory_order_release);
    while (!core->stop_requested.load(std::memory_order_acquire)) {
        wl_display_flush_clients(core->display);
        int rc = wl_event_loop_dispatch(core->loop, -1);
        if (rc < 0 && errno != EINTR) {
            if (core->config.callbacks.on_fatal_error != nullptr) {
                core->config.callbacks.on_fatal_error(
                    core->config.userdata, WC_ERR_IO,
                    "wl_event_loop_dispatch failed");
            }
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(core->cmd_push_mtx);
        core->stop_requested.store(true, std::memory_order_release);
        core->running.store(false, std::memory_order_release);
        wc::CoreLifecycleState expected = wc::CoreLifecycleState::kRunning;
        (void)core->lifecycle_state.compare_exchange_strong(
            expected, wc::CoreLifecycleState::kStopping,
            std::memory_order_acq_rel);
    }

    wc::CoreCommand leftover{};
    while (core->cmd_ring.pop(leftover)) {
        cancel_command(core, leftover);
    }
}

wc_status_t push_command(wc_core* core, const wc::CoreCommand& cmd) noexcept {
    if (core == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lock(core->cmd_push_mtx);
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state != wc::CoreLifecycleState::kRunning ||
        core->stop_requested.load(std::memory_order_acquire) ||
        !core->running.load(std::memory_order_acquire)) {
        return WC_ERR_STATE;
    }
    if (!core->cmd_ring.push(cmd)) {
        return WC_ERR_QUEUE_FULL;
    }
    core->wakeup.notify();
    return WC_OK;
}

wc_status_t push_sync_command(wc_core* core, wc::CoreCommand& cmd) noexcept {
    wc::WindowSync sync{};
    cmd.sync = &sync;
    wc_status_t st = push_command(core, cmd);
    if (st != WC_OK) {
        return st;
    }
    std::unique_lock<std::mutex> lock(sync.mtx);
    sync.cv.wait(lock, [&sync]() { return sync.done; });
    return sync.status;
}

}  // namespace

extern "C" {

#define WC_EXPORT __attribute__((visibility("default")))

WC_EXPORT wc_core_t* wc_create(const wc_config_t* cfg) {
    if (cfg == nullptr) {
        return nullptr;
    }
    auto* core = new (std::nothrow) wc_core();
    if (core == nullptr) {
        return nullptr;
    }
    core->config = *cfg;
    core->config.socket_path = nullptr;
    const uint32_t init_w = cfg->width_px > 0 ? cfg->width_px : 1920;
    const uint32_t init_h = cfg->height_px > 0 ? cfg->height_px : 1080;
    core->output_metrics.width.store(init_w, std::memory_order_relaxed);
    core->output_metrics.height.store(init_h, std::memory_order_relaxed);
    core->output_refresh_mhz = cfg->refresh_mhz > 0 ? cfg->refresh_mhz : 60000;

#ifdef __ANDROID__
    wl_log_set_handler_server([](const char* fmt, va_list args) noexcept {
        __android_log_vprint(ANDROID_LOG_WARN, "wayland_server", fmt, args);
    });
#endif

    core->display = wl_display_create();
    core->display_guard.display = core->display;
    if (core->display == nullptr) {
        wc_destroy(core);
        return nullptr;
    }
    core->loop = wl_display_get_event_loop(core->display);
    if (core->loop == nullptr) {
        wc_destroy(core);
        return nullptr;
    }

    if (!core->wakeup.init()) {
        wc_destroy(core);
        return nullptr;
    }

    if (wl_display_init_shm(core->display) < 0) {
        wc_destroy(core);
        return nullptr;
    }

    core->output_global = wl_global_create(core->display, &wl_output_interface,
                                           4, core, bind_output);
    if (core->output_global == nullptr) {
        wc_destroy(core);
        return nullptr;
    }
    auto on_pointer_constraint = [](void* ctx, bool active) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c != nullptr && c->config.callbacks.on_pointer_constraint != nullptr) {
            c->config.callbacks.on_pointer_constraint(c->config.userdata, active);
        }
    };
    auto on_clipboard_text = [](void* ctx, const char* utf8, size_t len) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c != nullptr && c->config.callbacks.on_clipboard_text != nullptr) {
            c->config.callbacks.on_clipboard_text(c->config.userdata, utf8, len);
        }
    };
    auto on_text_input_state = [](void* ctx, bool active) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c != nullptr && c->config.callbacks.on_text_input_state != nullptr) {
            c->config.callbacks.on_text_input_state(c->config.userdata, active);
        }
    };
    auto on_dmabuf_created = [](void* ctx, uint64_t buffer_uid, int dmabuf_fd) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c != nullptr) {
            c->renderer.register_dmabuf_uid(buffer_uid, dmabuf_fd);
        }
    };
    auto on_dmabuf_destroyed = [](void* ctx, uint64_t buffer_uid) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c != nullptr) {
            c->renderer.purge_buffer_uid(buffer_uid);
        }
    };
    auto on_commit_ready = [](void* ctx, wc::PendingCommit&& commit) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c == nullptr) {
            return;
        }
        const bool submitted_async =
            commit.has_dmabuf && c->renderer.submit_vk_frame(commit);
        if (!submitted_async) {
            c->sync_mgr.complete_buffer_release(
                commit.buffer_res, commit.release_res, wc::UniqueFd{});
        }
        c->xdg_mgr.notify_frame_presented(0);
    };
    wc::XdgShellCallbacks xdg_callbacks{};
    xdg_callbacks.on_surface_mapped = [](void* ctx, wl_resource* surface) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c == nullptr || surface == nullptr) {
            return;
        }
        c->seat_mgr.on_surface_mapped(surface);
        c->tablet_mgr.on_surface_mapped(surface);
        c->text_input_mgr.on_surface_mapped(surface);
    };
    xdg_callbacks.on_first_frame = [](void* ctx, uint32_t w, uint32_t h) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c != nullptr && c->config.callbacks.on_first_frame != nullptr) {
            c->config.callbacks.on_first_frame(c->config.userdata, w, h);
        }
    };
    xdg_callbacks.on_shm_frame = [](void* ctx,
                                    const uint8_t* data,
                                    uint32_t w,
                                    uint32_t h,
                                    uint32_t stride,
                                    uint32_t fmt) noexcept -> bool {
        auto* c = static_cast<wc_core*>(ctx);
        return c != nullptr && c->renderer.render_shm_frame(data, w, h, stride, fmt);
    };
    xdg_callbacks.on_dmabuf_commit = [](void* ctx, wc::PendingCommit&& commit) noexcept {
        auto* c = static_cast<wc_core*>(ctx);
        if (c == nullptr) {
            return;
        }
        if (commit.has_dmabuf && c->renderer.try_direct_scanout(commit)) {
            c->sync_mgr.cancel_pending();
            c->xdg_mgr.notify_frame_presented(0);
            return;
        }
        c->sync_mgr.defer_until_acquire_ready(std::move(commit));
    };
    xdg_callbacks.has_output_window = [](void* ctx) noexcept -> bool {
        auto* c = static_cast<wc_core*>(ctx);
        return c != nullptr && c->renderer.has_window();
    };

    if (!core->seat_mgr.init(core->display, &core->output_metrics,
                             on_pointer_constraint, core)) {
        wc_destroy(core);
        return nullptr;
    }
    if (!core->tablet_mgr.init(core->display, &core->output_metrics)) {
        wc_destroy(core);
        return nullptr;
    }
    if (!core->data_device_mgr.init(core->display, core->loop,
                                    on_clipboard_text, core)) {
        wc_destroy(core);
        return nullptr;
    }
    if (!core->text_input_mgr.init(core->display, on_text_input_state, core)) {
        wc_destroy(core);
        return nullptr;
    }
    if (!core->viewport_mgr.init(core->display)) {
        wc_destroy(core);
        return nullptr;
    }
    wl_list_init(&core->client_created_listener.link);
    core->client_created_listener.notify = on_client_created;
    wl_display_add_client_created_listener(core->display, &core->client_created_listener);
    core->client_created_listener_active = true;
    core->subcompositor_global = wl_global_create(
        core->display, &wl_subcompositor_interface, 1, core, bind_subcompositor);
    if (core->subcompositor_global == nullptr) {
        wc_destroy(core);
        return nullptr;
    }

    (void)core->renderer.init_display();
    core->renderer.bind_wakeup(&core->wakeup);
    core->renderer.configure_target(
        init_w, init_h,
        core->output_refresh_mhz, cfg->hdr_enabled);
    auto formats = core->renderer.query_dmabuf_formats();

    if (core->renderer.is_ready() && !formats.empty()) {
        if (!core->dmabuf_mgr.init(core->display, std::move(formats),
                                   on_dmabuf_created, on_dmabuf_destroyed, core)) {
            wc_destroy(core);
            return nullptr;
        }
    }
    if (!core->sync_mgr.init(core->display, core->loop, on_commit_ready, core)) {
        wc_destroy(core);
        return nullptr;
    }
    const uint32_t s120 = core->output_metrics.scale_120.load(std::memory_order_relaxed);
    if (!core->xdg_mgr.init(
            core->display, &core->dmabuf_mgr, &core->sync_mgr,
            &core->wakeup, xdg_callbacks, core,
            wc::OutputMetrics::logical_dim(init_w, s120),
            wc::OutputMetrics::logical_dim(init_h, s120))) {
        wc_destroy(core);
        return nullptr;
    }

    if (cfg->initial_listen_fd >= 0) {
        (void)wc::UniqueFd::configure_fd(cfg->initial_listen_fd, true);
        if (wl_display_add_socket_fd(core->display, cfg->initial_listen_fd) < 0) {
            wc_destroy(core);
            return nullptr;
        }
    } else if (cfg->socket_path != nullptr && cfg->socket_path[0] != '\0') {
        core->socket_path.assign(cfg->socket_path);
        if (wl_display_add_socket(core->display, cfg->socket_path) < 0) {
            wc_destroy(core);
            return nullptr;
        }
        setup_alloc_socket(core);
    }

    return core;
}

WC_EXPORT void wc_destroy(wc_core_t* core) {
    if (core == nullptr) {
        return;
    }
    const std::thread::id self_id = std::this_thread::get_id();
    if (self_id != std::thread::id{} &&
        self_id == core->loop_thread_id.load(std::memory_order_acquire)) {
        return;
    }
    wc_stop(core);
    {
        std::lock_guard<std::mutex> life_lock(core->lifecycle_mtx);
        core->lifecycle_state.store(wc::CoreLifecycleState::kDestroyed,
                                    std::memory_order_release);
        wc::CoreCommand leftover{};
        while (core->cmd_ring.pop(leftover)) {
            cancel_command(core, leftover);
        }
    }
    if (core->client_created_listener_active) {
        wl_list_remove(&core->client_created_listener.link);
        core->client_created_listener_active = false;
    }
    if (core->active_client != nullptr) {
        wl_list_remove(&core->client_destroy_listener.link);
        core->active_client = nullptr;
    }
    if (core->alloc_listen_source != nullptr) {
        wl_event_source_remove(core->alloc_listen_source);
        core->alloc_listen_source = nullptr;
    }
    core->alloc_listen_fd.reset();
    for (AllocClientSession* sess : core->alloc_sessions) {
        if (sess != nullptr) {
            if (sess->source != nullptr) {
                wl_event_source_remove(sess->source);
                sess->source = nullptr;
            }
            delete sess;
        }
    }
    core->alloc_sessions.clear();
    if (!core->alloc_socket_path.empty()) {
        (void)::unlink(core->alloc_socket_path.c_str());
        core->alloc_socket_path.clear();
    }
    if (core->wakeup_source != nullptr) {
        wl_event_source_remove(core->wakeup_source);
        core->wakeup_source = nullptr;
    }
    for (wc_fd_watch* w : core->fd_watches) {
        if (w != nullptr) {
            if (w->source != nullptr) {
                wl_event_source_remove(w->source);
                w->source = nullptr;
            }
            delete w;
        }
    }
    core->fd_watches.clear();
    if (core->display != nullptr) {
        wl_display_destroy_clients(core->display);
    }
    if (core->subcompositor_global != nullptr) {
        wl_global_destroy(core->subcompositor_global);
        core->subcompositor_global = nullptr;
    }
    if (core->output_global != nullptr) {
        wl_global_destroy(core->output_global);
        core->output_global = nullptr;
    }
    core->loop = nullptr;
    delete core;
}

WC_EXPORT wc_status_t wc_start(wc_core_t* core) {
    if (core == nullptr || core->loop == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    const std::thread::id self_id = std::this_thread::get_id();
    if (self_id != std::thread::id{} &&
        self_id == core->loop_thread_id.load(std::memory_order_acquire)) {
        return WC_ERR_STATE;
    }
    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState prev =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (prev != wc::CoreLifecycleState::kCreated &&
        prev != wc::CoreLifecycleState::kStopped) {
        return WC_ERR_STATE;
    }
    core->lifecycle_state.store(wc::CoreLifecycleState::kStarting,
                                std::memory_order_release);

    if (core->loop_thread.joinable()) {
        core->stop_in_progress = true;
        std::thread stale_thread = std::move(core->loop_thread);
        life_lock.unlock();
        stale_thread.join();
        life_lock.lock();
        core->loop_thread_id.store(std::thread::id{}, std::memory_order_release);
        core->stop_in_progress = false;
        core->lifecycle_cv.notify_all();
        const wc::CoreLifecycleState cur_after_join =
            core->lifecycle_state.load(std::memory_order_acquire);
        if (cur_after_join != wc::CoreLifecycleState::kStarting) {
            return WC_ERR_STATE;
        }
    }

    if (core->wakeup_source == nullptr) {
        core->wakeup_source = wl_event_loop_add_fd(
            core->loop, core->wakeup.fd(), WL_EVENT_READABLE,
            on_wakeup_event, core);
        if (core->wakeup_source == nullptr) {
            core->lifecycle_state.store(prev, std::memory_order_release);
            return WC_ERR_IO;
        }
    }

    if (core->alloc_listen_source == nullptr && core->alloc_listen_fd.valid()) {
        core->alloc_listen_source = wl_event_loop_add_fd(
            core->loop, core->alloc_listen_fd.get(), WL_EVENT_READABLE,
            on_alloc_listen_event, core);
    }

    {
        std::lock_guard<std::mutex> in_lock(core->input_push_mtx);
        core->input_ring.clear();
    }
    {
        std::lock_guard<std::mutex> txt_lock(core->text_queue_mtx);
        core->text_queue.clear();
    }

    {
        std::lock_guard<std::mutex> push_lock(core->cmd_push_mtx);
        core->stop_requested.store(false, std::memory_order_release);
        core->running.store(true, std::memory_order_release);
        core->lifecycle_state.store(wc::CoreLifecycleState::kRunning,
                                    std::memory_order_release);
    }
    core->loop_thread = std::thread(event_loop_thread_main, core);
    return WC_OK;
}

WC_EXPORT void wc_stop(wc_core_t* core) {
    if (core == nullptr) {
        return;
    }
    const std::thread::id self_id = std::this_thread::get_id();
    if (self_id != std::thread::id{} &&
        self_id == core->loop_thread_id.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> push_lock(core->cmd_push_mtx);
        if (!core->stop_requested.exchange(true, std::memory_order_acq_rel)) {
            wc::CoreCommand cmd{};
            cmd.type = wc::CoreCommandType::kStop;
            (void)core->cmd_ring.push(cmd);
        }
        core->wakeup.notify();
        return;
    }

    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state == wc::CoreLifecycleState::kCreated ||
        state == wc::CoreLifecycleState::kStopped ||
        state == wc::CoreLifecycleState::kDestroyed) {
        if (core->loop_thread.joinable()) {
            core->stop_in_progress = true;
            std::thread thread_to_join = std::move(core->loop_thread);
            life_lock.unlock();
            thread_to_join.join();
            life_lock.lock();
            core->loop_thread_id.store(std::thread::id{}, std::memory_order_release);
            core->stop_in_progress = false;
            core->lifecycle_cv.notify_all();
        }
        return;
    }

    core->stop_in_progress = true;
    {
        std::lock_guard<std::mutex> push_lock(core->cmd_push_mtx);
        core->lifecycle_state.store(wc::CoreLifecycleState::kStopping,
                                    std::memory_order_release);
        if (!core->stop_requested.exchange(true, std::memory_order_acq_rel)) {
            wc::CoreCommand cmd{};
            cmd.type = wc::CoreCommandType::kStop;
            (void)core->cmd_ring.push(cmd);
        }
        core->wakeup.notify();
    }
    {
        std::lock_guard<std::mutex> in_lock(core->input_push_mtx);
        (void)in_lock;
    }
    {
        std::lock_guard<std::mutex> txt_lock(core->text_queue_mtx);
        (void)txt_lock;
    }

    std::thread thread_to_join = std::move(core->loop_thread);
    life_lock.unlock();
    if (thread_to_join.joinable()) {
        thread_to_join.join();
    }
    life_lock.lock();
    core->loop_thread_id.store(std::thread::id{}, std::memory_order_release);
    core->running.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> in_lock(core->input_push_mtx);
        core->input_ring.clear();
    }
    {
        std::lock_guard<std::mutex> txt_lock(core->text_queue_mtx);
        core->text_queue.clear();
    }
    core->lifecycle_state.store(wc::CoreLifecycleState::kStopped,
                                std::memory_order_release);
    core->stop_in_progress = false;
    core->lifecycle_cv.notify_all();
}

WC_EXPORT wc_status_t wc_set_native_window(wc_core_t* core,
                                 ANativeWindow* window,
                                 uint32_t width,
                                 uint32_t height,
                                 uint32_t refresh_mhz) {
    if (core == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    if (std::this_thread::get_id() == core->loop_thread_id.load(std::memory_order_acquire)) {
        return core->renderer.set_window(window, width, height);
    }
    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state == wc::CoreLifecycleState::kCreated ||
        state == wc::CoreLifecycleState::kStopped) {
        return core->renderer.set_window(window, width, height);
    }
    if (state != wc::CoreLifecycleState::kRunning) {
        return WC_ERR_STATE;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kSetNativeWindow;
    cmd.window = window;
    cmd.width = width;
    cmd.height = height;
    cmd.refresh_mhz = refresh_mhz;
    return push_sync_command(core, cmd);
}

WC_EXPORT wc_status_t wc_set_surface_control(wc_core_t* core,
                                   ASurfaceControl* surface_control,
                                   ANativeWindow* window,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t dst_width,
                                   uint32_t dst_height,
                                   uint32_t refresh_mhz,
                                   bool hdr_enabled) {
    if (core == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    if (std::this_thread::get_id() == core->loop_thread_id.load(std::memory_order_acquire)) {
        return core->renderer.set_surface_control(
            surface_control, window, width, height,
            dst_width, dst_height, refresh_mhz, hdr_enabled);
    }
    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state == wc::CoreLifecycleState::kCreated ||
        state == wc::CoreLifecycleState::kStopped) {
        return core->renderer.set_surface_control(
            surface_control, window, width, height,
            dst_width, dst_height, refresh_mhz, hdr_enabled);
    }
    if (state != wc::CoreLifecycleState::kRunning) {
        return WC_ERR_STATE;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kSetSurfaceControl;
    cmd.surface_control = surface_control;
    cmd.window = window;
    cmd.width = width;
    cmd.height = height;
    cmd.dst_width = dst_width;
    cmd.dst_height = dst_height;
    cmd.refresh_mhz = refresh_mhz;
    cmd.hdr_enabled = hdr_enabled;
    return push_sync_command(core, cmd);
}

WC_EXPORT wc_status_t wc_resize_output(wc_core_t* core,
                             uint32_t width,
                             uint32_t height,
                             uint32_t refresh_mhz) {
    if (core == nullptr || width == 0 || height == 0) {
        return WC_ERR_INVALID_ARG;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kResizeOutput;
    cmd.width = width;
    cmd.height = height;
    cmd.refresh_mhz = refresh_mhz;
    return push_command(core, cmd);
}

WC_EXPORT wc_status_t wc_set_output_viewport(wc_core_t* core,
                                             uint32_t dst_width,
                                             uint32_t dst_height) {
    if (core == nullptr || dst_width == 0U || dst_height == 0U) {
        return WC_ERR_INVALID_ARG;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kSetOutputViewport;
    cmd.dst_width = dst_width;
    cmd.dst_height = dst_height;
    return push_command(core, cmd);
}

WC_EXPORT wc_status_t wc_set_output_scale(wc_core_t* core, uint32_t scale_120) {
    if (core == nullptr || scale_120 == 0U) {
        return WC_ERR_INVALID_ARG;
    }
    if (scale_120 < 60U) {
        scale_120 = 60U;
    } else if (scale_120 > 480U) {
        scale_120 = 480U;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kSetOutputScale;
    cmd.width = scale_120;
    return push_command(core, cmd);
}

WC_EXPORT wc_status_t wc_adopt_client_fd(wc_core_t* core, int client_fd) {
    if (core == nullptr || client_fd < 0) {
        return WC_ERR_INVALID_ARG;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kAdoptClientFd;
    cmd.client_fd = client_fd;
    return push_command(core, cmd);
}

WC_EXPORT wc_status_t wc_post_input(wc_core_t* core, const wc_input_event_t* ev) {
    if (core == nullptr || ev == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> lock(core->input_push_mtx);
        if (core->lifecycle_state.load(std::memory_order_acquire) !=
            wc::CoreLifecycleState::kRunning) {
            return WC_ERR_STATE;
        }
        if (!core->input_ring.push(*ev)) {
            return WC_ERR_QUEUE_FULL;
        }
    }
    core->wakeup.notify();
    return WC_OK;
}

WC_EXPORT wc_status_t wc_post_text_utf8(wc_core_t* core, const char* utf8, size_t len) {
    if (core == nullptr || (utf8 == nullptr && len > 0)) {
        return WC_ERR_INVALID_ARG;
    }
    if (len == 0U) {
        std::lock_guard<std::mutex> lock(core->text_queue_mtx);
        if (core->lifecycle_state.load(std::memory_order_acquire) !=
            wc::CoreLifecycleState::kRunning) {
            return WC_ERR_STATE;
        }
        return WC_OK;
    }
    {
        std::lock_guard<std::mutex> lock(core->text_queue_mtx);
        if (core->lifecycle_state.load(std::memory_order_acquire) !=
            wc::CoreLifecycleState::kRunning) {
            return WC_ERR_STATE;
        }
        if (core->text_queue.size() >= 64U) {
            return WC_ERR_QUEUE_FULL;
        }
        wc::PendingTextPayload item{};
        item.kind = wc::TextPayloadKind::kTextInput;
        item.utf8.assign(utf8, len);
        core->text_queue.push_back(std::move(item));
    }
    core->wakeup.notify();
    return WC_OK;
}

WC_EXPORT wc_status_t wc_post_clipboard_utf8(wc_core_t* core,
                                   const char* utf8,
                                   size_t len) {
    if (core == nullptr || (utf8 == nullptr && len > 0)) {
        return WC_ERR_INVALID_ARG;
    }
    {
        std::lock_guard<std::mutex> lock(core->text_queue_mtx);
        if (core->lifecycle_state.load(std::memory_order_acquire) !=
            wc::CoreLifecycleState::kRunning) {
            return WC_ERR_STATE;
        }
        if (core->text_queue.size() >= 64U) {
            return WC_ERR_QUEUE_FULL;
        }
        wc::PendingTextPayload item{};
        item.kind = wc::TextPayloadKind::kClipboard;
        if (utf8 != nullptr && len > 0U) {
            item.utf8.assign(utf8, len);
        }
        core->text_queue.push_back(std::move(item));
    }
    core->wakeup.notify();
    return WC_OK;
}

WC_EXPORT wc_status_t wc_reset_input_state(wc_core_t* core) {
    if (core == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kResetInput;
    return push_command(core, cmd);
}

WC_EXPORT wc_status_t wc_disconnect_client(wc_core_t* core) {
    if (core == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kDisconnectClient;
    return push_command(core, cmd);
}

WC_EXPORT int32_t wc_get_client_pid(const wc_core_t* core) {
    if (core == nullptr) {
        return -1;
    }
    return core->active_client_pid.load(std::memory_order_acquire);
}

WC_EXPORT wc_fd_watch_t* wc_watch_fd(wc_core_t* core,
                                     int fd,
                                     uint32_t mask,
                                     wc_fd_callback_t cb,
                                     void* userdata) {
    if (core == nullptr || core->loop == nullptr || fd < 0 || cb == nullptr) {
        return nullptr;
    }
    auto* watch = new (std::nothrow) wc_fd_watch();
    if (watch == nullptr) {
        return nullptr;
    }
    watch->core = core;
    watch->fd = fd;
    watch->mask = mask;
    watch->cb = cb;
    watch->userdata = userdata;

    if (std::this_thread::get_id() == core->loop_thread_id.load(std::memory_order_acquire)) {
        if (attach_fd_watch(core, watch) != WC_OK) {
            delete watch;
            return nullptr;
        }
        return watch;
    }

    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state == wc::CoreLifecycleState::kCreated ||
        state == wc::CoreLifecycleState::kStopped) {
        if (attach_fd_watch(core, watch) != WC_OK) {
            delete watch;
            return nullptr;
        }
        return watch;
    }
    if (state != wc::CoreLifecycleState::kRunning) {
        delete watch;
        return nullptr;
    }

    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kWatchFd;
    cmd.fd_watch = watch;
    if (push_sync_command(core, cmd) != WC_OK) {
        delete watch;
        return nullptr;
    }
    return watch;
}

WC_EXPORT wc_status_t wc_update_watch_fd(wc_core_t* core,
                                         wc_fd_watch_t* watch,
                                         uint32_t mask) {
    if (core == nullptr || watch == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    if (std::this_thread::get_id() == core->loop_thread_id.load(std::memory_order_acquire)) {
        return update_fd_watch(watch, mask);
    }
    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state == wc::CoreLifecycleState::kCreated ||
        state == wc::CoreLifecycleState::kStopped) {
        return update_fd_watch(watch, mask);
    }
    if (state != wc::CoreLifecycleState::kRunning) {
        return WC_ERR_STATE;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kUpdateWatchFd;
    cmd.fd_watch = watch;
    cmd.width = mask;
    return push_sync_command(core, cmd);
}

WC_EXPORT void wc_unwatch_fd(wc_core_t* core, wc_fd_watch_t* watch) {
    if (core == nullptr || watch == nullptr) {
        return;
    }
    if (std::this_thread::get_id() == core->loop_thread_id.load(std::memory_order_acquire)) {
        detach_fd_watch(core, watch);
        return;
    }
    std::unique_lock<std::mutex> life_lock(core->lifecycle_mtx);
    core->lifecycle_cv.wait(life_lock, [core]() noexcept {
        return !core->stop_in_progress;
    });
    const wc::CoreLifecycleState state =
        core->lifecycle_state.load(std::memory_order_acquire);
    if (state == wc::CoreLifecycleState::kCreated ||
        state == wc::CoreLifecycleState::kStopped) {
        detach_fd_watch(core, watch);
        return;
    }
    if (state != wc::CoreLifecycleState::kRunning) {
        return;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kUnwatchFd;
    cmd.fd_watch = watch;
    (void)push_sync_command(core, cmd);
}

}  // extern "C"
