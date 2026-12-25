/*
 * inputgrab -- the root helper behind "immersive mode".
 *
 * Immersive mode hands the device over to the Linux desktop: the touchscreen,
 * the keyboard and any pointer stop reaching Android entirely and are streamed
 * to the app instead, which replays them onto the remote desktop. Controllers
 * retain their original evdev nodes for desktop games; a root child suppresses
 * only Android InputReader without a kernel-wide exclusive grab.
 *
 *   usage: libinputgrab.so <bridge_socket_path> <toggle_scancode>
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "input_grab_internal.h"

struct dev_entry g_devs[IGRAB_MAX_DEVICES];
int g_ndevs = 0;
struct toggle_watch g_toggle_watches[IGRAB_MAX_DEVICES];
int g_ntoggle_watches = 0;
enum input_source g_source = SOURCE_PHYSICAL;
const char *g_apk = NULL;
int g_session_toggle = -1;
int g_gamepad_setup_failed = 0;
int g_has_power_button = 0;
volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

long igrab_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int pending_setup(void)
{
    return pending_gamepad_leases() || pending_gold();
}

/* Release grabs and suppression leases before announcing the end. Kernel grabs
 * disappear on death; shared-client masks instead need their restoration child. */
static void release_all(void)
{
    close_android_passthrough_uinput();
    for (int i = 0; i < g_ndevs; i++) {
        if (g_devs[i].fd < 0)
            continue;
        stop_android_suppression(&g_devs[i]);
        if (g_devs[i].grabbed)
            ioctl(g_devs[i].fd, EVIOCGRAB, 0);
        close(g_devs[i].fd);
        g_devs[i].fd = -1;
    }
    g_ndevs = 0;
    for (int i = 0; i < g_ntoggle_watches; i++) {
        if (g_toggle_watches[i].fd >= 0)
            close(g_toggle_watches[i].fd);
    }
    g_ntoggle_watches = 0;
}

/*
 * Read at most one batch from a device so continuous input cannot monopolize
 * the helper. Returns 1 to keep going, 0 for the toggle key, -1 for socket loss,
 * -2 for a detached node, and -3 when the app is not reading.
 */
int pump_device(int sock, int idx, int toggle)
{
    if (g_devs[idx].cls == IGRAB_CLASS_GAMEPAD && !g_devs[idx].toggle_capable)
        return 1;

    struct input_event evs[DEVICE_EVENT_BATCH_SIZE];
    ssize_t n = read(g_devs[idx].fd, evs, sizeof(evs));
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return 1;
        return -2;
    }
    if (n == 0)
        return -2;

    if (g_devs[idx].waiting_idle) {
        int ready = grab_idle_gold(&g_devs[idx]);
        if (ready < 0)
            return -2;
        if (ready > 0)
            g_devs[idx].announced = 0;
        return 1;
    }

    int count = (int)(n / (ssize_t)sizeof(struct input_event));
    for (int i = 0; i < count; i++) {
        struct input_event *e = &evs[i];

        if (e->type == EV_KEY && e->code == toggle) {
            if (e->value == 1) {
                LOGI("immersive exit key: device=%d scancode=%d", idx, toggle);
                return 0;
            }
            continue;
        }

        if (!g_devs[idx].grabbed)
            continue;

        if (e->type == EV_KEY && e->code <= KEY_MAX
                && TEST_BIT(e->code, g_android_passthrough_keys)) {
            emit_android_passthrough_key(e->code, e->value);
            continue;
        }

        if (!g_devs[idx].announced) {
            g_need_resync = 1;
            continue;
        }

        int ready = recover_output(sock);
        if (ready < 0)
            return -1;
        if (ready == 0) {
            g_drops++;
            g_need_resync = 1;
            if (g_drops > MAX_DROPS) {
                LOGE("app is not reading (%d dropped records); giving input back",
                     g_drops);
                return -3;
            }
            continue;
        }

        struct igrab_rec rec;
        memset(&rec, 0, sizeof(rec));
        rec.rtype = IGRAB_REC_EVENT;
        rec.dev   = (uint16_t)idx;
        rec.etype = e->type;
        rec.code  = e->code;
        rec.value = e->value;
        uint64_t event_us = (uint64_t)e->time.tv_sec * 1000000ULL + e->time.tv_usec;
        rec.aux[IGRAB_EVENT_TIME_LO] = (int32_t)(uint32_t)event_us;
        rec.aux[IGRAB_EVENT_TIME_HI] = (int32_t)(event_us >> 32);
        if (send_rec(sock, &rec) < 0)
            return -1;
        if (g_drops > MAX_DROPS) {
            LOGE("app is not reading (%d dropped records); giving input back",
                 g_drops);
            return -3;
        }
    }
    return 1;
}

static int should_poll_device_events(const struct dev_entry *entry)
{
    return entry->cls != IGRAB_CLASS_GAMEPAD || entry->toggle_capable;
}

