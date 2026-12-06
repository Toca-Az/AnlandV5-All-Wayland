#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * Zero-copy DMA-BUF allocator LD_PRELOAD shim for unpatched Wayland clients /
 * nested compositors (e.g., Niri on Freedreno KGSL) running inside a container.
 *
 * When Mesa allocates swapchain-sized buffers (>= 512 KiB) via DMA_HEAP_IOCTL_ALLOC,
 * this shim requests an Android Vulkan OPAQUE_FD buffer over <WAYLAND_DISPLAY>.alloc
 * (one-shot AF_UNIX SOCK_SEQPACKET + SCM_RIGHTS). Any small allocation or unavailable
 * socket transparently falls back to the kernel's native DMA_HEAP_IOCTL_ALLOC.
 */

#define MIN_ZEROCOPY_ALLOC_BYTES (512ULL * 1024ULL)

typedef int (*real_ioctl_fn)(int fd, unsigned long request, ...);
static real_ioctl_fn g_real_ioctl = NULL;
static char g_alloc_sock_path[256];

__attribute__((constructor))
static void anland_dmabuf_preload_init(void)
{
    g_real_ioctl = (real_ioctl_fn)dlsym(RTLD_NEXT, "ioctl");

    const char *explicit_sock = getenv("ANLAND_ALLOC_SOCK");
    if (explicit_sock && explicit_sock[0] != '\0') {
        snprintf(g_alloc_sock_path, sizeof(g_alloc_sock_path), "%s", explicit_sock);
    } else {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        const char *wld = getenv("WAYLAND_DISPLAY");
        if (!xdg || xdg[0] == '\0')
            xdg = "/run/user/1000";
        if (!wld || wld[0] == '\0')
            wld = "wayland-0";
        if (wld[0] == '/')
            snprintf(g_alloc_sock_path, sizeof(g_alloc_sock_path), "%s.alloc", wld);
        else
            snprintf(g_alloc_sock_path, sizeof(g_alloc_sock_path), "%s/%s.alloc", xdg, wld);
    }

    /* Strip LD_PRELOAD when ANLAND_PRELOAD_ONCE=1 so nested compositors (Niri)
     * do not inject the host-compositor shim into every child Wayland client. */
    const char *once = getenv("ANLAND_PRELOAD_ONCE");
    if (once && strcmp(once, "1") == 0) {
        unsetenv("LD_PRELOAD");
        unsetenv("ANLAND_PRELOAD_ONCE");
    }
}

static int try_alloc_from_android(uint64_t req_len, uint32_t fd_flags)
{
    if (g_alloc_sock_path[0] == '\0' || strlen(g_alloc_sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;

    int sfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (sfd < 0)
        return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, g_alloc_sock_path, strlen(g_alloc_sock_path));

    if (connect(sfd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sfd);
        return -1;
    }

    if (send(sfd, &req_len, sizeof(req_len), MSG_NOSIGNAL) != (ssize_t)sizeof(req_len)) {
        close(sfd);
        return -1;
    }

    uint64_t actual_len = 0;
    struct iovec iov = { .iov_base = &actual_len, .iov_len = sizeof(actual_len) };
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cmsg_buf;
    memset(&cmsg_buf, 0, sizeof(cmsg_buf));

    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = cmsg_buf.buf,
        .msg_controllen = sizeof(cmsg_buf.buf),
    };

    int recv_flags = (fd_flags & O_CLOEXEC) ? MSG_CMSG_CLOEXEC : 0;
    ssize_t n;
    do {
        n = recvmsg(sfd, &msg, recv_flags);
    } while (n < 0 && errno == EINTR);
    close(sfd);

    if (n != (ssize_t)sizeof(actual_len) || actual_len < req_len || (msg.msg_flags & MSG_CTRUNC))
        return -1;

    int rx_fd = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len >= CMSG_LEN(sizeof(int))) {
            memcpy(&rx_fd, CMSG_DATA(c), sizeof(int));
            break;
        }
    }
    return rx_fd;
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    if (!g_real_ioctl)
        g_real_ioctl = (real_ioctl_fn)dlsym(RTLD_NEXT, "ioctl");

    if ((unsigned int)request == (unsigned int)DMA_HEAP_IOCTL_ALLOC && arg != NULL) {
        struct dma_heap_allocation_data *alloc = (struct dma_heap_allocation_data *)arg;
        if (alloc->len >= MIN_ZEROCOPY_ALLOC_BYTES && alloc->fd == 0) {
            int zc_fd = try_alloc_from_android((uint64_t)alloc->len, alloc->fd_flags);
            if (zc_fd >= 0) {
                alloc->fd = (uint32_t)zc_fd;
                return 0;
            }
        }
    }

    return g_real_ioctl(fd, request, arg);
}
