#define _GNU_SOURCE
#include "camera_service_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "socket_utils.h"

struct camera_hw g_cam;
pthread_mutex_t s_cam_sock_lock = PTHREAD_MUTEX_INITIALIZER;
char s_cam_socket_path[256];

/* --- JNI: camera service lifecycle (called from CameraServices, main thread) --- */

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_CameraServices_nativeSetCameraSocketPath(
    JNIEnv *env, jclass clazz, jstring path)
{
    (void)clazz;
    if (!path) {
        camera_service_set_socket_path("");
        return;
    }
    const char *s = (*env)->GetStringUTFChars(env, path, NULL);
    if (s) {
        camera_service_set_socket_path(s);
        (*env)->ReleaseStringUTFChars(env, path, s);
    }
}

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_CameraServices_nativeInitCameraService(
    JNIEnv *env, jclass clazz, jobject activity)
{ (void)env; (void)clazz; (void)activity; camera_service_init(); }

JNIEXPORT void JNICALL
Java_com_wayshim_consumer_CameraServices_nativeDestroyCameraService(
    JNIEnv *env, jclass clazz)
{ (void)env; (void)clazz; camera_service_destroy(); }

/* --- lifecycle --- */

static void cam_arm_listen_watch(wc_core_t *watch_core, int watch_fd)
{
    if (!watch_core || watch_fd < 0)
        return;
    wc_fd_watch_t *w = wc_watch_fd(
        watch_core, watch_fd, WC_EVENT_READABLE, on_cam_listen_event, NULL);
    pthread_mutex_lock(&s_cam_sock_lock);
    if (g_cam.core == watch_core && g_cam.listen_fd == watch_fd && !g_cam.listen_watch) {
        g_cam.listen_watch = w;
        w = NULL;
    }
    pthread_mutex_unlock(&s_cam_sock_lock);
    if (w)
        wc_unwatch_fd(watch_core, w);
}

void camera_service_set_socket_path(const char *path)
{
    wc_core_t *unwatch_core = NULL;
    wc_fd_watch_t *old_watch = NULL;
    int old_fd = -1;
    char old_path[256];
    old_path[0] = '\0';

    wc_core_t *watch_core = NULL;
    int new_fd = -1;

    pthread_mutex_lock(&s_cam_sock_lock);
    const char *new_path = path ? path : "";
    if (strcmp(s_cam_socket_path, new_path) == 0) {
        if (g_cam.ready && g_cam.listen_fd < 0 && s_cam_socket_path[0] != '\0') {
            g_cam.listen_fd = open_unix_listener(s_cam_socket_path, SOCK_SEQPACKET, TAG);
        }
        if (g_cam.ready && g_cam.core && g_cam.listen_fd >= 0 && !g_cam.listen_watch) {
            watch_core = g_cam.core;
            new_fd = g_cam.listen_fd;
        }
        pthread_mutex_unlock(&s_cam_sock_lock);
        cam_arm_listen_watch(watch_core, new_fd);
        cam_start_epoll_thread_if_needed();
        return;
    }

    if (g_cam.ready && g_cam.listen_watch && g_cam.core) {
        unwatch_core = g_cam.core;
        old_watch = g_cam.listen_watch;
        g_cam.listen_watch = NULL;
    }
    if (g_cam.ready && g_cam.listen_fd >= 0) {
        old_fd = g_cam.listen_fd;
        g_cam.listen_fd = -1;
        snprintf(old_path, sizeof(old_path), "%s", s_cam_socket_path);
    }
    snprintf(s_cam_socket_path, sizeof(s_cam_socket_path), "%s", new_path);
    if (g_cam.ready && s_cam_socket_path[0] != '\0') {
        g_cam.listen_fd = open_unix_listener(s_cam_socket_path, SOCK_SEQPACKET, TAG);
        if (g_cam.core && g_cam.listen_fd >= 0 && !g_cam.listen_watch) {
            watch_core = g_cam.core;
            new_fd = g_cam.listen_fd;
        }
    }
    pthread_mutex_unlock(&s_cam_sock_lock);

    cam_stop_epoll_thread();
    if (unwatch_core && old_watch)
        wc_unwatch_fd(unwatch_core, old_watch);
    if (old_fd >= 0) {
        close(old_fd);
        if (old_path[0] != '\0')
            unlink(old_path);
    }
    cam_arm_listen_watch(watch_core, new_fd);
    cam_start_epoll_thread_if_needed();
}

