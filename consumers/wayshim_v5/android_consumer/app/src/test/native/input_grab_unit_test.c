#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define main input_grab_helper_main
#include "../../main/jni/input_grab.c"
#undef main

static int g_failures = 0;

#define CHECK(cond, label) do { \
    if (cond) { \
        printf("ok   %s\n", (label)); \
    } else { \
        printf("FAIL %s (line %d)\n", (label), __LINE__); \
        g_failures++; \
    } \
} while (0)

static void reset_test_state(void)
{
    for (int i = 0; i < g_ndevs; i++) {
        if (g_devs[i].fd >= 0)
            close(g_devs[i].fd);
        if (g_devs[i].lease_fd >= 0)
            close(g_devs[i].lease_fd);
    }
    memset(g_devs, 0, sizeof(g_devs));
    for (int i = 0; i < IGRAB_MAX_DEVICES; i++) {
        g_devs[i].fd = -1;
        g_devs[i].lease_fd = -1;
    }
    g_ndevs = 0;
    memset(&g_selected, 0, sizeof(g_selected));
    memset(&g_excluded, 0, sizeof(g_excluded));
    g_source = SOURCE_PHYSICAL;
    g_apk = NULL;
    g_session_toggle = -1;
    g_gamepad_setup_failed = 0;
    g_has_power_button = 0;
    g_pending_len = 0;
    g_drops = 0;
    g_need_resync = 0;
    memset(g_android_passthrough_keys, 0, sizeof(g_android_passthrough_keys));
    g_has_android_passthrough = 0;
}

static void test_node_parsing(void)
{
    reset_test_state();
    CHECK(valid_node_name("event0", 1) == 1, "valid_node_name strict accepts event0");
    CHECK(valid_node_name("event12", 1) == 1, "valid_node_name strict accepts event12");
    CHECK(valid_node_name("event01", 1) == 0, "valid_node_name strict rejects event01");
    CHECK(valid_node_name("event01", 0) == 1, "valid_node_name loose accepts event01");
    CHECK(valid_node_name("event", 0) == 0, "valid_node_name rejects bare event");
    CHECK(valid_node_name("hidraw0", 0) == 0, "valid_node_name rejects hidraw0");
    CHECK(valid_node_name(NULL, 0) == 0, "valid_node_name rejects NULL");

    struct node_list list;
    CHECK(parse_node_argument(NULL, &list, 1) == 0 && list.count == 0,
          "parse_node_argument NULL gives empty list");
    CHECK(parse_node_argument("", &list, 1) == 0 && list.count == 0,
          "parse_node_argument empty gives empty list");
    CHECK(parse_node_argument("event0,event3,event12", &list, 1) == 0 && list.count == 3,
          "parse_node_argument parses valid list");
    CHECK(parse_node_argument("event0,event0", &list, 1) < 0,
          "parse_node_argument rejects duplicate");
    CHECK(parse_node_argument("event0,", &list, 1) < 0,
          "parse_node_argument rejects trailing comma");
    CHECK(parse_node_argument(",event0", &list, 1) < 0,
          "parse_node_argument rejects leading comma");
    CHECK(parse_node_argument("event123456789012", &list, 1) < 0,
          "parse_node_argument rejects overlong node name");
    CHECK(parse_node_argument("event0", NULL, 1) < 0,
          "parse_node_argument rejects NULL out");
}

static void test_session_args(void)
{
    reset_test_state();
    const char *bridge = NULL;
    int toggle = -1;

    char *short_argv[] = { "inputgrab", "sock" };
    CHECK(parse_session_args(2, short_argv, &bridge, &toggle) == 1,
          "parse_session_args rejects argc < 3");

    char *valid_argv[] = {
        "inputgrab", "wayshim_bridge", "125",
        "nodes=event0,event01", "exclude=event2",
        "source=keyboard_pointer", "android_keys=113,114"
    };
    CHECK(parse_session_args(7, valid_argv, &bridge, &toggle) == 0
          && strcmp(bridge, "wayshim_bridge") == 0
          && toggle == 125
          && g_selected.count == 2
          && g_excluded.count == 1
          && g_source == SOURCE_KEYBOARD_POINTER
          && g_has_android_passthrough == 1
          && TEST_BIT(114, g_android_passthrough_keys),
          "parse_session_args parses valid arguments");

    char *bad_source[] = { "inputgrab", "sock", "125", "source=bogus" };
    CHECK(parse_session_args(4, bad_source, &bridge, &toggle) == 2,
          "parse_session_args rejects unknown source");

    char *bad_exclude[] = { "inputgrab", "sock", "125", "exclude=event01" };
    CHECK(parse_session_args(4, bad_exclude, &bridge, &toggle) == 2,
          "parse_session_args enforces strict exclude node names");

    char *bad_keys[] = { "inputgrab", "sock", "125", "android_keys=0" };
    CHECK(parse_session_args(4, bad_keys, &bridge, &toggle) == 2,
          "parse_session_args rejects keycode 0");
}

