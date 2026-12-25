/*
 * Controller Android-suppression leases (native EVIOCSMASK via pidfd_getfd and
 * ART GamepadInputLease fallback) and Android key passthrough uinput device.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "input_grab_internal.h"

unsigned long g_android_passthrough_keys[NBITS(KEY_MAX + 1)];
static unsigned long g_android_passthrough_down[NBITS(KEY_MAX + 1)];
int g_has_android_passthrough = 0;
static int g_uinput_fd = -1;

#ifndef EVIOCSMASK
struct input_mask {
    uint32_t type;
    uint32_t codes_size;
    uint64_t codes_ptr;
};
#define EVIOCGMASK _IOR('E', 0x92, struct input_mask)
#define EVIOCSMASK _IOW('E', 0x93, struct input_mask)
#endif

/* arm64 generic syscall numbers; the APK only ships arm64-v8a. */
#ifndef __NR_pidfd_open
#define __NR_pidfd_open 434
#endif
#ifndef __NR_pidfd_getfd
#define __NR_pidfd_getfd 438
#endif

int parse_android_keys_arg(const char *spec)
{
    memset(g_android_passthrough_keys, 0, sizeof(g_android_passthrough_keys));
    g_has_android_passthrough = 0;
    if (!spec || !spec[0])
        return 0;
    const char *p = spec;
    while (*p) {
        char *end = NULL;
        long code = strtol(p, &end, 10);
        if (end == p || code <= 0 || code > KEY_MAX)
            return -1;
        SET_BIT((int)code, g_android_passthrough_keys);
        g_has_android_passthrough = 1;
        if (*end == '\0')
            break;
        if (*end != ',' || end[1] == '\0')
            return -1;
        p = end + 1;
    }
    return 0;
}

static void write_uinput_event(int fd, uint16_t type, uint16_t code, int32_t value)
{
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    ssize_t n = write(fd, &ev, sizeof(ev));
    (void)n;
}

