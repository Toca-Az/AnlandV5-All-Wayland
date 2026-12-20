#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * Stock Xwayland (24.1+) requires either wl_drm or zwp_linux_dmabuf_v1 v4
 * (with default_feedback.main_dev + format_table) to enable Glamor/GBM/DRI3.
 * Niri + xwayland-satellite only expose zwp_linux_dmabuf_v1 v3 without modifiers.
 *
 * This LD_PRELOAD shim wraps wl_display_connect() for Xwayland with a local
 * socketpair and a lightweight Wayland wire-protocol relay thread that:
 *   1. Upgrades wl_registry.global("zwp_linux_dmabuf_v1") v3 -> v4;
 *   2. Downgrades wl_registry.bind("zwp_linux_dmabuf_v1") v4 -> v3;
 *   3. Intercepts zwp_linux_dmabuf_v1.get_default_feedback() locally and
 *      synthesizes v4 feedback events (ARGB8888/XRGB8888 + LINEAR/INVALID +
 *      /dev/dri/renderD128);
 *   4. Intercepts zwp_linux_dmabuf_feedback_v1.destroy() locally and emits
 *      wl_display.delete_id().
 */

#ifndef DRM_FORMAT_ARGB8888
#define DRM_FORMAT_ARGB8888 0x34325241u
#endif
#ifndef DRM_FORMAT_XRGB8888
#define DRM_FORMAT_XRGB8888 0x34325258u
#endif
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif
#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

struct dmabuf_fmt_entry {
    uint32_t format;
    uint32_t pad;
    uint64_t modifier;
};

struct fd_fifo {
    int fds[256];
    int count;
};

struct relay_ctx {
    int client_fd; /* sv[1], talks to Xwayland's libwayland-client */
    int server_fd; /* talks to xwayland-satellite / niri */
    uint32_t registry_id;
    uint32_t dmabuf_name;
    uint32_t dmabuf_orig_ver;
    uint32_t dmabuf_id;
    uint32_t feedback_id;
    int feedback_cb_pending;
};

static int send_all(int fd, const void *buf, size_t len, struct fd_fifo *fds) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        struct msghdr msg;
        struct iovec iov;
        char cbuf[CMSG_SPACE(sizeof(int) * 256)];
        memset(&msg, 0, sizeof(msg));
        iov.iov_base = (void *)(p + sent);
        iov.iov_len = len - sent;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        if (sent == 0 && fds && fds->count > 0) {
            size_t csize = sizeof(int) * (size_t)fds->count;
            msg.msg_control = cbuf;
            msg.msg_controllen = CMSG_SPACE(csize);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(csize);
            memcpy(CMSG_DATA(cm), fds->fds, csize);
        }

        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT };
                poll(&pfd, 1, -1);
                continue;
            }
            return -1;
        }
        if (sent == 0 && fds && fds->count > 0) {
            for (int i = 0; i < fds->count; i++)
                close(fds->fds[i]);
            fds->count = 0;
        }
        sent += (size_t)n;
    }
    return 0;
}

static uint32_t align4(uint32_t n) {
    return (n + 3u) & ~3u;
}

static void send_wl_msg(int fd, uint32_t obj_id, uint16_t opcode,
                        const void *payload, uint32_t payload_len, int attach_fd) {
    uint8_t pkt[512];
    uint32_t total = 8u + payload_len;
    if (total > sizeof(pkt))
        return;
    uint32_t hdr[2] = { obj_id, (total << 16) | (uint32_t)opcode };
    memcpy(pkt, hdr, 8);
    if (payload_len > 0)
        memcpy(pkt + 8, payload, payload_len);

    struct fd_fifo fds;
    fds.count = 0;
    if (attach_fd >= 0)
        fds.fds[fds.count++] = attach_fd;
    send_all(fd, pkt, total, &fds);
    if (fds.count > 0) {
        for (int i = 0; i < fds.count; i++)
            close(fds.fds[i]);
    }
}

