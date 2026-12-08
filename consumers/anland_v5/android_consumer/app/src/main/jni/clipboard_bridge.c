#define _GNU_SOURCE
#include "clipboard_bridge.h"

#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define TAG "AnlandClip"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define CLIP_MAX_BYTES (4U * 1024U * 1024U)
#define CLIP_HDR_BYTES 4U

struct clipboard_bridge {
    wc_core_t *core;
    char socket_path[256];

    int listen_fd;
    int client_fd;
    int wake_efd;

    wc_fd_watch_t *listen_watch;
    wc_fd_watch_t *client_watch;
    wc_fd_watch_t *wake_watch;
    uint32_t client_mask;
    bool running;

    /* RX state (epoll thread only) */
    uint8_t rx_hdr[CLIP_HDR_BYTES];
    size_t rx_hdr_got;
    uint32_t rx_len;
    char *rx_buf;
    size_t rx_got;

    /* TX state (guarded by tx_lock) */
    pthread_mutex_t tx_lock;
    uint8_t *tx_buf;
    size_t tx_len;
    size_t tx_off;
    uint8_t *pending_buf;
    size_t pending_len;

    clipboard_text_cb on_text;
    clipboard_conn_cb on_connected;
    clipboard_conn_cb on_disconnected;
    void *userdata;
};

static void reset_rx_locked_thread(struct clipboard_bridge *b)
{
    b->rx_hdr_got = 0;
    b->rx_len = 0;
    free(b->rx_buf);
    b->rx_buf = NULL;
    b->rx_got = 0;
}

static void clear_tx_buffers(struct clipboard_bridge *b)
{
    pthread_mutex_lock(&b->tx_lock);
    free(b->tx_buf);
    b->tx_buf = NULL;
    b->tx_len = 0;
    b->tx_off = 0;
    free(b->pending_buf);
    b->pending_buf = NULL;
    b->pending_len = 0;
    pthread_mutex_unlock(&b->tx_lock);
}

static void update_client_watch_mask(struct clipboard_bridge *b, uint32_t want_mask)
{
    if (!b->client_watch || !b->core || b->client_mask == want_mask)
        return;
    if (wc_update_watch_fd(b->core, b->client_watch, want_mask) == WC_OK) {
        b->client_mask = want_mask;
    }
}

static void disconnect_client(struct clipboard_bridge *b)
{
    if (!b)
        return;
    bool was_connected = (b->client_fd >= 0);
    if (b->client_watch && b->core) {
        wc_unwatch_fd(b->core, b->client_watch);
        b->client_watch = NULL;
    }
    b->client_mask = 0;
    if (b->client_fd >= 0) {
        close(b->client_fd);
        b->client_fd = -1;
    }
    reset_rx_locked_thread(b);
    clear_tx_buffers(b);
    if (was_connected && b->on_disconnected)
        b->on_disconnected(b->userdata);
}

static void flush_tx(struct clipboard_bridge *b)
{
    if (!b || !b->running || b->client_fd < 0)
        return;

    bool need_writable = false;
    bool io_error = false;

    pthread_mutex_lock(&b->tx_lock);
    for (;;) {
        if (!b->tx_buf) {
            if (!b->pending_buf)
                break;
            b->tx_buf = b->pending_buf;
            b->tx_len = b->pending_len;
            b->tx_off = 0;
            b->pending_buf = NULL;
            b->pending_len = 0;
        }

        while (b->tx_off < b->tx_len) {
            ssize_t n = send(b->client_fd,
                             b->tx_buf + b->tx_off,
                             b->tx_len - b->tx_off,
                             MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n > 0) {
                b->tx_off += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                need_writable = true;
                break;
            }
            io_error = true;
            break;
        }

        if (io_error || need_writable)
            break;

        free(b->tx_buf);
        b->tx_buf = NULL;
        b->tx_len = 0;
        b->tx_off = 0;
    }
    pthread_mutex_unlock(&b->tx_lock);

    if (io_error) {
        disconnect_client(b);
        return;
    }

    uint32_t want = WC_EVENT_READABLE | (need_writable ? WC_EVENT_WRITABLE : 0U);
    update_client_watch_mask(b, want);
}

