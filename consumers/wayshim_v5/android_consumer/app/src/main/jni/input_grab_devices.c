/*
 * Device discovery, capability classification, node filtering, hotplug, and
 * read-only toggle-key watching for inputgrab.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "input_grab_internal.h"

struct node_list g_selected;   /* nodes= ...; empty means "auto" */
struct node_list g_excluded;   /* exclude= ... */

static int any_key_bit(const unsigned long *key)
{
    for (int i = 0; i <= KEY_MAX; i++) {
        if (TEST_BIT(i, key))
            return 1;
    }
    return 0;
}

/* Buttons, not ABS_X/Y, distinguish controllers from touch and sensors. */
static int has_gamepad_keys(const unsigned long *key)
{
    for (int code = BTN_JOYSTICK; code < BTN_DIGI; code++)
        if (TEST_BIT(code, key))
            return 1;
    for (int code = BTN_DPAD_UP; code <= BTN_DPAD_RIGHT; code++)
        if (TEST_BIT(code, key))
            return 1;
    return 0;
}

/* Full keyboards may advertise KEY_POWER alongside their ordinary keys. */
static int has_alpha_keys(const unsigned long *key)
{
    static const int letters[] = {
        KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y,
        KEY_A, KEY_S, KEY_D, KEY_F, KEY_G,
        KEY_Z, KEY_X, KEY_C, KEY_V,
    };
    for (size_t i = 0; i < sizeof(letters) / sizeof(letters[0]); i++) {
        if (!TEST_BIT(letters[i], key))
            return 0;
    }
    return 1;
}

static int has_power_key(const unsigned long *key)
{
    if (TEST_BIT(KEY_POWER, key))
        return 1;
#ifdef KEY_POWER2
    if (TEST_BIT(KEY_POWER2, key))
        return 1;
#endif
    return 0;
}

static int is_physical_android_key(int code)
{
    switch (code) {
    case KEY_POWER:
#ifdef KEY_POWER2
    case KEY_POWER2:
#endif
    case KEY_WAKEUP:
    case KEY_SLEEP:
    case KEY_VOLUMEUP:
    case KEY_VOLUMEDOWN:
    case KEY_MUTE:
        return 1;
    default:
        return 0;
    }
}

static int has_only_physical_android_keys(const unsigned long *key)
{
    int any = 0;
    for (int i = 0; i <= KEY_MAX; i++) {
        if (!TEST_BIT(i, key))
            continue;
        any = 1;
        if (!is_physical_android_key(i))
            return 0;
    }
    return any;
}

