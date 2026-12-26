#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "clipboard_bridge.h"

/* Minimal wc_core event-loop stub for host-side testing. */
#define MAX_WATCHES 16

struct wc_fd_watch {
    int fd;
    uint32_t mask;
    wc_fd_callback_t cb;
    void *userdata;
    int active;
};

struct wc_core {
    struct wc_fd_watch watches[MAX_WATCHES];
};

wc_fd_watch_t *wc_watch_fd(wc_core_t *core,
                           int fd,
                           uint32_t mask,
                           wc_fd_callback_t cb,
                           void *userdata)
{
    if (!core || fd < 0 || !cb)
        return NULL;
    for (int i = 0; i < MAX_WATCHES; i++) {
        if (!core->watches[i].active) {
            core->watches[i] = (struct wc_fd_watch){
                .fd = fd,
                .mask = mask,
                .cb = cb,
                .userdata = userdata,
                .active = 1,
            };
            return &core->watches[i];
        }
    }
    return NULL;
}

wc_status_t wc_update_watch_fd(wc_core_t *core,
                               wc_fd_watch_t *watch,
                               uint32_t mask)
{
    if (!core || !watch || !watch->active)
        return WC_ERR_INVALID_ARG;
    watch->mask = mask;
    return WC_OK;
}

static int g_double_unwatch = 0;

void wc_unwatch_fd(wc_core_t *core, wc_fd_watch_t *watch)
{
    (void)core;
    if (watch) {
        if (!watch->active)
            g_double_unwatch++;
        watch->active = 0;
        watch->fd = -1;
        watch->cb = NULL;
    }
}

static void pump_core(wc_core_t *core, int turns)
{
    for (int t = 0; t < turns; t++) {
        struct pollfd pfds[MAX_WATCHES];
        struct wc_fd_watch *ptrs[MAX_WATCHES];
        int n = 0;
        for (int i = 0; i < MAX_WATCHES; i++) {
            if (!core->watches[i].active)
                continue;
            short ev = 0;
            if (core->watches[i].mask & WC_EVENT_READABLE)
                ev |= POLLIN;
            if (core->watches[i].mask & WC_EVENT_WRITABLE)
                ev |= POLLOUT;
            pfds[n] = (struct pollfd){ .fd = core->watches[i].fd, .events = ev };
            ptrs[n] = &core->watches[i];
            n++;
        }
        if (n == 0)
            break;
        int ready = poll(pfds, (nfds_t)n, 5);
        if (ready <= 0)
            break;
        for (int i = 0; i < n; i++) {
            if (pfds[i].revents == 0 || !ptrs[i]->active || !ptrs[i]->cb)
                continue;
            uint32_t m = 0;
            if (pfds[i].revents & POLLIN)
                m |= WC_EVENT_READABLE;
            if (pfds[i].revents & POLLOUT)
                m |= WC_EVENT_WRITABLE;
            if (pfds[i].revents & POLLHUP)
                m |= WC_EVENT_HANGUP;
            if (pfds[i].revents & POLLERR)
                m |= WC_EVENT_ERROR;
            ptrs[i]->cb(ptrs[i]->fd, m, ptrs[i]->userdata);
        }
    }
}

static int g_failures = 0;
#define CHECK(cond, label) do { \
    if (cond) { \
        printf("ok   %s\n", (label)); \
    } else { \
        printf("FAIL %s (line %d)\n", (label), __LINE__); \
        g_failures++; \
    } \
} while (0)

struct test_ctx {
    int connected;
    int disconnected;
    int text_count;
    char last_text[256];
    size_t last_len;
};

static void on_text(void *userdata, const char *utf8, size_t len)
{
    struct test_ctx *ctx = userdata;
    ctx->text_count++;
    ctx->last_len = len;
    size_t copy = len < sizeof(ctx->last_text) - 1 ? len : sizeof(ctx->last_text) - 1;
    memcpy(ctx->last_text, utf8, copy);
    ctx->last_text[copy] = '\0';
}

static void on_conn(void *userdata)
{
    ((struct test_ctx *)userdata)->connected++;
}

static void on_disc(void *userdata)
{
    ((struct test_ctx *)userdata)->disconnected++;
}