static void test_pump_device_and_wire(void)
{
    reset_test_state();
    int dev_pair[2];
    int sock_pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, dev_pair) == 0,
          "socketpair for device fd");
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sock_pair) == 0,
          "socketpair for app sock");

    g_ndevs = 1;
    g_devs[0].fd = dev_pair[0];
    g_devs[0].cls = IGRAB_CLASS_KEYBOARD;
    g_devs[0].grabbed = 1;
    g_devs[0].announced = 1;

    /* Partial / malformed input_event (< sizeof(struct input_event)) */
    uint8_t partial[5] = {1, 2, 3, 4, 5};
    CHECK(write(dev_pair[1], partial, sizeof(partial)) == (ssize_t)sizeof(partial),
          "write malformed short evdev packet");
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == 1,
          "pump_device ignores short read without error");
    struct igrab_rec rec;
    CHECK(recv(sock_pair[1], &rec, sizeof(rec), MSG_DONTWAIT) < 0 && errno == EAGAIN,
          "short evdev packet emits no wire record");

    /* Drain remaining partial state by recreating dev_pair */
    close(dev_pair[0]);
    close(dev_pair[1]);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, dev_pair) == 0,
          "recreate device socketpair");
    g_devs[0].fd = dev_pair[0];

    /* Valid event + android passthrough key + toggle release + toggle press */
    SET_BIT(KEY_VOLUMEUP, g_android_passthrough_keys);
    struct input_event evs[4];
    memset(evs, 0, sizeof(evs));
    evs[0].type = EV_KEY;
    evs[0].code = KEY_A;
    evs[0].value = 1;
    evs[0].time.tv_sec = 2;
    evs[0].time.tv_usec = 500;
    evs[1].type = EV_KEY;
    evs[1].code = KEY_VOLUMEUP;
    evs[1].value = 1;
    evs[2].type = EV_KEY;
    evs[2].code = KEY_RIGHTALT;
    evs[2].value = 0;
    evs[3].type = EV_KEY;
    evs[3].code = KEY_RIGHTALT;
    evs[3].value = 1;
    CHECK(write(dev_pair[1], evs, sizeof(evs)) == (ssize_t)sizeof(evs),
          "write evdev batch");
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == 0,
          "pump_device returns 0 on toggle key press");
    CHECK(recv(sock_pair[1], &rec, sizeof(rec), MSG_WAITALL) == (ssize_t)sizeof(rec)
          && rec.rtype == IGRAB_REC_EVENT
          && rec.etype == EV_KEY && rec.code == KEY_A && rec.value == 1
          && rec.aux[IGRAB_EVENT_TIME_LO] == 2000500,
          "KEY_A forwarded with microsecond timestamp");
    CHECK(recv(sock_pair[1], &rec, sizeof(rec), MSG_DONTWAIT) < 0 && errno == EAGAIN,
          "android passthrough and toggle keys are not forwarded");

    /* Unannounced hotplugged device drops event and marks resync */
    g_devs[0].announced = 0;
    g_need_resync = 0;
    CHECK(write(dev_pair[1], &evs[0], sizeof(evs[0])) == (ssize_t)sizeof(evs[0]),
          "write event for unannounced device");
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == 1 && g_need_resync == 1,
          "unannounced device sets g_need_resync without sending");
    CHECK(recover_output(sock_pair[0]) == 1 && g_need_resync == 0,
          "recover_output delivers SYN_DROPPED resync");
    CHECK(recv(sock_pair[1], &rec, sizeof(rec), MSG_WAITALL) == (ssize_t)sizeof(rec)
          && rec.dev == IGRAB_DEV_ALL && rec.etype == EV_SYN && rec.code == SYN_DROPPED,
          "SYN_DROPPED record matches wire protocol");

    /* Gamepad without toggle_capable skips read */
    g_devs[0].cls = IGRAB_CLASS_GAMEPAD;
    g_devs[0].toggle_capable = 0;
    CHECK(write(dev_pair[1], &evs[3], sizeof(evs[3])) == (ssize_t)sizeof(evs[3]),
          "write event to non-toggle gamepad");
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == 1,
          "gamepad without toggle_capable does not consume events");

    /* EOF on device fd returns -2 */
    g_devs[0].cls = IGRAB_CLASS_KEYBOARD;
    close(dev_pair[1]);
    /* Drain the unread evs[3] first or expect toggle=0; use a fresh pair for clean EOF */
    close(dev_pair[0]);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, dev_pair) == 0,
          "create EOF device socketpair");
    g_devs[0].fd = dev_pair[0];
    close(dev_pair[1]);
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == -2,
          "pump_device returns -2 on device EOF");

    /* waiting_idle on non-evdev fd returns -2 cleanly */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, dev_pair) == 0,
          "create waiting_idle socketpair");
    g_devs[0].fd = dev_pair[0];
    g_devs[0].waiting_idle = 1;
    CHECK(write(dev_pair[1], &evs[0], sizeof(evs[0])) == (ssize_t)sizeof(evs[0]),
          "write event for waiting_idle");
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == -2,
          "pump_device returns -2 when EVIOCGKEY fails");
    close(dev_pair[1]);

    /* send_bye flushes partial g_pending before BYE */
    memset(g_pending, 0xAA, IGRAB_REC_SIZE);
    g_pending_len = 4;
    CHECK(send_bye(sock_pair[0], IGRAB_BYE_TOGGLE) == 0 && g_pending_len == 0,
          "send_bye flushes pending tail and sends BYE");
    uint8_t tail[4];
    CHECK(recv(sock_pair[1], tail, sizeof(tail), MSG_WAITALL) == 4
          && tail[0] == 0xAA && tail[3] == 0xAA,
          "partial pending bytes arrived before BYE");
    CHECK(recv(sock_pair[1], &rec, sizeof(rec), MSG_WAITALL) == (ssize_t)sizeof(rec)
          && rec.rtype == IGRAB_REC_BYE && rec.value == IGRAB_BYE_TOGGLE,
          "BYE record received intact after partial flush");

    close(sock_pair[0]);
    close(sock_pair[1]);
    reset_test_state();
}