static int query_input(int fd, unsigned long request, void *data)
{
    int result;
    do {
        result = ioctl(fd, request, data);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int read_capabilities(int fd, const char *path, int type, void *bits, size_t size)
{
    if (query_input(fd, EVIOCGBIT(type, size), bits) >= 0)
        return 0;
    LOGE("%s: EVIOCGBIT(%d) failed: %s", path, type, strerror(errno));
    return -1;
}

static void read_abs_range(int fd, const char *path, int axis, int *min, int *max)
{
    struct input_absinfo info;
    if (query_input(fd, EVIOCGABS(axis), &info) < 0) {
        LOGE("%s: EVIOCGABS(%#x) failed: %s", path, axis, strerror(errno));
        return;
    }
    if (info.maximum <= info.minimum) {
        LOGE("%s: invalid axis %#x range %d..%d", path, axis,
             info.minimum, info.maximum);
        return;
    }
    *min = info.minimum;
    *max = info.maximum;
}

static void read_tablet_axis_range(int fd, unsigned long *abs, int axis,
                                   struct dev_entry *entry)
{
    if (entry->tablet_range_count >= IGRAB_MAX_TABLET_RANGES
            || !TEST_BIT(axis, abs))
        return;
    struct input_absinfo info;
    if (query_input(fd, EVIOCGABS(axis), &info) < 0
            || info.maximum <= info.minimum)
        return;
    struct tablet_axis_range *range =
            &entry->tablet_ranges[entry->tablet_range_count++];
    range->axis = axis;
    range->min = info.minimum;
    range->max = info.maximum;
}

static int is_builtin_bus(unsigned int bus)
{
    return bus == 0 || bus == BUS_HOST || bus == BUS_I8042
            || bus == BUS_I2C || bus == BUS_SPI;
}

int is_builtin_physical_android_node(const struct dev_entry *entry,
                                     const unsigned long *key)
{
    if (!entry || !key)
        return 0;
    if (!is_builtin_bus(entry->bus))
        return 0;
    if (strcmp(entry->name, "gpio-keys") == 0
            || strncmp(entry->name, "pmic", 4) == 0
            || strstr(entry->name, "qpnp_pon") != NULL
            || strcmp(entry->name, "pogo_wakeup") == 0
            || strstr(entry->name, "Button Jack") != NULL)
        return 1;
    return has_only_physical_android_keys(key);
}

/* Preserve Android's matching key releases before switching the output owner. */
int grab_idle_gold(struct dev_entry *entry)
{
    unsigned long held[NBITS(KEY_MAX + 1)] = {0};
    if (query_input(entry->fd, EVIOCGKEY(sizeof(held)), held) < 0)
        return -1;
    for (size_t i = 0; i < sizeof(held) / sizeof(held[0]); i++)
        if (held[i])
            return 0;
    if (ioctl(entry->fd, EVIOCGRAB, 1) < 0)
        return -1;
    entry->grabbed = 1;
    entry->waiting_idle = 0;
    return 1;
}

/* Classify by capabilities and identity, then take only the requested source. */
static int inspect_device(const char *path, struct dev_entry *out, int do_grab)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LOGE("open(%s) failed: %s", path, strerror(errno));
        return -1;
    }

    unsigned long ev[NBITS(EV_MAX + 1)];
    unsigned long key[NBITS(KEY_MAX + 1)];
    unsigned long abs[NBITS(ABS_MAX + 1)];
    unsigned long rel[NBITS(REL_MAX + 1)];
    unsigned long prop[NBITS(INPUT_PROP_MAX + 1)];
    memset(ev, 0, sizeof(ev));
    memset(key, 0, sizeof(key));
    memset(abs, 0, sizeof(abs));
    memset(rel, 0, sizeof(rel));
    memset(prop, 0, sizeof(prop));

    if (read_capabilities(fd, path, 0, ev, sizeof(ev)) < 0
            || (TEST_BIT(EV_KEY, ev)
                && read_capabilities(fd, path, EV_KEY, key, sizeof(key)) < 0)
            || (TEST_BIT(EV_ABS, ev)
                && read_capabilities(fd, path, EV_ABS, abs, sizeof(abs)) < 0)
            || (TEST_BIT(EV_REL, ev)
                && read_capabilities(fd, path, EV_REL, rel, sizeof(rel)) < 0)) {
        close(fd);
        return -1;
    }
    /* Older drivers may not expose properties; contact capabilities still let
     * us classify them. Required capability queries above must not silently
     * turn a failed touch-axis query into an apparently valid button node. */
    if (query_input(fd, EVIOCGPROP(sizeof(prop)), prop) < 0) {
        LOGI("%s: input properties unavailable (%s); using contact capabilities",
             path, strerror(errno));
        memset(prop, 0, sizeof(prop));
    }

    memset(out, 0, sizeof(*out));
    out->fd = fd;
    out->lease_fd = -1;
    int name_result = query_input(fd, EVIOCGNAME(sizeof(out->name)), out->name);
    int have_name = name_result >= 0 && out->name[0]
            && name_result < (int)sizeof(out->name);
    if (name_result < 0)
        out->name[0] = '\0';
    out->name[sizeof(out->name) - 1] = '\0';
    if (strcmp(out->name, ANDROID_PASSTHROUGH_NAME) == 0) {
        close(fd);
        return -1;
    }

    int mt      = TEST_BIT(ABS_MT_POSITION_X, abs) && TEST_BIT(ABS_MT_POSITION_Y, abs);
    int abs_xy  = TEST_BIT(ABS_X, abs) && TEST_BIT(ABS_Y, abs);
    int rel_xy  = TEST_BIT(REL_X, rel) && TEST_BIT(REL_Y, rel);
    int direct  = TEST_BIT(INPUT_PROP_DIRECT, prop);
    int pointer = TEST_BIT(INPUT_PROP_POINTER, prop);
    int touch   = TEST_BIT(BTN_TOUCH, key);
    int click   = TEST_BIT(BTN_LEFT, key);
    int pen     = TEST_BIT(BTN_TOOL_PEN, key) || TEST_BIT(BTN_STYLUS, key)
            || TEST_BIT(BTN_TOOL_RUBBER, key);
    int finger  = TEST_BIT(BTN_TOOL_FINGER, key);
    int alpha   = has_alpha_keys(key);
    int gamepad = has_gamepad_keys(key);
    int power   = has_power_key(key);
    out->alpha = alpha;
    out->power = power;

    struct input_id id;
    int have_id = query_input(fd, EVIOCGID, &id) == 0;
    if (have_id) {
        out->bus = id.bustype;
        out->vendor = id.vendor;
        out->product = id.product;
    }
    out->gold = have_id && id.vendor == GOLD_VENDOR && id.product == GOLD_PRODUCT &&
            strncmp(out->name, GOLD_NAME_PREFIX, sizeof(GOLD_NAME_PREFIX) - 1) == 0;
    if (out->gold && (g_source == SOURCE_PHYSICAL || g_source == SOURCE_KEYBOARD_POINTER)) {
        close(fd);
        return -1;
    }
    int keys    = any_key_bit(key);
    out->power_button = power && !alpha && have_id && is_builtin_bus(out->bus)
            && !TEST_BIT(EV_ABS, ev) && !TEST_BIT(EV_REL, ev);

    /* Skip a pen-only digitizer, but keep nodes that also carry finger contacts.
     * Shared pen/touch nodes are decoded by tool type on the app side. */
    if (pen && !mt && !finger && !gamepad) {
        close(fd);
        return -1;
    }

    int contacts = mt || (abs_xy && (direct || pointer || touch || finger));

    if (gamepad) {
        out->cls = IGRAB_CLASS_GAMEPAD;
    } else if (contacts) {
        if (direct)
            out->cls = IGRAB_CLASS_TOUCHSCREEN;
        else if (pointer || click)
            out->cls = IGRAB_CLASS_TOUCHPAD;
        else
            out->cls = IGRAB_CLASS_TOUCHSCREEN;
    } else if (rel_xy) {
        out->cls = IGRAB_CLASS_MOUSE;
    } else if (keys) {
        out->cls = IGRAB_CLASS_KEYBOARD;
    } else {
        close(fd);
        return -1;
    }

    if (rel_xy) {
        int clock_id = CLOCK_MONOTONIC;
        if (query_input(fd, EVIOCSCLOCKID, &clock_id) < 0)
            LOGE("%s: monotonic mouse timestamps unavailable: %s; using device clock",
                 path, strerror(errno));
    }
    out->multitouch = mt;
    out->toggle_capable = g_session_toggle > 0 && g_session_toggle <= KEY_MAX
            && TEST_BIT(g_session_toggle, key);
    out->clickpad = TEST_BIT(INPUT_PROP_BUTTONPAD, prop)
            || (click && !TEST_BIT(BTN_RIGHT, key));
    if (out->cls == IGRAB_CLASS_TOUCHSCREEN || out->cls == IGRAB_CLASS_TOUCHPAD) {
        if (mt) {
            read_abs_range(fd, path, ABS_MT_POSITION_X, &out->min_x, &out->max_x);
            read_abs_range(fd, path, ABS_MT_POSITION_Y, &out->min_y, &out->max_y);
        }
        if (out->max_x <= out->min_x && TEST_BIT(ABS_X, abs))
            read_abs_range(fd, path, ABS_X, &out->min_x, &out->max_x);
        if (out->max_y <= out->min_y && TEST_BIT(ABS_Y, abs))
            read_abs_range(fd, path, ABS_Y, &out->min_y, &out->max_y);
        if (out->max_x <= out->min_x || out->max_y <= out->min_y) {
            LOGE("%s '%s': no usable touch coordinate range", path, out->name);
            close(fd);
            return -1;
        }
        read_tablet_axis_range(fd, abs, ABS_PRESSURE, out);
        read_tablet_axis_range(fd, abs, ABS_MT_PRESSURE, out);
        read_tablet_axis_range(fd, abs, ABS_TILT_X, out);
        read_tablet_axis_range(fd, abs, ABS_TILT_Y, out);
        read_tablet_axis_range(fd, abs, ABS_DISTANCE, out);
        read_tablet_axis_range(fd, abs, ABS_MT_DISTANCE, out);
        read_tablet_axis_range(fd, abs, ABS_X, out);
        read_tablet_axis_range(fd, abs, ABS_Y, out);
        read_tablet_axis_range(fd, abs, ABS_MT_POSITION_X, out);
        read_tablet_axis_range(fd, abs, ABS_MT_POSITION_Y, out);
    }

    int builtin_button_node = out->cls == IGRAB_CLASS_KEYBOARD
            && is_builtin_physical_android_node(out, key);
    int touch_power_only = out->cls == IGRAB_CLASS_TOUCHSCREEN
            && power && !alpha && !g_has_power_button;
    int builtin_power_only = is_builtin_bus(out->bus) && power && !alpha
            && out->cls != IGRAB_CLASS_TOUCHSCREEN;
    out->watch_only = !out->gold && (touch_power_only || builtin_power_only
            || builtin_button_node);

    if (do_grab && !out->gold &&
            (g_source == SOURCE_GOLD || !selected_physical_node(path) ||
             (g_source == SOURCE_COMBINED && out->cls == IGRAB_CLASS_KEYBOARD &&
              !out->watch_only) ||
             (g_source == SOURCE_KEYBOARD_POINTER &&
              ((out->cls != IGRAB_CLASS_KEYBOARD &&
                out->cls != IGRAB_CLASS_MOUSE &&
                out->cls != IGRAB_CLASS_TOUCHPAD) ||
               (out->watch_only && g_session_toggle == 0))))) {
        close(fd);
        return -1;
    }

    if (!do_grab || out->watch_only) {
        out->grabbed = 0;
        return 0;
    }

    if (out->cls == IGRAB_CLASS_GAMEPAD) {
        if (!have_id || !have_name) {
            LOGE("controller %s: missing/truncated evdev identity; ending immersive session", path);
            g_gamepad_setup_failed = 1;
            close(fd);
            return -1;
        }
        if (apply_android_mask(out, path) < 0 && start_gamepad_lease(out, path) < 0) {
            LOGE("controller '%s': could not suppress Android; ending immersive session",
                 out->name);
            g_gamepad_setup_failed = 1;
            close(fd);
            return -1;
        }
        return 0;
    }

    if (out->gold || out->cls == IGRAB_CLASS_KEYBOARD) {
        out->waiting_idle = 1;
        if (grab_idle_gold(out) >= 0)
            return 0;
        close(fd);
        return -1;
    }

    if (ioctl(fd, EVIOCGRAB, 1) < 0) {
        LOGE("grab %s '%s' failed: %s", path, out->name, strerror(errno));
        close(fd);
        return -1;
    }
    out->grabbed = 1;
    return 0;
}

