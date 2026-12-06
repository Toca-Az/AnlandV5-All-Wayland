#define _GNU_SOURCE
#include "anland_audio.h"
#include "anland_camera.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * Standalone All-Wayland container peripheral bridge (PipeWire <-> Android AF_UNIX).
 *
 * Strictly zero-polling:
 *   - Blocks exclusively in epoll_wait(..., -1).
 *   - Discovers Android socket creation/recreation via inotify on runtime_dir.
 *   - Detects Android disconnects immediately via EPOLLRDHUP | EPOLLHUP.
 *   - Uses a one-shot timerfd ONLY if connect() races between bind() and listen().
 *   - Reuses libdisplay_producer's anland_audio.c (including on-demand mic
 *     AUDIO_MSG_MIC_START/STOP) and anland_camera.c (shared-memory hot-standby)
 *     without display_daemon or legacy display_producer transport.
 */

#define BRIDGE_MAX_CAMERAS 8

enum watch_tag {
    TAG_SIGNAL = 1,
    TAG_INOTIFY = 2,
    TAG_RETRY_TIMER = 3,
    TAG_AUDIO_CONN = 4,
    TAG_CAM_BOOTSTRAP = 5,
    TAG_CAM_CONN = 6,
};

struct bridge_ctx {
    int epfd;
    int lock_fd;
    int sig_fd;
    int ino_fd;
    int ino_wd;
    int retry_tfd;

    char runtime_dir[256];
    char audio_sock[320];
    char camera_sock[320];
    bool enable_audio;
    bool enable_camera;

    int audio_watch_fd;
    int cam_bootstrap_fd;
    int cam_watch_fd;
};

static void close_epoll_fd(int epfd, int *fd)
{
    if (*fd >= 0) {
        (void)epoll_ctl(epfd, EPOLL_CTL_DEL, *fd, NULL);
        close(*fd);
        *fd = -1;
    }
}

static void arm_retry_once(struct bridge_ctx *b, int delay_ms)
{
    if (b->retry_tfd < 0)
        return;
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    if (delay_ms > 0) {
        its.it_value.tv_sec = delay_ms / 1000;
        its.it_value.tv_nsec = (long)(delay_ms % 1000) * 1000000L;
    }
    (void)timerfd_settime(b->retry_tfd, 0, &its, NULL);
}

static int connect_seqpacket_nonblock(const char *path, bool *out_transient)
{
    *out_transient = false;
    if (!path || path[0] == '\0')
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path))
        return -1;
    memcpy(addr.sun_path, path, strlen(path));

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) == 0)
        return fd;

    if (errno == EAGAIN || errno == ECONNREFUSED || errno == EINPROGRESS)
        *out_transient = true;

    close(fd);
    return -1;
}