static void on_clip_wake_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct clipboard_bridge *b = userdata;
    uint64_t cnt = 0;
    while (read(fd, &cnt, sizeof(cnt)) > 0) {}
    if (!b || !b->running)
        return;
    flush_tx(b);
}

static void handle_rx(struct clipboard_bridge *b)
{
    for (;;) {
        if (b->rx_hdr_got < CLIP_HDR_BYTES) {
            ssize_t n = recv(b->client_fd,
                             b->rx_hdr + b->rx_hdr_got,
                             CLIP_HDR_BYTES - b->rx_hdr_got,
                             MSG_DONTWAIT);
            if (n > 0) {
                b->rx_hdr_got += (size_t)n;
                if (b->rx_hdr_got < CLIP_HDR_BYTES)
                    continue;
                uint32_t len = (uint32_t)b->rx_hdr[0] |
                               ((uint32_t)b->rx_hdr[1] << 8U) |
                               ((uint32_t)b->rx_hdr[2] << 16U) |
                               ((uint32_t)b->rx_hdr[3] << 24U);
                if (len == 0U) {
                    b->rx_hdr_got = 0;
                    continue;
                }
                if (len > CLIP_MAX_BYTES) {
                    LOGE("clipboard frame too large: %u", len);
                    disconnect_client(b);
                    return;
                }
                b->rx_len = len;
                b->rx_got = 0;
                b->rx_buf = malloc((size_t)len + 1U);
                if (!b->rx_buf) {
                    disconnect_client(b);
                    return;
                }
            } else if (n == 0) {
                disconnect_client(b);
                return;
            } else {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return;
                disconnect_client(b);
                return;
            }
        }

        if (b->rx_buf && b->rx_got < b->rx_len) {
            ssize_t n = recv(b->client_fd,
                             b->rx_buf + b->rx_got,
                             b->rx_len - b->rx_got,
                             MSG_DONTWAIT);
            if (n > 0) {
                b->rx_got += (size_t)n;
                if (b->rx_got < b->rx_len)
                    continue;
            } else if (n == 0) {
                disconnect_client(b);
                return;
            } else {
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return;
                disconnect_client(b);
                return;
            }
        }

        if (b->rx_buf && b->rx_got == b->rx_len) {
            b->rx_buf[b->rx_len] = '\0';
            if (b->on_text)
                b->on_text(b->userdata, b->rx_buf, (size_t)b->rx_len);
            reset_rx_locked_thread(b);
        }
    }
}

static void on_clip_client_event(int fd, uint32_t mask, void *userdata)
{
    struct clipboard_bridge *b = userdata;
    if (!b || !b->running || fd != b->client_fd)
        return;

    if (mask & (WC_EVENT_HANGUP | WC_EVENT_ERROR)) {
        LOGI("clipboard bridge client disconnected");
        disconnect_client(b);
        return;
    }
    if (mask & WC_EVENT_READABLE) {
        handle_rx(b);
        if (b->client_fd < 0)
            return;
    }
    if (mask & WC_EVENT_WRITABLE) {
        flush_tx(b);
    }
}

static void on_clip_listen_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct clipboard_bridge *b = userdata;
    if (!b || !b->running)
        return;

    int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0)
        return;

    disconnect_client(b);
    b->client_fd = cfd;
    b->client_mask = WC_EVENT_READABLE;
    b->client_watch = wc_watch_fd(b->core, cfd, WC_EVENT_READABLE,
                                  on_clip_client_event, b);
    if (!b->client_watch) {
        disconnect_client(b);
        return;
    }
    LOGI("clipboard bridge client connected (fd=%d)", cfd);
    if (b->on_connected)
        b->on_connected(b->userdata);
}

