#define _GNU_SOURCE
#include "native_consumer_internal.h"

#include <stdlib.h>
#include <string.h>

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendTouch(
    JNIEnv *env, jclass clazz, jlong handle, jint action, jfloat x, jfloat y, jint pointer_id)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    wc_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.time_msec = wc_now_msec();
    if (action == INPUT_ACTION_DOWN)
        ev.type = WC_INPUT_TOUCH_DOWN;
    else if (action == INPUT_ACTION_UP)
        ev.type = WC_INPUT_TOUCH_UP;
    else
        ev.type = WC_INPUT_TOUCH_MOTION;
    ev.u.touch.slot = pointer_id;
    ev.u.touch.x = x;
    ev.u.touch.y = y;
    wc_post_input_locked(s, &ev);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendTouchFrame(
    JNIEnv *env, jclass clazz, jlong handle)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    wc_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = WC_INPUT_TOUCH_FRAME;
    ev.time_msec = wc_now_msec();
    wc_post_input_locked(s, &ev);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendKey(
    JNIEnv *env, jclass clazz, jlong handle, jint action, jint keycode)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    wc_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = WC_INPUT_KEY;
    ev.time_msec = wc_now_msec();
    ev.u.key.code = keycode;
    ev.u.key.value = (action == INPUT_ACTION_DOWN) ? 1 : 0;
    wc_post_input_locked(s, &ev);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendMouseMotion(
    JNIEnv *env, jclass clazz, jlong handle, jfloat x, jfloat y, jfloat dx, jfloat dy)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    pthread_mutex_lock(&s->input_lock);
    if (!s->wc_core) {
        pthread_mutex_unlock(&s->input_lock);
        return;
    }

    if (dx == 0.0f && dy == 0.0f && s->motion_has_last) {
        dx = x - s->motion_last_x;
        dy = y - s->motion_last_y;
    }

    s->motion_last_x = x;
    s->motion_last_y = y;
    s->motion_has_last = true;

    wc_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = WC_INPUT_POINTER_MOTION_ABS;
    ev.time_msec = wc_now_msec();
    ev.u.motion.x = x;
    ev.u.motion.y = y;
    ev.u.motion.dx_unaccel = dx;
    ev.u.motion.dy_unaccel = dy;
    (void)wc_post_input(s->wc_core, &ev);
    pthread_mutex_unlock(&s->input_lock);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendMouseButton(
    JNIEnv *env, jclass clazz, jlong handle, jint button, jboolean pressed)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    wc_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = WC_INPUT_POINTER_BUTTON;
    ev.time_msec = wc_now_msec();
    ev.u.button.code = button;
    ev.u.button.value = (pressed == JNI_TRUE) ? 1 : 0;
    wc_post_input_locked(s, &ev);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendMouseScroll(
    JNIEnv *env, jclass clazz, jlong handle, jint axis, jfloat value)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    wc_input_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = WC_INPUT_POINTER_AXIS;
    ev.time_msec = wc_now_msec();
    ev.u.axis.axis = axis;
    ev.u.axis.value = value;
    ev.u.axis.discrete = 0;
    wc_post_input_locked(s, &ev);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendTabletSample(
    JNIEnv *env, jclass clazz, jlong handle, jint tool_id, jint tool_type,
    jint capabilities, jint device_id, jfloat x, jfloat y, jfloat pressure,
    jfloat tilt_x, jfloat tilt_y, jfloat distance, jint flags, jint buttons,
    jlong time_msec)
{
    (void)env; (void)clazz; (void)device_id;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    uint32_t frame_flags = (uint32_t)flags;
    uint32_t frame_buttons = (uint32_t)buttons;
    if (frame_flags & TABLET_FLAG_CANCELED) {
        frame_flags = TABLET_FLAG_CANCELED;
        frame_buttons = 0;
        pressure = 0.0f;
    } else if (!(frame_flags & TABLET_FLAG_PROXIMITY)) {
        frame_flags = 0;
        frame_buttons = 0;
        pressure = 0.0f;
    }

    wc_input_event_t wc_ev;
    memset(&wc_ev, 0, sizeof(wc_ev));
    wc_ev.type = WC_INPUT_TABLET_FRAME;
    wc_ev.time_msec = (time_msec > 0) ? (uint32_t)time_msec : wc_now_msec();
    wc_ev.u.tablet.x = x;
    wc_ev.u.tablet.y = y;
    wc_ev.u.tablet.tool_id = (uint32_t)tool_id;
    wc_ev.u.tablet.tool_type = (uint32_t)tool_type;
    wc_ev.u.tablet.capabilities = (uint32_t)capabilities;
    wc_ev.u.tablet.flags = frame_flags;
    wc_ev.u.tablet.buttons = frame_buttons;
    wc_ev.u.tablet.pressure = pressure;
    wc_ev.u.tablet.tilt_x = tilt_x;
    wc_ev.u.tablet.tilt_y = tilt_y;
    wc_ev.u.tablet.distance = distance;
    wc_post_input_locked(s, &wc_ev);
}

static char *wc_copy_jbyte_array(JNIEnv *env, jbyteArray data,
                                  char *stack_buf, size_t stack_size,
                                  jsize *out_len)
{
    if (!data || !out_len)
        return NULL;
    jsize len = (*env)->GetArrayLength(env, data);
    if (len <= 0)
        return NULL;
    char *buf = ((size_t)len <= stack_size) ? stack_buf : malloc((size_t)len);
    if (!buf)
        return NULL;
    (*env)->GetByteArrayRegion(env, data, 0, len, (jbyte *)buf);
    *out_len = len;
    return buf;
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendClipboard(
    JNIEnv *env, jclass clazz, jlong handle, jbyteArray data)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s || !data)
        return;

    jsize arr_len = (*env)->GetArrayLength(env, data);
    if (arr_len <= 0 || (size_t)arr_len > (4U * 1024U * 1024U))
        return;

    char stack_buf[4096];
    jsize len = 0;
    char *buf = wc_copy_jbyte_array(env, data, stack_buf, sizeof(stack_buf), &len);
    if (!buf)
        return;

    if (s->clipboard)
        (void)clipboard_bridge_send_utf8(s->clipboard, buf, (size_t)len);
    pthread_mutex_lock(&s->input_lock);
    if (s->wc_core)
        (void)wc_post_clipboard_utf8(s->wc_core, buf, (size_t)len);
    pthread_mutex_unlock(&s->input_lock);
    if (buf != stack_buf)
        free(buf);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSendTextInput(
    JNIEnv *env, jclass clazz, jlong handle, jbyteArray data)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    char stack_buf[4096];
    jsize len = 0;
    char *buf = wc_copy_jbyte_array(env, data, stack_buf, sizeof(stack_buf), &len);
    if (!buf)
        return;

    pthread_mutex_lock(&s->input_lock);
    if (s->wc_core)
        (void)wc_post_text_utf8(s->wc_core, buf, (size_t)len);
    pthread_mutex_unlock(&s->input_lock);
    if (buf != stack_buf)
        free(buf);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSetMicEnabled(
    JNIEnv *env, jclass clazz, jlong handle, jboolean enabled)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    audio_set_mic_enabled(s->audio, enabled == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSetAudioLatency(
    JNIEnv *env, jclass clazz, jlong handle, jint speakerMs, jint micMs)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    audio_set_latency(s->audio, speakerMs, micMs);
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_Native_nativeSetAudioKeepalive(
    JNIEnv *env, jclass clazz, jlong handle, jboolean enabled)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    audio_set_keepalive(s->audio, enabled == JNI_TRUE);
}