int parse_session_args(int argc, char **argv, const char **out_bridge, int *out_toggle)
{
    if (argc < 3 || !argv || !out_bridge || !out_toggle)
        return 1;
    *out_bridge = argv[1];
    *out_toggle = atoi(argv[2]);
    for (int i = 3; i < argc; i++) {
        if (strncmp(argv[i], "nodes=", 6) == 0) {
            if (parse_node_argument(argv[i] + 6, &g_selected, 0) != 0) {
                LOGE("refusing invalid nodes argument: %s", argv[i] + 6);
                return 2;
            }
        } else if (strncmp(argv[i], "exclude=", 8) == 0) {
            if (parse_node_argument(argv[i] + 8, &g_excluded, 1) != 0) {
                LOGE("refusing invalid exclude argument: %s", argv[i] + 8);
                return 2;
            }
        } else if (strncmp(argv[i], "apk=", 4) == 0) {
            g_apk = argv[i] + 4;
        } else if (strncmp(argv[i], "source=", 7) == 0) {
            if (strcmp(argv[i] + 7, "gold") == 0)
                g_source = SOURCE_GOLD;
            else if (strcmp(argv[i] + 7, "combined") == 0)
                g_source = SOURCE_COMBINED;
            else if (strcmp(argv[i] + 7, "physical") == 0)
                g_source = SOURCE_PHYSICAL;
            else if (strcmp(argv[i] + 7, "keyboard_pointer") == 0)
                g_source = SOURCE_KEYBOARD_POINTER;
            else
                return 2;
        } else if (strncmp(argv[i], "android_keys=", 13) == 0) {
            if (parse_android_keys_arg(argv[i] + 13) != 0) {
                LOGE("refusing invalid android_keys argument: %s", argv[i] + 13);
                return 2;
            }
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--android-mask-lease") == 0) {
        char *end;
        long fd = strtol(argv[2], &end, 10);
        if (!argv[2][0] || *end || fd <= STDERR_FILENO || fd > INT_MAX)
            return 2;
        signal(SIGPIPE, SIG_IGN);
        signal(SIGTERM, on_signal);
        signal(SIGINT, on_signal);
        signal(SIGHUP, on_signal);
        return run_android_mask_lease((int)fd);
    }

    if (argc >= 2 && strcmp(argv[1], "--list") == 0)
        return list_devices();

    if (argc < 3) {
        LOGE("usage: %s <bridge_socket> <toggle_scancode> [nodes=...] [exclude=...]",
             argv[0]);
        return 1;
    }

    const char *bridge = NULL;
    int toggle = 0;
    int parse_rc = parse_session_args(argc, argv, &bridge, &toggle);
    if (parse_rc != 0)
        return parse_rc;

    if (toggle < 0 || toggle > KEY_MAX ||
            (toggle == 0 && g_source != SOURCE_GOLD && g_source != SOURCE_KEYBOARD_POINTER)) {
        LOGE("refusing invalid toggle scancode (%d)", toggle);
        return 2;
    }
    g_session_toggle = toggle;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);

    int sock = connect_abstract(bridge);
    if (sock < 0) {
        LOGE("connect to bridge '%s' failed: %s", bridge, strerror(errno));
        return 3;
    }

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int sndbuf = 512 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    int grabbed = scan_devices();
    if (g_gamepad_setup_failed) {
        release_all();
        send_bye(sock, IGRAB_BYE_CONTROLLER);
        close(sock);
        return 4;
    }
    if ((grabbed <= 0 && !pending_gold()) ||
            ((g_source == SOURCE_GOLD || g_source == SOURCE_COMBINED) &&
             !has_gold_output())) {
        LOGE("no grabbable input devices");
        release_all();
        send_bye(sock, IGRAB_BYE_ERROR);
        close(sock);
        return 4;
    }

    scan_toggle_devices(toggle);
    if (send_device_list(sock, grabbed) < 0) {
        LOGE("handshake failed: %s", strerror(errno));
        release_all();
        close(sock);
        return 5;
    }
    if (g_has_android_passthrough)
        init_android_passthrough_uinput();
    LOGI("immersive helper started: %d controlled/pending device(s), toggle=%d",
         grabbed, toggle);

    struct pollfd pfds[3 * IGRAB_MAX_DEVICES + 1];
    long last_beat = igrab_now_ms();
    long last_scan = igrab_now_ms();
    int reason = IGRAB_BYE_PEER_GONE;
    int ready_sent = !pending_setup();

    for (;;) {
        if (g_quit) {
            reason = IGRAB_BYE_PEER_GONE;
            break;
        }

        int nfds = 0;
        pfds[nfds].fd = sock;
        pfds[nfds].events = POLLIN;
        if (g_pending_len != 0 || g_need_resync || has_unannounced_devices())
            pfds[nfds].events |= POLLOUT;
        pfds[nfds].revents = 0;
        nfds++;
        for (int i = 0; i < g_ndevs; i++) {
            if (g_devs[i].fd < 0)
                continue;
            pfds[nfds].fd = g_devs[i].fd;
            pfds[nfds].events = should_poll_device_events(&g_devs[i]) ? POLLIN : 0;
            pfds[nfds].revents = 0;
            nfds++;
            if (g_devs[i].lease_fd >= 0) {
                pfds[nfds].fd = g_devs[i].lease_fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }

        for (int i = 0; i < g_ntoggle_watches; i++) {
            if (g_toggle_watches[i].fd < 0)
                continue;
            pfds[nfds].fd = g_toggle_watches[i].fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int ret = poll(pfds, (nfds_t)nfds, POLL_SLICE_MS);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            reason = IGRAB_BYE_ERROR;
            break;
        }

        if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            reason = IGRAB_BYE_PEER_GONE;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            char beat[64];
            ssize_t n = recv(sock, beat, sizeof(beat), MSG_DONTWAIT);
            if (n == 0) {
                reason = IGRAB_BYE_PEER_GONE;
                break;
            }
            if (n > 0)
                last_beat = igrab_now_ms();
        }

        if (igrab_now_ms() - last_beat > HEARTBEAT_TIMEOUT_MS) {
            LOGE("no heartbeat for %d ms; releasing", HEARTBEAT_TIMEOUT_MS);
            reason = IGRAB_BYE_STALLED;
            break;
        }

        int output_ready = recover_output(sock);
        if (output_ready < 0) {
            reason = IGRAB_BYE_PEER_GONE;
            break;
        }

        if (output_ready > 0) {
            int announced = announce_pending_devices(sock);
            if (announced < 0) {
                reason = IGRAB_BYE_PEER_GONE;
                break;
            }
            if (!ready_sent && !pending_setup() && announced > 0) {
                int controlled = controlled_device_count();
                if (controlled == 0 && !pending_gold()) {
                    reason = IGRAB_BYE_ERROR;
                    break;
                }
                struct igrab_rec ready = { .rtype = IGRAB_REC_READY };
                ready.aux[0] = controlled;
                if (send_rec(sock, &ready) < 0) {
                    reason = IGRAB_BYE_PEER_GONE;
                    break;
                }
                if (!g_need_resync)
                    ready_sent = 1;
            }
        }

        int stop = 0;
        for (int p = 1; p < nfds && !stop; p++) {
            if (!(pfds[p].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
                continue;
            int idx = -1;
            for (int i = 0; i < g_ndevs; i++) {
                if (g_devs[i].fd == pfds[p].fd) {
                    idx = i;
                    break;
                }
            }
            if (idx < 0) {
                for (int i = 0; i < g_ntoggle_watches; i++) {
                    if (g_toggle_watches[i].fd != pfds[p].fd)
                        continue;
                    int r = pump_toggle_watch(i, toggle);
                    if (r == 0) {
                        reason = IGRAB_BYE_TOGGLE;
                        stop = 1;
                    } else if (r == -2) {
                        drop_toggle_watch(i);
                    }
                    break;
                }
                continue;
            }
            int r;
            if (!should_poll_device_events(&g_devs[idx])) {
                if (pfds[p].revents & (POLLHUP | POLLERR | POLLNVAL))
                    r = -2;
                else
                    continue;
            } else {
                r = pump_device(sock, idx, toggle);
            }
            if (r == 0) {
                reason = IGRAB_BYE_TOGGLE;
                stop = 1;
            } else if (r == -1) {
                reason = IGRAB_BYE_PEER_GONE;
                stop = 1;
            } else if (r == -3) {
                reason = IGRAB_BYE_STALLED;
                stop = 1;
            } else if (r == -2) {
                LOGI("device '%s' went away", g_devs[idx].name);
                stop_android_suppression(&g_devs[idx]);
                if (g_devs[idx].grabbed && g_devs[idx].announced)
                    g_need_resync = 1;
                if (g_devs[idx].grabbed)
                    ioctl(g_devs[idx].fd, EVIOCGRAB, 0);
                close(g_devs[idx].fd);
                memset(&g_devs[idx], 0, sizeof(g_devs[idx]));
                g_devs[idx].fd = -1;
            }
        }
        if (stop)
            break;

        if (update_gamepad_leases() < 0) {
            reason = IGRAB_BYE_CONTROLLER;
            break;
        }

        if (igrab_now_ms() - last_scan > RESCAN_INTERVAL_MS) {
            if (scan_new_devices() < 0) {
                reason = g_gamepad_setup_failed ? IGRAB_BYE_CONTROLLER : IGRAB_BYE_ERROR;
                break;
            }
            if (revalidate_android_masks() < 0) {
                reason = IGRAB_BYE_CONTROLLER;
                break;
            }
            scan_toggle_devices(toggle);
            last_scan = igrab_now_ms();
        }

        int alive = 0;
        for (int i = 0; i < g_ndevs; i++) {
            if (device_is_live(&g_devs[i]))
                alive++;
        }
        if (alive == 0 && !pending_gold() && g_source != SOURCE_GOLD) {
            LOGI("all grabbed devices are gone; ending session");
            reason = IGRAB_BYE_ERROR;
            break;
        }
    }

    release_all();
    send_bye(sock, reason);
    close(sock);
    LOGI("immersive session ended (reason=%d)", reason);
    return 0;
}
