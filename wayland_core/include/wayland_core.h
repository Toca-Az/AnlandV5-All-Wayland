#ifndef WAYLAND_CORE_H
#define WAYLAND_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ANativeWindow ANativeWindow;
typedef struct ASurfaceControl ASurfaceControl;
typedef struct wc_core wc_core_t;

typedef enum wc_status {
    WC_OK = 0,
    WC_ERR_INVALID_ARG = -1,
    WC_ERR_NO_MEM = -2,
    WC_ERR_IO = -3,
    WC_ERR_STATE = -4,
    WC_ERR_QUEUE_FULL = -5,
    WC_ERR_EGL = -6
} wc_status_t;

typedef enum wc_disconnect_reason {
    WC_DISCONNECT_EOF = 0,
    WC_DISCONNECT_PROTOCOL_ERROR = 1,
    WC_DISCONNECT_IO_ERROR = 2,
    WC_DISCONNECT_SERVER_STOP = 3
} wc_disconnect_reason_t;

typedef enum wc_input_type {
    WC_INPUT_KEY = 1,
    WC_INPUT_POINTER_MOTION = 2,
    WC_INPUT_POINTER_MOTION_ABS = 3,
    WC_INPUT_POINTER_BUTTON = 4,
    WC_INPUT_POINTER_AXIS = 5,
    WC_INPUT_TOUCH_DOWN = 6,
    WC_INPUT_TOUCH_UP = 7,
    WC_INPUT_TOUCH_MOTION = 8,
    WC_INPUT_TOUCH_FRAME = 9,
    WC_INPUT_TOUCH_CANCEL = 10,
    WC_INPUT_TABLET_FRAME = 11,
    WC_INPUT_FOCUS = 12
} wc_input_type_t;

typedef struct wc_input_event {
    wc_input_type_t type;
    uint32_t time_msec;
    int32_t code;
    int32_t value;
    float x;
    float y;
    float dx_unaccel;
    float dy_unaccel;
    float axis_value;
    int32_t discrete;
    struct {
        uint32_t tool_id;
        uint32_t tool_type;
        uint32_t capabilities;
        uint32_t flags;
        uint32_t buttons;
        float pressure;
        float tilt_x;
        float tilt_y;
        float distance;
    } tablet;
} wc_input_event_t;

typedef struct wc_callbacks {
    void (*on_client_connected)(void *userdata, uint64_t session_id);
    void (*on_client_disconnected)(void *userdata, uint64_t session_id,
                                   wc_disconnect_reason_t reason);
    void (*on_first_frame)(void *userdata, uint32_t width, uint32_t height);
    void (*on_pointer_constraint)(void *userdata, bool active);
    void (*on_text_input_state)(void *userdata, bool active);
    void (*on_clipboard_text)(void *userdata, const char *utf8, size_t len);
    void (*on_fatal_error)(void *userdata, wc_status_t err, const char *msg);
} wc_callbacks_t;

typedef struct wc_config {
    int initial_listen_fd;
    const char *socket_path;
    uint32_t width_px;
    uint32_t height_px;
    uint32_t refresh_mhz;
    int32_t physical_width_mm;
    int32_t physical_height_mm;
    bool hdr_enabled;
    wc_callbacks_t callbacks;
    void *userdata;
} wc_config_t;

wc_core_t *wc_create(const wc_config_t *cfg);
void wc_destroy(wc_core_t *core);
wc_status_t wc_start(wc_core_t *core);
void wc_stop(wc_core_t *core);

wc_status_t wc_set_native_window(wc_core_t *core, ANativeWindow *window,
                                 uint32_t width, uint32_t height,
                                 uint32_t refresh_mhz);
wc_status_t wc_set_surface_control(wc_core_t *core,
                                   ASurfaceControl *surface_control,
                                   ANativeWindow *window,
                                   uint32_t width, uint32_t height,
                                   uint32_t dst_width, uint32_t dst_height,
                                   uint32_t refresh_mhz,
                                   bool hdr_enabled);
wc_status_t wc_resize_output(wc_core_t *core, uint32_t width, uint32_t height,
                             uint32_t refresh_mhz);
wc_status_t wc_adopt_client_fd(wc_core_t *core, int client_fd);

wc_status_t wc_post_input(wc_core_t *core, const wc_input_event_t *ev);
wc_status_t wc_post_text_utf8(wc_core_t *core, const char *utf8, size_t len);
wc_status_t wc_post_clipboard_utf8(wc_core_t *core, const char *utf8, size_t len);
wc_status_t wc_reset_input_state(wc_core_t *core);
int32_t wc_get_client_pid(const wc_core_t *core);

#ifdef __cplusplus
}
#endif

#endif /* WAYLAND_CORE_H */
