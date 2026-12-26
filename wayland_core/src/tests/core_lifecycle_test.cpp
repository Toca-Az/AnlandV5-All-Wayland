#include "wayland_core.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

struct TestState {
    std::mutex mtx{};
    std::condition_variable cv{};
    bool connected{false};
    bool disconnected{false};
    uint64_t session_id{0};
};

void on_connected(void* userdata, uint64_t session_id) noexcept {
    auto* st = static_cast<TestState*>(userdata);
    if (st == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(st->mtx);
    st->connected = true;
    st->session_id = session_id;
    st->cv.notify_all();
}

void on_disconnected(void* userdata,
                     uint64_t /*session_id*/,
                     wc_disconnect_reason_t /*reason*/) noexcept {
    auto* st = static_cast<TestState*>(userdata);
    if (st == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(st->mtx);
    st->disconnected = true;
    st->cv.notify_all();
}

bool test_start_stop_cycle() noexcept {
    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 1280U;
    cfg.height_px = 720U;
    cfg.refresh_mhz = 60000U;
    cfg.physical_width_mm = 200;
    cfg.physical_height_mm = 120;

    wc_core_t* core = wc_create(&cfg);
    if (core == nullptr) {
        std::fprintf(stderr, "wc_create failed\n");
        return false;
    }
    if (wc_start(core) != WC_OK) {
        std::fprintf(stderr, "first wc_start failed\n");
        wc_destroy(core);
        return false;
    }
    wc_stop(core);
    if (wc_start(core) != WC_OK) {
        std::fprintf(stderr, "second wc_start failed\n");
        wc_destroy(core);
        return false;
    }
    /* Implicit wc_stop inside wc_destroy */
    wc_destroy(core);
    return true;
}

bool test_client_adopt_and_disconnect() noexcept {
    TestState st{};
    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 1920U;
    cfg.height_px = 1080U;
    cfg.refresh_mhz = 60000U;
    cfg.physical_width_mm = 250;
    cfg.physical_height_mm = 150;
    cfg.callbacks.on_client_connected = on_connected;
    cfg.callbacks.on_client_disconnected = on_disconnected;
    cfg.userdata = &st;

    wc_core_t* core = wc_create(&cfg);
    if (core == nullptr) {
        std::fprintf(stderr, "wc_create failed in client test\n");
        return false;
    }
    if (wc_start(core) != WC_OK) {
        std::fprintf(stderr, "wc_start failed in client test\n");
        wc_destroy(core);
        return false;
    }

    int sv[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        std::fprintf(stderr, "socketpair failed\n");
        wc_destroy(core);
        return false;
    }

    if (wc_adopt_client_fd(core, sv[0]) != WC_OK) {
        std::fprintf(stderr, "wc_adopt_client_fd failed\n");
        ::close(sv[0]);
        ::close(sv[1]);
        wc_destroy(core);
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(st.mtx);
        if (!st.cv.wait_for(lock, std::chrono::seconds(2),
                            [&st]() noexcept { return st.connected; })) {
            std::fprintf(stderr, "timed out waiting for client connect\n");
            ::close(sv[1]);
            wc_destroy(core);
            return false;
        }
    }

    (void)wc_resize_output(core, 1600U, 900U, 120000U);
    (void)wc_set_output_scale(core, 180U);

    wc_input_event_t ev{};
    ev.type = WC_INPUT_KEY;
    ev.time_msec = 10U;
    ev.u.key.code = 30;
    ev.u.key.value = 1;
    (void)wc_post_input(core, &ev);

    ev.u.key.value = 0;
    (void)wc_post_input(core, &ev);
    (void)wc_post_text_utf8(core, "hello", 5U);
    (void)wc_post_clipboard_utf8(core, "clip", 4U);
    (void)wc_reset_input_state(core);

    ::close(sv[1]);

    {
        std::unique_lock<std::mutex> lock(st.mtx);
        if (!st.cv.wait_for(lock, std::chrono::seconds(2),
                            [&st]() noexcept { return st.disconnected; })) {
            std::fprintf(stderr, "timed out waiting for client disconnect\n");
            wc_destroy(core);
            return false;
        }
    }

    wc_destroy(core);
    return true;
}

struct SelfStopState {
    std::mutex mtx{};
    std::condition_variable cv{};
    wc_core_t* core{nullptr};
    bool callback_called{false};
};

void on_connected_stop_self(void* userdata, uint64_t session_id) noexcept {
    auto* state = static_cast<SelfStopState*>(userdata);
    (void)session_id;
    if (state == nullptr) {
        return;
    }
    if (state->core != nullptr) {
        /* Calling wc_destroy from the event loop thread must be a safe no-op. */
        wc_destroy(state->core);
        wc_stop(state->core);
    }
    std::lock_guard<std::mutex> lock(state->mtx);
    state->callback_called = true;
    state->cv.notify_all();
}

bool test_concurrent_stop_and_commands() noexcept {
    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 1280U;
    cfg.height_px = 720U;
    cfg.refresh_mhz = 60000U;
    cfg.physical_width_mm = 200;
    cfg.physical_height_mm = 120;

    wc_core_t* core = wc_create(&cfg);
    if (core == nullptr) {
        std::fprintf(stderr, "wc_create failed in concurrent stop test\n");
        return false;
    }

    for (int iter = 0; iter < 5; ++iter) {
        if (wc_start(core) != WC_OK) {
            std::fprintf(stderr, "wc_start failed in iter %d\n", iter);
            wc_destroy(core);
            return false;
        }
        /* Double start must return WC_ERR_STATE */
        if (wc_start(core) != WC_ERR_STATE) {
            std::fprintf(stderr, "double wc_start did not return WC_ERR_STATE\n");
            wc_destroy(core);
            return false;
        }

        std::thread stopper1([core]() noexcept { wc_stop(core); });
        std::thread stopper2([core]() noexcept { wc_stop(core); });
        std::thread poster([core]() noexcept {
            for (int i = 0; i < 20; ++i) {
                (void)wc_resize_output(core, 1280U, 720U, 60000U);
                (void)wc_set_output_scale(core, 120U);
                (void)wc_reset_input_state(core);
            }
        });
        stopper1.join();
        stopper2.join();
        poster.join();

        /* Async commands submitted after stop must be rejected */
        if (wc_resize_output(core, 800U, 600U, 60000U) != WC_ERR_STATE) {
            std::fprintf(stderr, "wc_resize_output after stop should return WC_ERR_STATE\n");
            wc_destroy(core);
            return false;
        }
        /* Window/surface clear in stopped state must succeed synchronously */
        if (wc_set_native_window(core, nullptr, 800U, 600U, 60000U) != WC_OK ||
            wc_set_surface_control(core, nullptr, nullptr, 800U, 600U,
                                   800U, 600U, 60000U, false) != WC_OK) {
            std::fprintf(stderr, "wc_set_native_window/surface_control in stopped state failed\n");
            wc_destroy(core);
            return false;
        }
        int sv[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
            if (wc_adopt_client_fd(core, sv[0]) != WC_ERR_STATE) {
                std::fprintf(stderr, "wc_adopt_client_fd after stop should return WC_ERR_STATE\n");
                ::close(sv[1]);
                wc_destroy(core);
                return false;
            }
            ::close(sv[0]);
            ::close(sv[1]);
        }
    }

    wc_destroy(core);
    return true;
}

bool test_self_thread_stop_in_callback() noexcept {
    SelfStopState state{};
    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 1280U;
    cfg.height_px = 720U;
    cfg.refresh_mhz = 60000U;
    cfg.physical_width_mm = 200;
    cfg.physical_height_mm = 120;
    cfg.callbacks.on_client_connected = on_connected_stop_self;
    cfg.userdata = &state;

    state.core = wc_create(&cfg);
    if (state.core == nullptr) {
        std::fprintf(stderr, "wc_create failed in self-stop test\n");
        return false;
    }
    if (wc_start(state.core) != WC_OK) {
        std::fprintf(stderr, "wc_start failed in self-stop test\n");
        wc_destroy(state.core);
        return false;
    }

    int sv[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        wc_destroy(state.core);
        return false;
    }
    if (wc_adopt_client_fd(state.core, sv[0]) != WC_OK) {
        ::close(sv[0]);
        ::close(sv[1]);
        wc_destroy(state.core);
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(state.mtx);
        const bool ok = state.cv.wait_for(
            lock, std::chrono::seconds(2),
            [&state]() { return state.callback_called; });
        if (!ok) {
            std::fprintf(stderr, "on_connected_stop_self was not invoked\n");
            ::close(sv[1]);
            wc_destroy(state.core);
            return false;
        }
    }

    wc_stop(state.core);
    ::close(sv[1]);
    wc_destroy(state.core);
    return true;
}

bool test_concurrent_stop_and_unwatch() noexcept {
    struct WatchState {
        std::atomic<bool> freed{false};
        std::atomic<bool> uaf_detected{false};
    };

    auto watch_cb = [](int fd, uint32_t /*mask*/, void* userdata) noexcept {
        auto* ws = static_cast<WatchState*>(userdata);
        char buf[16];
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        (void)n;
        if (ws->freed.load(std::memory_order_acquire)) {
            ws->uaf_detected.store(true, std::memory_order_release);
        }
    };

    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 640U;
    cfg.height_px = 480U;
    cfg.refresh_mhz = 60000U;

    for (int iter = 0; iter < 50; ++iter) {
        wc_core_t* core = wc_create(&cfg);
        if (core == nullptr || wc_start(core) != WC_OK) {
            wc_destroy(core);
            return false;
        }
        int pipes[2]{-1, -1};
        if (::pipe(pipes) != 0) {
            wc_destroy(core);
            return false;
        }
        WatchState ws{};
        wc_fd_watch_t* watch = wc_watch_fd(core, pipes[0], WC_EVENT_READABLE, watch_cb, &ws);
        if (watch == nullptr) {
            ::close(pipes[0]);
            ::close(pipes[1]);
            wc_destroy(core);
            return false;
        }
        const char byte = 'x';
        if (::write(pipes[1], &byte, 1) != 1) {
            wc_unwatch_fd(core, watch);
            ::close(pipes[0]);
            ::close(pipes[1]);
            wc_stop(core);
            wc_destroy(core);
            return false;
        }

        std::thread stopper([core]() noexcept { wc_stop(core); });
        std::thread unwatcher([core, watch, &ws]() noexcept {
            wc_unwatch_fd(core, watch);
            ws.freed.store(true, std::memory_order_release);
        });
        stopper.join();
        unwatcher.join();

        ::close(pipes[0]);
        ::close(pipes[1]);
        wc_destroy(core);
        if (ws.uaf_detected.load(std::memory_order_acquire)) {
            std::fprintf(stderr, "watch callback ran after wc_unwatch_fd returned\n");
            return false;
        }
    }
    return true;
}

bool test_post_rejected_when_stopped() noexcept {
    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 640U;
    cfg.height_px = 480U;
    cfg.refresh_mhz = 60000U;
    wc_core_t* core = wc_create(&cfg);
    if (core == nullptr) {
        return false;
    }

    wc_input_event_t ev{};
    ev.type = WC_INPUT_KEY;
    ev.u.key.code = 30;
    ev.u.key.value = 1;

    if (wc_post_input(core, &ev) != WC_ERR_STATE ||
        wc_post_text_utf8(core, "hi", 2U) != WC_ERR_STATE ||
        wc_post_text_utf8(core, "", 0U) != WC_ERR_STATE ||
        wc_post_clipboard_utf8(core, "clip", 4U) != WC_ERR_STATE) {
        std::fprintf(stderr, "post calls must fail with WC_ERR_STATE before wc_start\n");
        wc_destroy(core);
        return false;
    }

    if (wc_start(core) != WC_OK) {
        wc_destroy(core);
        return false;
    }
    std::atomic<bool> stop_flag{false};
    std::thread poster([core, &ev, &stop_flag]() noexcept {
        while (!stop_flag.load(std::memory_order_acquire)) {
            (void)wc_post_input(core, &ev);
            (void)wc_post_text_utf8(core, "abc", 3U);
            (void)wc_post_clipboard_utf8(core, "xyz", 3U);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    wc_stop(core);
    stop_flag.store(true, std::memory_order_release);
    poster.join();

    if (wc_post_input(core, &ev) != WC_ERR_STATE ||
        wc_post_text_utf8(core, "hi", 2U) != WC_ERR_STATE ||
        wc_post_clipboard_utf8(core, "clip", 4U) != WC_ERR_STATE) {
        std::fprintf(stderr, "post calls must fail with WC_ERR_STATE after wc_stop\n");
        wc_destroy(core);
        return false;
    }
    wc_destroy(core);
    return true;
}

}  // namespace

int main() {
    if (!test_start_stop_cycle()) {
        return 1;
    }
    if (!test_client_adopt_and_disconnect()) {
        return 1;
    }
    if (!test_concurrent_stop_and_commands()) {
        return 1;
    }
    if (!test_self_thread_stop_in_callback()) {
        return 1;
    }
    if (!test_concurrent_stop_and_unwatch()) {
        return 1;
    }
    if (!test_post_rejected_when_stopped()) {
        return 1;
    }
    return 0;
}
