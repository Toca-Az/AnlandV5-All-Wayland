#ifndef CLIPBOARD_BRIDGE_H
#define CLIPBOARD_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include "wayland_core.h"

/*
 * Zero-polling Unix Domain Socket clipboard bridge attached to wayland_core's
 * single wl_event_loop via wc_watch_fd().
 *
 * Wire protocol (little-endian):
 *   [uint32_t payload_len_le][utf8_bytes...]
 * Max payload: 4 MiB. Empty payload (len == 0) is ignored.
 */

typedef struct clipboard_bridge clipboard_bridge;

typedef void (*clipboard_text_cb)(void *userdata, const char *utf8, size_t len);
typedef void (*clipboard_conn_cb)(void *userdata);

clipboard_bridge *clipboard_bridge_create(clipboard_text_cb on_text,
                                          clipboard_conn_cb on_connected,
                                          clipboard_conn_cb on_disconnected,
                                          void *userdata);
void clipboard_bridge_destroy(clipboard_bridge *b);

void clipboard_bridge_set_socket_path(clipboard_bridge *b, const char *path);
void clipboard_bridge_start(clipboard_bridge *b, wc_core_t *core);
void clipboard_bridge_stop(clipboard_bridge *b);

/* Thread-safe, non-blocking: queues UTF-8 text and wakes the event loop. */
bool clipboard_bridge_send_utf8(clipboard_bridge *b, const char *utf8, size_t len);

#endif /* CLIPBOARD_BRIDGE_H */
