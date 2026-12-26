#define _GNU_SOURCE
#include "camera_service_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "socket_utils.h"

/* ---------------------------------------------------------------
 * Client registry. clients_lock guards the array and every client's
 * busy/recording fields. A snapshot bumps busy on each client so worker
 * threads can use them without holding clients_lock across the (brief,
 * non-blocking) per-frame work; camera_release_client waits for busy==0.
 * --------------------------------------------------------------- */

static void registry_add_locked(struct camera_client *c)
{
    for (size_t i = 0; i < g_cam.clients_cap; i++) {
        if (!g_cam.clients[i]) { g_cam.clients[i] = c; return; }
    }
    size_t old = g_cam.clients_cap;
    size_t ncap = old ? old * 2 : 4;
    struct camera_client **n = realloc(g_cam.clients, ncap * sizeof(*n));
    if (!n) { LOGE("registry: realloc to %zu failed", ncap); return; }
    for (size_t i = old; i < ncap; i++) n[i] = NULL;
    n[old] = c;
    g_cam.clients = n;
    g_cam.clients_cap = ncap;
}

static void registry_remove_locked(struct camera_client *c)
{
    for (size_t i = 0; i < g_cam.clients_cap; i++)
        if (g_cam.clients[i] == c) { g_cam.clients[i] = NULL; return; }
}

static struct camera_client *registry_find_locked(void *owner)
{
    for (size_t i = 0; i < g_cam.clients_cap; i++)
        if (g_cam.clients[i] && g_cam.clients[i]->owner == owner)
            return g_cam.clients[i];
    return NULL;
}

struct camera_client **cam_snapshot_clients(int *out_n)
{
    pthread_mutex_lock(&g_cam.clients_lock);
    int n = 0;
    for (size_t i = 0; i < g_cam.clients_cap; i++)
        if (g_cam.clients[i]) n++;
    struct camera_client **arr = n ? malloc((size_t)n * sizeof(*arr)) : NULL;
    int k = 0;
    if (arr) {
        for (size_t i = 0; i < g_cam.clients_cap && k < n; i++)
            if (g_cam.clients[i]) { g_cam.clients[i]->busy++; arr[k++] = g_cam.clients[i]; }
    }
    pthread_mutex_unlock(&g_cam.clients_lock);
    *out_n = k;
    return arr;
}

void cam_release_snapshot(struct camera_client **arr, int n)
{
    if (!arr) return;
    pthread_mutex_lock(&g_cam.clients_lock);
    for (int i = 0; i < n; i++) arr[i]->busy--;
    pthread_cond_broadcast(&g_cam.clients_cond);
    pthread_mutex_unlock(&g_cam.clients_lock);
    free(arr);
}

static void send_stream(int sock, uint8_t type, uint8_t slot, uint16_t fmt,
                        uint32_t a, uint32_t b, int fd)
{
    struct cam_stream_msg m = { .type = type, .slot = slot, .fmt = fmt, .a = a, .b = b };
    struct iovec iov = { .iov_base = &m, .iov_len = sizeof(m) };
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } cmsg;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (fd >= 0) {
        msg.msg_control = cmsg.buf;
        msg.msg_controllen = sizeof(cmsg.buf);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
    }
    if (sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
        LOGE("stream: send type=%u failed: %s", type, strerror(errno));
}

void cam_frame_ready(struct camera_client *c, int cam, int slot, int w, int h, int fmt)
{
    send_stream(c->stream_local[cam], CAM_STREAM_READY, (uint8_t)slot,
                (uint16_t)fmt, (uint32_t)w, (uint32_t)h, -1);
}

/* ---------------------------------------------------------------
 * Recording-list membership. START_RECORD adds a client to camera cam's
 * list (opening the physical camera if it was the first); STOP / free /
 * release removes it (closing the camera when the list empties).
 * --------------------------------------------------------------- */