static void try_connect_audio(struct bridge_ctx *b, bool *need_retry)
{
    if (!b->enable_audio || b->audio_watch_fd >= 0)
        return;

    bool transient = false;
    int fd = connect_seqpacket_nonblock(b->audio_sock, &transient);
    if (fd < 0) {
        if (transient)
            *need_retry = true;
        return;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLRDHUP | EPOLLHUP | EPOLLERR;
    ev.data.u32 = TAG_AUDIO_CONN;
    if (epoll_ctl(b->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        close(fd);
        return;
    }

    b->audio_watch_fd = fd;
    anland_audio_set_fd(fd);
    fprintf(stderr, "anland-bridge: connected audio -> %s\n", b->audio_sock);
}

static void try_connect_camera(struct bridge_ctx *b, bool *need_retry)
{
    if (!b->enable_camera || b->cam_bootstrap_fd >= 0 || b->cam_watch_fd >= 0)
        return;

    bool transient = false;
    int fd = connect_seqpacket_nonblock(b->camera_sock, &transient);
    if (fd < 0) {
        if (transient)
            *need_retry = true;
        return;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR;
    ev.data.u32 = TAG_CAM_BOOTSTRAP;
    if (epoll_ctl(b->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        close(fd);
        return;
    }

    b->cam_bootstrap_fd = fd;
    fprintf(stderr, "anland-bridge: camera bootstrap connected -> %s\n", b->camera_sock);
}

static void try_connect_all(struct bridge_ctx *b)
{
    bool need_retry = false;
    try_connect_audio(b, &need_retry);
    try_connect_camera(b, &need_retry);
    if (need_retry)
        arm_retry_once(b, 50);
    else
        arm_retry_once(b, 0);
}

static void handle_camera_bootstrap(struct bridge_ctx *b)
{
    if (b->cam_bootstrap_fd < 0)
        return;

    uint32_t num_cameras = 0;
    struct iovec iov = { .iov_base = &num_cameras, .iov_len = sizeof(num_cameras) };
    union {
        char buf[CMSG_SPACE(sizeof(int) * (1 + BRIDGE_MAX_CAMERAS))];
        struct cmsghdr align;
    } cmsg;
    memset(&cmsg, 0, sizeof(cmsg));

    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = cmsg.buf,
        .msg_controllen = sizeof(cmsg.buf),
    };

    ssize_t n = recvmsg(b->cam_bootstrap_fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;

    int rx_fds[1 + BRIDGE_MAX_CAMERAS];
    int n_fds = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        if (c->cmsg_len < CMSG_LEN(0))
            continue;
        size_t cnt = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < cnt; i++) {
            int rfd = -1;
            memcpy(&rfd, (char *)CMSG_DATA(c) + i * sizeof(int), sizeof(int));
            if (n_fds < (int)(sizeof(rx_fds) / sizeof(rx_fds[0])))
                rx_fds[n_fds++] = rfd;
            else if (rfd >= 0)
                close(rfd);
        }
    }

    close_epoll_fd(b->epfd, &b->cam_bootstrap_fd);

    if (n != (ssize_t)sizeof(num_cameras) || (msg.msg_flags & MSG_CTRUNC) ||
        num_cameras > BRIDGE_MAX_CAMERAS || n_fds != (int)(1 + num_cameras)) {
        fprintf(stderr, "anland-bridge: invalid camera handshake (n=%zd ncam=%u nfds=%d)\n",
                n, num_cameras, n_fds);
        for (int i = 0; i < n_fds; i++) {
            if (rx_fds[i] >= 0)
                close(rx_fds[i]);
        }
        return;
    }

    int ctrl_fd = rx_fds[0];
    int watch_dup = fcntl(ctrl_fd, F_DUPFD_CLOEXEC, 3);
    if (watch_dup >= 0) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLRDHUP | EPOLLHUP | EPOLLERR;
        ev.data.u32 = TAG_CAM_CONN;
        if (epoll_ctl(b->epfd, EPOLL_CTL_ADD, watch_dup, &ev) == 0) {
            b->cam_watch_fd = watch_dup;
        } else {
            close(watch_dup);
        }
    }

    anland_camera_set_resources(ctrl_fd, &rx_fds[1], (int)num_cameras);
    fprintf(stderr, "anland-bridge: attached %u camera(s)\n", num_cameras);
}

static void drain_inotify(struct bridge_ctx *b)
{
    uint8_t buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t len = read(b->ino_fd, buf, sizeof(buf));
        if (len <= 0)
            break;
    }
    try_connect_all(b);
}

static void derive_parent_dir(const char *sock_path, char *out_dir, size_t out_sz)
{
    const char *slash = strrchr(sock_path, '/');
    if (slash && slash > sock_path) {
        size_t len = (size_t)(slash - sock_path);
        if (len >= out_sz)
            len = out_sz - 1;
        memcpy(out_dir, sock_path, len);
        out_dir[len] = '\0';
    } else {
        snprintf(out_dir, out_sz, ".");
    }
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [--runtime-dir DIR] [--audio-sock PATH] [--camera-sock PATH] "
            "[--no-audio] [--no-camera]\n",
            prog);
}