void camera_service_attach_core(wc_core_t *core)
{
    if (!core)
        return;
    cam_stop_epoll_thread();
    if (g_cam.core && g_cam.core != core)
        camera_service_detach_core(g_cam.core);

    wc_core_t *watch_core = NULL;
    int watch_fd = -1;

    pthread_mutex_lock(&s_cam_sock_lock);
    g_cam.core = core;
    if (!g_cam.ready) {
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    if (g_cam.listen_fd >= 0 && !g_cam.listen_watch) {
        watch_core = core;
        watch_fd = g_cam.listen_fd;
    }
    pthread_mutex_unlock(&s_cam_sock_lock);

    cam_arm_listen_watch(watch_core, watch_fd);

    int count = 0;
    struct camera_client **snap = cam_snapshot_clients(&count);
    if (snap) {
        for (int i = 0; i < count; i++)
            cam_attach_client_watches(snap[i], core);
        cam_release_snapshot(snap, count);
    }
}

void camera_service_detach_core(wc_core_t *core)
{
    if (!core)
        return;
    wc_fd_watch_t *old_watch = NULL;

    pthread_mutex_lock(&s_cam_sock_lock);
    if (g_cam.core != core) {
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    if (!g_cam.ready) {
        g_cam.core = NULL;
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    if (g_cam.listen_watch) {
        old_watch = g_cam.listen_watch;
        g_cam.listen_watch = NULL;
    }
    pthread_mutex_unlock(&s_cam_sock_lock);

    if (old_watch)
        wc_unwatch_fd(core, old_watch);

    int count = 0;
    struct camera_client **snap = cam_snapshot_clients(&count);
    if (snap) {
        for (int i = 0; i < count; i++)
            cam_detach_client_watches(snap[i], core);
        cam_release_snapshot(snap, count);
    }
    pthread_mutex_lock(&s_cam_sock_lock);
    if (g_cam.core == core)
        g_cam.core = NULL;
    pthread_mutex_unlock(&s_cam_sock_lock);
}

int camera_service_init(void)
{
    if (g_cam.ready)
        return 0;                    /* idempotent */

    pthread_mutex_lock(&s_cam_sock_lock);
    wc_core_t *saved_core = g_cam.core;
    pthread_mutex_unlock(&s_cam_sock_lock);

    memset(&g_cam, 0, sizeof(g_cam));
    g_cam.listen_fd = -1;
    g_cam.epoll_fd = -1;
    g_cam.wake_efd = -1;
    pthread_mutex_lock(&s_cam_sock_lock);
    if (!g_cam.core)
        g_cam.core = saved_core;
    pthread_mutex_unlock(&s_cam_sock_lock);
    pthread_mutex_init(&g_cam.clients_lock, NULL);
    pthread_cond_init(&g_cam.clients_cond, NULL);
    pthread_mutex_init(&g_cam.cap_lock, NULL);
    for (int i = 0; i < MAX_CAMERAS; i++) {
        pthread_mutex_init(&g_cam.slot_lock[i], NULL);
        pthread_cond_init(&g_cam.slot_cond[i], NULL);
        g_cam.shm_fd[i] = -1;
    }

    g_cam.num_cameras = discover_cameras();
    LOGI("init: %d camera(s)", g_cam.num_cameras);

    /* One shared frame buffer per camera, sized for its max resolution. */
    for (int i = 0; i < g_cam.num_cameras; i++)
        if (cam_shm_create(i) < 0)
            LOGE("init: shared shm for cam %d failed", i);

    pthread_mutex_lock(&s_cam_sock_lock);
    if (s_cam_socket_path[0] != '\0')
        g_cam.listen_fd = open_unix_listener(s_cam_socket_path, SOCK_SEQPACKET, TAG);
    wc_core_t *attached_core = g_cam.core;
    pthread_mutex_unlock(&s_cam_sock_lock);

    atomic_store_explicit(&g_cam.running, true, memory_order_release);
    atomic_store_explicit(&g_cam.ready, true, memory_order_release);
    if (attached_core) {
        camera_service_attach_core(attached_core);
        LOGI("camera service initialised (unified wayland_core epoll)");
    } else {
        cam_start_epoll_thread_if_needed();
        LOGI("camera service initialised (standalone zero-polling epoll)");
    }
    return 0;
}

void camera_service_destroy(void)
{
    if (!g_cam.ready)
        return;
    LOGI("camera service destroying");

    atomic_store_explicit(&g_cam.ready, false, memory_order_release);
    atomic_store_explicit(&g_cam.running, false, memory_order_release);
    cam_stop_epoll_thread();

    wc_core_t *prev = g_cam.core;
    if (prev) {
        camera_service_detach_core(prev);
        pthread_mutex_lock(&s_cam_sock_lock);
        if (!g_cam.core)
            g_cam.core = prev;
        pthread_mutex_unlock(&s_cam_sock_lock);
    }

    pthread_mutex_lock(&s_cam_sock_lock);
    if (g_cam.listen_fd >= 0) {
        close(g_cam.listen_fd);
        g_cam.listen_fd = -1;
        if (s_cam_socket_path[0] != '\0')
            unlink(s_cam_socket_path);
    }
    pthread_mutex_unlock(&s_cam_sock_lock);

    for (int i = 0; i < g_cam.num_cameras; i++)
        cam_stop_recording(i);

    pthread_mutex_lock(&g_cam.clients_lock);
    struct camera_client **all = g_cam.clients;
    size_t cap = g_cam.clients_cap;
    g_cam.clients = NULL;
    g_cam.clients_cap = 0;
    pthread_mutex_unlock(&g_cam.clients_lock);
    for (size_t i = 0; i < cap; i++)
        if (all[i]) cam_client_destroy_now(all[i]);   /* io/reader threads are stopped */
    free(all);

    for (int i = 0; i < g_cam.num_cameras; i++)
        cam_shm_destroy(i);   /* reader/io threads are stopped -> safe to unmap */
    for (int i = 0; i < MAX_CAMERAS; i++) {
        pthread_mutex_destroy(&g_cam.slot_lock[i]);
        pthread_cond_destroy(&g_cam.slot_cond[i]);
    }
    pthread_mutex_destroy(&g_cam.cap_lock);
    for (int i = 0; i < g_cam.num_cameras; i++)
        free(g_cam.cam_ids[i]);
    if (g_cam.cam_mgr) { ACameraManager_delete(g_cam.cam_mgr); g_cam.cam_mgr = NULL; }

    pthread_cond_destroy(&g_cam.clients_cond);
    pthread_mutex_destroy(&g_cam.clients_lock);

    memset(&g_cam, 0, sizeof(g_cam));
    g_cam.listen_fd = -1;
    g_cam.epoll_fd = -1;
    g_cam.wake_efd = -1;
}