static void client_start_record(struct camera_client *c, int cam, int w, int h)
{
    if (cam < 0 || cam >= g_cam.num_cameras)
        return;
    bool first = false;
    pthread_mutex_lock(&g_cam.clients_lock);
    if (!c->recording[cam]) {
        c->recording[cam] = true;
        first = (++g_cam.rec_count[cam] == 1);
    }
    pthread_mutex_unlock(&g_cam.clients_lock);
    if (first) {
        /* First recorder: reset the shared slot state before the reader thread starts. */
        pthread_mutex_lock(&g_cam.slot_lock[cam]);
        g_cam.cur_slot[cam] = 0;
        g_cam.last_sent[cam] = 0;
        for (int s = 0; s < CAMERA_SLOTS; s++) g_cam.slot_pending[cam][s] = 0;
        pthread_mutex_unlock(&g_cam.slot_lock[cam]);
        cam_start_recording(cam, w, h);   /* on-demand: first recorder opens camera */
    }
}

static void client_stop_record(struct camera_client *c, int cam)
{
    if (cam < 0 || cam >= g_cam.num_cameras)
        return;
    bool last = false;
    pthread_mutex_lock(&g_cam.clients_lock);
    if (c->recording[cam]) {
        c->recording[cam] = false;
        last = (--g_cam.rec_count[cam] == 0);
    }
    pthread_mutex_unlock(&g_cam.clients_lock);
    if (last)
        cam_pause_recording(cam);   /* list empty: put camera in hot standby */
}

static void client_stop_all(struct camera_client *c)
{
    for (int cam = 0; cam < g_cam.num_cameras; cam++)
        client_stop_record(c, cam);
}

/* ---------------------------------------------------------------
 * Control + stream message handling (per client).
 * --------------------------------------------------------------- */

static void ctrl_handle_msg(struct camera_client *c,
                            const struct camera_ctrl_msg *hdr, const uint8_t *payload)
{
    switch (hdr->type) {
    case CAMERA_CTRL_GET_INFO: {
        _Alignas(uint16_t) uint8_t reply[sizeof(struct camera_ctrl_msg) + 1 + MAX_CAMERAS * 4];
        struct camera_ctrl_msg *rh = (struct camera_ctrl_msg *)reply;
        rh->type = CAMERA_CTRL_INFO_REPLY;
        rh->reserved = 0;
        uint8_t *pl = reply + sizeof(struct camera_ctrl_msg);
        int n = g_cam.num_cameras;
        pl[0] = (uint8_t)n;
        size_t off = 1;
        for (int i = 0; i < n; i++) {
            uint16_t w16 = (uint16_t)g_cam.max_w[i];
            uint16_t h16 = (uint16_t)g_cam.max_h[i];
            memcpy(pl + off, &w16, sizeof(w16)); off += sizeof(w16);
            memcpy(pl + off, &h16, sizeof(h16)); off += sizeof(h16);
        }
        rh->len = (uint16_t)off;
        if (send(c->ctrl_local, reply, sizeof(struct camera_ctrl_msg) + off, MSG_NOSIGNAL) < 0)
            LOGE("ctrl: INFO_REPLY send failed: %s", strerror(errno));
        break;
    }
    case CAMERA_CTRL_START_RECORD: {
        if (hdr->len < 5) { LOGE("ctrl: START_RECORD short payload (%u)", hdr->len); break; }
        uint8_t id = payload[0];
        uint16_t w, h;
        memcpy(&w, payload + 1, sizeof(w));
        memcpy(&h, payload + 3, sizeof(h));
        if (id >= g_cam.num_cameras) { LOGE("ctrl: START_RECORD bad id %u", id); break; }
        LOGI("ctrl: START_RECORD cam=%u %ux%u", id, w, h);
        client_start_record(c, id, w, h);
        break;
    }
    case CAMERA_CTRL_STOP_RECORD: {
        if (hdr->len < 1) { LOGE("ctrl: STOP_RECORD short payload"); break; }
        uint8_t id = payload[0];
        if (id >= g_cam.num_cameras) break;
        LOGI("ctrl: STOP_RECORD cam=%u", id);
        client_stop_record(c, id);
        break;
    }
    default:
        LOGE("ctrl: unknown msg type 0x%02x", hdr->type);
        break;
    }
}

