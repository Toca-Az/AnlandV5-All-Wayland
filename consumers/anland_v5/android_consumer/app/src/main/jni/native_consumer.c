#define _GNU_SOURCE
#include <android/data_space.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <android/surface_control_jni.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wayland_core.h"
#include "camera_service.h"
#include "clipboard_bridge.h"
#include "native_audio.h"
#include "tracy_zones.h"

#define TAG "Anland"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define CONSUMER_VAR_CAPTURE_MOUSE 1

#define INPUT_ACTION_DOWN 0
#define INPUT_ACTION_UP   1
#define INPUT_ACTION_MOVE 2

#define TABLET_FLAG_PROXIMITY 1u
#define TABLET_FLAG_TIP_DOWN  2u
#define TABLET_FLAG_CANCELED  4u

#define ANLAND_HDR_SDR_WHITE_NITS           203.0f
#define ANLAND_HDR_SDR_WHITE_MIN_NITS       80u
#define ANLAND_HDR_SDR_WHITE_MAX_NITS       500u
#define ANLAND_HDR_CONTENT_GAIN_DEFAULT_PERCENT 100u
#define ANLAND_HDR_CONTENT_GAIN_MIN_PERCENT 50u
#define ANLAND_HDR_CONTENT_GAIN_MAX_PERCENT 200u

#define DEFAULT_WAYLAND_SOCKET "/data/local/tmp/wayland-0"

/* Saved JVM reference for wayland_core JNI callbacks. Process-global (the JVM is);
 * the per-thread env is attached as needed. The activity callback target is
 * per-instance -> consumer_state.clipboard_obj / activity_obj. */
static JavaVM *g_jvm = NULL;

struct consumer_state {
    pthread_mutex_t lock;
    /* Serialises wayland_core input submission across JNI threads. */
    pthread_mutex_t input_lock;

    ANativeWindow *window;
    ASurfaceControl *surface_control;
    wc_core_t *wc_core;
    char active_wc_socket[256];
    bool active_hdr_enabled;
    bool is_focused;

    volatile uint32_t refresh_mhz;

    /* Connection config, set from Java via nativeConfigure(). Guarded by cfg_lock. */
    pthread_mutex_t cfg_lock;
    char cfg_socket_path[256];
    bool cfg_hdr_enabled;
    bool cfg_hdr10_supported;
    int cfg_hdr_sdr_white_nits;
    int cfg_hdr_content_gain_percent;
    char cfg_bridge_path[512];
    int cfg_custom_width;
    int cfg_custom_height;
    int cfg_scale_120;
    /* SurfaceHolder dimensions avoid stale ANativeWindow geometry after rotation. */
    int cfg_screen_width;
    int cfg_screen_height;
    bool cfg_topapp_enable;
    char cfg_topapp_path[512];
    char cfg_topapp_stops[192];

    /* Snapshot used by the topapp helper lifecycle after cfg_lock is released. */
    bool topapp_run_enable;
    char topapp_run_path[512];
    char topapp_run_stops[192];

    /* Foreground-scheduling state, serialized by topapp_lock. */
    pthread_mutex_t topapp_lock;
    pthread_cond_t topapp_cv;
    pthread_t topapp_thread;
    bool topapp_thread_running;
    bool topapp_thread_stop;
    bool topapp_cmd_pending;
    pid_t topapp_desired_pid;
    pid_t topapp_root_pid;

    /* Pointer-motion delta tracking (per-instance). */
    bool motion_has_last;
    float motion_last_x, motion_last_y;

    /* Java callback targets (per-instance global refs, guarded by cb_lock). */
    pthread_mutex_t cb_lock;
    jobject clipboard_obj;
    jobject activity_obj;
    jobject state_obj;

    /* Per-instance standalone audio bridge (own AAudio streams & socket). */
    audio_bridge *audio;
    /* Per-instance standalone clipboard bridge (anland-clipboard.sock). */
    clipboard_bridge *clipboard;
};

static void wc_topapp_request_pid(struct consumer_state *s, pid_t client_pid);
static void wc_topapp_worker_start(struct consumer_state *s);
static void wc_topapp_worker_stop(struct consumer_state *s);

static ASurfaceControl *wc_acquire_surface_control(JNIEnv *env, jobject jsc)
{
    if (!env || !jsc)
        return NULL;
    if (__builtin_available(android 34, *)) {
        return ASurfaceControl_fromJava(env, jsc);
    }
    return NULL;
}

static void wc_release_surface_control(struct consumer_state *s)
{
    if (s && s->surface_control) {
        ASurfaceControl_release(s->surface_control);
        s->surface_control = NULL;
    }
}

static void call_display_error(JNIEnv *env, jobject activity, int error)
{
    if (!activity)
        return;
    jclass cls = (*env)->GetObjectClass(env, activity);
    if (!cls)
        return;
    jmethodID mid = (*env)->GetMethodID(env, cls, "onDisplayError", "(I)V");
    if (mid)
        (*env)->CallVoidMethod(env, activity, mid, (jint)error);
    (*env)->DeleteLocalRef(env, cls);
}

static uint32_t wc_now_msec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL);
}

static bool wc_jni_attach(JNIEnv **out_env, bool *did_attach)
{
    *out_env = NULL;
    *did_attach = false;
    if (!g_jvm)
        return false;
    jint rc = (*g_jvm)->GetEnv(g_jvm, (void **)out_env, JNI_VERSION_1_6);
    if (rc == JNI_OK)
        return true;
    if (rc == JNI_EDETACHED) {
        if ((*g_jvm)->AttachCurrentThread(g_jvm, out_env, NULL) == 0) {
            *did_attach = true;
            return true;
        }
    }
    return false;
}

static void wc_jni_detach(bool did_attach)
{
    if (did_attach && g_jvm)
        (*g_jvm)->DetachCurrentThread(g_jvm);
}

static jobject wc_dup_activity_ref(struct consumer_state *s, JNIEnv *env)
{
    if (!s || !env)
        return NULL;
    pthread_mutex_lock(&s->cb_lock);
    jobject ref = s->activity_obj ? (*env)->NewLocalRef(env, s->activity_obj) : NULL;
    pthread_mutex_unlock(&s->cb_lock);
    return ref;
}

static jobject wc_dup_clipboard_ref(struct consumer_state *s, JNIEnv *env)
{
    if (!s || !env)
        return NULL;
    pthread_mutex_lock(&s->cb_lock);
    jobject ref = s->clipboard_obj ? (*env)->NewLocalRef(env, s->clipboard_obj) : NULL;
    pthread_mutex_unlock(&s->cb_lock);
    return ref;
}

