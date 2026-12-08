#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-data-control-v1-client-protocol.h"

#define CLIP_MAX_BYTES (4U * 1024U * 1024U)
#define CLIP_HDR_BYTES 4U

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

struct offer_data {
    struct ext_data_control_offer_v1 *offer;
    char *best_mime;
    int best_rank;
};

struct source_data {
    struct ext_data_control_source_v1 *source;
    char *payload;
    size_t len;
};

struct app_state {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_seat *seat;
    struct ext_data_control_manager_v1 *mgr;
    struct ext_data_control_device_v1 *dev;

    int sock_fd;
    uint8_t rx_hdr[CLIP_HDR_BYTES];
    size_t rx_hdr_got;
    uint32_t rx_len;
    char *rx_buf;
    size_t rx_got;

    /* Async non-blocking pipe read from Wayland offer (never blocks event loop). */
    int pipe_fd;
    char *pipe_buf;
    size_t pipe_len;
    size_t pipe_cap;

    char *last_from_android;
    size_t last_from_android_len;
    char *last_from_niri;
    size_t last_from_niri_len;
};

static int mime_rank(const char *mime) {
    if (!mime) return 0;
    if (strcmp(mime, "text/plain;charset=utf-8") == 0) return 6;
    if (strcmp(mime, "text/plain; charset=utf-8") == 0) return 5;
    if (strcmp(mime, "UTF8_STRING") == 0) return 4;
    if (strcmp(mime, "text/plain") == 0) return 3;
    if (strcmp(mime, "TEXT") == 0) return 2;
    if (strcmp(mime, "STRING") == 0) return 1;
    return 0;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static bool send_frame_to_android(struct app_state *st, const char *utf8, size_t len) {
    if (st->sock_fd < 0 || !utf8 || len == 0 || len > CLIP_MAX_BYTES) return false;
    uint8_t hdr[CLIP_HDR_BYTES];
    uint32_t ulen = (uint32_t)len;
    hdr[0] = (uint8_t)(ulen & 0xFFU);
    hdr[1] = (uint8_t)((ulen >> 8U) & 0xFFU);
    hdr[2] = (uint8_t)((ulen >> 16U) & 0xFFU);
    hdr[3] = (uint8_t)((ulen >> 24U) & 0xFFU);
    if (!write_all(st->sock_fd, hdr, CLIP_HDR_BYTES)) return false;
    if (!write_all(st->sock_fd, utf8, len)) return false;
    return true;
}

static void close_pipe_read(struct app_state *st) {
    if (st->pipe_fd >= 0) {
        close(st->pipe_fd);
        st->pipe_fd = -1;
    }
    free(st->pipe_buf);
    st->pipe_buf = NULL;
    st->pipe_len = 0;
    st->pipe_cap = 0;
}

static void src_send(void *data,
                     struct ext_data_control_source_v1 *source,
                     const char *mime_type,
                     int32_t fd) {
    (void)source;
    struct source_data *sd = (struct source_data *)data;
    if (sd && sd->payload && mime_rank(mime_type) > 0) {
        (void)write_all(fd, sd->payload, sd->len);
    }
    close(fd);
}

static void src_cancelled(void *data, struct ext_data_control_source_v1 *source) {
    struct source_data *sd = (struct source_data *)data;
    ext_data_control_source_v1_destroy(source);
    if (sd) {
        free(sd->payload);
        free(sd);
    }
}

static const struct ext_data_control_source_v1_listener k_src_listener = {
    .send = src_send,
    .cancelled = src_cancelled,
};

static void set_niri_selection(struct app_state *st, const char *utf8, size_t len) {
    if (!st->mgr || !st->dev || !utf8 || len == 0) return;

    struct source_data *sd = calloc(1, sizeof(*sd));
    if (!sd) return;
    sd->payload = malloc(len);
    if (!sd->payload) {
        free(sd);
        return;
    }
    memcpy(sd->payload, utf8, len);
    sd->len = len;

    sd->source = ext_data_control_manager_v1_create_data_source(st->mgr);
    if (!sd->source) {
        free(sd->payload);
        free(sd);
        return;
    }
    ext_data_control_source_v1_add_listener(sd->source, &k_src_listener, sd);
    ext_data_control_source_v1_offer(sd->source, "text/plain;charset=utf-8");
    ext_data_control_source_v1_offer(sd->source, "text/plain");
    ext_data_control_source_v1_offer(sd->source, "UTF8_STRING");
    ext_data_control_device_v1_set_selection(st->dev, sd->source);
    wl_display_flush(st->dpy);
}

static void offer_mime(void *data,
                       struct ext_data_control_offer_v1 *offer,
                       const char *mime_type) {
    (void)offer;
    struct offer_data *od = (struct offer_data *)data;
    if (!od) return;
    int r = mime_rank(mime_type);
    if (r > od->best_rank) {
        char *dup = strdup(mime_type);
        if (dup) {
            free(od->best_mime);
            od->best_mime = dup;
            od->best_rank = r;
        }
    }
}

static const struct ext_data_control_offer_v1_listener k_offer_listener = {
    .offer = offer_mime,
};

static void free_offer_data(struct offer_data *od) {
    if (!od) return;
    if (od->offer) ext_data_control_offer_v1_destroy(od->offer);
    free(od->best_mime);
    free(od);
}

static void dev_data_offer(void *data,
                           struct ext_data_control_device_v1 *dev,
                           struct ext_data_control_offer_v1 *offer) {
    (void)data;
    (void)dev;
    struct offer_data *od = calloc(1, sizeof(*od));
    if (!od) {
        ext_data_control_offer_v1_destroy(offer);
        return;
    }
    od->offer = offer;
    ext_data_control_offer_v1_add_listener(offer, &k_offer_listener, od);
}

static void dev_selection(void *data,
                          struct ext_data_control_device_v1 *dev,
                          struct ext_data_control_offer_v1 *offer) {
    (void)dev;
    struct app_state *st = (struct app_state *)data;
    if (!offer) return;
    struct offer_data *od =
        (struct offer_data *)ext_data_control_offer_v1_get_user_data(offer);
    if (!od || !od->best_mime) {
        free_offer_data(od);
        return;
    }

    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        free_offer_data(od);
        return;
    }
    ext_data_control_offer_v1_receive(offer, od->best_mime, pfd[1]);
    wl_display_flush(st->dpy);
    close(pfd[1]);
    free_offer_data(od);

    close_pipe_read(st);
    st->pipe_fd = pfd[0];
    st->pipe_cap = 4096;
    st->pipe_buf = malloc(st->pipe_cap);
    if (!st->pipe_buf) {
        close_pipe_read(st);
    }
}