static void stream_handle_msg(struct camera_client *c, int cam, const struct cam_stream_msg *m)
{
    switch (m->type) {
    case CAM_STREAM_GET_SHM:
        /* Every recorder of this camera is handed the SAME shared region. */
        send_stream(c->stream_local[cam], CAM_STREAM_SHM_OFFER, 0, 0,
                    (uint32_t)g_cam.slot_bytes[cam], 0, g_cam.shm_fd[cam]);
        LOGI("stream cam=%d: offered shared shm (%zu B/slot)", cam, g_cam.slot_bytes[cam]);
        break;
    case CAM_STREAM_DONE:
        /* One producer finished reading the slot; wake the reader once all have. */
        if (m->slot < CAMERA_SLOTS) {
            pthread_mutex_lock(&g_cam.slot_lock[cam]);
            if (g_cam.slot_pending[cam][m->slot] > 0 &&
                --g_cam.slot_pending[cam][m->slot] == 0)
                pthread_cond_signal(&g_cam.slot_cond[cam]);
            pthread_mutex_unlock(&g_cam.slot_lock[cam]);
        }
        break;
    default:
        LOGE("stream cam=%d: unknown msg type %u", cam, m->type);
        break;
    }
}

static struct camera_client *camera_client_create_ex(void *owner, bool standalone);

static void cam_accept_standalone_clients(int lfd)
{
    if (lfd < 0)
        return;
    for (;;) {
        int peer = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (peer < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        struct camera_client *c = camera_client_create_ex(NULL, true);
        if (!c) {
            close(peer);
            continue;
        }
        uint32_t ncam_u32 = (uint32_t)g_cam.num_cameras;
        int n_send_fds = 1 + g_cam.num_cameras;
        struct iovec iov = { .iov_base = &ncam_u32, .iov_len = sizeof(ncam_u32) };
        union {
            char buf[CMSG_SPACE(sizeof(int) * (1 + MAX_CAMERAS))];
            struct cmsghdr align;
        } cmsg;
        memset(&cmsg, 0, sizeof(cmsg));
        struct msghdr msg = {
            .msg_iov = &iov,
            .msg_iovlen = 1,
            .msg_control = cmsg.buf,
            .msg_controllen = CMSG_SPACE((size_t)n_send_fds * sizeof(int)),
        };
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN((size_t)n_send_fds * sizeof(int));
        memcpy(CMSG_DATA(cm), c->alloc_fds, (size_t)n_send_fds * sizeof(int));

        ssize_t sent = sendmsg(peer, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        close(peer);

        /* Close remote ends locally so container disconnect triggers immediate EOF/POLLHUP. */
        if (c->ctrl_remote >= 0) {
            close(c->ctrl_remote);
            c->ctrl_remote = -1;
        }
        for (int i = 0; i < g_cam.num_cameras; i++) {
            if (c->stream_remote[i] >= 0) {
                close(c->stream_remote[i]);
                c->stream_remote[i] = -1;
            }
        }

        if (sent != (ssize_t)sizeof(ncam_u32)) {
            LOGE("standalone camera handshake sendmsg failed: %s", strerror(errno));
            camera_release_client(c->owner);
        } else {
            LOGI("standalone camera client accepted (%u cameras)", ncam_u32);
        }
    }
}

static void cam_epoll_sync_fd(int fd, bool add, void *ptr)
{
    if (g_cam.epoll_fd < 0 || fd < 0)
        return;
    if (add) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = ptr;
        if (epoll_ctl(g_cam.epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0 && errno == EEXIST) {
            (void)epoll_ctl(g_cam.epoll_fd, EPOLL_CTL_MOD, fd, &ev);
        }
    } else {
        (void)epoll_ctl(g_cam.epoll_fd, EPOLL_CTL_DEL, fd, NULL);
    }
}

static void cam_wake_epoll(void)
{
    if (g_cam.wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_cam.wake_efd, &one, sizeof(one));
        (void)r;
    }
}

static bool handle_cam_ctrl_event(int fd, uint32_t mask, struct camera_client *c)
{
    if (!c || !g_cam.running)
        return false;

    if (mask & (WC_EVENT_HANGUP | WC_EVENT_ERROR)) {
        if (c->standalone) {
            LOGI("standalone camera client %p disconnected", c->owner);
            return true;
        }
        return false;
    }

    if (!(mask & WC_EVENT_READABLE))
        return false;

    for (;;) {
        size_t need = sizeof(struct camera_ctrl_msg);
        if (c->ctrl_rx_got >= sizeof(struct camera_ctrl_msg)) {
            struct camera_ctrl_msg hdr;
            memcpy(&hdr, c->ctrl_rx, sizeof(hdr));
            if (hdr.len > 256) {
                LOGE("ctrl: oversized payload %u", hdr.len);
                c->ctrl_rx_got = 0;
                return c->standalone;
            }
            need = sizeof(struct camera_ctrl_msg) + (size_t)hdr.len;
        }
        if (c->ctrl_rx_got < need) {
            ssize_t rn = recv(fd, c->ctrl_rx + c->ctrl_rx_got,
                              need - c->ctrl_rx_got, MSG_DONTWAIT);
            if (rn > 0) {
                c->ctrl_rx_got += (size_t)rn;
                continue;
            }
            if (rn == 0) {
                if (c->standalone) {
                    LOGI("standalone camera client %p EOF", c->owner);
                    return true;
                }
                return false;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return false;
            if (c->standalone) {
                LOGI("standalone camera client %p recv err: %s",
                     c->owner, strerror(errno));
                return true;
            }
            return false;
        }

        struct camera_ctrl_msg hdr;
        memcpy(&hdr, c->ctrl_rx, sizeof(hdr));
        ctrl_handle_msg(c, &hdr, c->ctrl_rx + sizeof(struct camera_ctrl_msg));
        c->ctrl_rx_got = 0;
    }
}

static void on_cam_ctrl_event(int fd, uint32_t mask, void *userdata)
{
    struct camera_client *c = userdata;
    if (handle_cam_ctrl_event(fd, mask, c) && c) {
        camera_release_client(c->owner);
    }
}

static void on_cam_stream_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct cam_stream_watch_ctx *ctx = userdata;
    if (!ctx || !ctx->client || !g_cam.running)
        return;
    struct cam_stream_msg m;
    if (recv(fd, &m, sizeof(m), MSG_DONTWAIT) == (ssize_t)sizeof(m))
        stream_handle_msg(ctx->client, ctx->cam, &m);
}

void on_cam_listen_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    (void)userdata;
    if (!g_cam.running)
        return;
    cam_accept_standalone_clients(fd);
}