static void test_backpressure_stall(void)
{
    reset_test_state();
    int dev_pair[2];
    int sock_pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, dev_pair) == 0,
          "socketpair for backpressure dev");
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sock_pair) == 0,
          "socketpair for backpressure sock");

    int sndbuf = 4096;
    setsockopt(sock_pair[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    int rcvbuf = 4096;
    setsockopt(sock_pair[1], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    /* Fill sock_pair[0] until send_rec hits EAGAIN */
    struct igrab_rec dummy;
    memset(&dummy, 0, sizeof(dummy));
    dummy.rtype = IGRAB_REC_EVENT;
    for (int i = 0; i < 4096 && g_drops == 0; i++) {
        if (send_rec(sock_pair[0], &dummy) < 0)
            break;
    }
    CHECK(g_drops > 0 && g_need_resync == 1,
          "back-pressure triggers drop counting and resync flag");

    /* Exceed MAX_DROPS via pump_device */
    g_ndevs = 1;
    g_devs[0].fd = dev_pair[0];
    g_devs[0].cls = IGRAB_CLASS_KEYBOARD;
    g_devs[0].grabbed = 1;
    g_devs[0].announced = 1;
    g_drops = MAX_DROPS;

    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = EV_KEY;
    ev.code = KEY_B;
    ev.value = 1;
    CHECK(write(dev_pair[1], &ev, sizeof(ev)) == (ssize_t)sizeof(ev),
          "write event under back-pressure");
    CHECK(pump_device(sock_pair[0], 0, KEY_RIGHTALT) == -3,
          "pump_device returns -3 when drops exceed MAX_DROPS");

    close(dev_pair[1]);
    close(sock_pair[0]);
    close(sock_pair[1]);
    reset_test_state();
}

static void test_device_helpers(void)
{
    reset_test_state();
    g_ndevs = 2;
    g_devs[0].fd = 100;
    g_devs[0].grabbed = 1;
    g_devs[1].fd = -1;
    CHECK(find_free_device_slot() == 1, "find_free_device_slot reuses detached slot");
    g_devs[1].fd = 101;
    CHECK(find_free_device_slot() == 2, "find_free_device_slot advances when full");

    struct dev_entry btn = { .cls = IGRAB_CLASS_KEYBOARD, .alpha = 0 };
    CHECK(node_is_common_input(&btn) == 0, "button-only keyboard excluded from common input");
    struct dev_entry kb = { .cls = IGRAB_CLASS_KEYBOARD, .alpha = 1 };
    CHECK(node_is_common_input(&kb) == 1, "alpha keyboard included in common input");
    CHECK(node_is_common_input(NULL) == 0, "node_is_common_input handles NULL");

    /* Prevent reset_test_state from closing fake fds 100/101 */
    g_devs[0].fd = -1;
    g_devs[1].fd = -1;
    reset_test_state();
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_node_parsing();
    test_session_args();
    test_pump_device_and_wire();
    test_backpressure_stall();
    test_device_helpers();
    return g_failures ? 1 : 0;
}
