// Zero-polling udev metadata shim for /dev/input/event* inside DroidSpace
// containers where systemd-udevd is masked to protect host ueventd.
// Watches /dev/input via inotify and atomically maintains /run/udev/data/c13:*
// so libudev-based apps (SDL2, Firefox, Steam, Wine/Proton, etc.) discover
// gamepads/joysticks without running systemd-udevd or touching /sys/*/uevent.

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_SLOTS 256
#define SYS_INPUT_DIR "/sys/class/input"
#define DEV_INPUT_DIR "/dev/input"
#define UDEV_DATA_DIR "/run/udev/data"

// Linux input event codes needed for joystick classification.
#define EV_KEY_BIT 1U
#define EV_ABS_BIT 3U
#define BTN_JOYSTICK_CODE 0x120U
#define BTN_DEAD_CODE 0x12fU
#define BTN_GAMEPAD_CODE 0x130U
#define BTN_THUMBR_CODE 0x13eU
#define BTN_TOUCH_CODE 0x14aU
#define ABS_X_CODE 0x00U
#define ABS_Y_CODE 0x01U
#define ABS_MT_POS_X_CODE 0x35U

struct tracked_node {
    bool active;
    unsigned int major;
    unsigned int minor;
    char name[64];
};

static struct tracked_node g_nodes[MAX_SLOTS];
static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool read_file_str(const char *path, char *buf, size_t buf_sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, buf, buf_sz - 1U);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                     buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
        buf[--n] = '\0';
    }
    return n > 0;
}

static bool read_hex_u16(const char *path, unsigned int *out) {
    char buf[32];
    if (!read_file_str(path, buf, sizeof(buf))) {
        return false;
    }
    char *end = NULL;
    unsigned long val = strtoul(buf, &end, 16);
    if (end == buf || *end != '\0' || val > 0xffffUL) {
        return false;
    }
    *out = (unsigned int)val;
    return true;
}

// Sysfs capability masks are space-separated 64-bit hex words, MSB word first.
static bool cap_has_bit(const char *cap_str, unsigned int bit) {
    uint64_t words[16];
    size_t count = 0;
    const char *p = cap_str;
    while (*p != '\0' && count < 16U) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        char *end = NULL;
        uint64_t w = (uint64_t)strtoull(p, &end, 16);
        if (end == p) {
            return false;
        }
        words[count++] = w;
        p = end;
    }
    unsigned int word_from_lsb = bit / 64U;
    if (word_from_lsb >= count) {
        return false;
    }
    uint64_t w = words[count - 1U - word_from_lsb];
    return ((w >> (bit % 64U)) & 1ULL) != 0ULL;
}

static bool cap_has_any_range(const char *cap_str, unsigned int lo, unsigned int hi) {
    for (unsigned int b = lo; b <= hi; b++) {
        if (cap_has_bit(cap_str, b)) {
            return true;
        }
    }
    return false;
}

static bool mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1U);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) {
                return false;
            }
            tmp[i] = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static const char *bus_name_from_id(unsigned int bustype) {
    switch (bustype) {
        case 0x0003U:
            return "usb";
        case 0x0005U:
            return "bluetooth";
        case 0x0006U:
            return "virtual";
        case 0x0019U:
            return "host";
        default:
            return NULL;
    }
}

static void remove_tracked_by_name(const char *ev_name) {
    for (size_t i = 0; i < MAX_SLOTS; i++) {
        if (g_nodes[i].active && strcmp(g_nodes[i].name, ev_name) == 0) {
            char db_path[PATH_MAX];
            snprintf(db_path, sizeof(db_path), "%s/c%u:%u", UDEV_DATA_DIR,
                     g_nodes[i].major, g_nodes[i].minor);
            unlink(db_path);
            g_nodes[i].active = false;
            g_nodes[i].name[0] = '\0';
        }
    }
}

static void record_tracked(const char *ev_name, unsigned int major, unsigned int minor) {
    remove_tracked_by_name(ev_name);
    for (size_t i = 0; i < MAX_SLOTS; i++) {
        if (!g_nodes[i].active) {
            g_nodes[i].active = true;
            g_nodes[i].major = major;
            g_nodes[i].minor = minor;
            snprintf(g_nodes[i].name, sizeof(g_nodes[i].name), "%s", ev_name);
            return;
        }
    }
}