static int connect_client(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_frame(int fd, uint32_t len, const char *payload)
{
    uint8_t hdr[4] = {
        (uint8_t)(len & 0xFFU),
        (uint8_t)((len >> 8U) & 0xFFU),
        (uint8_t)((len >> 16U) & 0xFFU),
        (uint8_t)((len >> 24U) & 0xFFU),
    };
    ssize_t w1 = send(fd, hdr, 4, 0);
    (void)w1;
    if (payload && len > 0) {
        ssize_t w2 = send(fd, payload, len, 0);
        (void)w2;
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    /* Null / boundary checks */
    clipboard_bridge_destroy(NULL);
    clipboard_bridge_set_socket_path(NULL, "/tmp/x");
    clipboard_bridge_start(NULL, NULL);
    clipboard_bridge_stop(NULL);
    CHECK(!clipboard_bridge_send_utf8(NULL, "hi", 2),
          "send_utf8 rejects NULL bridge");

    char dir_tmpl[] = "/tmp/wayshim_clip_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != NULL, "mkdtemp for clipboard test");
    if (!dir)
        return 1;
    char sock_path[108];
    snprintf(sock_path, sizeof(sock_path), "%s/clip.sock", dir);

    wc_core_t core;
    memset(&core, 0, sizeof(core));
    struct test_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));

    clipboard_bridge *b = clipboard_bridge_create(on_text, on_conn, on_disc, &ctx);
    CHECK(b != NULL, "clipboard_bridge_create succeeds");
    CHECK(!clipboard_bridge_send_utf8(b, "hi", 2),
          "send_utf8 fails before start");

    clipboard_bridge_set_socket_path(b, sock_path);
    clipboard_bridge_start(b, &core);

    CHECK(!clipboard_bridge_send_utf8(b, "hi", 2),
          "send_utf8 fails when no client connected");
    CHECK(!clipboard_bridge_send_utf8(b, "hi", 0),
          "send_utf8 rejects len == 0");
    CHECK(!clipboard_bridge_send_utf8(b, "hi", (4U * 1024U * 1024U) + 1U),
          "send_utf8 rejects len > 4 MiB");

    int cfd = connect_client(sock_path);
    CHECK(cfd >= 0, "client connects to clipboard bridge");
    pump_core(&core, 4);
    CHECK(ctx.connected == 1, "on_connected fired");

    /* Zero-length frame ignored, followed by valid UTF-8 frame */
    send_frame(cfd, 0, NULL);
    const char *hello = "clipboard-utf8-\xE4\xB8\xAD\xE6\x96\x87";
    send_frame(cfd, (uint32_t)strlen(hello), hello);
    pump_core(&core, 4);
    CHECK(ctx.text_count == 1 && ctx.last_len == strlen(hello)
          && strcmp(ctx.last_text, hello) == 0,
          "zero-len frame ignored and valid UTF-8 received");

    /* Fragmented byte-by-byte RX */
    const char *frag = "fragmented";
    uint8_t pkt[4 + 10];
    pkt[0] = 10; pkt[1] = 0; pkt[2] = 0; pkt[3] = 0;
    memcpy(pkt + 4, frag, 10);
    for (size_t i = 0; i < sizeof(pkt); i++) {
        ssize_t w = send(cfd, &pkt[i], 1, 0);
        (void)w;
        pump_core(&core, 2);
    }
    CHECK(ctx.text_count == 2 && strcmp(ctx.last_text, frag) == 0,
          "fragmented 1-byte RX reassembled");

    /* TX from host to client */
    const char *out_txt = "from-android";
    CHECK(clipboard_bridge_send_utf8(b, out_txt, strlen(out_txt)),
          "send_utf8 queues frame");
    pump_core(&core, 4);
    uint8_t rx_hdr[4];
    char rx_buf[32] = {0};
    CHECK(recv(cfd, rx_hdr, 4, MSG_WAITALL) == 4
          && rx_hdr[0] == (uint8_t)strlen(out_txt)
          && recv(cfd, rx_buf, strlen(out_txt), MSG_WAITALL) == (ssize_t)strlen(out_txt)
          && strcmp(rx_buf, out_txt) == 0,
          "client receives TX frame");

    /* Oversized frame disconnects client */
    send_frame(cfd, (4U * 1024U * 1024U) + 1U, NULL);
    pump_core(&core, 4);
    CHECK(ctx.disconnected == 1, "oversized frame disconnects client");
    close(cfd);

    /* Stopping while a client is connected unwatches cleanly with no double-unwatch */
    int cfd2 = connect_client(sock_path);
    CHECK(cfd2 >= 0, "second client connects before stop");
    pump_core(&core, 4);
    CHECK(ctx.connected == 2, "second on_connected fired");
    clipboard_bridge_stop(b);
    CHECK(ctx.disconnected == 2, "on_disconnected fired once on stop");
    CHECK(g_double_unwatch == 0, "no double wc_unwatch_fd calls");
    close(cfd2);

    clipboard_bridge_destroy(b);
    unlink(sock_path);
    rmdir(dir);
    return g_failures ? 1 : 0;
}