static void wc_cb_call_consumer_var(struct consumer_state *s, int var, int value)
{
    if (!s)
        return;
    JNIEnv *env = NULL;
    bool attached = false;
    if (!wc_jni_attach(&env, &attached))
        return;
    jobject activity = wc_dup_activity_ref(s, env);
    if (activity) {
        jclass cls = (*env)->GetObjectClass(env, activity);
        if (cls) {
            jmethodID mid = (*env)->GetMethodID(env, cls, "nativeSetConsumerVar", "(II)V");
            if (mid)
                (*env)->CallVoidMethod(env, activity, mid, (jint)var, (jint)value);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, activity);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
}

static void wc_cb_notify_state_changed(struct consumer_state *s)
{
    if (!s)
        return;
    JNIEnv *env = NULL;
    bool attached = false;
    if (!wc_jni_attach(&env, &attached))
        return;
    pthread_mutex_lock(&s->cb_lock);
    jobject ref = s->state_obj ? (*env)->NewLocalRef(env, s->state_obj) : NULL;
    pthread_mutex_unlock(&s->cb_lock);
    if (ref) {
        jclass cls = (*env)->GetObjectClass(env, ref);
        if (cls) {
            jmethodID mid = (*env)->GetMethodID(env, cls, "run", "()V");
            if (mid)
                (*env)->CallVoidMethod(env, ref, mid);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, ref);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
}

static void wc_cb_client_connected(void *userdata, uint64_t session_id)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    int32_t client_pid = (s && s->wc_core) ? wc_get_client_pid(s->wc_core) : -1;
    LOGI("wayland_core: client connected (session=%llu, pid=%d)",
         (unsigned long long)session_id, client_pid);
    if (s && client_pid > 0)
        wc_topapp_request_pid(s, (pid_t)client_pid);
    if (!s)
        return;
    JNIEnv *env = NULL;
    bool attached = false;
    if (!wc_jni_attach(&env, &attached))
        return;
    jobject clipboard = wc_dup_clipboard_ref(s, env);
    if (clipboard) {
        jclass cls = (*env)->GetObjectClass(env, clipboard);
        if (cls) {
            jmethodID listenMid = (*env)->GetMethodID(env, cls, "nativeClipListening", "(Z)V");
            if (listenMid)
                (*env)->CallVoidMethod(env, clipboard, listenMid, JNI_TRUE);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, clipboard);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
    wc_cb_notify_state_changed(s);
}

static void wc_cb_call_on_fallback(struct consumer_state *s)
{
    if (!s)
        return;
    JNIEnv *env = NULL;
    bool attached = false;
    if (!wc_jni_attach(&env, &attached))
        return;
    jobject activity = wc_dup_activity_ref(s, env);
    if (activity) {
        jclass cls = (*env)->GetObjectClass(env, activity);
        if (cls) {
            jmethodID mid = (*env)->GetMethodID(env, cls, "onFallback", "()V");
            if (mid)
                (*env)->CallVoidMethod(env, activity, mid);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, activity);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
}

static void wc_cb_client_disconnected(void *userdata, uint64_t session_id,
                                      wc_disconnect_reason_t reason)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    LOGI("wayland_core: client disconnected (session=%llu, reason=%d)",
         (unsigned long long)session_id, (int)reason);
    if (!s)
        return;
    pthread_mutex_lock(&s->input_lock);
    s->motion_has_last = false;
    pthread_mutex_unlock(&s->input_lock);

    wc_topapp_request_pid(s, 0);
    wc_cb_call_consumer_var(s, CONSUMER_VAR_CAPTURE_MOUSE, 0);
    wc_cb_call_on_fallback(s);
    JNIEnv *env = NULL;
    bool attached = false;
    if (!wc_jni_attach(&env, &attached))
        return;
    jobject clipboard = wc_dup_clipboard_ref(s, env);
    if (clipboard) {
        jclass cls = (*env)->GetObjectClass(env, clipboard);
        if (cls) {
            jmethodID listenMid = (*env)->GetMethodID(env, cls, "nativeClipListening", "(Z)V");
            if (listenMid)
                (*env)->CallVoidMethod(env, clipboard, listenMid, JNI_FALSE);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, clipboard);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
    wc_cb_notify_state_changed(s);
}

static void wc_cb_first_frame(void *userdata, uint32_t width, uint32_t height)
{
    (void)userdata;
    LOGI("wayland_core: first frame presented (%ux%u)", width, height);
}

static void wc_cb_pointer_constraint(void *userdata, bool active)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    LOGI("wayland_core: pointer constraint %s", active ? "ACTIVE" : "RELEASED");
    wc_cb_call_consumer_var(s, CONSUMER_VAR_CAPTURE_MOUSE, active ? 1 : 0);
}

static void wc_cb_text_input_state(void *userdata, bool active)
{
    (void)userdata;
    LOGI("wayland_core: text_input_v3 %s", active ? "ENABLED" : "DISABLED");
}

static void wc_cb_clipboard_text(void *userdata, const char *utf8, size_t len)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    if (!s || !utf8)
        return;

    JNIEnv *env = NULL;
    bool attached = false;
    if (wc_jni_attach(&env, &attached)) {
        jobject clipboard = wc_dup_clipboard_ref(s, env);
        if (clipboard) {
            jclass cls = (*env)->GetObjectClass(env, clipboard);
            if (cls) {
                jmethodID mid = (*env)->GetMethodID(env, cls, "nativeSetClipboardUtf8", "([B)V");
                if (mid) {
                    jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
                    if (arr) {
                        if (len > 0) {
                            (*env)->SetByteArrayRegion(env, arr, 0, (jsize)len,
                                                       (const jbyte *)utf8);
                        }
                        (*env)->CallVoidMethod(env, clipboard, mid, arr);
                        (*env)->DeleteLocalRef(env, arr);
                    }
                }
                (*env)->DeleteLocalRef(env, cls);
            }
            (*env)->DeleteLocalRef(env, clipboard);
        }
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
        wc_jni_detach(attached);
    }
}

static void wc_cb_clip_connected(void *userdata)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    if (!s)
        return;
    JNIEnv *env = NULL;
    bool attached = false;
    if (!wc_jni_attach(&env, &attached))
        return;
    jobject clipboard = wc_dup_clipboard_ref(s, env);
    if (clipboard) {
        jclass cls = (*env)->GetObjectClass(env, clipboard);
        if (cls) {
            jmethodID listenMid = (*env)->GetMethodID(env, cls, "nativeClipListening", "(Z)V");
            if (listenMid)
                (*env)->CallVoidMethod(env, clipboard, listenMid, JNI_TRUE);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, clipboard);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
}

static void wc_cb_fatal_error(void *userdata, wc_status_t err, const char *msg)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    LOGE("wayland_core fatal error (%d): %s", (int)err, msg ? msg : "unknown");
    if (!s)
        return;
    JNIEnv *env = NULL;
    bool attached = false;
    if (wc_jni_attach(&env, &attached)) {
        jobject activity = wc_dup_activity_ref(s, env);
        if (activity) {
            call_display_error(env, activity, 2);
            (*env)->DeleteLocalRef(env, activity);
        }
        wc_jni_detach(attached);
    }
}