static uint32_t epoll_to_wc_mask(uint32_t ev)
{
    uint32_t m = 0U;
    if (ev & EPOLLIN) m |= WC_EVENT_READABLE;
    if (ev & EPOLLOUT) m |= WC_EVENT_WRITABLE;
    if (ev & EPOLLHUP) m |= WC_EVENT_HANGUP;
    if (ev & EPOLLERR) m |= WC_EVENT_ERROR;
    return m;
}

static void *cam_epoll_thread_main(void *arg)
{
    (void)arg;
    struct epoll_event events[16];
    while (!atomic_load_explicit(&g_cam.epoll_stop, memory_order_acquire)) {
        int nfds = epoll_wait(g_cam.epoll_fd, events, 16, -1);
        if (nfds < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int i = 0; i < nfds; i++) {
            void *ptr = events[i].data.ptr;
            uint32_t mask = epoll_to_wc_mask(events[i].events);
            if (ptr == &g_cam.wake_efd) {
                uint64_t val = 0;
                while (read(g_cam.wake_efd, &val, sizeof(val)) > 0) {}
                continue;
            }
            if (ptr == &g_cam.listen_fd) {
                if (g_cam.listen_fd >= 0 && g_cam.running)
                    cam_accept_standalone_clients(g_cam.listen_fd);
                continue;
            }
            /* Client ctrl or stream event */
            void *release_owner = NULL;
            int n = 0;
            struct camera_client **snap = cam_snapshot_clients(&n);
            bool handled = false;
            for (int k = 0; k < n && !handled; k++) {
                struct camera_client *c = snap[k];
                if (ptr == c) {
                    if (handle_cam_ctrl_event(c->ctrl_local, mask, c)) {
                        release_owner = c->owner;
                    }
                    handled = true;
                    break;
                }
                for (int cam = 0; cam < g_cam.num_cameras; cam++) {
                    if (ptr == &c->stream_ctx[cam]) {
                        on_cam_stream_event(c->stream_local[cam], mask, &c->stream_ctx[cam]);
                        handled = true;
                        break;
                    }
                }
            }
            cam_release_snapshot(snap, n);
            if (release_owner) {
                camera_release_client(release_owner);
            }
        }
    }
    return NULL;
}