int init_android_passthrough_uinput(void)
{
    if (!g_has_android_passthrough || g_uinput_fd >= 0)
        return 0;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LOGE("open(/dev/uinput) failed: %s", strerror(errno));
        return -1;
    }
    if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 || ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0) {
        LOGE("uinput UI_SET_EVBIT failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    for (int code = 1; code <= KEY_MAX; code++) {
        if (TEST_BIT(code, g_android_passthrough_keys)) {
            if (ioctl(fd, UI_SET_KEYBIT, code) < 0) {
                LOGE("uinput UI_SET_KEYBIT(%d) failed: %s", code, strerror(errno));
                close(fd);
                return -1;
            }
        }
    }
    struct uinput_user_dev uidev;
    memset(&uidev, 0, sizeof(uidev));
    snprintf(uidev.name, sizeof(uidev.name), "%s", ANDROID_PASSTHROUGH_NAME);
    uidev.id.bustype = BUS_USB;
    uidev.id.vendor  = 0x18d1;
    uidev.id.product = 0x4e11;
    uidev.id.version = 1;
    if (write(fd, &uidev, sizeof(uidev)) != (ssize_t)sizeof(uidev)
            || ioctl(fd, UI_DEV_CREATE) < 0) {
        LOGE("uinput UI_DEV_CREATE failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    memset(g_android_passthrough_down, 0, sizeof(g_android_passthrough_down));
    g_uinput_fd = fd;
    LOGI("uinput Android passthrough ready");
    return 0;
}

void emit_android_passthrough_key(uint16_t code, int32_t value)
{
    if (g_uinput_fd < 0 || code > KEY_MAX)
        return;
    if (value != 0)
        SET_BIT(code, g_android_passthrough_down);
    else
        CLR_BIT(code, g_android_passthrough_down);
    write_uinput_event(g_uinput_fd, EV_KEY, code, value);
    write_uinput_event(g_uinput_fd, EV_SYN, SYN_REPORT, 0);
}

void close_android_passthrough_uinput(void)
{
    if (g_uinput_fd < 0)
        return;
    int any_released = 0;
    for (int code = 1; code <= KEY_MAX; code++) {
        if (TEST_BIT(code, g_android_passthrough_down)) {
            write_uinput_event(g_uinput_fd, EV_KEY, (uint16_t)code, 0);
            CLR_BIT(code, g_android_passthrough_down);
            any_released = 1;
        }
    }
    if (any_released)
        write_uinput_event(g_uinput_fd, EV_SYN, SYN_REPORT, 0);
    ioctl(g_uinput_fd, UI_DEV_DESTROY);
    close(g_uinput_fd);
    g_uinput_fd = -1;
}

/* Controller passthrough does not use EVIOCGRAB: that ioctl would also
 * silence every desktop reader of a bind-mounted /dev/input. Each child owns
 * an Android-only suppression lease and restores it on EOF or missed beats. */
int start_gamepad_lease(struct dev_entry *entry, const char *path)
{
    if (!g_apk || g_apk[0] != '/') {
        LOGE("controller passthrough needs the APK classpath");
        return -1;
    }
    if (!entry->name[0] || entry->vendor > 0xffff || entry->product > 0xffff)
        return -1;
    char vendor[5], product[5];
    snprintf(vendor, sizeof(vendor), "%04x", entry->vendor);
    snprintf(product, sizeof(product), "%04x", entry->product);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
        return -1;
    pid_t child = fork();
    if (child == 0) {
        close(pair[0]);
        if (dup2(pair[1], STDIN_FILENO) < 0 || dup2(pair[1], STDOUT_FILENO) < 0)
            _exit(127);
        if (pair[1] > STDERR_FILENO)
            close(pair[1]);
        DIR *fds = opendir("/proc/self/fd");
        if (!fds)
            _exit(127);
        struct dirent *ent;
        while ((ent = readdir(fds)) != NULL) {
            int inherited = atoi(ent->d_name);
            if (inherited > STDERR_FILENO)
                fcntl(inherited, F_SETFD, FD_CLOEXEC);
        }
        closedir(fds);
        if (setenv("CLASSPATH", g_apk, 1) < 0)
            _exit(127);
        execl("/system/bin/app_process", "app_process", "/system/bin",
              "com.wayshim.consumer.GamepadInputLease", path, entry->name,
              vendor, product, (char *)NULL);
        _exit(127);
    }
    close(pair[1]);
    if (child < 0) {
        close(pair[0]);
        return -1;
    }
    entry->lease_fd = pair[0];
    entry->lease_last_beat = entry->lease_started_at = igrab_now_ms();
    return 0;
}

int stop_gamepad_lease(struct dev_entry *entry)
{
    if (entry->lease_fd < 0)
        return 0;
    int fd = entry->lease_fd;
    int restored = entry->mask_path[0] == '\0';
    char release = 'R';
    send(fd, &release, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
    shutdown(fd, SHUT_WR);
    long deadline = igrab_now_ms() + 1000;
    while (!restored) {
        long remaining = deadline - igrab_now_ms();
        if (remaining <= 0)
            break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int ready = poll(&pfd, 1, (int)remaining);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0)
            break;
        unsigned char status[16];
        ssize_t n = recv(fd, status, sizeof(status), MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0)
            break;
        for (ssize_t i = 0; i < n; i++)
            if (status[i] == 2 || status[i] == 0)
                restored = 1;
    }
    close(fd);
    entry->lease_fd = -1;
    entry->mask_path[0] = '\0';
    entry->passthrough = 0;
    return restored ? 0 : -1;
}

static const unsigned int android_mask_types[] = { EV_KEY, EV_ABS, EV_REL, EV_MSC };
#define ANDROID_MASK_COUNT (sizeof(android_mask_types) / sizeof(android_mask_types[0]))
struct android_masks {
    unsigned long codes[ANDROID_MASK_COUNT][NBITS(KEY_CNT)];
};

static size_t android_mask_bytes(unsigned int type)
{
    size_t count;
    switch (type) {
    case EV_KEY: count = KEY_CNT; break;
    case EV_ABS: count = ABS_CNT; break;
    case EV_REL: count = REL_CNT; break;
    case EV_MSC: count = MSC_CNT; break;
    default: return 0;
    }
    return sizeof(unsigned long) * ((count + BITS_PER_LONG - 1) / BITS_PER_LONG);
}

static int android_mask_ioctl(int fd, unsigned long request, size_t index,
                              unsigned long *codes)
{
    struct input_mask mask = {
        .type = android_mask_types[index],
        .codes_size = (uint32_t)android_mask_bytes(android_mask_types[index]),
        .codes_ptr = (uint64_t)(uintptr_t)codes,
    };
    int result;
    do {
        result = ioctl(fd, request, &mask);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int android_client_masked(int fd)
{
    unsigned long codes[NBITS(KEY_CNT)];
    for (size_t i = 0; i < ANDROID_MASK_COUNT; i++) {
        memset(codes, 0, sizeof(codes));
        if (android_mask_ioctl(fd, EVIOCGMASK, i, codes) < 0)
            return -1;
        size_t words = android_mask_bytes(android_mask_types[i]) / sizeof(codes[0]);
        for (size_t word = 0; word < words; word++)
            if (codes[word] != 0)
                return 0;
    }
    return 1;
}

int run_android_mask_lease(int fd)
{
    struct android_masks saved;
    memset(&saved, 0, sizeof(saved));
    size_t changed = 0;
    int active = 0;
    for (size_t i = 0; i < ANDROID_MASK_COUNT; i++) {
        if (android_mask_ioctl(fd, EVIOCGMASK, i, saved.codes[i]) < 0)
            goto restore;
    }
    for (size_t i = 0; i < ANDROID_MASK_COUNT; i++) {
        unsigned long empty[NBITS(KEY_CNT)] = {0};
        if (g_quit || android_mask_ioctl(fd, EVIOCSMASK, i, empty) < 0)
            goto restore;
        changed = i + 1;
    }
    unsigned char status = 1;
    if (send(STDIN_FILENO, &status, 1, MSG_NOSIGNAL) != 1)
        goto restore;
    active = 1;
    long last_beat = igrab_now_ms();
    while (!g_quit && igrab_now_ms() - last_beat < HEARTBEAT_TIMEOUT_MS) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int ready = poll(&pfd, 1, POLL_SLICE_MS);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
            break;
        if (!(pfd.revents & POLLIN))
            continue;
        char beats[64];
        ssize_t n = recv(STDIN_FILENO, beats, sizeof(beats), MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        if (n <= 0)
            break;
        last_beat = igrab_now_ms();
        if (memchr(beats, 'R', (size_t)n))
            break;
    }

restore:
    for (size_t i = 0; i < changed; i++) {
        while (android_mask_ioctl(fd, EVIOCSMASK, i, saved.codes[i]) < 0) {
            if (errno == ENODEV)
                break;
            LOGE("Android mask restore type=%u failed: %s; retrying",
                 android_mask_types[i], strerror(errno));
            poll(NULL, 0, POLL_SLICE_MS);
        }
    }
    unsigned char restored = active ? 2 : 0;
    send(STDIN_FILENO, &restored, 1, MSG_NOSIGNAL);
    close(fd);
    return active ? 0 : 1;
}

static pid_t find_system_server(void)
{
    DIR *dir = opendir("/proc");
    if (!dir)
        return -1;
    pid_t found = -1;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
            continue;
        char path[320];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", ent->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        char cmd[32];
        ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
        close(fd);
        if (n <= 0)
            continue;
        cmd[n] = '\0';
        if (strncmp(cmd, "system_server", sizeof("system_server") - 1) == 0) {
            found = (pid_t)atoi(ent->d_name);
            break;
        }
    }
    closedir(dir);
    return found;
}

static int duplicate_android_client(pid_t pid, const char *path)
{
    char dirpath[64];
    snprintf(dirpath, sizeof(dirpath), "/proc/%d/fd", pid);
    DIR *dir = opendir(dirpath);
    if (!dir)
        return -1;
    int pidfd = (int)syscall(__NR_pidfd_open, pid, 0);
    if (pidfd < 0) {
        closedir(dir);
        return -1;
    }
    int duplicate = -1;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9')
            continue;
        char link[384];
        snprintf(link, sizeof(link), "%s/%s", dirpath, ent->d_name);
        char target[PATH_MAX];
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n <= 0)
            continue;
        target[n] = '\0';
        if (strcmp(target, path) != 0)
            continue;
        int duplicate_fd = (int)syscall(__NR_pidfd_getfd, pidfd, atoi(ent->d_name), 0);
        if (duplicate_fd < 0)
            continue;
        duplicate = duplicate_fd;
        break;
    }
    closedir(dir);
    close(pidfd);
    return duplicate;
}

int apply_android_mask(struct dev_entry *entry, const char *path)
{
    pid_t pid = find_system_server();
    int fd = pid > 0 ? duplicate_android_client(pid, path) : -1;
    if (fd < 0) {
        LOGE("controller '%s': no Android evdev client for %s", entry->name, path);
        return -1;
    }
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) {
        close(fd);
        return -1;
    }
    pid_t child = fork();
    if (child == 0) {
        close(pair[0]);
        if (dup2(pair[1], STDIN_FILENO) < 0)
            _exit(127);
        if (pair[1] != STDIN_FILENO)
            close(pair[1]);
        DIR *fds = opendir("/proc/self/fd");
        if (!fds)
            _exit(127);
        struct dirent *ent;
        while ((ent = readdir(fds)) != NULL) {
            int inherited = atoi(ent->d_name);
            if (inherited > STDERR_FILENO && inherited != fd
                    && fcntl(inherited, F_SETFD, FD_CLOEXEC) < 0)
                _exit(127);
        }
        closedir(fds);
        if (fcntl(fd, F_SETFD, 0) < 0 || fcntl(STDIN_FILENO, F_SETFD, 0) < 0)
            _exit(127);
        char fdarg[16];
        snprintf(fdarg, sizeof(fdarg), "%d", fd);
        execl("/proc/self/exe", "inputgrab-mask-lease", "--android-mask-lease",
              fdarg, (char *)NULL);
        _exit(127);
    }
    close(fd);
    close(pair[1]);
    if (child < 0) {
        close(pair[0]);
        return -1;
    }
    entry->lease_fd = pair[0];
    entry->lease_last_beat = entry->lease_started_at = igrab_now_ms();
    snprintf(entry->mask_path, sizeof(entry->mask_path), "%s", path);
    return 0;
}