static void wc_ensure_parent_dir(const char *path)
{
    if (!path || path[0] == '\0')
        return;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *last_slash = strrchr(tmp, '/');
    if (!last_slash || last_slash == tmp)
        return;
    *last_slash = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0777);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0777);
    (void)chmod(tmp, 0777);
}

static void wc_resolve_socket_path(struct consumer_state *s, char *out, size_t out_size);

static void wc_compute_aux_sockets(struct consumer_state *s,
                                   char *audio_sock, size_t audio_sz,
                                   char *cam_sock, size_t cam_sz,
                                   char *clip_sock, size_t clip_sz,
                                   bool *out_has_suffix)
{
    char wl_sock[256];
    wc_resolve_socket_path(s, wl_sock, sizeof(wl_sock));
    const char *slash = strrchr(wl_sock, '/');
    const char *base = slash ? (slash + 1) : wl_sock;
    const char *suffix = NULL;
    if (strncmp(base, "wayland-", 8) == 0 && strcmp(base, "wayland-0") != 0 &&
        base[8] != '\0') {
        suffix = base + 8;
    }
    if (out_has_suffix)
        *out_has_suffix = (suffix != NULL);

    if (slash && slash > wl_sock) {
        int dir_len = (int)(slash - wl_sock);
        if (suffix) {
            snprintf(audio_sock, audio_sz, "%.*s/anland-audio-%s.sock",
                     dir_len, wl_sock, suffix);
            snprintf(cam_sock, cam_sz, "%.*s/anland-camera-%s.sock",
                     dir_len, wl_sock, suffix);
            snprintf(clip_sock, clip_sz, "%.*s/anland-clipboard-%s.sock",
                     dir_len, wl_sock, suffix);
        } else {
            snprintf(audio_sock, audio_sz, "%.*s/anland-audio.sock",
                     dir_len, wl_sock);
            snprintf(cam_sock, cam_sz, "%.*s/anland-camera.sock",
                     dir_len, wl_sock);
            snprintf(clip_sock, clip_sz, "%.*s/anland-clipboard.sock",
                     dir_len, wl_sock);
        }
    } else {
        snprintf(audio_sock, audio_sz, "/data/local/tmp/anland-audio.sock");
        snprintf(cam_sock, cam_sz, "/data/local/tmp/anland-camera.sock");
        snprintf(clip_sock, clip_sz, "/data/local/tmp/anland-clipboard.sock");
    }
}

static void wc_resolve_socket_path(struct consumer_state *s, char *out, size_t out_size)
{
    pthread_mutex_lock(&s->cfg_lock);
    if (s->cfg_socket_path[0] != '\0' && strstr(s->cfg_socket_path, "wayland") != NULL) {
        snprintf(out, out_size, "%s", s->cfg_socket_path);
        pthread_mutex_unlock(&s->cfg_lock);
        return;
    }
    if (s->cfg_bridge_path[0] != '\0') {
        const char *slash = strrchr(s->cfg_bridge_path, '/');
        if (slash && slash > s->cfg_bridge_path) {
            size_t dir_len = (size_t)(slash - s->cfg_bridge_path);
            if (dir_len + sizeof("/wayland-0") < out_size) {
                memcpy(out, s->cfg_bridge_path, dir_len);
                memcpy(out + dir_len, "/wayland-0", sizeof("/wayland-0"));
                pthread_mutex_unlock(&s->cfg_lock);
                return;
            }
        }
    }
    pthread_mutex_unlock(&s->cfg_lock);
    snprintf(out, out_size, "%s", DEFAULT_WAYLAND_SOCKET);
}

static void wc_post_input_locked(struct consumer_state *s, const wc_input_event_t *ev)
{
    pthread_mutex_lock(&s->input_lock);
    if (s->wc_core)
        (void)wc_post_input(s->wc_core, ev);
    pthread_mutex_unlock(&s->input_lock);
}

/* ---------- Foreground scheduling (direct PID via libsettopapp.so) ---------- */

static bool safe_helper_path(const char *path)
{
    if (!path || path[0] != '/')
        return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (!(isalnum(*p) || *p == '/' || *p == '.' || *p == '_'
              || *p == '-' || *p == '+' || *p == '=' || *p == ':'
              || *p == '~')) {
            return false;
        }
    }
    return true;
}