/* ---------------- node names the caller asked to keep or leave alone -------- */

int valid_node_name(const char *name, int strict)
{
    if (!name || strncmp(name, "event", 5) != 0)
        return 0;
    const char *digits = name + 5;
    if (*digits == '\0')
        return 0;
    if (strict && digits[0] == '0')
        return digits[1] == '\0';
    for (const char *p = digits; *p != '\0'; p++) {
        if (*p < '0' || *p > '9')
            return 0;
    }
    return 1;
}

int parse_node_argument(const char *value, struct node_list *out, int strict)
{
    if (!out)
        return -1;
    out->count = 0;
    if (value == NULL || *value == '\0')
        return 0;

    const char *cursor = value;
    for (;;) {
        const char *comma = strchr(cursor, ',');
        size_t length = comma ? (size_t)(comma - cursor) : strlen(cursor);
        if (length == 0 || length >= IGRAB_NODE_NAME_MAX)
            return -1;
        char name[IGRAB_NODE_NAME_MAX];
        memcpy(name, cursor, length);
        name[length] = '\0';

        if (!valid_node_name(name, strict) || out->count >= IGRAB_MAX_NODE_ARG)
            return -1;
        for (int i = 0; i < out->count; i++) {
            if (strcmp(out->names[i], name) == 0)
                return -1;
        }
        memcpy(out->names[out->count], name, length + 1);
        out->count++;

        if (comma == NULL)
            return 0;
        cursor = comma + 1;
    }
}