void stop_android_suppression(struct dev_entry *entry)
{
    if (stop_gamepad_lease(entry) < 0)
        LOGE("controller '%s': mask restoration still pending in child", entry->name);
}

int revalidate_android_masks(void)
{
    for (int i = 0; i < g_ndevs; i++) {
        struct dev_entry *entry = &g_devs[i];
        if (entry->fd < 0 || entry->lease_fd < 0 || !entry->passthrough
                || !entry->mask_path[0])
            continue;
        pid_t pid = find_system_server();
        int fd = pid > 0 ? duplicate_android_client(pid, entry->mask_path) : -1;
        if (fd < 0)
            return -1;
        int masked = android_client_masked(fd);
        close(fd);
        if (masked < 0) {
            LOGE("controller '%s': cannot verify the current Android mask", entry->name);
            return -1;
        }
        if (masked == 1)
            continue;
        LOGI("controller '%s': Android client changed; renewing suppression", entry->name);
        char path[IGRAB_MASK_PATH_MAX];
        snprintf(path, sizeof(path), "%s", entry->mask_path);
        if (stop_gamepad_lease(entry) < 0)
            return -1;
        if (apply_android_mask(entry, path) < 0 && start_gamepad_lease(entry, path) < 0)
            return -1;
    }
    return 0;
}