void cam_stop_epoll_thread(void)
{
    if (!g_cam.epoll_running)
        return;
    atomic_store_explicit(&g_cam.epoll_stop, true, memory_order_release);
    cam_wake_epoll();
    pthread_join(g_cam.epoll_thread, NULL);
    g_cam.epoll_running = false;
    if (g_cam.epoll_fd >= 0) {
        close(g_cam.epoll_fd);
        g_cam.epoll_fd = -1;
    }
    if (g_cam.wake_efd >= 0) {
        close(g_cam.wake_efd);
        g_cam.wake_efd = -1;
    }
}

void cam_start_epoll_thread_if_needed(void)
{
    pthread_mutex_lock(&s_cam_sock_lock);
    if (!g_cam.ready || g_cam.core != NULL || g_cam.listen_fd < 0 || g_cam.epoll_running) {
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ep < 0 || wfd < 0) {
        if (ep >= 0) close(ep);
        if (wfd >= 0) close(wfd);
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    g_cam.epoll_fd = ep;
    g_cam.wake_efd = wfd;
    atomic_store_explicit(&g_cam.epoll_stop, false, memory_order_release);
    cam_epoll_sync_fd(g_cam.wake_efd, true, &g_cam.wake_efd);
    cam_epoll_sync_fd(g_cam.listen_fd, true, &g_cam.listen_fd);
    pthread_mutex_unlock(&s_cam_sock_lock);

    int count = 0;
    struct camera_client **snap = cam_snapshot_clients(&count);
    for (int i = 0; i < count; i++) {
        struct camera_client *c = snap[i];
        if (c->ctrl_local >= 0)
            cam_epoll_sync_fd(c->ctrl_local, true, c);
        for (int cam = 0; cam < g_cam.num_cameras; cam++) {
            if (c->stream_local[cam] >= 0) {
                c->stream_ctx[cam].client = c;
                c->stream_ctx[cam].cam = cam;
                cam_epoll_sync_fd(c->stream_local[cam], true, &c->stream_ctx[cam]);
            }
        }
    }
    cam_release_snapshot(snap, count);

    if (pthread_create(&g_cam.epoll_thread, NULL, cam_epoll_thread_main, NULL) == 0) {
        g_cam.epoll_running = true;
        LOGI("camera standalone zero-polling epoll thread started");
    } else {
        close(g_cam.epoll_fd);
        g_cam.epoll_fd = -1;
        close(g_cam.wake_efd);
        g_cam.wake_efd = -1;
    }
}

void cam_attach_client_watches(struct camera_client *c, wc_core_t *core)
{
    if (!c)
        return;
    if (!core) {
        if (g_cam.epoll_fd >= 0) {
            if (c->ctrl_local >= 0)
                cam_epoll_sync_fd(c->ctrl_local, true, c);
            for (int i = 0; i < g_cam.num_cameras; i++) {
                if (c->stream_local[i] >= 0) {
                    c->stream_ctx[i].client = c;
                    c->stream_ctx[i].cam = i;
                    cam_epoll_sync_fd(c->stream_local[i], true, &c->stream_ctx[i]);
                }
            }
        }
        return;
    }
    if (c->ctrl_local >= 0 && !c->ctrl_watch) {
        c->ctrl_watch = wc_watch_fd(
            core, c->ctrl_local, WC_EVENT_READABLE, on_cam_ctrl_event, c);
    }
    for (int i = 0; i < g_cam.num_cameras; i++) {
        if (c->stream_local[i] >= 0 && !c->stream_watch[i]) {
            c->stream_ctx[i].client = c;
            c->stream_ctx[i].cam = i;
            c->stream_watch[i] = wc_watch_fd(
                core, c->stream_local[i], WC_EVENT_READABLE,
                on_cam_stream_event, &c->stream_ctx[i]);
        }
    }
}

void cam_detach_client_watches(struct camera_client *c, wc_core_t *core)
{
    if (!c)
        return;
    if (g_cam.epoll_fd >= 0) {
        if (c->ctrl_local >= 0)
            cam_epoll_sync_fd(c->ctrl_local, false, NULL);
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (c->stream_local[i] >= 0)
                cam_epoll_sync_fd(c->stream_local[i], false, NULL);
        }
    }
    if (!core)
        return;
    if (c->ctrl_watch) {
        wc_unwatch_fd(core, c->ctrl_watch);
        c->ctrl_watch = NULL;
    }
    for (int i = 0; i < MAX_CAMERAS; i++) {
        if (c->stream_watch[i]) {
            wc_unwatch_fd(core, c->stream_watch[i]);
            c->stream_watch[i] = NULL;
        }
    }
}