static bool is_event_name(const char *name) {
    if (strncmp(name, "event", 5) != 0 || name[5] == '\0') {
        return false;
    }
    for (const char *p = name + 5; *p != '\0'; p++) {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

static void sync_event_node(const char *ev_name) {
    if (!is_event_name(ev_name)) {
        return;
    }

    char path[PATH_MAX];
    char dev_str[32];
    snprintf(path, sizeof(path), "%s/%s/dev", SYS_INPUT_DIR, ev_name);
    if (!read_file_str(path, dev_str, sizeof(dev_str))) {
        remove_tracked_by_name(ev_name);
        return;
    }

    unsigned int major = 0, minor = 0;
    if (sscanf(dev_str, "%u:%u", &major, &minor) != 2 || major != 13U) {
        return;
    }

    char ev_cap[128] = {0};
    char key_cap[512] = {0};
    char abs_cap[256] = {0};

    snprintf(path, sizeof(path), "%s/%s/device/capabilities/ev", SYS_INPUT_DIR, ev_name);
    if (!read_file_str(path, ev_cap, sizeof(ev_cap))) {
        return;
    }
    snprintf(path, sizeof(path), "%s/%s/device/capabilities/key", SYS_INPUT_DIR, ev_name);
    (void)read_file_str(path, key_cap, sizeof(key_cap));
    snprintf(path, sizeof(path), "%s/%s/device/capabilities/abs", SYS_INPUT_DIR, ev_name);
    (void)read_file_str(path, abs_cap, sizeof(abs_cap));

    bool has_ev_key = cap_has_bit(ev_cap, EV_KEY_BIT);
    bool has_ev_abs = cap_has_bit(ev_cap, EV_ABS_BIT);
    bool has_pad_btn = has_ev_key &&
                       (cap_has_any_range(key_cap, BTN_JOYSTICK_CODE, BTN_DEAD_CODE) ||
                        cap_has_any_range(key_cap, BTN_GAMEPAD_CODE, BTN_THUMBR_CODE));
    bool has_sticks = has_ev_abs && cap_has_bit(abs_cap, ABS_X_CODE) &&
                      cap_has_bit(abs_cap, ABS_Y_CODE);
    bool is_touch = cap_has_bit(key_cap, BTN_TOUCH_CODE) ||
                    cap_has_bit(abs_cap, ABS_MT_POS_X_CODE);

    if (!(has_pad_btn || (has_sticks && !is_touch && has_ev_key))) {
        remove_tracked_by_name(ev_name);
        return;
    }

    unsigned int bustype = 0, vendor = 0, product = 0, version = 0;
    snprintf(path, sizeof(path), "%s/%s/device/id/bustype", SYS_INPUT_DIR, ev_name);
    (void)read_hex_u16(path, &bustype);
    snprintf(path, sizeof(path), "%s/%s/device/id/vendor", SYS_INPUT_DIR, ev_name);
    (void)read_hex_u16(path, &vendor);
    snprintf(path, sizeof(path), "%s/%s/device/id/product", SYS_INPUT_DIR, ev_name);
    (void)read_hex_u16(path, &product);
    snprintf(path, sizeof(path), "%s/%s/device/id/version", SYS_INPUT_DIR, ev_name);
    (void)read_hex_u16(path, &version);

    if (!mkdir_p(UDEV_DATA_DIR)) {
        return;
    }

    char tmp_path[PATH_MAX];
    char db_path[PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s/.c%u:%u.tmp", UDEV_DATA_DIR, major, minor);
    snprintf(db_path, sizeof(db_path), "%s/c%u:%u", UDEV_DATA_DIR, major, minor);

    FILE *f = fopen(tmp_path, "we");
    if (!f) {
        return;
    }
    fprintf(f, "I:1000000000\n");
    fprintf(f, "E:ID_INPUT=1\n");
    fprintf(f, "E:ID_INPUT_JOYSTICK=1\n");
    const char *bus = bus_name_from_id(bustype);
    if (bus != NULL) {
        fprintf(f, "E:ID_BUS=%s\n", bus);
    }
    if (vendor != 0U || product != 0U) {
        fprintf(f, "E:ID_VENDOR_ID=%04x\n", vendor);
        fprintf(f, "E:ID_MODEL_ID=%04x\n", product);
        fprintf(f, "E:ID_REVISION=%04x\n", version);
        fprintf(f, "E:ID_SERIAL=noserial\n");
    }
    fprintf(f, "G:seat\n");
    fprintf(f, "G:uaccess\n");
    fclose(f);

    if (rename(tmp_path, db_path) < 0) {
        unlink(tmp_path);
        return;
    }
    record_tracked(ev_name, major, minor);
}

static void scan_all_inputs(void) {
    DIR *dir = opendir(SYS_INPUT_DIR);
    if (!dir) {
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        sync_event_node(ent->d_name);
    }
    closedir(dir);
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    scan_all_inputs();

    int ifd = inotify_init1(IN_CLOEXEC);
    if (ifd < 0) {
        perror("inotify_init1");
        return 1;
    }
    int wd = inotify_add_watch(ifd, DEV_INPUT_DIR,
                               IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB);
    if (wd < 0) {
        perror("inotify_add_watch /dev/input");
        close(ifd);
        return 1;
    }

    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (!g_stop) {
        ssize_t n = read(ifd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf + off);
            if (ev->len > 0 && is_event_name(ev->name)) {
                if ((ev->mask & (IN_DELETE | IN_MOVED_FROM)) != 0U) {
                    remove_tracked_by_name(ev->name);
                } else {
                    sync_event_node(ev->name);
                }
            }
            off += (ssize_t)(sizeof(struct inotify_event) + ev->len);
        }
    }

    close(ifd);
    return 0;
}