static dev_t find_render_dev(void) {
    const char *env_dev = getenv("XWAYLAND_DRM_DEVICE");
    struct stat st;
    if (env_dev && *env_dev && stat(env_dev, &st) == 0 && S_ISCHR(st.st_mode))
        return st.st_rdev;
    if (stat("/dev/dri/renderD128", &st) == 0 && S_ISCHR(st.st_mode))
        return st.st_rdev;
    return 0;
}

static void send_synthetic_feedback(int client_fd, uint32_t fb_id) {
    static const struct dmabuf_fmt_entry entries[4] = {
        { DRM_FORMAT_ARGB8888, 0, DRM_FORMAT_MOD_LINEAR },
        { DRM_FORMAT_ARGB8888, 0, DRM_FORMAT_MOD_INVALID },
        { DRM_FORMAT_XRGB8888, 0, DRM_FORMAT_MOD_LINEAR },
        { DRM_FORMAT_XRGB8888, 0, DRM_FORMAT_MOD_INVALID },
    };

    int mfd = memfd_create("anland-dmabuf-fmt", MFD_CLOEXEC);
    if (mfd >= 0) {
        if (write(mfd, entries, sizeof(entries)) == (ssize_t)sizeof(entries)) {
            lseek(mfd, 0, SEEK_SET);
            uint32_t size = (uint32_t)sizeof(entries);
            send_wl_msg(client_fd, fb_id, 1 /* format_table */, &size, 4, mfd);
            /* send_wl_msg closes mfd on success */
        } else {
            close(mfd);
        }
    }

    dev_t rdev = find_render_dev();
    if (rdev != 0) {
        uint8_t dev_payload[4 + sizeof(dev_t)];
        uint32_t arr_len = (uint32_t)sizeof(dev_t);
        memcpy(dev_payload, &arr_len, 4);
        memcpy(dev_payload + 4, &rdev, sizeof(dev_t));
        uint32_t padded = 4u + align4(arr_len);
        if (padded > sizeof(dev_payload))
            padded = sizeof(dev_payload);
        send_wl_msg(client_fd, fb_id, 2 /* main_device */, dev_payload, padded, -1);
        send_wl_msg(client_fd, fb_id, 4 /* tranche_target_device */, dev_payload, padded, -1);
    }

    /* tranche_formats: uint16_t indices[4] = {0, 1, 2, 3} */
    uint8_t idx_payload[12];
    uint32_t idx_len = 8;
    uint16_t indices[4] = { 0, 1, 2, 3 };
    memcpy(idx_payload, &idx_len, 4);
    memcpy(idx_payload + 4, indices, 8);
    send_wl_msg(client_fd, fb_id, 5 /* tranche_formats */, idx_payload, 12, -1);

    uint32_t flags = 0;
    send_wl_msg(client_fd, fb_id, 6 /* tranche_flags */, &flags, 4, -1);
    send_wl_msg(client_fd, fb_id, 3 /* tranche_done */, NULL, 0, -1);
    send_wl_msg(client_fd, fb_id, 0 /* done */, NULL, 0, -1);
}

