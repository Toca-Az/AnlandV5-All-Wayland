/*
 * Internal declarations shared among the input_grab_* modules of libinputgrab.so.
 * Never expose this header outside the inputgrab executable target.
 */
#ifndef WAYSHIM_INPUT_GRAB_INTERNAL_H
#define WAYSHIM_INPUT_GRAB_INTERNAL_H

#include <android/log.h>
#include <linux/input.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#include "input_grab.h"

#define TAG "WayshimGrab"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

/* No heartbeat for this long => the app is gone or frozen; release everything. */
#define HEARTBEAT_TIMEOUT_MS 6000
/* How often to look for input devices that appeared since the session started. */
#define RESCAN_INTERVAL_MS 2000
/* Consecutive dropped records before we give the input back. */
#define MAX_DROPS 2000
/* Poll slice; also how often the timeout above is re-checked. */
#define POLL_SLICE_MS 250
/* One read per device per poll turn. */
#define DEVICE_EVENT_BATCH_SIZE 64
/* Overall ART/Binder setup deadline. */
#define GAMEPAD_SETUP_TIMEOUT_MS 15000

#define GOLD_NAME_PREFIX "Gold Keyboardremaps"
#define GOLD_VENDOR 0xffff
#define GOLD_PRODUCT 0xffff
#define ANDROID_PASSTHROUGH_NAME "Wayshim Android Passthrough"

#define BITS_PER_LONG  (8 * (int)sizeof(unsigned long))
#define NBITS(x)       ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) \
    (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)
#define SET_BIT(bit, arr) \
    ((arr)[(bit) / BITS_PER_LONG] |= 1UL << ((bit) % BITS_PER_LONG))
#define CLR_BIT(bit, arr) \
    ((arr)[(bit) / BITS_PER_LONG] &= ~(1UL << ((bit) % BITS_PER_LONG)))

#define IGRAB_MASK_PATH_MAX 64
#define IGRAB_MAX_TABLET_RANGES 10
#define IGRAB_NODE_NAME_MAX 16
#define IGRAB_MAX_NODE_ARG 32

enum input_source {
    SOURCE_PHYSICAL,
    SOURCE_GOLD,
    SOURCE_COMBINED,
    SOURCE_KEYBOARD_POINTER
};

struct tablet_axis_range {
    int axis;
    int min;
    int max;
};

struct dev_entry {
    int  fd;
    int  cls;        /* IGRAB_CLASS_* */
    int  lease_fd;
    char mask_path[IGRAB_MASK_PATH_MAX]; /* nonempty for a native mask lease */
    int  passthrough;
    long lease_last_beat;
    long lease_started_at;
    int  grabbed;    /* 0 => watched only (toggle detection), events not forwarded */
    int  gold;
    int  waiting_idle; /* finish Android's held keys before taking Gold output */
    int  announced;  /* the app has received this entry's DEVICE record */
    int  alpha;      /* a full keyboard, not just a node that happens to have keys */
    int  watch_only; /* classified as tracked-but-never-grabbed */
    int  power;      /* advertises KEY_POWER or KEY_POWER2 */
    int  power_button; /* a separate built-in, key-only power-button node */
    unsigned int bus; /* bustype: how the device is attached, e.g. USB / Bluetooth */
    unsigned int vendor, product; /* EVIOCGID identity passed to the Android lease */
    int  multitouch;
    int  clickpad;   /* one button under the pad: BTN_LEFT alone means "a click" */
    int  min_x, max_x, min_y, max_y;
    int  tablet_range_count;
    struct tablet_axis_range tablet_ranges[IGRAB_MAX_TABLET_RANGES];
    int  toggle_capable; /* cached: the session toggle key exists on this node */
    char name[256]; /* full identity, not the shortened discovery/display label */
};

struct toggle_watch {
    int fd;
    char name[80];
};

struct node_list {
    char names[IGRAB_MAX_NODE_ARG][IGRAB_NODE_NAME_MAX];
    int count;
};

/* Core state (defined in input_grab.c) */
extern struct dev_entry g_devs[IGRAB_MAX_DEVICES];
extern int g_ndevs;
extern struct toggle_watch g_toggle_watches[IGRAB_MAX_DEVICES];
extern int g_ntoggle_watches;
extern enum input_source g_source;
extern const char *g_apk;
extern int g_session_toggle;
extern int g_gamepad_setup_failed;
extern int g_has_power_button;
extern volatile sig_atomic_t g_quit;

long igrab_now_ms(void);
int parse_session_args(int argc, char **argv, const char **out_bridge, int *out_toggle);
int pump_device(int sock, int idx, int toggle);

/* Wire transport & protocol framing (defined in input_grab_wire.c) */
extern uint8_t g_pending[IGRAB_REC_SIZE];
extern size_t  g_pending_len;
extern int     g_drops;
extern int     g_need_resync;

int connect_abstract(const char *name);
int recover_output(int fd);
int send_rec(int fd, const struct igrab_rec *rec);
int send_bye(int fd, int reason);
int announce_pending_devices(int sock);
int has_unannounced_devices(void);
int send_device_list(int sock, int grabbed);

/* Device discovery, classification & hotplug (defined in input_grab_devices.c) */
extern struct node_list g_selected;
extern struct node_list g_excluded;

int valid_node_name(const char *name, int strict);
int parse_node_argument(const char *value, struct node_list *out, int strict);
int selected_physical_node(const char *path);
int is_builtin_physical_android_node(const struct dev_entry *entry,
                                     const unsigned long *key);
int node_is_common_input(const struct dev_entry *entry);
int find_free_device_slot(void);
int grab_idle_gold(struct dev_entry *entry);
int list_devices(void);
int scan_devices(void);
int scan_new_devices(void);
void drop_toggle_watch(int idx);
void scan_toggle_devices(int toggle);
int pump_toggle_watch(int idx, int toggle);
int device_is_live(const struct dev_entry *entry);
int controlled_device_count(void);
int pending_gold(void);
int has_gold_output(void);

/* Controller suppression leases & Android key passthrough (input_grab_lease.c) */
extern unsigned long g_android_passthrough_keys[NBITS(KEY_MAX + 1)];
extern int g_has_android_passthrough;

int parse_android_keys_arg(const char *spec);
int init_android_passthrough_uinput(void);
void emit_android_passthrough_key(uint16_t code, int32_t value);
void close_android_passthrough_uinput(void);
int start_gamepad_lease(struct dev_entry *entry, const char *path);
int stop_gamepad_lease(struct dev_entry *entry);
int update_gamepad_leases(void);
int pending_gamepad_leases(void);
int run_android_mask_lease(int fd);
int apply_android_mask(struct dev_entry *entry, const char *path);
void stop_android_suppression(struct dev_entry *entry);
int revalidate_android_masks(void);

#endif /* WAYSHIM_INPUT_GRAB_INTERNAL_H */