static void handle_pipe_readable(struct app_state *st) {
    if (st->pipe_fd < 0) return;
    bool eof = false;
    for (;;) {
        if (st->pipe_len == st->pipe_cap) {
            if (st->pipe_cap >= CLIP_MAX_BYTES) {
                eof = true;
                break;
            }
            size_t ncap = st->pipe_cap * 2U;
            if (ncap > CLIP_MAX_BYTES) ncap = CLIP_MAX_BYTES;
            char *nb = realloc(st->pipe_buf, ncap);
            if (!nb) {
                eof = true;
                break;
            }
            st->pipe_buf = nb;
            st->pipe_cap = ncap;
        }
        ssize_t n = read(st->pipe_fd, st->pipe_buf + st->pipe_len, st->pipe_cap - st->pipe_len);
        if (n > 0) {
            st->pipe_len += (size_t)n;
            continue;
        }
        if (n == 0) {
            eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        eof = true;
        break;
    }

    if (!eof) return;

    char *text = st->pipe_buf;
    size_t len = st->pipe_len;
    st->pipe_buf = NULL;
    close_pipe_read(st);

    if (!text || len == 0) {
        free(text);
        return;
    }
    if (st->last_from_android &&
        len == st->last_from_android_len &&
        memcmp(text, st->last_from_android, len) == 0) {
        free(text);
        return;
    }
    if (st->last_from_niri &&
        len == st->last_from_niri_len &&
        memcmp(text, st->last_from_niri, len) == 0) {
        free(text);
        return;
    }

    free(st->last_from_niri);
    st->last_from_niri = text;
    st->last_from_niri_len = len;
    free(st->last_from_android);
    st->last_from_android = NULL;
    st->last_from_android_len = 0;

    if (send_frame_to_android(st, text, len)) {
        fprintf(stderr, "anland-clipboard-bridge: niri->android (%zu bytes)\n", len);
        fflush(stderr);
    }
}

static void dev_finished(void *data, struct ext_data_control_device_v1 *dev) {
    (void)data;
    (void)dev;
    g_stop = 1;
}

static void dev_primary_selection(void *data,
                                  struct ext_data_control_device_v1 *dev,
                                  struct ext_data_control_offer_v1 *offer) {
    (void)data;
    (void)dev;
    if (offer) {
        struct offer_data *od =
            (struct offer_data *)ext_data_control_offer_v1_get_user_data(offer);
        free_offer_data(od);
    }
}

static const struct ext_data_control_device_v1_listener k_dev_listener = {
    .data_offer = dev_data_offer,
    .selection = dev_selection,
    .finished = dev_finished,
    .primary_selection = dev_primary_selection,
};

static void reg_global(void *data,
                       struct wl_registry *reg,
                       uint32_t name,
                       const char *iface,
                       uint32_t version) {
    struct app_state *st = (struct app_state *)data;
    if (strcmp(iface, wl_seat_interface.name) == 0 && !st->seat) {
        uint32_t v = version < 7U ? version : 7U;
        st->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
    } else if (strcmp(iface, ext_data_control_manager_v1_interface.name) == 0 && !st->mgr) {
        uint32_t v = version < 1U ? version : 1U;
        st->mgr = wl_registry_bind(reg, name, &ext_data_control_manager_v1_interface, v);
    }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener k_reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

static int connect_unix_socket(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool handle_sock_readable(struct app_state *st) {
    for (;;) {
        if (st->rx_hdr_got < CLIP_HDR_BYTES) {
            ssize_t n = recv(st->sock_fd,
                             st->rx_hdr + st->rx_hdr_got,
                             CLIP_HDR_BYTES - st->rx_hdr_got,
                             MSG_DONTWAIT);
            if (n > 0) {
                st->rx_hdr_got += (size_t)n;
                if (st->rx_hdr_got < CLIP_HDR_BYTES) continue;
                uint32_t len = (uint32_t)st->rx_hdr[0] |
                               ((uint32_t)st->rx_hdr[1] << 8U) |
                               ((uint32_t)st->rx_hdr[2] << 16U) |
                               ((uint32_t)st->rx_hdr[3] << 24U);
                if (len == 0U) {
                    st->rx_hdr_got = 0;
                    continue;
                }
                if (len > CLIP_MAX_BYTES) return false;
                st->rx_len = len;
                st->rx_got = 0;
                st->rx_buf = malloc((size_t)len + 1U);
                if (!st->rx_buf) return false;
            } else if (n == 0) {
                return false;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
                return false;
            }
        }

        if (st->rx_buf && st->rx_got < st->rx_len) {
            ssize_t n = recv(st->sock_fd,
                             st->rx_buf + st->rx_got,
                             st->rx_len - st->rx_got,
                             MSG_DONTWAIT);
            if (n > 0) {
                st->rx_got += (size_t)n;
                if (st->rx_got < st->rx_len) continue;
            } else if (n == 0) {
                return false;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
                return false;
            }
        }

        if (st->rx_buf && st->rx_got == st->rx_len) {
            st->rx_buf[st->rx_len] = '\0';
            free(st->last_from_android);
            st->last_from_android = st->rx_buf;
            st->last_from_android_len = st->rx_len;
            free(st->last_from_niri);
            st->last_from_niri = NULL;
            st->last_from_niri_len = 0;
            st->rx_buf = NULL;
            st->rx_hdr_got = 0;
            st->rx_got = 0;

            set_niri_selection(st, st->last_from_android, st->last_from_android_len);
            fprintf(stderr, "anland-clipboard-bridge: android->niri (%zu bytes)\n",
                    st->last_from_android_len);
            fflush(stderr);
        }
    }
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    const char *wl_name = getenv("WAYLAND_DISPLAY");
    if (!wl_name || wl_name[0] == '\0') wl_name = "wayland-1";
    const char *sock_path = getenv("ANLAND_CLIPBOARD_SOCKET");
    if (!sock_path || sock_path[0] == '\0') sock_path = "/run/user/1000/anland-clipboard.sock";

    struct app_state st;
    memset(&st, 0, sizeof(st));
    st.sock_fd = -1;
    st.pipe_fd = -1;

    st.dpy = wl_display_connect(wl_name);
    if (!st.dpy) {
        fprintf(stderr, "anland-clipboard-bridge: failed to connect %s\n", wl_name);
        return 1;
    }
    st.reg = wl_display_get_registry(st.dpy);
    wl_registry_add_listener(st.reg, &k_reg_listener, &st);
    wl_display_roundtrip(st.dpy);

    if (!st.seat || !st.mgr) {
        fprintf(stderr, "anland-clipboard-bridge: missing globals seat=%p mgr=%p\n",
                (void *)st.seat, (void *)st.mgr);
        wl_display_disconnect(st.dpy);
        return 1;
    }
    st.dev = ext_data_control_manager_v1_get_data_device(st.mgr, st.seat);
    ext_data_control_device_v1_add_listener(st.dev, &k_dev_listener, &st);
    wl_display_roundtrip(st.dpy);

    st.sock_fd = connect_unix_socket(sock_path);
    if (st.sock_fd < 0) {
        fprintf(stderr, "anland-clipboard-bridge: failed to connect %s: %s\n",
                sock_path, strerror(errno));
        wl_display_disconnect(st.dpy);
        return 1;
    }

    fprintf(stderr, "anland-clipboard-bridge: connected %s <-> %s\n", sock_path, wl_name);
    fflush(stderr);

    int wl_fd = wl_display_get_fd(st.dpy);
    while (!g_stop) {
        while (wl_display_prepare_read(st.dpy) != 0) {
            if (wl_display_dispatch_pending(st.dpy) < 0) {
                g_stop = 1;
                break;
            }
        }
        if (g_stop) {
            wl_display_cancel_read(st.dpy);
            break;
        }
        wl_display_flush(st.dpy);

        struct pollfd pfds[3] = {
            {.fd = wl_fd, .events = POLLIN, .revents = 0},
            {.fd = st.sock_fd, .events = POLLIN, .revents = 0},
            {.fd = st.pipe_fd, .events = POLLIN, .revents = 0},
        };
        nfds_t nfds = (st.pipe_fd >= 0) ? 3U : 2U;
        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            wl_display_cancel_read(st.dpy);
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(st.dpy) < 0) break;
            if (wl_display_dispatch_pending(st.dpy) < 0) break;
        } else {
            wl_display_cancel_read(st.dpy);
        }

        if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & POLLIN) {
            if (!handle_sock_readable(&st)) break;
        }
        if (nfds == 3U && (pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            handle_pipe_readable(&st);
        }
    }

    close_pipe_read(&st);
    close(st.sock_fd);
    free(st.rx_buf);
    free(st.last_from_android);
    free(st.last_from_niri);
    if (st.dev) ext_data_control_device_v1_destroy(st.dev);
    if (st.mgr) ext_data_control_manager_v1_destroy(st.mgr);
    if (st.seat) wl_seat_destroy(st.seat);
    if (st.reg) wl_registry_destroy(st.reg);
    wl_display_disconnect(st.dpy);
    return 0;
}