static int node_list_contains(const struct node_list *list, const char *name)
{
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->names[i], name) == 0)
            return 1;
    }
    return 0;
}

static void refresh_power_button(void)
{
    g_has_power_button = 0;
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0
                || node_list_contains(&g_excluded, ent->d_name))
            continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        struct dev_entry entry;
        if (inspect_device(path, &entry, 0) < 0)
            continue;
        int power_button = entry.power_button;
        close(entry.fd);
        if (power_button) {
            g_has_power_button = 1;
            break;
        }
    }
    closedir(dir);
}

static int node_is_allowed(const char *name)
{
    if (node_list_contains(&g_excluded, name))
        return 0;
    if (g_source != SOURCE_COMBINED && g_selected.count > 0 &&
            !node_list_contains(&g_selected, name))
        return 0;
    return 1;
}

int selected_physical_node(const char *path)
{
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    return g_selected.count == 0 || node_list_contains(&g_selected, name);
}

int node_is_common_input(const struct dev_entry *entry)
{
    if (!entry)
        return 0;
    if (entry->gold)
        return 1;
    if (entry->watch_only)
        return 0;
    if (entry->cls == IGRAB_CLASS_KEYBOARD && !entry->alpha)
        return 0;
    return 1;
}

static void drop_inspected(struct dev_entry *entry)
{
    if (entry->fd < 0)
        return;
    stop_android_suppression(entry);
    if (entry->grabbed)
        ioctl(entry->fd, EVIOCGRAB, 0);
    close(entry->fd);
    entry->fd = -1;
    entry->grabbed = 0;
}

