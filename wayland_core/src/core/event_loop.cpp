#include "core_state.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

void set_cloexec_nonblock(int fd) noexcept {
    if (fd < 0) {
        return;
    }
    int flags = ::fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
    int status_flags = ::fcntl(fd, F_GETFL, 0);
    if (status_flags >= 0) {
        (void)::fcntl(fd, F_SETFL, status_flags | O_NONBLOCK);
    }
}

void on_output_resource_destroy(wl_resource* resource) noexcept {
    auto* core = static_cast<wc_core*>(wl_resource_get_user_data(resource));
    if (core != nullptr && core->output_resource == resource) {
        core->output_resource = nullptr;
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
        "Anland",
        "VirtualDisplay",
        WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(
        resource,
        WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        static_cast<int32_t>(core->output_width),
        static_cast<int32_t>(core->output_height),
        static_cast<int32_t>(core->output_refresh_mhz));
    if (wl_resource_get_version(resource) >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(resource, 1);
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
    core->output_resource = resource;
    send_output_state(core, resource);
}

void on_client_destroy(wl_listener* listener, void* /*data*/) noexcept {
    wc_core* core = wl_container_of(listener, core, client_destroy_listener);
    if (core == nullptr) {
        return;
    }
    uint64_t session_id = core->active_session_id;
    core->active_client = nullptr;
    core->active_session_id = 0;
    core->output_resource = nullptr;

    core->sync_mgr.on_client_disconnected();
    core->xdg_mgr.on_client_disconnected();
    core->dmabuf_mgr.on_client_disconnected();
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

void handle_adopt_client_fd(wc_core* core, int client_fd) noexcept {
    if (client_fd < 0) {
        return;
    }
    if (core->active_client != nullptr) {
        wl_client_destroy(core->active_client);
    }
    set_cloexec_nonblock(client_fd);
    wl_client* client = wl_client_create(core->display, client_fd);
    if (client == nullptr) {
        ::close(client_fd);
        return;
    }
    core->active_client = client;
    core->active_session_id = core->next_session_id++;
    wl_list_init(&core->client_destroy_listener.link);
    core->client_destroy_listener.notify = on_client_destroy;
    wl_client_add_destroy_listener(client, &core->client_destroy_listener);

    if (core->config.callbacks.on_client_connected != nullptr) {
        core->config.callbacks.on_client_connected(
            core->config.userdata, core->active_session_id);
    }
}

void process_commands(wc_core* core) noexcept {
    wc::CoreCommand cmd{};
    while (core->cmd_ring.pop(cmd)) {
        switch (cmd.type) {
            case wc::CoreCommandType::kSetNativeWindow: {
                wc_status_t st = core->renderer.set_window(
                    cmd.window, cmd.width, cmd.height);
                if (cmd.sync != nullptr) {
                    std::lock_guard<std::mutex> lock(cmd.sync->mtx);
                    cmd.sync->status = st;
                    cmd.sync->done = true;
                    cmd.sync->cv.notify_one();
                }
                break;
            }
            case wc::CoreCommandType::kResizeOutput: {
                core->output_width = cmd.width;
                core->output_height = cmd.height;
                core->output_refresh_mhz = cmd.refresh_mhz;
                if (core->output_resource != nullptr) {
                    send_output_state(core, core->output_resource);
                }
                core->xdg_mgr.request_resize(cmd.width, cmd.height);
                break;
            }
            case wc::CoreCommandType::kAdoptClientFd: {
                handle_adopt_client_fd(core, cmd.client_fd);
                break;
            }
            case wc::CoreCommandType::kResetInput: {
                break;
            }
            case wc::CoreCommandType::kStop: {
                core->stop_requested.store(true, std::memory_order_release);
                break;
            }
        }
    }
}

void process_inputs(wc_core* core) noexcept {
    wc_input_event_t ev{};
    while (core->input_ring.pop(ev)) {
        (void)ev;
    }
}

int on_wakeup_event(int /*fd*/, uint32_t /*mask*/, void* data) noexcept {
    auto* core = static_cast<wc_core*>(data);
    if (core == nullptr) {
        return 0;
    }
    (void)core->wakeup.drain();
    process_commands(core);
    process_inputs(core);
    return 0;
}

void event_loop_thread_main(wc_core* core) noexcept {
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
}

wc_status_t push_command(wc_core* core, const wc::CoreCommand& cmd) noexcept {
    if (!core->cmd_ring.push(cmd)) {
        return WC_ERR_QUEUE_FULL;
    }
    core->wakeup.notify();
    return WC_OK;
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
    core->output_width = cfg->width_px > 0 ? cfg->width_px : 1920;
    core->output_height = cfg->height_px > 0 ? cfg->height_px : 1080;
    core->output_refresh_mhz = cfg->refresh_mhz > 0 ? cfg->refresh_mhz : 60000;

    core->display = wl_display_create();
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

    core->output_global = wl_global_create(core->display, &wl_output_interface,
                                           4, core, bind_output);
    if (core->output_global == nullptr) {
        wc_destroy(core);
        return nullptr;
    }

    (void)core->renderer.init_display();
    auto formats = core->renderer.query_dmabuf_formats();

    if (!core->dmabuf_mgr.init(core->display, &core->renderer,
                               std::move(formats))) {
        wc_destroy(core);
        return nullptr;
    }
    if (!core->sync_mgr.init(core->display, core->loop, core)) {
        wc_destroy(core);
        return nullptr;
    }
    if (!core->xdg_mgr.init(core->display, core->output_global,
                            &core->dmabuf_mgr, &core->sync_mgr, core,
                            core->output_width, core->output_height)) {
        wc_destroy(core);
        return nullptr;
    }

    if (cfg->initial_listen_fd >= 0) {
        set_cloexec_nonblock(cfg->initial_listen_fd);
        if (wl_display_add_socket_fd(core->display, cfg->initial_listen_fd) < 0) {
            wc_destroy(core);
            return nullptr;
        }
    } else if (cfg->socket_path != nullptr && cfg->socket_path[0] != '\0') {
        if (wl_display_add_socket(core->display, cfg->socket_path) < 0) {
            wc_destroy(core);
            return nullptr;
        }
    }

    return core;
}

WC_EXPORT void wc_destroy(wc_core_t* core) {
    if (core == nullptr) {
        return;
    }
    wc_stop(core);
    if (core->wakeup_source != nullptr) {
        wl_event_source_remove(core->wakeup_source);
        core->wakeup_source = nullptr;
    }
    if (core->output_global != nullptr) {
        wl_global_destroy(core->output_global);
        core->output_global = nullptr;
    }
    if (core->display != nullptr) {
        wl_display_destroy(core->display);
        core->display = nullptr;
        core->loop = nullptr;
    }
    delete core;
}

WC_EXPORT wc_status_t wc_start(wc_core_t* core) {
    if (core == nullptr || core->loop == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    if (core->running.load(std::memory_order_acquire)) {
        return WC_ERR_STATE;
    }

    if (core->wakeup_source == nullptr) {
        core->wakeup_source = wl_event_loop_add_fd(
            core->loop, core->wakeup.fd(), WL_EVENT_READABLE,
            on_wakeup_event, core);
        if (core->wakeup_source == nullptr) {
            return WC_ERR_IO;
        }
    }

    core->stop_requested.store(false, std::memory_order_release);
    core->running.store(true, std::memory_order_release);
    core->loop_thread = std::thread(event_loop_thread_main, core);
    return WC_OK;
}

WC_EXPORT void wc_stop(wc_core_t* core) {
    if (core == nullptr) {
        return;
    }
    if (!core->running.load(std::memory_order_acquire)) {
        return;
    }
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kStop;
    (void)core->cmd_ring.push(cmd);
    core->stop_requested.store(true, std::memory_order_release);
    core->wakeup.notify();

    if (core->loop_thread.joinable()) {
        core->loop_thread.join();
    }
    core->running.store(false, std::memory_order_release);
}

WC_EXPORT wc_status_t wc_set_native_window(wc_core_t* core,
                                 ANativeWindow* window,
                                 uint32_t width,
                                 uint32_t height,
                                 uint32_t refresh_mhz) {
    if (core == nullptr) {
        return WC_ERR_INVALID_ARG;
    }
    if (!core->running.load(std::memory_order_acquire)) {
        return core->renderer.set_window(window, width, height);
    }
    wc::WindowSync sync{};
    wc::CoreCommand cmd{};
    cmd.type = wc::CoreCommandType::kSetNativeWindow;
    cmd.window = window;
    cmd.width = width;
    cmd.height = height;
    cmd.refresh_mhz = refresh_mhz;
    cmd.sync = &sync;

    wc_status_t st = push_command(core, cmd);
    if (st != WC_OK) {
        return st;
    }
    std::unique_lock<std::mutex> lock(sync.mtx);
    sync.cv.wait(lock, [&sync]() { return sync.done; });
    return sync.status;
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
    if (!core->input_ring.push(*ev)) {
        return WC_ERR_QUEUE_FULL;
    }
    core->wakeup.notify();
    return WC_OK;
}

WC_EXPORT wc_status_t wc_post_text_utf8(wc_core_t* core, const char* utf8, size_t len) {
    if (core == nullptr || (utf8 == nullptr && len > 0)) {
        return WC_ERR_INVALID_ARG;
    }
    return WC_OK;
}

WC_EXPORT wc_status_t wc_post_clipboard_utf8(wc_core_t* core,
                                   const char* utf8,
                                   size_t len) {
    if (core == nullptr || (utf8 == nullptr && len > 0)) {
        return WC_ERR_INVALID_ARG;
    }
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

}  // extern "C"