static int handle_client_msg(struct relay_ctx *ctx, uint8_t *msg, uint32_t size,
                             struct fd_fifo *fds) {
    uint32_t obj_id = 0, word1 = 0;
    memcpy(&obj_id, msg, 4);
    memcpy(&word1, msg + 4, 4);
    uint16_t opcode = (uint16_t)(word1 & 0xffffu);
    const uint8_t *payload = msg + 8;
    uint32_t plen = size - 8;

    /* wl_display.get_registry(new_id) */
    if (obj_id == 1 && opcode == 1 && plen >= 4) {
        memcpy(&ctx->registry_id, payload, 4);
    }
    /* wl_registry.bind(name, interface_str, version, new_id) */
    else if (ctx->registry_id && obj_id == ctx->registry_id && opcode == 0 && plen >= 16) {
        uint32_t name = 0, slen = 0;
        memcpy(&name, payload, 4);
        memcpy(&slen, payload + 4, 4);
        uint32_t off = 8u + align4(slen);
        if (off + 8u <= plen) {
            const char *iface = (const char *)(payload + 8);
            if (slen > 0 && strcmp(iface, "zwp_linux_dmabuf_v1") == 0 &&
                name == ctx->dmabuf_name && ctx->dmabuf_orig_ver == 3) {
                uint32_t ver = 0, new_id = 0;
                memcpy(&ver, payload + off, 4);
                memcpy(&new_id, payload + off + 4, 4);
                ctx->dmabuf_id = new_id;
                if (ver >= 4) {
                    uint32_t v3 = 3;
                    memcpy(msg + 8 + off, &v3, 4);
                }
            }
        }
    }
    /* zwp_linux_dmabuf_v1.get_default_feedback(new_id) (opcode 2) */
    else if (ctx->dmabuf_id && obj_id == ctx->dmabuf_id && opcode == 2 && plen >= 4) {
        uint32_t fb_id = 0;
        memcpy(&fb_id, payload, 4);
        ctx->feedback_id = fb_id;
        ctx->feedback_cb_pending = 1;
        send_synthetic_feedback(ctx->client_fd, fb_id);
        /* Keep server's sequential new_id counter in sync using wl_display.sync(fb_id). */
        send_wl_msg(ctx->server_fd, 1 /* wl_display */, 0 /* sync */, &fb_id, 4, -1);
        return 0;
    }
    /* zwp_linux_dmabuf_feedback_v1.destroy() */
    else if (ctx->feedback_id && obj_id == ctx->feedback_id && opcode == 0) {
        /* Server's wl_callback.done will trigger wl_display.delete_id(fb_id). */
        return 0;
    }

    return send_all(ctx->server_fd, msg, size, fds);
}

static int handle_server_msg(struct relay_ctx *ctx, uint8_t *msg, uint32_t size,
                             struct fd_fifo *fds) {
    uint32_t obj_id = 0, word1 = 0;
    memcpy(&obj_id, msg, 4);
    memcpy(&word1, msg + 4, 4);
    uint16_t opcode = (uint16_t)(word1 & 0xffffu);
    const uint8_t *payload = msg + 8;
    uint32_t plen = size - 8;

    /* Swallow wl_callback.done for our synthetic wl_display.sync(feedback_id) */
    if (ctx->feedback_cb_pending && obj_id == ctx->feedback_id && opcode == 0) {
        ctx->feedback_cb_pending = 0;
        return 0;
    }

    /* wl_registry.global(name, interface_str, version) */
    if (ctx->registry_id && obj_id == ctx->registry_id && opcode == 0 && plen >= 12) {
        uint32_t name = 0, slen = 0;
        memcpy(&name, payload, 4);
        memcpy(&slen, payload + 4, 4);
        uint32_t off = 8u + align4(slen);
        if (off + 4u <= plen) {
            const char *iface = (const char *)(payload + 8);
            if (slen > 0 && strcmp(iface, "zwp_linux_dmabuf_v1") == 0) {
                uint32_t ver = 0;
                memcpy(&ver, payload + off, 4);
                ctx->dmabuf_name = name;
                ctx->dmabuf_orig_ver = ver;
                if (ver == 3) {
                    uint32_t v4 = 4;
                    memcpy(msg + 8 + off, &v4, 4);
                }
            }
        }
    }

    return send_all(ctx->client_fd, msg, size, fds);
}

static int pump_stream(int src_fd, uint8_t *buf, size_t cap, size_t *len,
                       struct fd_fifo *fds, struct relay_ctx *ctx, int from_client) {
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int) * 256)];
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = buf + *len;
    iov.iov_len = cap - *len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(src_fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0) {
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    *len += (size_t)n;

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t nfds = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *in_fds = (const int *)CMSG_DATA(cm);
            for (size_t i = 0; i < nfds; i++) {
                if (fds->count < 256)
                    fds->fds[fds->count++] = in_fds[i];
                else
                    close(in_fds[i]);
            }
        }
    }

    size_t pos = 0;
    while (*len - pos >= 8) {
        uint32_t word1 = 0;
        memcpy(&word1, buf + pos + 4, 4);
        uint32_t msize = word1 >> 16;
        if (msize < 8 || msize > cap)
            return -1;
        if (*len - pos < msize)
            break;
        int rc = from_client
                     ? handle_client_msg(ctx, buf + pos, msize, fds)
                     : handle_server_msg(ctx, buf + pos, msize, fds);
        if (rc < 0)
            return -1;
        pos += msize;
    }

    if (pos > 0) {
        memmove(buf, buf + pos, *len - pos);
        *len -= pos;
    }
    return 0;
}