/* Free everything in a client. Caller guarantees it is unlinked and busy==0. */
void cam_client_destroy_now(struct camera_client *c)
{
    cam_detach_client_watches(c, g_cam.core);
    if (c->ctrl_local  >= 0) close(c->ctrl_local);
    if (c->ctrl_remote >= 0) close(c->ctrl_remote);
    for (int i = 0; i < g_cam.num_cameras; i++) {
        if (c->stream_local[i]  >= 0) close(c->stream_local[i]);
        if (c->stream_remote[i] >= 0) close(c->stream_remote[i]);
    }
    free(c);
}

static struct camera_client *camera_client_create_ex(void *owner, bool standalone)
{
    struct camera_client *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->owner = standalone ? (void *)c : owner;
    c->standalone = standalone;
    c->ctrl_local = c->ctrl_remote = -1;
    for (int i = 0; i < MAX_CAMERAS; i++)
        c->stream_local[i] = c->stream_remote[i] = -1;

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
        LOGE("client: ctrl socketpair failed: %s", strerror(errno));
        free(c);
        return NULL;
    }
    c->ctrl_local = sv[0];
    c->ctrl_remote = sv[1];
    c->alloc_fds[0] = c->ctrl_remote;

    for (int i = 0; i < g_cam.num_cameras; i++) {
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
            LOGE("client: stream socketpair[%d] failed: %s", i, strerror(errno));
            cam_client_destroy_now(c);
            return NULL;
        }
        c->stream_local[i]  = sv[0];
        c->stream_remote[i] = sv[1];
        c->alloc_fds[1 + i] = c->stream_remote[i];
    }

    pthread_mutex_lock(&g_cam.clients_lock);
    registry_add_locked(c);
    pthread_mutex_unlock(&g_cam.clients_lock);
    cam_attach_client_watches(c, g_cam.core);
    LOGI("camera client %p created (%d cameras, standalone=%d)",
         c->owner, g_cam.num_cameras, standalone ? 1 : 0);
    return c;
}

void camera_release_client(void *owner)
{
    pthread_mutex_lock(&g_cam.clients_lock);
    struct camera_client *c = registry_find_locked(owner);
    if (c) registry_remove_locked(c);   /* no new snapshot will include it */
    pthread_mutex_unlock(&g_cam.clients_lock);
    if (!c)
        return;
    client_stop_all(c);   /* leave every recording list (may stop physical capture) */

    pthread_mutex_lock(&g_cam.clients_lock);
    while (c->busy > 0)
        pthread_cond_wait(&g_cam.clients_cond, &g_cam.clients_lock);
    pthread_mutex_unlock(&g_cam.clients_lock);

    cam_client_destroy_now(c);
    LOGI("camera client %p released", owner);
}