int list_devices(void)
{
    refresh_power_button();
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        LOGE("opendir(/dev/input): %s", strerror(errno));
        return 1;
    }

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0)
            continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        struct dev_entry entry;
        if (inspect_device(path, &entry, 0) < 0)
            continue;
        char flags[3];
        int next = 0;
        if (entry.alpha)
            flags[next++] = 'a';
        if (entry.watch_only)
            flags[next++] = 'w';
        flags[next] = '\0';
        printf("%s\t%s\t%d\t%04x\t%s\n", ent->d_name, entry.name, entry.cls,
               entry.bus, next == 0 ? "-" : flags);
        fflush(stdout);
        close(entry.fd);
    }
    closedir(dir);
    return 0;
}

int scan_devices(void)
{
    refresh_power_button();
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        LOGE("opendir(/dev/input): %s", strerror(errno));
        return -1;
    }

    struct dirent *ent;
    int grabbed = 0;
    while ((ent = readdir(dir)) != NULL && g_ndevs < IGRAB_MAX_DEVICES) {
        if (strncmp(ent->d_name, "event", 5) != 0)
            continue;
        if (!node_is_allowed(ent->d_name))
            continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        if (inspect_device(path, &g_devs[g_ndevs], 1) < 0)
            continue;
        if (g_selected.count == 0 && !node_is_common_input(&g_devs[g_ndevs])) {
            drop_inspected(&g_devs[g_ndevs]);
            continue;
        }
        LOGI("%s '%s' class=%d %s", path, g_devs[g_ndevs].name,
             g_devs[g_ndevs].cls, g_devs[g_ndevs].grabbed ? "GRABBED" :
             (g_devs[g_ndevs].lease_fd >= 0 ? "controller suppression pending" : "watch-only"));
        if (device_is_live(&g_devs[g_ndevs]))
            grabbed++;
        g_ndevs++;
    }
    closedir(dir);
    return g_gamepad_setup_failed ? -1 : grabbed;
}

/* ---------------- mid-session device hotplug ---------------- */

static int node_identity(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode))
        return -1;
    return (int)st.st_rdev;
}

static int already_tracked(int rdev)
{
    for (int i = 0; i < g_ndevs; i++) {
        if (g_devs[i].fd < 0)
            continue;
        struct stat st;
        if (fstat(g_devs[i].fd, &st) == 0 && (int)st.st_rdev == rdev)
            return 1;
    }
    return 0;
}

int find_free_device_slot(void)
{
    for (int i = 0; i < g_ndevs; i++) {
        if (g_devs[i].fd < 0)
            return i;
    }
    return g_ndevs < IGRAB_MAX_DEVICES ? g_ndevs : -1;
}

int scan_new_devices(void)
{
    refresh_power_button();
    if (!g_has_power_button) {
        for (int i = 0; i < g_ndevs; i++) {
            const struct dev_entry *entry = &g_devs[i];
            if (entry->fd >= 0 && entry->grabbed && entry->power && !entry->alpha
                    && entry->cls == IGRAB_CLASS_TOUCHSCREEN) {
                LOGE("power-button path disappeared; releasing '%s'", entry->name);
                return -1;
            }
        }
    }
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return 0;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0)
            continue;
        if (!node_is_allowed(ent->d_name))
            continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        int rdev = node_identity(path);
        if (rdev < 0 || already_tracked(rdev))
            continue;

        int idx = find_free_device_slot();
        if (idx < 0)
            break;

        struct dev_entry de;
        if (inspect_device(path, &de, 1) < 0)
            continue;
        if (g_selected.count == 0 && !node_is_common_input(&de)) {
            drop_inspected(&de);
            continue;
        }
        g_devs[idx] = de;
        if (idx == g_ndevs)
            g_ndevs++;
        LOGI("new device %s '%s' class=%d %s", path, de.name, de.cls,
             de.grabbed ? "GRABBED (awaiting DEVICE)" :
             (de.lease_fd >= 0 ? "controller suppression pending" : "watch-only (awaiting DEVICE)"));
    }
    closedir(dir);
    return g_gamepad_setup_failed ? -1 : 0;
}