int update_gamepad_leases(void)
{
    int lost = 0;
    for (int i = 0; i < g_ndevs; i++) {
        struct dev_entry *entry = &g_devs[i];
        if (entry->fd < 0 || entry->lease_fd < 0)
            continue;
        char status[16];
        ssize_t count = recv(entry->lease_fd, status, sizeof(status), MSG_DONTWAIT);
        int failed = count == 0 || (count < 0 && errno != EAGAIN
                && errno != EWOULDBLOCK && errno != EINTR);
        int mask_failed = count == 1 && status[0] == 0 && entry->mask_path[0]
                && !entry->passthrough;
        if (count > 0) {
            for (ssize_t n = 0; n < count; n++) {
                if (status[n] != 1 && !(mask_failed && n == 0))
                    failed = 1;
            }
        }
        if (!failed && mask_failed) {
            char path[IGRAB_MASK_PATH_MAX];
            snprintf(path, sizeof(path), "%s", entry->mask_path);
            close(entry->lease_fd);
            entry->lease_fd = -1;
            entry->mask_path[0] = 0;
            if (start_gamepad_lease(entry, path) == 0)
                continue;
            failed = 1;
        }
        if (!failed && count > 0 && !entry->passthrough) {
            entry->passthrough = 1;
            entry->announced = 0;
            LOGI("controller '%s': Android suppressed (%s), desktop evdev direct",
                 entry->name, entry->mask_path[0] ? "evdev mask" : "InputReader lease");
        }
        if (!failed && igrab_now_ms() - entry->lease_last_beat >= 1000) {
            char beat = 'H';
            ssize_t sent = send(entry->lease_fd, &beat, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent == 1)
                entry->lease_last_beat = igrab_now_ms();
            else if (sent == 0 || (sent < 0 && errno != EAGAIN
                    && errno != EWOULDBLOCK && errno != EINTR))
                failed = 1;
        }
        if (!entry->passthrough && igrab_now_ms() - entry->lease_started_at > GAMEPAD_SETUP_TIMEOUT_MS)
            failed = 1;
        if (failed) {
            if (entry->passthrough) {
                LOGE("controller '%s': suppression lease lost; ending immersive session",
                     entry->name);
            } else {
                LOGE("controller '%s': Android suppression unavailable during setup; ending immersive session",
                     entry->name);
                g_gamepad_setup_failed = 1;
            }
            lost = 1;
            stop_android_suppression(entry);
            entry->watch_only = 1;
            entry->announced = 0;
        }
    }
    while (waitpid(-1, NULL, WNOHANG) > 0) {
    }
    return lost ? -1 : 0;
}

int pending_gamepad_leases(void)
{
    for (int i = 0; i < g_ndevs; i++)
        if (g_devs[i].fd >= 0 && g_devs[i].lease_fd >= 0 && !g_devs[i].passthrough)
            return 1;
    return 0;
}
