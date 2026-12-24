// Exercise real handshake records without Android or physical input devices.
#define _GNU_SOURCE
#include <stdio.h>
#define main input_grab_helper_main
#include "../../main/jni/input_grab.c"
#undef main

static int check_handshake(const char *label, int expect_ready)
{
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0)
        return 1;
    int result = send_device_list(sockets[0], controlled_device_count());
    close(sockets[0]);
    int ready = 0, hello = 0, devices = 0;
    struct igrab_rec rec;
    ssize_t bytes;
    while ((bytes = recv(sockets[1], &rec, sizeof(rec), MSG_WAITALL)) == sizeof(rec)) {
        ready += rec.rtype == IGRAB_REC_READY;
        hello += rec.rtype == IGRAB_REC_HELLO;
        devices += rec.rtype == IGRAB_REC_DEVICE;
    }
    close(sockets[1]);
    int failed = result < 0 || bytes != 0 || hello != 1 || devices != g_ndevs
            || ready != expect_ready;
    printf("%s %s\n", failed ? "FAIL" : "ok  ", label);
    return failed;
}

int main(void)
{
    int failures = 0;
    g_ndevs = 1;
    g_devs[0] = (struct dev_entry){.fd = 10, .lease_fd = -1, .gold = 1,
                                 .waiting_idle = 1, .cls = IGRAB_CLASS_KEYBOARD};
    failures += check_handshake("held Gold output does not announce READY", 0);
    g_devs[0].waiting_idle = 0;
    g_devs[0].grabbed = 1;
    failures += check_handshake("grabbed Gold output announces READY", 1);
    g_devs[0].gold = 0;
    g_devs[0].lease_fd = 11;
    g_devs[0].passthrough = 0;
    failures += check_handshake("pending controller lease still blocks READY", 0);
    g_devs[0].lease_fd = -1;
    failures += check_handshake("physical input keeps its normal READY handshake", 1);

    unsigned long consumer_keys[NBITS(KEY_MAX + 1)] = {0};
    consumer_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= 1UL << (KEY_VOLUMEUP % BITS_PER_LONG);
    consumer_keys[KEY_VOLUMEDOWN / BITS_PER_LONG] |= 1UL << (KEY_VOLUMEDOWN % BITS_PER_LONG);
    consumer_keys[KEY_MUTE / BITS_PER_LONG] |= 1UL << (KEY_MUTE % BITS_PER_LONG);

    struct dev_entry builtin_gpio = {.bus = BUS_HOST};
    snprintf(builtin_gpio.name, sizeof(builtin_gpio.name), "gpio-keys");
    int gpio_blocked = is_builtin_physical_android_node(&builtin_gpio, consumer_keys);
    printf("%s built-in gpio-keys stays watch_only\n", gpio_blocked ? "ok  " : "FAIL");
    failures += !gpio_blocked;

    struct dev_entry bt_consumer = {.bus = BUS_BLUETOOTH};
    snprintf(bt_consumer.name, sizeof(bt_consumer.name),
             "OnePlus Pad 2 Pro Keyboard Consumer Control");
    int bt_allowed = !is_builtin_physical_android_node(&bt_consumer, consumer_keys);
    printf("%s bluetooth Consumer Control is allowed for grab\n",
           bt_allowed ? "ok  " : "FAIL");
    failures += !bt_allowed;

    int parsed_ok = parse_android_keys_arg("113,114,224,225,580") == 0
            && TEST_BIT(113, g_android_passthrough_keys)
            && TEST_BIT(224, g_android_passthrough_keys)
            && TEST_BIT(580, g_android_passthrough_keys)
            && !TEST_BIT(125, g_android_passthrough_keys);
    int parsed_bad = parse_android_keys_arg("113,abc") < 0
            && parse_android_keys_arg("113,") < 0;
    printf("%s android_keys parser validates and sets bitmask\n",
           (parsed_ok && parsed_bad) ? "ok  " : "FAIL");
    failures += !(parsed_ok && parsed_bad);

    return failures ? 1 : 0;
}
