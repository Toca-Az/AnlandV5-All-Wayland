#define _GNU_SOURCE
#include "native_consumer_internal.h"

/* Saved JVM reference for wayland_core JNI callbacks. Process-global (the JVM is);
 * the per-thread env is attached as needed. The activity callback target is
 * per-instance -> consumer_state.clipboard_obj / activity_obj. */
static JavaVM *g_jvm = NULL;

void wc_jni_init_vm(JNIEnv *env)
{
    if (!g_jvm && env) {
        (*env)->GetJavaVM(env, &g_jvm);
    }
}

void call_display_error(JNIEnv *env, jobject activity, int error)
{
    if (!activity)
        return;
    jclass cls = (*env)->GetObjectClass(env, activity);
    if (!cls) {
        if ((*env)->ExceptionCheck(env))
            (*env)->ExceptionClear(env);
        return;
    }
    jmethodID mid = (*env)->GetMethodID(env, cls, "onDisplayError", "(I)V");
    if (mid)
        (*env)->CallVoidMethod(env, activity, mid, (jint)error);
    (*env)->DeleteLocalRef(env, cls);
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
}

bool wc_jni_attach(JNIEnv **out_env, bool *did_attach)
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

void wc_jni_detach(bool did_attach)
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

void wc_cb_set_clip_listening(struct consumer_state *s, jboolean listening)
{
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
                (*env)->CallVoidMethod(env, clipboard, listenMid, listening);
            (*env)->DeleteLocalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, clipboard);
    }
    if ((*env)->ExceptionCheck(env))
        (*env)->ExceptionClear(env);
    wc_jni_detach(attached);
}

void wc_cb_client_connected(void *userdata, uint64_t session_id)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    int32_t client_pid = (s && s->wc_core) ? wc_get_client_pid(s->wc_core) : -1;
    LOGI("wayland_core: client connected (session=%llu, pid=%d)",
         (unsigned long long)session_id, client_pid);
    if (s && client_pid > 0)
        wc_topapp_request_pid(s, (pid_t)client_pid);
    if (!s)
        return;
    wc_cb_set_clip_listening(s, JNI_TRUE);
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

void wc_cb_client_disconnected(void *userdata, uint64_t session_id,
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
    wc_cb_set_clip_listening(s, JNI_FALSE);
    wc_cb_notify_state_changed(s);
}

void wc_cb_first_frame(void *userdata, uint32_t width, uint32_t height)
{
    (void)userdata;
    LOGI("wayland_core: first frame presented (%ux%u)", width, height);
}

void wc_cb_pointer_constraint(void *userdata, bool active)
{
    struct consumer_state *s = (struct consumer_state *)userdata;
    LOGI("wayland_core: pointer constraint %s", active ? "ACTIVE" : "RELEASED");
    wc_cb_call_consumer_var(s, CONSUMER_VAR_CAPTURE_MOUSE, active ? 1 : 0);
}

void wc_cb_text_input_state(void *userdata, bool active)
{
    (void)userdata;
    LOGI("wayland_core: text_input_v3 %s", active ? "ENABLED" : "DISABLED");
}

void wc_cb_clipboard_text(void *userdata, const char *utf8, size_t len)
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

void wc_cb_clip_connected(void *userdata)
{
    wc_cb_set_clip_listening((struct consumer_state *)userdata, JNI_TRUE);
}

void wc_cb_fatal_error(void *userdata, wc_status_t err, const char *msg)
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