static void *relay_thread(void *arg) {
    struct relay_ctx *ctx = (struct relay_ctx *)arg;
    uint8_t cbuf[65536], sbuf[65536];
    size_t clen = 0, slen = 0;
    struct fd_fifo cfds = { .count = 0 }, sfds = { .count = 0 };

    for (;;) {
        struct pollfd pfds[2] = {
            { .fd = ctx->client_fd, .events = POLLIN },
            { .fd = ctx->server_fd, .events = POLLIN },
        };
        int rc = poll(pfds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (pump_stream(ctx->client_fd, cbuf, sizeof(cbuf), &clen, &cfds, ctx, 1) < 0)
                break;
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (pump_stream(ctx->server_fd, sbuf, sizeof(sbuf), &slen, &sfds, ctx, 0) < 0)
                break;
        }
    }

    for (int i = 0; i < cfds.count; i++) close(cfds.fds[i]);
    for (int i = 0; i < sfds.count; i++) close(sfds.fds[i]);
    close(ctx->client_fd);
    close(ctx->server_fd);
    free(ctx);
    return NULL;
}

static int connect_real_wayland_fd(const char *name) {
    const char *ws = getenv("WAYLAND_SOCKET");
    if (ws && *ws) {
        char *end = NULL;
        long fd = strtol(ws, &end, 10);
        unsetenv("WAYLAND_SOCKET");
        if (end != ws && *end == '\0' && fd >= 0)
            return (int)fd;
    }

    const char *disp = name ? name : getenv("WAYLAND_DISPLAY");
    if (!disp || !*disp)
        disp = "wayland-0";

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (disp[0] == '/') {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", disp);
    } else {
        const char *rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || !*rt)
            return -1;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", rt, disp);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

struct wl_display;
typedef struct wl_display *(*wl_display_connect_fn)(const char *);

struct wl_display *wl_display_connect(const char *name) {
    wl_display_connect_fn real_connect =
        (wl_display_connect_fn)dlsym(RTLD_NEXT, "wl_display_connect");
    if (!real_connect)
        return NULL;

    int server_fd = connect_real_wayland_fd(name);
    if (server_fd < 0)
        return real_connect(name);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        char fd_buf[32];
        snprintf(fd_buf, sizeof(fd_buf), "%d", server_fd);
        setenv("WAYLAND_SOCKET", fd_buf, 1);
        return real_connect(NULL);
    }

    struct relay_ctx *ctx = (struct relay_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        close(sv[0]);
        close(sv[1]);
        char fd_buf[32];
        snprintf(fd_buf, sizeof(fd_buf), "%d", server_fd);
        setenv("WAYLAND_SOCKET", fd_buf, 1);
        return real_connect(NULL);
    }
    ctx->client_fd = sv[1];
    ctx->server_fd = server_fd;

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&tid, &attr, relay_thread, ctx) != 0) {
        pthread_attr_destroy(&attr);
        free(ctx);
        close(sv[0]);
        close(sv[1]);
        char fd_buf[32];
        snprintf(fd_buf, sizeof(fd_buf), "%d", server_fd);
        setenv("WAYLAND_SOCKET", fd_buf, 1);
        return real_connect(NULL);
    }
    pthread_attr_destroy(&attr);

    char fd_buf[32];
    snprintf(fd_buf, sizeof(fd_buf), "%d", sv[0]);
    setenv("WAYLAND_SOCKET", fd_buf, 1);
    return real_connect(NULL);
}