static pid_t run_su_capture_pid(const char *cmd)
{
    int link[2];
    if (pipe(link) < 0) {
        LOGE("settopapp: pipe failed: %s", strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        LOGE("settopapp: fork failed: %s", strerror(errno));
        close(link[0]);
        close(link[1]);
        return -1;
    }
    if (pid == 0) {
        close(link[0]);
        dup2(link[1], STDOUT_FILENO);
        close(link[1]);
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("su", "su", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(link[1]);

    char line[32];
    ssize_t n = read(link[0], line, sizeof(line) - 1);
    close(link[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (n <= 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOGE("settopapp: helper failed (status=%d, read=%zd)", status, n);
        return -1;
    }
    line[n] = '\0';
    int got = atoi(line);
    return got > 0 ? (pid_t)got : -1;
}

static void topapp_restore_tree(struct consumer_state *s)
{
    pthread_mutex_lock(&s->topapp_lock);
    pid_t root = s->topapp_root_pid;
    s->topapp_root_pid = 0;
    pthread_mutex_unlock(&s->topapp_lock);

    if (root <= 0 || !safe_helper_path(s->topapp_run_path))
        return;

    char cmd[sizeof(s->topapp_run_path) + 32];
    snprintf(cmd, sizeof(cmd), "%s %d restore", s->topapp_run_path, (int)root);
    if (run_su_capture_pid(cmd) > 0)
        LOGI("settopapp: tree root %d restored", (int)root);
}

static pid_t topapp_promote_direct_pid(struct consumer_state *s, pid_t client_pid)
{
    if (client_pid <= 0 || !safe_helper_path(s->topapp_run_path))
        return -1;
    char cmd[sizeof(s->topapp_run_path) + sizeof(s->topapp_run_stops) + 48];
    if (s->topapp_run_stops[0] != '\0') {
        snprintf(cmd, sizeof(cmd), "%s pid=%d stops=%s",
                 s->topapp_run_path, (int)client_pid, s->topapp_run_stops);
    } else {
        snprintf(cmd, sizeof(cmd), "%s pid=%d",
                 s->topapp_run_path, (int)client_pid);
    }
    pid_t root = run_su_capture_pid(cmd);
    if (root > 0)
        LOGI("settopapp: direct pid %d -> tree root %d promoted to top-app",
             (int)client_pid, (int)root);
    return root;
}

static void *wc_topapp_worker_func(void *arg)
{
    struct consumer_state *s = (struct consumer_state *)arg;
    for (;;) {
        pthread_mutex_lock(&s->topapp_lock);
        while (!s->topapp_cmd_pending && !s->topapp_thread_stop) {
            pthread_cond_wait(&s->topapp_cv, &s->topapp_lock);
        }
        bool should_stop = s->topapp_thread_stop;
        pid_t desired = s->topapp_desired_pid;
        s->topapp_cmd_pending = false;
        pthread_mutex_unlock(&s->topapp_lock);

        if (should_stop) {
            topapp_restore_tree(s);
            break;
        }

        topapp_restore_tree(s);

        if (desired > 0 && s->topapp_run_enable && s->topapp_run_path[0] != '\0') {
            pid_t root = topapp_promote_direct_pid(s, desired);
            if (root > 0) {
                pthread_mutex_lock(&s->topapp_lock);
                if (s->topapp_thread_stop || s->topapp_desired_pid <= 0) {
                    s->topapp_root_pid = root;
                    pthread_mutex_unlock(&s->topapp_lock);
                    topapp_restore_tree(s);
                } else {
                    s->topapp_root_pid = root;
                    pthread_mutex_unlock(&s->topapp_lock);
                }
            }
        }
    }
    return NULL;
}

static void wc_topapp_request_pid(struct consumer_state *s, pid_t client_pid)
{
    if (!s)
        return;
    pthread_mutex_lock(&s->topapp_lock);
    if (s->topapp_thread_running) {
        s->topapp_desired_pid = client_pid;
        s->topapp_cmd_pending = true;
        pthread_cond_signal(&s->topapp_cv);
    }
    pthread_mutex_unlock(&s->topapp_lock);
}

static void wc_topapp_worker_start(struct consumer_state *s)
{
    pthread_mutex_lock(&s->topapp_lock);
    if (s->topapp_thread_running) {
        pthread_mutex_unlock(&s->topapp_lock);
        return;
    }
    s->topapp_thread_stop = false;
    s->topapp_cmd_pending = false;
    s->topapp_desired_pid = 0;
    if (pthread_create(&s->topapp_thread, NULL, wc_topapp_worker_func, s) == 0) {
        s->topapp_thread_running = true;
    }
    pthread_mutex_unlock(&s->topapp_lock);
}

static void wc_topapp_worker_stop(struct consumer_state *s)
{
    pthread_mutex_lock(&s->topapp_lock);
    if (!s->topapp_thread_running) {
        pthread_mutex_unlock(&s->topapp_lock);
        return;
    }
    s->topapp_thread_stop = true;
    s->topapp_desired_pid = 0;
    s->topapp_cmd_pending = true;
    pthread_cond_signal(&s->topapp_cv);
    pthread_mutex_unlock(&s->topapp_lock);

    pthread_join(s->topapp_thread, NULL);

    pthread_mutex_lock(&s->topapp_lock);
    s->topapp_thread_running = false;
    pthread_mutex_unlock(&s->topapp_lock);
}

/* ---------- JNI ---------- */

static void copy_jstring(JNIEnv *env, jstring js, char *dst, size_t dstsz)
{
    if (!js) {
        dst[0] = '\0';
        return;
    }
    const char *s = (*env)->GetStringUTFChars(env, js, NULL);
    if (s) {
        snprintf(dst, dstsz, "%s", s);
        (*env)->ReleaseStringUTFChars(env, js, s);
    } else {
        dst[0] = '\0';
    }
}

#define STATE(h) ((struct consumer_state *)(uintptr_t)(h))

JNIEXPORT jlong JNICALL
Java_com_anland_consumer_Native_nativeCreate(JNIEnv *env, jclass clazz)
{
    (void)env; (void)clazz;
    struct consumer_state *s = calloc(1, sizeof(*s));
    if (!s)
        return 0;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->input_lock, NULL);
    pthread_mutex_init(&s->cfg_lock, NULL);
    pthread_mutex_init(&s->topapp_lock, NULL);
    pthread_mutex_init(&s->cb_lock, NULL);
    pthread_cond_init(&s->topapp_cv, NULL);
    s->cfg_hdr_sdr_white_nits = (int)ANLAND_HDR_SDR_WHITE_NITS;
    s->cfg_hdr_content_gain_percent = (int)ANLAND_HDR_CONTENT_GAIN_DEFAULT_PERCENT;
    snprintf(s->cfg_socket_path, sizeof(s->cfg_socket_path), "%s", DEFAULT_WAYLAND_SOCKET);
    s->audio = audio_create();
    s->clipboard = clipboard_bridge_create(wc_cb_clipboard_text,
                                           wc_cb_clip_connected,
                                           NULL,
                                           s);
    LOGI("instance %p created", (void *)s);
    return (jlong)(uintptr_t)s;
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeDestroy(JNIEnv *env, jclass clazz, jlong handle)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    pthread_mutex_lock(&s->lock);
    audio_stop(s->audio);
    clipboard_bridge_stop(s->clipboard);
    wc_topapp_worker_stop(s);
    topapp_restore_tree(s);
    if (s->wc_core) {
        camera_service_detach_core(s->wc_core);
        wc_set_surface_control(s->wc_core, NULL, NULL, 0, 0, 0, 0, 0, false);
        wc_stop(s->wc_core);
        wc_destroy(s->wc_core);
        s->wc_core = NULL;
        s->active_wc_socket[0] = '\0';
    }
    pthread_mutex_lock(&s->input_lock);
    s->motion_has_last = false;
    pthread_mutex_unlock(&s->input_lock);
    wc_release_surface_control(s);
    if (s->window) {
        ANativeWindow_release(s->window);
        s->window = NULL;
    }
    pthread_mutex_unlock(&s->lock);

    audio_destroy(s->audio);
    s->audio = NULL;
    clipboard_bridge_destroy(s->clipboard);
    s->clipboard = NULL;
    camera_release_client(s);

    pthread_mutex_lock(&s->cb_lock);
    jobject clip_ref = s->clipboard_obj;
    jobject act_ref = s->activity_obj;
    jobject state_ref = s->state_obj;
    s->clipboard_obj = NULL;
    s->activity_obj = NULL;
    s->state_obj = NULL;
    pthread_mutex_unlock(&s->cb_lock);

    if ((clip_ref || act_ref || state_ref) && g_jvm) {
        JNIEnv *e = NULL;
        bool attached = false;
        if ((*g_jvm)->GetEnv(g_jvm, (void **)&e, JNI_VERSION_1_6) == JNI_EDETACHED)
            attached = ((*g_jvm)->AttachCurrentThread(g_jvm, &e, NULL) == 0);
        if (e) {
            if (clip_ref)
                (*e)->DeleteGlobalRef(e, clip_ref);
            if (act_ref)
                (*e)->DeleteGlobalRef(e, act_ref);
            if (state_ref)
                (*e)->DeleteGlobalRef(e, state_ref);
        }
        if (attached)
            (*g_jvm)->DetachCurrentThread(g_jvm);
    }
    pthread_cond_destroy(&s->topapp_cv);
    pthread_mutex_destroy(&s->cb_lock);
    pthread_mutex_destroy(&s->topapp_lock);
    pthread_mutex_destroy(&s->cfg_lock);
    pthread_mutex_destroy(&s->input_lock);
    pthread_mutex_destroy(&s->lock);
    LOGI("instance %p destroyed", (void *)s);
    free(s);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetFocused(
    JNIEnv *env, jclass clazz, jlong handle, jboolean focused)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    bool is_foc = (focused == JNI_TRUE);
    s->is_focused = is_foc;
    if (is_foc) {
        camera_set_focus(s);
        char audio_sock[256], cam_sock[256], clip_sock[256];
        bool has_suffix = false;
        wc_compute_aux_sockets(s, audio_sock, sizeof(audio_sock),
                               cam_sock, sizeof(cam_sock),
                               clip_sock, sizeof(clip_sock), &has_suffix);
        if (!has_suffix) {
            camera_service_set_socket_path(cam_sock);
            if (s->wc_core)
                camera_service_attach_core(s->wc_core);
        }
    } else if (s->wc_core) {
        camera_service_detach_core(s->wc_core);
    }
    pthread_mutex_lock(&s->input_lock);
    if (s->wc_core) {
        wc_input_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = WC_INPUT_FOCUS;
        ev.time_msec = wc_now_msec();
        ev.u.focus.focused = is_foc ? 1 : 0;
        (void)wc_post_input(s->wc_core, &ev);
        int32_t cpid = wc_get_client_pid(s->wc_core);
        if (is_foc && cpid > 0)
            wc_topapp_request_pid(s, (pid_t)cpid);
        else if (!is_foc)
            wc_topapp_request_pid(s, 0);
    }
    pthread_mutex_unlock(&s->input_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeConfigure(
    JNIEnv *env, jclass clazz, jlong handle, jstring socketPath, jboolean useRoot,
    jstring helperPath, jstring bridgePath, jboolean topappEnable, jstring topappPath,
    jstring topappStops, jboolean hdrEnabled, jboolean hdr10Supported)
{
    (void)clazz; (void)useRoot; (void)helperPath;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cfg_lock);
    char tmp[sizeof(s->cfg_socket_path)];
    copy_jstring(env, socketPath, tmp, sizeof(tmp));
    if (tmp[0] != '\0')
        snprintf(s->cfg_socket_path, sizeof(s->cfg_socket_path), "%s", tmp);
    s->cfg_hdr_enabled = (hdrEnabled == JNI_TRUE);
    s->cfg_hdr10_supported = (hdr10Supported == JNI_TRUE);
    copy_jstring(env, bridgePath, s->cfg_bridge_path, sizeof(s->cfg_bridge_path));
    s->cfg_topapp_enable = (topappEnable == JNI_TRUE);
    copy_jstring(env, topappPath, s->cfg_topapp_path, sizeof(s->cfg_topapp_path));
    copy_jstring(env, topappStops, s->cfg_topapp_stops, sizeof(s->cfg_topapp_stops));
    for (char *p = s->cfg_topapp_stops; *p; p++) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) {
            s->cfg_topapp_stops[0] = '\0';
            break;
        }
    }
    LOGI("configured: socket=%s bridge=%s topapp=%d stops=%s",
         s->cfg_socket_path, s->cfg_bridge_path,
         s->cfg_topapp_enable, s->cfg_topapp_stops);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetHdrSdrWhiteNits(
    JNIEnv *env, jclass clazz, jlong handle, jint nits)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    if (nits < (int)ANLAND_HDR_SDR_WHITE_MIN_NITS)
        nits = (int)ANLAND_HDR_SDR_WHITE_MIN_NITS;
    if (nits > (int)ANLAND_HDR_SDR_WHITE_MAX_NITS)
        nits = (int)ANLAND_HDR_SDR_WHITE_MAX_NITS;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_hdr_sdr_white_nits = nits;
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetHdrContentGainPercent(
    JNIEnv *env, jclass clazz, jlong handle, jint percent)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    if (percent < (int)ANLAND_HDR_CONTENT_GAIN_MIN_PERCENT)
        percent = (int)ANLAND_HDR_CONTENT_GAIN_MIN_PERCENT;
    if (percent > (int)ANLAND_HDR_CONTENT_GAIN_MAX_PERCENT)
        percent = (int)ANLAND_HDR_CONTENT_GAIN_MAX_PERCENT;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_hdr_content_gain_percent = percent;
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetCustomResolution(
    JNIEnv *env, jclass clazz, jlong handle, jint width, jint height)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_custom_width = width;
    s->cfg_custom_height = height;
    int sw = s->cfg_screen_width;
    int sh = s->cfg_screen_height;
    pthread_mutex_unlock(&s->cfg_lock);
    pthread_mutex_lock(&s->lock);
    if (s->wc_core) {
        int out_w = (width > 0 && height > 0) ? width : sw;
        int out_h = (width > 0 && height > 0) ? height : sh;
        if (out_w > 0 && out_h > 0) {
            uint32_t hz = s->refresh_mhz ? s->refresh_mhz : 60000;
            (void)wc_resize_output(s->wc_core, (uint32_t)out_w, (uint32_t)out_h, hz);
        }
    }
    pthread_mutex_unlock(&s->lock);
    LOGI("custom resolution: %dx%d", width, height);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetDisplayScale(
    JNIEnv *env, jclass clazz, jlong handle, jint scale120)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    int clamped = scale120 > 0 ? scale120 : 120;
    if (clamped < 60) clamped = 60;
    if (clamped > 480) clamped = 480;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_scale_120 = clamped;
    pthread_mutex_unlock(&s->cfg_lock);
    pthread_mutex_lock(&s->lock);
    if (s->wc_core) {
        (void)wc_set_output_scale(s->wc_core, (uint32_t)clamped);
    }
    pthread_mutex_unlock(&s->lock);
    LOGI("display scale_120: %d", clamped);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetScreenSize(
    JNIEnv *env, jclass clazz, jlong handle, jint width, jint height)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_screen_width = width;
    s->cfg_screen_height = height;
    int cw = s->cfg_custom_width;
    pthread_mutex_unlock(&s->cfg_lock);
    pthread_mutex_lock(&s->lock);
    if (s->wc_core && width > 0 && height > 0) {
        (void)wc_set_output_viewport(s->wc_core, (uint32_t)width, (uint32_t)height);
        if (cw <= 0) {
            uint32_t hz = s->refresh_mhz ? s->refresh_mhz : 60000;
            (void)wc_resize_output(s->wc_core, (uint32_t)width, (uint32_t)height, hz);
        }
    }
    pthread_mutex_unlock(&s->lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeStart(
    JNIEnv *env, jclass clazz, jlong handle, jobject surface, jobject surfaceControl,
    jobject clipboardTarget, jobject activityTarget)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    pthread_mutex_lock(&s->cfg_lock);
    bool hdr_enabled = s->cfg_hdr_enabled;
    bool hdr10_supported = s->cfg_hdr10_supported;
    int custom_w = s->cfg_custom_width;
    int custom_h = s->cfg_custom_height;
    int scale_120 = s->cfg_scale_120 > 0 ? s->cfg_scale_120 : 120;
    int screen_w = s->cfg_screen_width;
    int screen_h = s->cfg_screen_height;
    s->topapp_run_enable = s->cfg_topapp_enable;
    memcpy(s->topapp_run_path, s->cfg_topapp_path, sizeof(s->topapp_run_path));
    memcpy(s->topapp_run_stops, s->cfg_topapp_stops, sizeof(s->topapp_run_stops));
    pthread_mutex_unlock(&s->cfg_lock);

    if (hdr_enabled && !hdr10_supported) {
        call_display_error(env, activityTarget, 1);
        return;
    }

    pthread_mutex_lock(&s->lock);
    s->motion_has_last = false;

    char target_sock[256];
    wc_resolve_socket_path(s, target_sock, sizeof(target_sock));

    /* In-place surface / split-screen / freeform resize for active wayland_core:
     * keep the Wayland display socket and connected compositor/apps alive instead
     * of tearing down wayland-0 / wayland-anland-1. */
    if (s->wc_core != NULL &&
        strcmp(s->active_wc_socket, target_sock) == 0 &&
        s->active_hdr_enabled == hdr_enabled) {
        if (!g_jvm) {
            (*env)->GetJavaVM(env, &g_jvm);
        }
        pthread_mutex_lock(&s->cb_lock);
        if (clipboardTarget) {
            if (s->clipboard_obj)
                (*env)->DeleteGlobalRef(env, s->clipboard_obj);
            s->clipboard_obj = (*env)->NewGlobalRef(env, clipboardTarget);
        }
        if (s->activity_obj)
            (*env)->DeleteGlobalRef(env, s->activity_obj);
        s->activity_obj = activityTarget ? (*env)->NewGlobalRef(env, activityTarget) : NULL;
        pthread_mutex_unlock(&s->cb_lock);

        if (!surface) {
            pthread_mutex_unlock(&s->lock);
            return;
        }

        ANativeWindow *new_win = ANativeWindow_fromSurface(env, surface);
        if (!new_win) {
            LOGE("ANativeWindow_fromSurface failed on live resize");
            pthread_mutex_unlock(&s->lock);
            return;
        }
        ASurfaceControl *new_sc = wc_acquire_surface_control(env, surfaceControl);
        wc_set_surface_control(s->wc_core, NULL, NULL, 0, 0, 0, 0, 0, hdr_enabled);
        wc_release_surface_control(s);
        if (s->window) {
            ANativeWindow_release(s->window);
        }
        s->window = new_win;
        s->surface_control = new_sc;

        uint32_t w = (custom_w > 0 && custom_h > 0) ? (uint32_t)custom_w
                   : (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_w
                   : (uint32_t)ANativeWindow_getWidth(s->window);
        uint32_t h = (custom_w > 0 && custom_h > 0) ? (uint32_t)custom_h
                   : (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_h
                   : (uint32_t)ANativeWindow_getHeight(s->window);
        if (w == 0) w = 1920;
        if (h == 0) h = 1080;
        uint32_t dst_w = (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_w : w;
        uint32_t dst_h = (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_h : h;
        uint32_t hz = s->refresh_mhz ? s->refresh_mhz : 60000;

        uint32_t win_fmt = hdr_enabled ? AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM
                                       : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        (void)ANativeWindow_setBuffersGeometry(s->window, (int32_t)w, (int32_t)h, (int32_t)win_fmt);
        (void)ANativeWindow_setBuffersDataSpace(
            s->window, hdr_enabled ? ADATASPACE_BT2020_PQ : ADATASPACE_SRGB);

        wc_set_surface_control(
            s->wc_core, s->surface_control, s->window, w, h, dst_w, dst_h, hz, hdr_enabled);
        wc_set_output_scale(s->wc_core, (uint32_t)scale_120);
        wc_resize_output(s->wc_core, w, h, hz);
        int32_t cpid = wc_get_client_pid(s->wc_core);
        if (cpid > 0) {
            wc_topapp_request_pid(s, (pid_t)cpid);
        }
        pthread_mutex_unlock(&s->lock);
        return;
    }

    if (s->wc_core) {
        audio_stop(s->audio);
        camera_service_detach_core(s->wc_core);
        wc_topapp_worker_stop(s);
        wc_set_surface_control(s->wc_core, NULL, NULL, 0, 0, 0, 0, 0, false);
        wc_stop(s->wc_core);
        wc_destroy(s->wc_core);
        s->wc_core = NULL;
        s->active_wc_socket[0] = '\0';
    }
    wc_release_surface_control(s);
    if (s->window) {
        ANativeWindow_release(s->window);
        s->window = NULL;
    }

    if (surface) {
        s->window = ANativeWindow_fromSurface(env, surface);
        if (!s->window) {
            LOGE("ANativeWindow_fromSurface failed");
            if (hdr_enabled)
                call_display_error(env, activityTarget, 2);
            pthread_mutex_unlock(&s->lock);
            return;
        }
        s->surface_control = wc_acquire_surface_control(env, surfaceControl);
    } else {
        s->window = NULL;
        s->surface_control = NULL;
    }

    /* Save JVM (process-global) and callback targets BEFORE starting wayland_core
     * so early callbacks (client connect, first frame, pointer constraint) never
     * race with NULL refs. */
    if (!g_jvm) {
        (*env)->GetJavaVM(env, &g_jvm);
    }
    pthread_mutex_lock(&s->cb_lock);
    if (s->clipboard_obj) {
        (*env)->DeleteGlobalRef(env, s->clipboard_obj);
    }
    s->clipboard_obj = clipboardTarget ? (*env)->NewGlobalRef(env, clipboardTarget) : NULL;

    if (s->activity_obj) {
        (*env)->DeleteGlobalRef(env, s->activity_obj);
    }
    s->activity_obj = activityTarget ? (*env)->NewGlobalRef(env, activityTarget) : NULL;
    pthread_mutex_unlock(&s->cb_lock);

    {
        uint32_t w = (custom_w > 0 && custom_h > 0) ? (uint32_t)custom_w
                   : (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_w
                   : (s->window ? (uint32_t)ANativeWindow_getWidth(s->window) : 1920U);
        uint32_t h = (custom_w > 0 && custom_h > 0) ? (uint32_t)custom_h
                   : (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_h
                   : (s->window ? (uint32_t)ANativeWindow_getHeight(s->window) : 1080U);
        if (w == 0) w = 1920;
        if (h == 0) h = 1080;
        uint32_t hz = s->refresh_mhz ? s->refresh_mhz : 60000;
        wc_ensure_parent_dir(target_sock);
        wc_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.initial_listen_fd = -1;
        cfg.socket_path = target_sock;
        cfg.width_px = w;
        cfg.height_px = h;
        cfg.refresh_mhz = hz;
        cfg.hdr_enabled = hdr_enabled;
        cfg.callbacks.on_client_connected = wc_cb_client_connected;
        cfg.callbacks.on_client_disconnected = wc_cb_client_disconnected;
        cfg.callbacks.on_first_frame = wc_cb_first_frame;
        cfg.callbacks.on_pointer_constraint = wc_cb_pointer_constraint;
        cfg.callbacks.on_text_input_state = wc_cb_text_input_state;
        cfg.callbacks.on_clipboard_text = wc_cb_clipboard_text;
        cfg.callbacks.on_fatal_error = wc_cb_fatal_error;
        cfg.userdata = s;

        if (s->window) {
            uint32_t win_fmt = hdr_enabled ? AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM
                                           : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            int geom_rc = ANativeWindow_setBuffersGeometry(
                s->window, (int32_t)cfg.width_px, (int32_t)cfg.height_px, (int32_t)win_fmt);
            int ds_rc = ANativeWindow_setBuffersDataSpace(
                s->window, hdr_enabled ? ADATASPACE_BT2020_PQ : ADATASPACE_SRGB);
            if (hdr_enabled && (geom_rc != 0 || ds_rc != 0)) {
                LOGE("wayland_core HDR surface configuration failed: geom=%d ds=%d", geom_rc, ds_rc);
                call_display_error(env, activityTarget, 2);
                wc_release_surface_control(s);
                ANativeWindow_release(s->window);
                s->window = NULL;
                pthread_mutex_unlock(&s->lock);
                return;
            }
        }
        s->active_hdr_enabled = hdr_enabled;

        uint32_t dst_w = (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_w : cfg.width_px;
        uint32_t dst_h = (screen_w > 0 && screen_h > 0) ? (uint32_t)screen_h : cfg.height_px;

        LOGI("wayland_core: starting on %s (%ux%u -> %ux%u @ %u mHz, HDR=%d, sc=%p, headless=%d)",
             target_sock, cfg.width_px, cfg.height_px, dst_w, dst_h, hz,
             hdr_enabled ? 1 : 0, (void *)s->surface_control, s->window ? 0 : 1);
        wc_topapp_worker_start(s);
        s->wc_core = wc_create(&cfg);
        if (!s->wc_core) {
            wc_topapp_worker_stop(s);
            LOGE("wc_create failed for socket %s", target_sock);
            if (hdr_enabled)
                call_display_error(env, activityTarget, 2);
            wc_release_surface_control(s);
            if (s->window) {
                ANativeWindow_release(s->window);
                s->window = NULL;
            }
            pthread_mutex_unlock(&s->lock);
            return;
        }
        snprintf(s->active_wc_socket, sizeof(s->active_wc_socket), "%s", target_sock);
        wc_set_surface_control(s->wc_core, s->surface_control, s->window,
                               cfg.width_px, cfg.height_px, dst_w, dst_h, hz, hdr_enabled);
        wc_set_output_scale(s->wc_core, (uint32_t)scale_120);
        wc_start(s->wc_core);
    }

    /* Configure independent zero-polling audio, camera & clipboard sockets alongside wayland-*.
     * Default wayland-0 -> anland-{audio,camera,clipboard}.sock;
     * Secondary wayland-<id> -> anland-{audio,camera,clipboard}-<id>.sock. */
    {
        char audio_sock[256];
        char cam_sock[256];
        char clip_sock[256];
        bool has_suffix = false;
        wc_compute_aux_sockets(s, audio_sock, sizeof(audio_sock),
                               cam_sock, sizeof(cam_sock),
                               clip_sock, sizeof(clip_sock), &has_suffix);
        audio_set_socket_path(s->audio, audio_sock);
        clipboard_bridge_set_socket_path(s->clipboard, clip_sock);
        if (!has_suffix && (s->window != NULL || s->is_focused)) {
            camera_service_set_socket_path(cam_sock);
            camera_service_attach_core(s->wc_core);
        }
    }
    audio_start(s->audio, s->wc_core);
    clipboard_bridge_start(s->clipboard, s->wc_core);

    pthread_mutex_unlock(&s->lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeStop(
    JNIEnv *env, jclass clazz, jlong handle)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    pthread_mutex_lock(&s->lock);

    audio_stop(s->audio);
    clipboard_bridge_stop(s->clipboard);
    wc_topapp_worker_stop(s);
    topapp_restore_tree(s);

    jobject clip_ref = wc_dup_clipboard_ref(s, env);
    if (clip_ref) {
        jclass cls = (*env)->GetObjectClass(env, clip_ref);
        if (cls) {
            jmethodID mid = (*env)->GetMethodID(env, cls, "nativeClipListening", "(Z)V");
            if (mid)
                (*env)->CallVoidMethod(env, clip_ref, mid, JNI_FALSE);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, clip_ref);
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
    }

    if (s->wc_core) {
        camera_service_detach_core(s->wc_core);
        wc_set_surface_control(s->wc_core, NULL, NULL, 0, 0, 0, 0, 0, false);
        wc_stop(s->wc_core);
        wc_destroy(s->wc_core);
        s->wc_core = NULL;
        s->active_wc_socket[0] = '\0';
    }
    pthread_mutex_lock(&s->input_lock);
    s->motion_has_last = false;
    pthread_mutex_unlock(&s->input_lock);
    wc_release_surface_control(s);
    if (s->window) {
        ANativeWindow_release(s->window);
        s->window = NULL;
    }

    pthread_mutex_unlock(&s->lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeDetachSurface(
    JNIEnv *env, jclass clazz, jlong handle)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;

    pthread_mutex_lock(&s->lock);
    if (s->wc_core) {
        wc_set_surface_control(s->wc_core, NULL, NULL, 0, 0, 0, 0, 0,
                               s->active_hdr_enabled);
    }
    wc_topapp_request_pid(s, 0);
    wc_release_surface_control(s);
    if (s->window) {
        ANativeWindow_release(s->window);
        s->window = NULL;
    }
    pthread_mutex_unlock(&s->lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetActivityTarget(
    JNIEnv *env, jclass clazz, jlong handle, jobject activityTarget)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cb_lock);
    if (s->activity_obj) {
        (*env)->DeleteGlobalRef(env, s->activity_obj);
        s->activity_obj = NULL;
    }
    if (activityTarget) {
        s->activity_obj = (*env)->NewGlobalRef(env, activityTarget);
    }
    pthread_mutex_unlock(&s->cb_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetStateTarget(
    JNIEnv *env, jclass clazz, jlong handle, jobject stateTarget)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    if (!g_jvm) {
        (*env)->GetJavaVM(env, &g_jvm);
    }
    pthread_mutex_lock(&s->cb_lock);
    if (s->state_obj) {
        (*env)->DeleteGlobalRef(env, s->state_obj);
        s->state_obj = NULL;
    }
    if (stateTarget) {
        s->state_obj = (*env)->NewGlobalRef(env, stateTarget);
    }
    pthread_mutex_unlock(&s->cb_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeDisconnectClient(
    JNIEnv *env, jclass clazz, jlong handle)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->lock);
    if (s->wc_core) {
        (void)wc_disconnect_client(s->wc_core);
    }
    pthread_mutex_unlock(&s->lock);
}

JNIEXPORT jint JNICALL
Java_com_anland_consumer_Native_nativeGetClientPid(
    JNIEnv *env, jclass clazz, jlong handle)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return 0;
    int32_t pid = 0;
    pthread_mutex_lock(&s->lock);
    if (s->wc_core) {
        pid = wc_get_client_pid(s->wc_core);
    }
    pthread_mutex_unlock(&s->lock);
    return (jint)pid;
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetRefreshRate(
    JNIEnv *env, jclass clazz, jlong handle, jfloat hz)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s || hz <= 0.0f)
        return;
    s->refresh_mhz = (uint32_t)(hz * 1000.0f + 0.5f);
    pthread_mutex_lock(&s->cfg_lock);
    int cw = s->cfg_custom_width;
    int ch = s->cfg_custom_height;
    int sw = s->cfg_screen_width;
    int sh = s->cfg_screen_height;
    pthread_mutex_unlock(&s->cfg_lock);
    pthread_mutex_lock(&s->lock);
    if (s->wc_core && s->window) {
        uint32_t w = (cw > 0 && ch > 0) ? (uint32_t)cw
                   : (sw > 0 && sh > 0) ? (uint32_t)sw
                   : (uint32_t)ANativeWindow_getWidth(s->window);
        uint32_t h = (cw > 0 && ch > 0) ? (uint32_t)ch
                   : (sw > 0 && sh > 0) ? (uint32_t)sh
                   : (uint32_t)ANativeWindow_getHeight(s->window);
        if (w > 0 && h > 0)
            (void)wc_resize_output(s->wc_core, w, h, s->refresh_mhz);
    }
    pthread_mutex_unlock(&s->lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendTouch(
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
Java_com_anland_consumer_Native_nativeSendTouchFrame(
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
Java_com_anland_consumer_Native_nativeSendKey(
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
Java_com_anland_consumer_Native_nativeSendMouseMotion(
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
Java_com_anland_consumer_Native_nativeSendMouseButton(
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
Java_com_anland_consumer_Native_nativeSendMouseScroll(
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
Java_com_anland_consumer_Native_nativeSendTabletSample(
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

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendClipboard(
    JNIEnv *env, jclass clazz, jlong handle, jbyteArray data)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s || !data)
        return;

    jsize len = (*env)->GetArrayLength(env, data);
    if (len <= 0)
        return;

    char stack_buf[4096];
    char *buf = ((size_t)len <= sizeof(stack_buf)) ? stack_buf : malloc((size_t)len);
    if (!buf)
        return;
    (*env)->GetByteArrayRegion(env, data, 0, len, (jbyte *)buf);

    if (s->clipboard)
        (void)clipboard_bridge_send_utf8(s->clipboard, buf, (size_t)len);
    if (buf != stack_buf)
        free(buf);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendTextInput(
    JNIEnv *env, jclass clazz, jlong handle, jbyteArray data)
{
    (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s || !data)
        return;

    jsize len = (*env)->GetArrayLength(env, data);
    if (len <= 0)
        return;

    char stack_buf[4096];
    char *buf = ((size_t)len <= sizeof(stack_buf)) ? stack_buf : malloc((size_t)len);
    if (!buf)
        return;
    (*env)->GetByteArrayRegion(env, data, 0, len, (jbyte *)buf);

    pthread_mutex_lock(&s->input_lock);
    if (s->wc_core)
        (void)wc_post_text_utf8(s->wc_core, buf, (size_t)len);
    pthread_mutex_unlock(&s->input_lock);
    if (buf != stack_buf)
        free(buf);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetMicEnabled(
    JNIEnv *env, jclass clazz, jlong handle, jboolean enabled)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    audio_set_mic_enabled(s->audio, enabled == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetAudioLatency(
    JNIEnv *env, jclass clazz, jlong handle, jint speakerMs, jint micMs)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    audio_set_latency(s->audio, speakerMs, micMs);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetAudioKeepalive(
    JNIEnv *env, jclass clazz, jlong handle, jboolean enabled)
{
    (void)env; (void)clazz;
    struct consumer_state *s = STATE(handle);
    if (!s)
        return;
    audio_set_keepalive(s->audio, enabled == JNI_TRUE);
}