int main(int argc, char **argv)
{
    struct bridge_ctx b;
    memset(&b, 0, sizeof(b));
    b.epfd = -1;
    b.lock_fd = -1;
    b.sig_fd = -1;
    b.ino_fd = -1;
    b.ino_wd = -1;
    b.retry_tfd = -1;
    b.audio_watch_fd = -1;
    b.cam_bootstrap_fd = -1;
    b.cam_watch_fd = -1;
    b.enable_audio = true;
    b.enable_camera = true;

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    snprintf(b.runtime_dir, sizeof(b.runtime_dir), "%s",
             (xdg && xdg[0] != '\0') ? xdg : "/run/user/1000");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--runtime-dir") == 0 && i + 1 < argc) {
            snprintf(b.runtime_dir, sizeof(b.runtime_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--audio-sock") == 0 && i + 1 < argc) {
            snprintf(b.audio_sock, sizeof(b.audio_sock), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--camera-sock") == 0 && i + 1 < argc) {
            snprintf(b.camera_sock, sizeof(b.camera_sock), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--no-audio") == 0) {
            b.enable_audio = false;
        } else if (strcmp(argv[i], "--no-camera") == 0) {
            b.enable_camera = false;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (b.audio_sock[0] == '\0')
        snprintf(b.audio_sock, sizeof(b.audio_sock), "%s/anland-audio.sock", b.runtime_dir);
    if (b.camera_sock[0] == '\0')
        snprintf(b.camera_sock, sizeof(b.camera_sock), "%s/anland-camera.sock", b.runtime_dir);

    if (b.enable_audio && b.audio_sock[0] != '\0')
        derive_parent_dir(b.audio_sock, b.runtime_dir, sizeof(b.runtime_dir));

    /* Single-instance lock per audio socket so duplicate daemons never ping-pong accept(). */
    {
        char lock_path[340];
        const char *abase = strrchr(b.audio_sock, '/');
        abase = abase ? (abase + 1) : b.audio_sock;
        snprintf(lock_path, sizeof(lock_path), "/tmp/.%s.lock", abase);
        b.lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (b.lock_fd >= 0 && flock(b.lock_fd, LOCK_EX | LOCK_NB) < 0) {
            fprintf(stderr, "anland-bridge: another instance already owns %s, exiting\n",
                    b.audio_sock);
            close(b.lock_fd);
            return 0;
        }
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    (void)sigprocmask(SIG_BLOCK, &mask, NULL);

    int rc = 1;
    b.epfd = epoll_create1(EPOLL_CLOEXEC);
    b.sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    b.ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    b.retry_tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (b.epfd < 0 || b.sig_fd < 0 || b.ino_fd < 0 || b.retry_tfd < 0) {
        fprintf(stderr, "anland-bridge: epoll/fd init failed: %s\n", strerror(errno));
        goto out;
    }

    b.ino_wd = inotify_add_watch(b.ino_fd, b.runtime_dir,
                                 IN_CREATE | IN_ATTRIB | IN_MOVED_TO);
    if (b.ino_wd < 0) {
        fprintf(stderr, "anland-bridge: warning: inotify_add_watch(%s) failed: %s\n",
                b.runtime_dir, strerror(errno));
    }

    {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u32 = TAG_SIGNAL;
        if (epoll_ctl(b.epfd, EPOLL_CTL_ADD, b.sig_fd, &ev) < 0)
            goto out;

        ev.data.u32 = TAG_INOTIFY;
        if (epoll_ctl(b.epfd, EPOLL_CTL_ADD, b.ino_fd, &ev) < 0)
            goto out;

        ev.data.u32 = TAG_RETRY_TIMER;
        if (epoll_ctl(b.epfd, EPOLL_CTL_ADD, b.retry_tfd, &ev) < 0)
            goto out;
    }

    if (b.enable_audio) {
        if (anland_audio_start() < 0) {
            fprintf(stderr, "anland-bridge: anland_audio_start failed\n");
            goto out;
        }
    }
    if (b.enable_camera) {
        if (anland_camera_start() < 0) {
            fprintf(stderr, "anland-bridge: anland_camera_start failed\n");
            goto out;
        }
    }

    fprintf(stderr, "anland-bridge: started (zero-polling epoll, dir=%s audio=%s cam=%s)\n",
            b.runtime_dir,
            b.enable_audio ? b.audio_sock : "off",
            b.enable_camera ? b.camera_sock : "off");

    try_connect_all(&b);

    bool running = true;
    while (running) {
        struct epoll_event events[8];
        int n = epoll_wait(b.epfd, events, 8, -1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("anland-bridge: epoll_wait");
            break;
        }
        for (int i = 0; i < n; i++) {
            uint32_t tag = events[i].data.u32;
            uint32_t mask_ev = events[i].events;
            switch (tag) {
            case TAG_SIGNAL: {
                struct signalfd_siginfo fdsi;
                while (read(b.sig_fd, &fdsi, sizeof(fdsi)) > 0) {}
                running = false;
                break;
            }
            case TAG_INOTIFY:
                drain_inotify(&b);
                break;
            case TAG_RETRY_TIMER: {
                uint64_t exp = 0;
                while (read(b.retry_tfd, &exp, sizeof(exp)) > 0) {}
                try_connect_all(&b);
                break;
            }
            case TAG_AUDIO_CONN:
                if (mask_ev & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                    fprintf(stderr, "anland-bridge: audio socket disconnected\n");
                    anland_audio_set_fd(-1);
                    close_epoll_fd(b.epfd, &b.audio_watch_fd);
                    try_connect_all(&b);
                }
                break;
            case TAG_CAM_BOOTSTRAP:
                if (mask_ev & EPOLLIN) {
                    handle_camera_bootstrap(&b);
                } else if (mask_ev & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                    close_epoll_fd(b.epfd, &b.cam_bootstrap_fd);
                }
                break;
            case TAG_CAM_CONN:
                if (mask_ev & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) {
                    fprintf(stderr, "anland-bridge: camera socket disconnected\n");
                    anland_camera_clear();
                    close_epoll_fd(b.epfd, &b.cam_watch_fd);
                    try_connect_all(&b);
                }
                break;
            default:
                break;
            }
        }
    }

    rc = 0;

out:
    close_epoll_fd(b.epfd, &b.audio_watch_fd);
    close_epoll_fd(b.epfd, &b.cam_bootstrap_fd);
    close_epoll_fd(b.epfd, &b.cam_watch_fd);
    if (b.enable_camera)
        anland_camera_stop();
    if (b.enable_audio)
        anland_audio_stop();
    if (b.retry_tfd >= 0)
        close(b.retry_tfd);
    if (b.ino_fd >= 0)
        close(b.ino_fd);
    if (b.sig_fd >= 0)
        close(b.sig_fd);
    if (b.epfd >= 0)
        close(b.epfd);
    if (b.lock_fd >= 0)
        close(b.lock_fd);
    return rc;
}