static int open_listen_socket(const char *path)
{
    if (!path || path[0] == '\0' || strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;

    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOGE("socket(%s) failed: %s", path, strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
        LOGE("bind(%s) failed: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    chmod(path, 0666);
    if (listen(fd, 4) < 0) {
        LOGE("listen(%s) failed: %s", path, strerror(errno));
        close(fd);
        unlink(path);
        return -1;
    }
    return fd;
}

clipboard_bridge *clipboard_bridge_create(clipboard_text_cb on_text,
                                          clipboard_conn_cb on_connected,
                                          clipboard_conn_cb on_disconnected,
                                          void *userdata)
{
    clipboard_bridge *b = calloc(1, sizeof(*b));
    if (!b)
        return NULL;
    b->listen_fd = -1;
    b->client_fd = -1;
    b->wake_efd = -1;
    pthread_mutex_init(&b->tx_lock, NULL);
    b->on_text = on_text;
    b->on_connected = on_connected;
    b->on_disconnected = on_disconnected;
    b->userdata = userdata;
    return b;
}

void clipboard_bridge_destroy(clipboard_bridge *b)
{
    if (!b)
        return;
    clipboard_bridge_stop(b);
    pthread_mutex_destroy(&b->tx_lock);
    free(b);
}

void clipboard_bridge_set_socket_path(clipboard_bridge *b, const char *path)
{
    if (!b || !path)
        return;
    snprintf(b->socket_path, sizeof(b->socket_path), "%s", path);
}

void clipboard_bridge_start(clipboard_bridge *b, wc_core_t *core)
{
    if (!b || !core)
        return;
    clipboard_bridge_stop(b);

    b->core = core;
    b->wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (b->wake_efd < 0) {
        LOGE("eventfd failed: %s", strerror(errno));
        return;
    }
    b->listen_fd = open_listen_socket(b->socket_path);
    if (b->listen_fd < 0) {
        close(b->wake_efd);
        b->wake_efd = -1;
        return;
    }

    b->running = true;
    b->wake_watch = wc_watch_fd(core, b->wake_efd, WC_EVENT_READABLE,
                                on_clip_wake_event, b);
    b->listen_watch = wc_watch_fd(core, b->listen_fd, WC_EVENT_READABLE,
                                  on_clip_listen_event, b);
    if (!b->wake_watch || !b->listen_watch) {
        clipboard_bridge_stop(b);
        return;
    }
    LOGI("clipboard bridge listening on %s", b->socket_path);
}

void clipboard_bridge_stop(clipboard_bridge *b)
{
    if (!b)
        return;
    b->running = false;
    disconnect_client(b);

    if (b->core) {
        if (b->listen_watch) {
            wc_unwatch_fd(b->core, b->listen_watch);
            b->listen_watch = NULL;
        }
        if (b->wake_watch) {
            wc_unwatch_fd(b->core, b->wake_watch);
            b->wake_watch = NULL;
        }
        b->core = NULL;
    }
    if (b->listen_fd >= 0) {
        close(b->listen_fd);
        b->listen_fd = -1;
        if (b->socket_path[0] != '\0')
            unlink(b->socket_path);
    }
    if (b->wake_efd >= 0) {
        close(b->wake_efd);
        b->wake_efd = -1;
    }
}

bool clipboard_bridge_send_utf8(clipboard_bridge *b, const char *utf8, size_t len)
{
    if (!b || !b->running || !utf8 || len == 0 || len > CLIP_MAX_BYTES)
        return false;

    size_t frame_len = CLIP_HDR_BYTES + len;
    uint8_t *frame = malloc(frame_len);
    if (!frame)
        return false;

    uint32_t ulen = (uint32_t)len;
    frame[0] = (uint8_t)(ulen & 0xFFU);
    frame[1] = (uint8_t)((ulen >> 8U) & 0xFFU);
    frame[2] = (uint8_t)((ulen >> 16U) & 0xFFU);
    frame[3] = (uint8_t)((ulen >> 24U) & 0xFFU);
    memcpy(frame + CLIP_HDR_BYTES, utf8, len);

    pthread_mutex_lock(&b->tx_lock);
    if (!b->running || b->client_fd < 0) {
        pthread_mutex_unlock(&b->tx_lock);
        free(frame);
        return false;
    }
    if (!b->tx_buf) {
        b->tx_buf = frame;
        b->tx_len = frame_len;
        b->tx_off = 0;
    } else {
        free(b->pending_buf);
        b->pending_buf = frame;
        b->pending_len = frame_len;
    }
    if (b->wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t wr = write(b->wake_efd, &one, sizeof(one));
        (void)wr;
    }
    pthread_mutex_unlock(&b->tx_lock);
    return true;
}
