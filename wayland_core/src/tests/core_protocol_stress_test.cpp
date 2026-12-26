#include "wayland_core.h"

#include "linux-explicit-synchronization-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>

namespace {

struct ServerState {
    std::mutex mtx{};
    std::condition_variable cv{};
    bool connected{false};
    bool disconnected{false};
    bool first_frame{false};
    uint32_t frame_w{0};
    uint32_t frame_h{0};
};

void on_connected(void* userdata, uint64_t /*session_id*/) noexcept {
    auto* st = static_cast<ServerState*>(userdata);
    if (st == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(st->mtx);
    st->connected = true;
    st->cv.notify_all();
}

void on_disconnected(void* userdata,
                     uint64_t /*session_id*/,
                     wc_disconnect_reason_t /*reason*/) noexcept {
    auto* st = static_cast<ServerState*>(userdata);
    if (st == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(st->mtx);
    st->disconnected = true;
    st->cv.notify_all();
}

void on_first_frame(void* userdata, uint32_t width, uint32_t height) noexcept {
    auto* st = static_cast<ServerState*>(userdata);
    if (st == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(st->mtx);
    st->first_frame = true;
    st->frame_w = width;
    st->frame_h = height;
    st->cv.notify_all();
}

struct ClientGlobals {
    wl_compositor* compositor{nullptr};
    wl_shm* shm{nullptr};
    wl_seat* seat{nullptr};
    xdg_wm_base* wm_base{nullptr};
    zwp_linux_explicit_synchronization_v1* explicit_sync{nullptr};
    bool configured{false};
};

void on_registry_global(void* data,
                        wl_registry* registry,
                        uint32_t name,
                        const char* interface,
                        uint32_t version) noexcept {
    auto* g = static_cast<ClientGlobals*>(data);
    if (g == nullptr || interface == nullptr) {
        return;
    }
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        const uint32_t v = version < 4U ? version : 4U;
        g->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, v));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        g->shm = static_cast<wl_shm*>(
            wl_registry_bind(registry, name, &wl_shm_interface, 1U));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        const uint32_t v = version < 5U ? version : 5U;
        g->seat = static_cast<wl_seat*>(
            wl_registry_bind(registry, name, &wl_seat_interface, v));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        const uint32_t v = version < 2U ? version : 2U;
        g->wm_base = static_cast<xdg_wm_base*>(
            wl_registry_bind(registry, name, &xdg_wm_base_interface, v));
    } else if (std::strcmp(interface, zwp_linux_explicit_synchronization_v1_interface.name) == 0) {
        const uint32_t v = version < 2U ? version : 2U;
        g->explicit_sync = static_cast<zwp_linux_explicit_synchronization_v1*>(
            wl_registry_bind(registry, name,
                             &zwp_linux_explicit_synchronization_v1_interface, v));
    }
}

void on_registry_remove(void* /*data*/, wl_registry* /*reg*/, uint32_t /*name*/) noexcept {}

const wl_registry_listener kRegistryListener = {
    on_registry_global,
    on_registry_remove,
};

void on_wm_ping(void* /*data*/, xdg_wm_base* wm_base, uint32_t serial) noexcept {
    xdg_wm_base_pong(wm_base, serial);
}

const xdg_wm_base_listener kWmBaseListener = {
    on_wm_ping,
};

void on_xdg_surface_configure(void* data,
                              xdg_surface* xdg_surf,
                              uint32_t serial) noexcept {
    xdg_surface_ack_configure(xdg_surf, serial);
    auto* g = static_cast<ClientGlobals*>(data);
    if (g != nullptr) {
        g->configured = true;
    }
}

const xdg_surface_listener kXdgSurfaceListener = {
    on_xdg_surface_configure,
};

void on_toplevel_configure(void* /*data*/,
                           xdg_toplevel* /*top*/,
                           int32_t /*w*/,
                           int32_t /*h*/,
                           wl_array* /*states*/) noexcept {}

void on_toplevel_close(void* /*data*/, xdg_toplevel* /*top*/) noexcept {}

void on_toplevel_configure_bounds(void* /*data*/,
                                  xdg_toplevel* /*top*/,
                                  int32_t /*w*/,
                                  int32_t /*h*/) noexcept {}

void on_toplevel_wm_capabilities(void* /*data*/,
                                 xdg_toplevel* /*top*/,
                                 wl_array* /*caps*/) noexcept {}

const xdg_toplevel_listener kToplevelListener = {
    on_toplevel_configure,
    on_toplevel_close,
    on_toplevel_configure_bounds,
    on_toplevel_wm_capabilities,
};

int create_shm_fd(size_t size) noexcept {
    int fd = ::memfd_create("wc_test_shm", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

}  // namespace

int main() {
    ServerState srv{};
    wc_config_t cfg{};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 640U;
    cfg.height_px = 480U;
    cfg.refresh_mhz = 60000U;
    cfg.physical_width_mm = 150;
    cfg.physical_height_mm = 100;
    cfg.callbacks.on_client_connected = on_connected;
    cfg.callbacks.on_client_disconnected = on_disconnected;
    cfg.callbacks.on_first_frame = on_first_frame;
    cfg.userdata = &srv;

    wc_core_t* core = wc_create(&cfg);
    if (core == nullptr || wc_start(core) != WC_OK) {
        std::fprintf(stderr, "failed to create/start wc_core\n");
        wc_destroy(core);
        return 1;
    }

    int sv[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        std::fprintf(stderr, "socketpair failed\n");
        wc_destroy(core);
        return 1;
    }
    if (wc_adopt_client_fd(core, sv[0]) != WC_OK) {
        ::close(sv[0]);
        ::close(sv[1]);
        wc_destroy(core);
        return 1;
    }

    wl_display* client_dpy = wl_display_connect_to_fd(sv[1]);
    if (client_dpy == nullptr) {
        ::close(sv[1]);
        wc_destroy(core);
        return 1;
    }

    ClientGlobals g{};
    wl_registry* registry = wl_display_get_registry(client_dpy);
    wl_registry_add_listener(registry, &kRegistryListener, &g);
    wl_display_roundtrip(client_dpy);

    if (g.compositor == nullptr || g.shm == nullptr || g.wm_base == nullptr ||
        g.explicit_sync == nullptr) {
        std::fprintf(stderr, "missing expected globals\n");
        wl_registry_destroy(registry);
        wl_display_disconnect(client_dpy);
        wc_destroy(core);
        return 1;
    }

    xdg_wm_base_add_listener(g.wm_base, &kWmBaseListener, nullptr);

    wl_surface* surface = wl_compositor_create_surface(g.compositor);
    xdg_surface* xdg_surf = xdg_wm_base_get_xdg_surface(g.wm_base, surface);
    xdg_surface_add_listener(xdg_surf, &kXdgSurfaceListener, &g);
    xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(toplevel, &kToplevelListener, nullptr);
    xdg_toplevel_set_title(toplevel, "stress_test");
    wl_surface_commit(surface);
    wl_display_roundtrip(client_dpy);

    if (!g.configured) {
        std::fprintf(stderr, "xdg_surface did not receive configure\n");
        xdg_toplevel_destroy(toplevel);
        xdg_surface_destroy(xdg_surf);
        wl_surface_destroy(surface);
        wl_registry_destroy(registry);
        wl_display_disconnect(client_dpy);
        wc_destroy(core);
        return 1;
    }

    constexpr uint32_t kW = 64U;
    constexpr uint32_t kH = 64U;
    constexpr size_t kStride = kW * 4U;
    constexpr size_t kBufSize = kStride * kH;
    int shm_fd = create_shm_fd(kBufSize);
    if (shm_fd < 0) {
        std::fprintf(stderr, "create_shm_fd failed\n");
        wc_destroy(core);
        return 1;
    }
    wl_shm_pool* pool = wl_shm_create_pool(g.shm, shm_fd, static_cast<int32_t>(kBufSize));
    wl_buffer* buf = wl_shm_pool_create_buffer(
        pool, 0, kW, kH, static_cast<int32_t>(kStride), WL_SHM_FORMAT_ARGB8888);
    ::close(shm_fd);

    /* Attach & commit 10 SHM frames + exercise input & explicit sync resource destruction */
    wl_pointer* ptr = (g.seat != nullptr) ? wl_seat_get_pointer(g.seat) : nullptr;
    wl_keyboard* kbd = (g.seat != nullptr) ? wl_seat_get_keyboard(g.seat) : nullptr;
    zwp_linux_surface_synchronization_v1* surf_sync =
        zwp_linux_explicit_synchronization_v1_get_synchronization(g.explicit_sync, surface);

    for (int i = 0; i < 10; ++i) {
        wl_surface_attach(surface, buf, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, kW, kH);
        if (i == 5) {
            int efd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
            if (efd >= 0) {
                zwp_linux_surface_synchronization_v1_set_acquire_fence(surf_sync, efd);
                ::close(efd);
            }
            zwp_linux_buffer_release_v1* rel =
                zwp_linux_surface_synchronization_v1_get_release(surf_sync);
            zwp_linux_buffer_release_v1_destroy(rel);
        }
        wl_surface_commit(surface);
        wl_display_roundtrip(client_dpy);
    }

    {
        std::unique_lock<std::mutex> lock(srv.mtx);
        if (!srv.cv.wait_for(lock, std::chrono::seconds(2),
                             [&srv]() noexcept { return srv.first_frame; })) {
            std::fprintf(stderr, "timed out waiting for first_frame\n");
            return 1;
        }
    }

    wc_input_event_t ev{};
    ev.type = WC_INPUT_POINTER_MOTION_ABS;
    ev.time_msec = 20U;
    ev.u.motion.x = 32.0f;
    ev.u.motion.y = 32.0f;
    (void)wc_post_input(core, &ev);
    wl_display_roundtrip(client_dpy);

    /* Destroy surface while seat/sync may still reference it */
    zwp_linux_surface_synchronization_v1_destroy(surf_sync);
    xdg_toplevel_destroy(toplevel);
    xdg_surface_destroy(xdg_surf);
    wl_surface_destroy(surface);
    wl_buffer_destroy(buf);
    wl_shm_pool_destroy(pool);
    if (ptr != nullptr) wl_pointer_destroy(ptr);
    if (kbd != nullptr) wl_keyboard_destroy(kbd);
    xdg_wm_base_destroy(g.wm_base);
    zwp_linux_explicit_synchronization_v1_destroy(g.explicit_sync);
    wl_shm_destroy(g.shm);
    if (g.seat != nullptr) wl_seat_destroy(g.seat);
    wl_compositor_destroy(g.compositor);
    wl_registry_destroy(registry);
    wl_display_roundtrip(client_dpy);
    wl_display_disconnect(client_dpy);

    {
        std::unique_lock<std::mutex> lock(srv.mtx);
        if (!srv.cv.wait_for(lock, std::chrono::seconds(2),
                             [&srv]() noexcept { return srv.disconnected; })) {
            std::fprintf(stderr, "timed out waiting for disconnect\n");
            wc_destroy(core);
            return 1;
        }
    }

    wc_destroy(core);

    /* Regression test for BUG-04: destroy wl_surface before
     * zwp_linux_surface_synchronization_v1 and issue get_release on the
     * orphaned synchronization object. Server must post NO_SURFACE cleanly
     * without use-after-free. */
    {
        ServerState srv2{};
        wc_config_t cfg2{};
        cfg2.initial_listen_fd = -1;
        cfg2.width_px = 640U;
        cfg2.height_px = 480U;
        cfg2.refresh_mhz = 60000U;
        cfg2.callbacks.on_client_disconnected = on_disconnected;
        cfg2.userdata = &srv2;

        wc_core_t* core2 = wc_create(&cfg2);
        if (core2 == nullptr || wc_start(core2) != WC_OK) {
            wc_destroy(core2);
            return 1;
        }
        int sv2[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv2) != 0) {
            wc_destroy(core2);
            return 1;
        }
        if (wc_adopt_client_fd(core2, sv2[0]) != WC_OK) {
            ::close(sv2[0]);
            ::close(sv2[1]);
            wc_destroy(core2);
            return 1;
        }
        wl_display* dpy2 = wl_display_connect_to_fd(sv2[1]);
        if (dpy2 == nullptr) {
            ::close(sv2[1]);
            wc_destroy(core2);
            return 1;
        }
        ClientGlobals g2{};
        wl_registry* reg2 = wl_display_get_registry(dpy2);
        wl_registry_add_listener(reg2, &kRegistryListener, &g2);
        wl_display_roundtrip(dpy2);
        if (g2.compositor != nullptr && g2.explicit_sync != nullptr) {
            wl_surface* surf2 = wl_compositor_create_surface(g2.compositor);
            zwp_linux_surface_synchronization_v1* sync2 =
                zwp_linux_explicit_synchronization_v1_get_synchronization(
                    g2.explicit_sync, surf2);
            wl_display_roundtrip(dpy2);
            wl_surface_destroy(surf2);
            wl_display_roundtrip(dpy2);
            zwp_linux_buffer_release_v1* rel2 =
                zwp_linux_surface_synchronization_v1_get_release(sync2);
            (void)wl_display_roundtrip(dpy2);
            if (rel2 != nullptr) {
                zwp_linux_buffer_release_v1_destroy(rel2);
            }
            zwp_linux_surface_synchronization_v1_destroy(sync2);
        }
        if (g2.wm_base != nullptr) xdg_wm_base_destroy(g2.wm_base);
        if (g2.explicit_sync != nullptr) zwp_linux_explicit_synchronization_v1_destroy(g2.explicit_sync);
        if (g2.shm != nullptr) wl_shm_destroy(g2.shm);
        if (g2.seat != nullptr) wl_seat_destroy(g2.seat);
        if (g2.compositor != nullptr) wl_compositor_destroy(g2.compositor);
        wl_registry_destroy(reg2);
        wl_display_disconnect(dpy2);

        std::unique_lock<std::mutex> lock(srv2.mtx);
        (void)srv2.cv.wait_for(lock, std::chrono::seconds(2),
                               [&srv2]() noexcept { return srv2.disconnected; });
        lock.unlock();
        wc_destroy(core2);
    }
    return 0;
}
