/*
 * Wire transport and protocol framing for inputgrab.
 *
 * Manages non-blocking 32-byte record delivery, partial-record tail buffering,
 * back-pressure drop accounting / SYN_DROPPED resync, and initial device
 * handshake records.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "input_grab_internal.h"
#include "socket_utils.h"

/* Tail of a record that only went out partially. A stream socket can accept
 * fewer than 32 bytes, and losing the rest would desync the framing for good,
 * so the remainder is held here and flushed before anything else. */
uint8_t g_pending[IGRAB_REC_SIZE];
size_t  g_pending_len = 0;
int     g_drops = 0;
int     g_need_resync = 0;

/*
 * Connect to the app's listening socket, which lives in the abstract namespace
 * (that is what android.net.LocalServerSocket creates). Abstract means there is
 * no file to find, chmod or clean up, and root needs one SELinux permission
 * fewer than for a socket inside the app's data directory. socket_utils'
 * connect_unix() only speaks filesystem paths, hence this one.
 */
int connect_abstract(const char *name)
{
    if (!name)
        return -1;
    size_t len = strlen(name);
    struct sockaddr_un addr;
    if (len + 1 > sizeof(addr.sun_path))
        return -1;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';            /* leading NUL == abstract namespace */
    memcpy(addr.sun_path + 1, name, len);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + len);

    if (connect(fd, (struct sockaddr *)&addr, alen) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int writable(int fd)
{
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    return poll(&p, 1, 0) > 0 && (p.revents & POLLOUT);
}

/* Flush a partial record. 1 = nothing pending anymore, 0 = still pending. */
static int flush_pending(int fd)
{
    while (g_pending_len > 0) {
        if (!writable(fd))
            return 0;
        ssize_t n = send(fd, g_pending + (IGRAB_REC_SIZE - g_pending_len),
                         g_pending_len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            g_pending_len -= (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return 0;
        return -1;
    }
    return 1;
}

/*
 * Send one record, never blocking. Under back-pressure the record is dropped
 * and counted: input that cannot be delivered is worth less than the ability to
 * keep polling for the toggle key. Returns 0 on success or a drop, -1 when the
 * socket is dead.
 */
int send_rec(int fd, const struct igrab_rec *rec)
{
    int fp = flush_pending(fd);
    if (fp < 0)
        return -1;
    if (fp == 0) {
        g_drops++;
        g_need_resync = 1;
        return 0;
    }

    if (!writable(fd)) {
        g_drops++;
        g_need_resync = 1;
        return 0;
    }

    ssize_t n = send(fd, rec, IGRAB_REC_SIZE, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n == IGRAB_REC_SIZE) {
        g_drops = 0;
        return 0;
    }
    if (n > 0) {
        /* Partial: stash the tail so the next call restores the framing. */
        memcpy(g_pending, rec, IGRAB_REC_SIZE);
        g_pending_len = IGRAB_REC_SIZE - (size_t)n;
        g_drops = 0;
        return 0;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        g_drops++;
        g_need_resync = 1;
        return 0;
    }
    return -1;
}

/* Tell the app that records were lost, so it can release every key/contact it
 * still believes is held instead of leaving them stuck on the desktop. Mirrors
 * what the kernel does with SYN_DROPPED. */
static int send_resync(int fd)
{
    struct igrab_rec rec;
    memset(&rec, 0, sizeof(rec));
    rec.rtype = IGRAB_REC_EVENT;
    rec.dev   = IGRAB_DEV_ALL;
    rec.etype = EV_SYN;
    rec.code  = SYN_DROPPED;
    if (send_rec(fd, &rec) < 0)
        return -1;
    /* Only clear once it actually left: a dropped resync marker is worse than
     * useless, it would hide the drop it was meant to report. */
    if (g_drops == 0 && g_pending_len == 0)
        g_need_resync = 0;
    return 0;
}

/*
 * Finish a partial record and, after any loss, deliver the global SYN_DROPPED
 * marker before normal traffic resumes. This is also driven by POLLOUT while
 * idle: waiting for another input event leaves a final KEY_UP or SYN_REPORT
 * stranded forever when the user stops moving.
 *
 *  1: normal records may be sent; 0: socket still back-pressured; -1: dead.
 */
int recover_output(int fd)
{
    int flushed = flush_pending(fd);
    if (flushed < 0)
        return -1;
    if (flushed == 0)
        return 0;
    if (!g_need_resync)
        return 1;
    if (send_resync(fd) < 0)
        return -1;
    return (!g_need_resync && g_pending_len == 0) ? 1 : 0;
}

int send_bye(int fd, int reason)
{
    /* Finish any half-written record first: leaving one truncated would put the
     * app's parser out of step with the stream, and this is the one record it
     * really has to be able to read. */
    if (g_pending_len > 0) {
        send_all(fd, g_pending + (IGRAB_REC_SIZE - g_pending_len), g_pending_len);
        g_pending_len = 0;
    }

    struct igrab_rec rec;
    memset(&rec, 0, sizeof(rec));
    rec.rtype = IGRAB_REC_BYE;
    rec.value = reason;
    /* Blocking on purpose: this is the last record and the socket has a send
     * timeout, so it cannot hang. Losing it would leave the app waiting for a
     * stream that has already ended. */
    return send_all(fd, &rec, sizeof(rec));
}

static void fill_device_record(struct igrab_rec *rec, int idx)
{
    const struct dev_entry *de = &g_devs[idx];
    memset(rec, 0, sizeof(*rec));
    rec->rtype = IGRAB_REC_DEVICE;
    rec->dev   = (uint16_t)idx;
    rec->etype = (uint16_t)de->cls;
    rec->aux[IGRAB_AUX_MIN_X] = de->min_x;
    rec->aux[IGRAB_AUX_MAX_X] = de->max_x;
    rec->aux[IGRAB_AUX_MIN_Y] = de->min_y;
    rec->aux[IGRAB_AUX_MAX_Y] = de->max_y;
    rec->aux[IGRAB_AUX_FLAGS] =
        (de->grabbed ? IGRAB_DEV_GRABBED : 0) |
        (de->passthrough ? IGRAB_DEV_PASSTHROUGH : 0) |
        (de->multitouch ? IGRAB_DEV_MULTITOUCH : 0) |
        (de->clickpad ? IGRAB_DEV_CLICKPAD : 0);
}

static void fill_axis_range_record(struct igrab_rec *rec, int idx,
                                   const struct tablet_axis_range *range)
{
    memset(rec, 0, sizeof(*rec));
    rec->rtype = IGRAB_REC_AXIS_RANGE;
    rec->dev = (uint16_t)idx;
    rec->code = (uint16_t)range->axis;
    rec->value = range->min;
    rec->aux[0] = range->max;
}

static int send_axis_ranges_impl(int sock, int idx, int blocking)
{
    const struct dev_entry *de = &g_devs[idx];
    for (int i = 0; i < de->tablet_range_count; i++) {
        struct igrab_rec rec;
        fill_axis_range_record(&rec, idx, &de->tablet_ranges[i]);
        if (blocking) {
            if (send_all(sock, &rec, sizeof(rec)) < 0)
                return -1;
        } else {
            if (send_rec(sock, &rec) < 0)
                return -1;
            if (g_pending_len != 0 || g_need_resync)
                return 0;
        }
    }
    return blocking ? 0 : 1;
}

static int send_axis_ranges(int sock, int idx)
{
    return send_axis_ranges_impl(sock, idx, 0);
}

static int send_axis_ranges_blocking(int sock, int idx)
{
    return send_axis_ranges_impl(sock, idx, 1);
}

/* A hotplugged device is grabbed before it can leak input to Android, but its
 * events stay local until its DEVICE record is definitely on the stream. The
 * non-blocking transport may drop a record under pressure, so retry on every
 * writable turn instead of treating that one announcement as expendable. */
int announce_pending_devices(int sock)
{
    for (int i = 0; i < g_ndevs; i++) {
        if (g_devs[i].fd < 0 || g_devs[i].announced)
            continue;

        int ready = recover_output(sock);
        if (ready <= 0)
            return ready;

        struct igrab_rec rec;
        fill_device_record(&rec, i);
        if (send_rec(sock, &rec) < 0)
            return -1;
        if (g_pending_len != 0 || g_need_resync)
            return 0;
        int ranges = send_axis_ranges(sock, i);
        if (ranges <= 0)
            return ranges;
        g_devs[i].announced = 1;
        LOGI("announced device %d '%s'", i, g_devs[i].name);
    }
    return 1;
}

int has_unannounced_devices(void)
{
    for (int i = 0; i < g_ndevs; i++) {
        if (g_devs[i].fd >= 0 && !g_devs[i].announced)
            return 1;
    }
    return 0;
}

int send_device_list(int sock, int grabbed)
{
    if (g_gamepad_setup_failed)
        return -1; /* Never send READY after a synchronous controller failure. */
    struct igrab_rec rec;

    memset(&rec, 0, sizeof(rec));
    rec.rtype  = IGRAB_REC_HELLO;
    rec.value  = IGRAB_PROTO_VERSION;
    rec.aux[0] = grabbed;
    rec.aux[1] = (int32_t)getpid();
    if (send_all(sock, &rec, sizeof(rec)) < 0)
        return -1;

    for (int i = 0; i < g_ndevs; i++) {
        fill_device_record(&rec, i);
        if (send_all(sock, &rec, sizeof(rec)) < 0)
            return -1;
        if (send_axis_ranges_blocking(sock, i) < 0)
            return -1;
        g_devs[i].announced = 1;
    }

    if (pending_gamepad_leases() || pending_gold())
        return 0; // READY requires Android suppression and the Gold output grab.
    memset(&rec, 0, sizeof(rec));
    rec.rtype = IGRAB_REC_READY;
    rec.aux[0] = controlled_device_count();
    return send_all(sock, &rec, sizeof(rec));
}