static int already_toggle_watched(int rdev)
{
    for (int i = 0; i < g_ntoggle_watches; i++) {
        struct stat st;
        if (g_toggle_watches[i].fd >= 0 &&
                fstat(g_toggle_watches[i].fd, &st) == 0 && (int)st.st_rdev == rdev)
            return 1;
    }
    return 0;
}

void drop_toggle_watch(int idx)
{
    if (g_toggle_watches[idx].fd >= 0) {
        close(g_toggle_watches[idx].fd);
        g_toggle_watches[idx].fd = -1;
    }
}

void scan_toggle_devices(int toggle)
{
    if (toggle <= 0 || toggle > KEY_MAX)
        return;
    for (int i = 0; i < g_ntoggle_watches; i++) {
        struct stat st;
        int fd = g_toggle_watches[i].fd;
        if (fd >= 0 && (fstat(fd, &st) < 0 || already_tracked((int)st.st_rdev)))
            drop_toggle_watch(i);
    }
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!valid_node_name(ent->d_name, 0) ||
                node_list_contains(&g_excluded, ent->d_name))
            continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        int rdev = node_identity(path);
        if (rdev < 0 || already_tracked(rdev) || already_toggle_watched(rdev))
            continue;
        int idx = 0;
        while (idx < g_ntoggle_watches && g_toggle_watches[idx].fd >= 0)
            idx++;
        if (idx == IGRAB_MAX_DEVICES)
            break;
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long keys[NBITS(KEY_MAX + 1)] = {0};
        if (query_input(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0 ||
                !TEST_BIT(toggle, keys)) {
            close(fd);
            continue;
        }
        struct toggle_watch *watch = &g_toggle_watches[idx];
        watch->fd = fd;
        if (query_input(fd, EVIOCGNAME(sizeof(watch->name)), watch->name) < 0)
            watch->name[0] = '\0';
        watch->name[sizeof(watch->name) - 1] = '\0';
        if (idx == g_ntoggle_watches)
            g_ntoggle_watches++;
        LOGI("exit-key watch %s '%s' scancode=%d (read-only)", path, watch->name, toggle);
    }
    closedir(dir);
}

int pump_toggle_watch(int idx, int toggle)
{
    struct input_event evs[DEVICE_EVENT_BATCH_SIZE];
    ssize_t n = read(g_toggle_watches[idx].fd, evs, sizeof(evs));
    if (n < 0)
        return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ? 1 : -2;
    if (n == 0)
        return -2;
    int count = (int)(n / (ssize_t)sizeof(struct input_event));
    for (int i = 0; i < count; i++) {
        if (evs[i].type == EV_KEY && evs[i].code == toggle && evs[i].value == 1) {
            LOGI("immersive exit key: read-only '%s' scancode=%d",
                 g_toggle_watches[idx].name, toggle);
            return 0;
        }
    }
    return 1;
}

int device_is_live(const struct dev_entry *entry)
{
    return entry->fd >= 0
            && (entry->grabbed || entry->passthrough || entry->lease_fd >= 0);
}

int controlled_device_count(void)
{
    int count = 0;
    for (int i = 0; i < g_ndevs; i++)
        if (g_devs[i].fd >= 0 && (g_devs[i].grabbed || g_devs[i].passthrough))
            count++;
    return count;
}

int pending_gold(void)
{
    for (int i = 0; i < g_ndevs; i++)
        if (g_devs[i].fd >= 0 && g_devs[i].waiting_idle)
            return 1;
    return 0;
}

int has_gold_output(void)
{
    for (int i = 0; i < g_ndevs; i++)
        if (g_devs[i].fd >= 0 && g_devs[i].gold)
            return 1;
    return 0;
}
