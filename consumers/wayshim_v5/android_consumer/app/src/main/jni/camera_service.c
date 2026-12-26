#define _GNU_SOURCE
#include "camera_service.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/sharedmem.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCaptureRequest.h>
#include <media/NdkImageReader.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "socket_utils.h"
#include "tracy_zones.h"

#define TAG "WayshimCam"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* Fallback slot size when a camera's max resolution is unknown (1080p I420). */
#define CAM_FALLBACK_BYTES (1920 * 1080 * 3 / 2)

/*
 * Per-client channel set: one per consumer window (one-to-one with its producer),
 * bound to the WINDOW lifetime. Created lazily on first allocate, torn down only by
 * camera_release_client() (nativeDestroy). Owns its own ctrl socketpair and per-camera
 * stream socketpair; the frame buffer itself is NOT per client -- all recorders of a
 * camera share the one ashmem region in g_cam (see below). `recording[cam]` marks
 * membership in camera `cam`'s recording list (producer START_RECORD adds it).
 */
struct camera_client;

struct cam_stream_watch_ctx {
    struct camera_client *client;
    int cam;
};

struct camera_client {
    void *owner;                 /* instance token (consumer_state*) from userdata */

    int   ctrl_local, ctrl_remote;
    int   stream_local[MAX_CAMERAS], stream_remote[MAX_CAMERAS];
    int   alloc_fds[1 + MAX_CAMERAS];   /* { ctrl_remote, stream_remote[0..N-1] } */

    wc_fd_watch_t *ctrl_watch;
    wc_fd_watch_t *stream_watch[MAX_CAMERAS];
    struct cam_stream_watch_ctx stream_ctx[MAX_CAMERAS];

    uint8_t ctrl_rx[sizeof(struct camera_ctrl_msg) + 256];
    size_t  ctrl_rx_got;

    bool recording[MAX_CAMERAS];   /* in camera cam's recording list */
    bool standalone;               /* accepted directly on wayshim-camera.sock */

    int  busy;   /* threads currently referencing this client via a snapshot */
};

/*
 * Global state: the physical capture pipeline (opened once per camera, shared) plus
 * a growable registry of the live per-client channel sets.
 *
 * Frame buffer sharing: each camera owns ONE ashmem region (shm_fd/shm_ptr, sized for
 * its max resolution) shared by every recorder. The reader packs each frame ONCE into
 * cur_slot, sends READY to every recording client, and records how many were sent in
 * slot_pending[cam][slot]. Every producer maps the same region read-only and DONEs the
 * slot when it has copied it out; the DONE handler decrements slot_pending, and the
 * slot only becomes writable again once it hits 0 (all readers finished). The reader
 * blocks on slot_cond until then -- concurrent reads are safe, overwrites are not.
 */
static struct camera_hw {
    ACameraManager *cam_mgr;
    char           *cam_ids[MAX_CAMERAS];
    int             max_w[MAX_CAMERAS];
    int             max_h[MAX_CAMERAS];
    int             num_cameras;

    pthread_mutex_t cap_lock;                   /* guard all camera open/pause/stop races */
    ACameraDevice               *device[MAX_CAMERAS];
    ACameraCaptureSession       *session[MAX_CAMERAS];
    AImageReader                *reader[MAX_CAMERAS];
    ANativeWindow               *window[MAX_CAMERAS];
    ACaptureSessionOutputContainer *out_container[MAX_CAMERAS];
    ACaptureSessionOutput       *session_output[MAX_CAMERAS];
    ACameraOutputTarget         *out_target[MAX_CAMERAS];
    ACaptureRequest             *request[MAX_CAMERAS];
    AImageReader_ImageListener      img_listener[MAX_CAMERAS];
    ACameraDevice_StateCallbacks    dev_cb[MAX_CAMERAS];
    ACameraCaptureSession_stateCallbacks ses_cb[MAX_CAMERAS];
    int  rec_count[MAX_CAMERAS];   /* #clients recording cam; capture runs while >0 */
    int  cur_w[MAX_CAMERAS];       /* currently configured width */
    int  cur_h[MAX_CAMERAS];       /* currently configured height */
    bool hot_standby[MAX_CAMERAS]; /* true when camera is in zero-power hot standby (stopRepeating) */

    /* Shared per-camera frame buffer + slot accounting. */
    int      shm_fd[MAX_CAMERAS];
    uint8_t *shm_ptr[MAX_CAMERAS];
    size_t   slot_bytes[MAX_CAMERAS];
    int      cur_slot[MAX_CAMERAS];                    /* reader write cursor (reader only) */
    int      last_sent[MAX_CAMERAS];                   /* #recorders the last frame went to */
    int      slot_pending[MAX_CAMERAS][CAMERA_SLOTS];  /* outstanding DONEs per slot */
    pthread_mutex_t slot_lock[MAX_CAMERAS];            /* guards slot_pending */
    pthread_cond_t  slot_cond[MAX_CAMERAS];            /* signalled when a slot hits 0 */

    pthread_mutex_t clients_lock;  /* guards the array + every client's busy/recording */
    pthread_cond_t  clients_cond;  /* signalled when a client's busy drops */
    struct camera_client **clients;
    size_t clients_cap;

    wc_core_t     *core;
    wc_fd_watch_t *listen_watch;
    int            listen_fd;
    int            epoll_fd;
    int            wake_efd;
    pthread_t      epoll_thread;
    bool           epoll_running;
    atomic_bool    epoll_stop;
    atomic_bool    running;
    atomic_bool    ready;
} g_cam;

static pthread_mutex_t s_cam_sock_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_cam_socket_path[256];

static void cam_stop_recording(int cam);

#ifdef TRACY_ENABLE
/* Per-camera frame-mark names for Tracy (one frame sequence per reader thread). */
static const char *const cam_framemark[MAX_CAMERAS] = {
    "cam0", "cam1", "cam2", "cam3", "cam4", "cam5", "cam6", "cam7",
};
#endif

/* ---------------------------------------------------------------
 * Client registry. clients_lock guards the array and every client's
 * busy/recording fields. A snapshot bumps busy on each client so worker
 * threads can use them without holding clients_lock across the (brief,
 * non-blocking) per-frame work; camera_release_client waits for busy==0.
 * --------------------------------------------------------------- */

/* Insert into the first free slot, growing the array if full (no fixed cap).
 * Caller holds clients_lock. */
static void registry_add_locked(struct camera_client *c)
{
    for (size_t i = 0; i < g_cam.clients_cap; i++) {
        if (!g_cam.clients[i]) { g_cam.clients[i] = c; return; }
    }
    size_t old = g_cam.clients_cap;
    size_t ncap = old ? old * 2 : 4;
    struct camera_client **n = realloc(g_cam.clients, ncap * sizeof(*n));
    if (!n) { LOGE("registry: realloc to %zu failed", ncap); return; }
    for (size_t i = old; i < ncap; i++) n[i] = NULL;
    n[old] = c;
    g_cam.clients = n;
    g_cam.clients_cap = ncap;
}

static void registry_remove_locked(struct camera_client *c)
{
    for (size_t i = 0; i < g_cam.clients_cap; i++)
        if (g_cam.clients[i] == c) { g_cam.clients[i] = NULL; return; }
}

static struct camera_client *registry_find_locked(void *owner)
{
    for (size_t i = 0; i < g_cam.clients_cap; i++)
        if (g_cam.clients[i] && g_cam.clients[i]->owner == owner)
            return g_cam.clients[i];
    return NULL;
}

/* Snapshot all live clients, bumping busy so they stay alive until release. */
static struct camera_client **snapshot_clients(int *out_n)
{
    pthread_mutex_lock(&g_cam.clients_lock);
    int n = 0;
    for (size_t i = 0; i < g_cam.clients_cap; i++)
        if (g_cam.clients[i]) n++;
    struct camera_client **arr = n ? malloc((size_t)n * sizeof(*arr)) : NULL;
    int k = 0;
    if (arr) {
        for (size_t i = 0; i < g_cam.clients_cap && k < n; i++)
            if (g_cam.clients[i]) { g_cam.clients[i]->busy++; arr[k++] = g_cam.clients[i]; }
    }
    pthread_mutex_unlock(&g_cam.clients_lock);
    *out_n = k;
    return arr;
}

static void release_snapshot(struct camera_client **arr, int n)
{
    if (!arr) return;
    pthread_mutex_lock(&g_cam.clients_lock);
    for (int i = 0; i < n; i++) arr[i]->busy--;
    pthread_cond_broadcast(&g_cam.clients_cond);
    pthread_mutex_unlock(&g_cam.clients_lock);
    free(arr);
}

/* Send a fixed stream-control message, optionally with an fd attached (SCM_RIGHTS). */
static void send_stream(int sock, uint8_t type, uint8_t slot, uint16_t fmt,
                        uint32_t a, uint32_t b, int fd)
{
    struct cam_stream_msg m = { .type = type, .slot = slot, .fmt = fmt, .a = a, .b = b };
    struct iovec iov = { .iov_base = &m, .iov_len = sizeof(m) };
    union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } cmsg;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (fd >= 0) {
        msg.msg_control = cmsg.buf;
        msg.msg_controllen = sizeof(cmsg.buf);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
    }
    if (sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
        LOGE("stream: send type=%u failed: %s", type, strerror(errno));
}

/* ---------------------------------------------------------------
 * NV21 packing into the shared per-camera slot (Y + interleaved V,U),
 * always w*h*3/2 bytes with Y-stride = w.
 * --------------------------------------------------------------- */

static void cam_frame_ready(struct camera_client *c, int cam, int slot, int w, int h, int fmt)
{
    send_stream(c->stream_local[cam], CAM_STREAM_READY, (uint8_t)slot,
                (uint16_t)fmt, (uint32_t)w, (uint32_t)h, -1);
}

/* Pack a YUV_420_888 frame into camera cam's shared slot as NV21 (Y + interleaved V,U). */
static int cam_pack_frame(int cam, int slot,
                          const uint8_t *y, int yRow,
                          const uint8_t *u, int uRow, int uPix,
                          const uint8_t *v, int vRow, int vPix,
                          int w, int h)
{
    if (!y || !u || !v)
        return CAM_FMT_I420;
    uint8_t *dst = g_cam.shm_ptr[cam] + (size_t)slot * g_cam.slot_bytes[cam];
    size_t ySize = (size_t)w * h;
    if (ySize + ySize / 2 > g_cam.slot_bytes[cam])
        return CAM_FMT_I420;   /* shouldn't happen (slot sized for max) */

    uint8_t *p = dst;
    if (yRow == w) {
        memcpy(p, y, ySize);
        p += ySize;
    } else {
        for (int r = 0; r < h; r++) { memcpy(p, y + (size_t)r * yRow, (size_t)w); p += w; }
    }

    int chh = h / 2;
    int cw = w / 2;
    if (uPix == 2 && vPix == 2 && v < u) {
        /* NV21 source (V before U): already NV21. */
        for (int r = 0; r < chh; r++) { memcpy(p, v + (size_t)r * vRow, (size_t)w); p += w; }
    } else if (uPix == 2 && vPix == 2) {
        /* NV12 source: swap each pair to V,U. */
        for (int r = 0; r < chh; r++) {
            const uint8_t *su = u + (size_t)r * uRow;
            for (int k = 0; k < cw; k++) { p[2*k] = su[2*k+1]; p[2*k+1] = su[2*k]; }
            p += w;
        }
    } else {
        /* Planar source: interleave V,U. */
        for (int r = 0; r < chh; r++) {
            const uint8_t *su = u + (size_t)r * uRow;
            const uint8_t *sv = v + (size_t)r * vRow;
            for (int k = 0; k < cw; k++) { p[2*k] = sv[k]; p[2*k+1] = su[k]; }
            p += w;
        }
    }
    return CAM_FMT_NV21;
}

/*
 * AImageReader callback (NDK reader thread). Acquires the latest frame for physical
 * camera `cam`, waits until the slot it is about to reuse has been fully consumed
 * (every producer that got the previous frame there has DONE'd it -- the shared buffer
 * must not be overwritten while anyone is still reading), packs it ONCE, then sends
 * READY to every recording client and records the recipient count so the DONE handler
 * knows when the slot is free again. The wait is bounded so a dead producer can't
 * freeze capture forever.
 */
static void on_frame_available(void *context, AImageReader *reader)
{
    int cam = (int)(intptr_t)context;
    if (cam < 0 || cam >= g_cam.num_cameras)
        return;

    AImage *image = NULL;
    TracyCZoneN(zAcquire, "cam acquireLatestImage", 1);
    media_status_t acq = AImageReader_acquireLatestImage(reader, &image);
    TracyCZoneEnd(zAcquire);
    if (acq != AMEDIA_OK || image == NULL)
        return;

    int32_t numPlanes = 0;
    AImage_getNumberOfPlanes(image, &numPlanes);
    if (numPlanes < 3) { AImage_delete(image); return; }

    int32_t w = 0, h = 0;
    AImage_getWidth(image, &w);
    AImage_getHeight(image, &h);

    uint8_t *yData = NULL, *uData = NULL, *vData = NULL;
    int yLen = 0, uLen = 0, vLen = 0;
    int32_t yRow = 0, uRow = 0, vRow = 0;
    int32_t yPix = 0, uPix = 0, vPix = 0;
    AImage_getPlaneData(image, 0, &yData, &yLen);
    AImage_getPlaneData(image, 1, &uData, &uLen);
    AImage_getPlaneData(image, 2, &vData, &vLen);
    AImage_getPlaneRowStride(image, 0, &yRow);
    AImage_getPlaneRowStride(image, 1, &uRow);
    AImage_getPlaneRowStride(image, 2, &vRow);
    AImage_getPlanePixelStride(image, 0, &yPix);
    AImage_getPlanePixelStride(image, 1, &uPix);
    AImage_getPlanePixelStride(image, 2, &vPix);
    (void)yPix; (void)yLen; (void)uLen; (void)vLen;

    if (yData && uData && vData) {
        int slot = g_cam.cur_slot[cam];

        /* Wait for every reader of the previous frame in this slot to finish. Bounded
         * (1s) so a stuck/dead producer can't stall capture indefinitely. */
        TracyCZoneN(zSlotWait, "cam wait slot free", 1);
        pthread_mutex_lock(&g_cam.slot_lock[cam]);
        while (g_cam.slot_pending[cam][slot] > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            if (pthread_cond_timedwait(&g_cam.slot_cond[cam], &g_cam.slot_lock[cam], &ts)
                    == ETIMEDOUT) {
                LOGE("cam %d slot %d: %d producer(s) never DONE'd; reclaiming",
                     cam, slot, g_cam.slot_pending[cam][slot]);
                g_cam.slot_pending[cam][slot] = 0;
                break;
            }
        }
        pthread_mutex_unlock(&g_cam.slot_lock[cam]);
        TracyCZoneEnd(zSlotWait);

        /* Pack the frame ONCE into the shared slot, then fan out READY to all
         * recorders. slot_pending is set under the lock before we drop it so a fast
         * producer's DONE can't race ahead of the count. */
        TracyCZoneN(zPack, "cam pack NV21", 1);
        int fmt = cam_pack_frame(cam, slot, yData, yRow, uData, uRow, uPix,
                                 vData, vRow, vPix, w, h);
        TracyCZoneEnd(zPack);

        int n = 0, sent = 0;
        struct camera_client **snap = snapshot_clients(&n);
        pthread_mutex_lock(&g_cam.slot_lock[cam]);
        TracyCZoneN(zFanout, "cam fan-out READY", 1);
        for (int i = 0; i < n; i++) {
            struct camera_client *c = snap[i];
            if (!c->recording[cam])
                continue;
            cam_frame_ready(c, cam, slot, w, h, fmt);
            sent++;
        }
        TracyCZoneEnd(zFanout);
        g_cam.slot_pending[cam][slot] = sent;
        g_cam.last_sent[cam] = sent;
        g_cam.cur_slot[cam] = slot ^ 1;
        pthread_mutex_unlock(&g_cam.slot_lock[cam]);
        release_snapshot(snap, n);
        TracyCPlot(cam_framemark[cam], (float)sent);
        TracyCFrameMarkNamed(cam_framemark[cam]);
    }

    AImage_delete(image);
}

/* ---------------------------------------------------------------
 * Camera2 NDK device/session callbacks (no-op / logging).
 * --------------------------------------------------------------- */

static void on_device_disconnected(void *context, ACameraDevice *dev)
{ (void)dev; LOGE("camera %d disconnected", (int)(intptr_t)context); }
static void on_device_error(void *context, ACameraDevice *dev, int error)
{ (void)dev; LOGE("camera %d device error=%d", (int)(intptr_t)context, error); }
static void on_session_closed(void *context, ACameraCaptureSession *s) { (void)context; (void)s; }
static void on_session_ready(void *context, ACameraCaptureSession *s) { (void)context; (void)s; }
static void on_session_active(void *context, ACameraCaptureSession *s) { (void)context; (void)s; }

/* ---------------------------------------------------------------
 * Physical capture pipeline (per camera, in g_cam). Opened on demand
 * when a camera's recording list becomes non-empty, closed when empty.
 * --------------------------------------------------------------- */

static void cam_stop_locked(int id);
static void cam_pause_locked(int id);

static bool cam_try_resume_standby_locked(int id, int w, int h)
{
    if (!g_cam.hot_standby[id] || !g_cam.session[id] || !g_cam.request[id] ||
        g_cam.cur_w[id] != w || g_cam.cur_h[id] != h) {
        return false;
    }
    camera_status_t cs = ACameraCaptureSession_setRepeatingRequest(
            g_cam.session[id], NULL, 1, &g_cam.request[id], NULL);
    if (cs == ACAMERA_OK) {
        g_cam.hot_standby[id] = false;
        LOGI("start: camera %d resumed from hot standby %dx%d (instant wake)", id, w, h);
        return true;
    }
    LOGE("start: camera %d hot standby resume failed: %d, falling back to full open", id, cs);
    return false;
}

static void cam_open_pipeline_locked(int id, int w, int h)
{
    cam_stop_locked(id);   /* tear down any prior pipeline first */

    media_status_t ms = AImageReader_newWithUsage(
            w, h, AIMAGE_FORMAT_YUV_420_888,
            AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 2, &g_cam.reader[id]);
    if (ms != AMEDIA_OK || !g_cam.reader[id]) {
        LOGE("start: AImageReader_new(%d) failed: %d", id, ms);
        cam_stop_locked(id);
        return;
    }
    g_cam.img_listener[id].context = (void *)(intptr_t)id;
    g_cam.img_listener[id].onImageAvailable = on_frame_available;
    AImageReader_setImageListener(g_cam.reader[id], &g_cam.img_listener[id]);
    if (AImageReader_getWindow(g_cam.reader[id], &g_cam.window[id]) != AMEDIA_OK
            || !g_cam.window[id]) {
        LOGE("start: AImageReader_getWindow(%d) failed", id);
        cam_stop_locked(id);
        return;
    }

    g_cam.dev_cb[id].context = (void *)(intptr_t)id;
    g_cam.dev_cb[id].onDisconnected = on_device_disconnected;
    g_cam.dev_cb[id].onError = on_device_error;
    camera_status_t cs = ACameraManager_openCamera(g_cam.cam_mgr, g_cam.cam_ids[id],
                                                   &g_cam.dev_cb[id], &g_cam.device[id]);
    if (cs != ACAMERA_OK || !g_cam.device[id]) {
        LOGE("start: openCamera(%d id=%s) failed: %d", id, g_cam.cam_ids[id], cs);
        cam_stop_locked(id);
        return;
    }

    if (ACaptureSessionOutputContainer_create(&g_cam.out_container[id]) != ACAMERA_OK ||
        ACaptureSessionOutput_create(g_cam.window[id], &g_cam.session_output[id]) != ACAMERA_OK ||
        ACaptureSessionOutputContainer_add(g_cam.out_container[id],
                                           g_cam.session_output[id]) != ACAMERA_OK) {
        LOGE("start: session output setup(%d) failed", id);
        cam_stop_locked(id);
        return;
    }
    g_cam.ses_cb[id].context = (void *)(intptr_t)id;
    g_cam.ses_cb[id].onClosed = on_session_closed;
    g_cam.ses_cb[id].onReady = on_session_ready;
    g_cam.ses_cb[id].onActive = on_session_active;
    cs = ACameraDevice_createCaptureSession(g_cam.device[id], g_cam.out_container[id],
                                            &g_cam.ses_cb[id], &g_cam.session[id]);
    if (cs != ACAMERA_OK || !g_cam.session[id]) {
        LOGE("start: createCaptureSession(%d) failed: %d", id, cs);
        cam_stop_locked(id);
        return;
    }

    if (ACameraDevice_createCaptureRequest(g_cam.device[id], TEMPLATE_RECORD,
                                           &g_cam.request[id]) != ACAMERA_OK ||
        ACameraOutputTarget_create(g_cam.window[id], &g_cam.out_target[id]) != ACAMERA_OK ||
        ACaptureRequest_addTarget(g_cam.request[id], g_cam.out_target[id]) != ACAMERA_OK) {
        LOGE("start: capture request setup(%d) failed", id);
        cam_stop_locked(id);
        return;
    }
    uint8_t aeMode = ACAMERA_CONTROL_AE_MODE_ON;
    uint8_t awbMode = ACAMERA_CONTROL_AWB_MODE_AUTO;
    uint8_t afMode = ACAMERA_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
    ACaptureRequest_setEntry_u8(g_cam.request[id], ACAMERA_CONTROL_AE_MODE, 1, &aeMode);
    ACaptureRequest_setEntry_u8(g_cam.request[id], ACAMERA_CONTROL_AWB_MODE, 1, &awbMode);
    ACaptureRequest_setEntry_u8(g_cam.request[id], ACAMERA_CONTROL_AF_MODE, 1, &afMode);

    cs = ACameraCaptureSession_setRepeatingRequest(g_cam.session[id], NULL, 1,
                                                   &g_cam.request[id], NULL);
    if (cs != ACAMERA_OK) {
        LOGE("start: setRepeatingRequest(%d) failed: %d", id, cs);
        cam_stop_locked(id);
        return;
    }
    g_cam.cur_w[id] = w;
    g_cam.cur_h[id] = h;
    g_cam.hot_standby[id] = false;
    LOGI("start: camera %d started %dx%d", id, w, h);
}

static void cam_start_locked(int id, int width, int height)
{
    /* If another camera is open/in-standby, close it to free Qualcomm ISP concurrent stream limits */
    for (int other = 0; other < g_cam.num_cameras; other++) {
        if (other != id && g_cam.device[other]) {
            LOGI("start: closing other camera %d before opening %d", other, id);
            cam_stop_locked(other);
        }
    }

    int w = (width  > 0) ? width  : g_cam.max_w[id];
    int h = (height > 0) ? height : g_cam.max_h[id];
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;

    if (cam_try_resume_standby_locked(id, w, h)) {
        return;
    }
    cam_open_pipeline_locked(id, w, h);
}

static void cam_pause_locked(int id)
{
    if (g_cam.session[id] && !g_cam.hot_standby[id]) {
        ACameraCaptureSession_stopRepeating(g_cam.session[id]);
        ACameraCaptureSession_abortCaptures(g_cam.session[id]);
        g_cam.hot_standby[id] = true;
        LOGI("pause: camera %d entered hot standby (stopRepeating, LED off, 0 power)", id);
    }
}

static void cam_stop_locked(int id)
{
    if (g_cam.session[id]) {
        ACameraCaptureSession_stopRepeating(g_cam.session[id]);
        ACameraCaptureSession_abortCaptures(g_cam.session[id]);
        ACameraCaptureSession_close(g_cam.session[id]);
        g_cam.session[id] = NULL;
    }
    if (g_cam.request[id]) { ACaptureRequest_free(g_cam.request[id]); g_cam.request[id] = NULL; }
    if (g_cam.out_target[id]) { ACameraOutputTarget_free(g_cam.out_target[id]); g_cam.out_target[id] = NULL; }
    if (g_cam.session_output[id]) { ACaptureSessionOutput_free(g_cam.session_output[id]); g_cam.session_output[id] = NULL; }
    if (g_cam.out_container[id]) { ACaptureSessionOutputContainer_free(g_cam.out_container[id]); g_cam.out_container[id] = NULL; }
    if (g_cam.reader[id]) {
        /* Disarm listener first to prevent on_frame_available callback during teardown */
        AImageReader_setImageListener(g_cam.reader[id], NULL);
        AImageReader_delete(g_cam.reader[id]);   /* invalidates its window */
        g_cam.reader[id] = NULL;
        g_cam.window[id] = NULL;
    }
    if (g_cam.device[id]) { ACameraDevice_close(g_cam.device[id]); g_cam.device[id] = NULL; }
    g_cam.hot_standby[id] = false;
    g_cam.cur_w[id] = 0;
    g_cam.cur_h[id] = 0;
}

static void cam_start_recording(int id, int w, int h)
{
    if (id < 0 || id >= g_cam.num_cameras) return;
    pthread_mutex_lock(&g_cam.cap_lock);
    cam_start_locked(id, w, h);
    pthread_mutex_unlock(&g_cam.cap_lock);
}

static void cam_pause_recording(int id)
{
    if (id < 0 || id >= g_cam.num_cameras) return;
    pthread_mutex_lock(&g_cam.cap_lock);
    cam_pause_locked(id);
    pthread_mutex_unlock(&g_cam.cap_lock);
}

static void cam_stop_recording(int id)
{
    if (id < 0 || id >= g_cam.num_cameras) return;
    pthread_mutex_lock(&g_cam.cap_lock);
    cam_stop_locked(id);
    pthread_mutex_unlock(&g_cam.cap_lock);
}

/* ---------------------------------------------------------------
 * Recording-list membership. START_RECORD adds a client to camera cam's
 * list (opening the physical camera if it was the first); STOP / free /
 * release removes it (closing the camera when the list empties).
 * --------------------------------------------------------------- */

static void client_start_record(struct camera_client *c, int cam, int w, int h)
{
    if (cam < 0 || cam >= g_cam.num_cameras)
        return;
    bool first = false;
    pthread_mutex_lock(&g_cam.clients_lock);
    if (!c->recording[cam]) {
        c->recording[cam] = true;
        first = (++g_cam.rec_count[cam] == 1);
    }
    pthread_mutex_unlock(&g_cam.clients_lock);
    if (first) {
        /* First recorder: reset the shared slot state before the reader thread starts. */
        pthread_mutex_lock(&g_cam.slot_lock[cam]);
        g_cam.cur_slot[cam] = 0;
        g_cam.last_sent[cam] = 0;
        for (int s = 0; s < CAMERA_SLOTS; s++) g_cam.slot_pending[cam][s] = 0;
        pthread_mutex_unlock(&g_cam.slot_lock[cam]);
        cam_start_recording(cam, w, h);   /* on-demand: first recorder opens camera */
    }
}

static void client_stop_record(struct camera_client *c, int cam)
{
    if (cam < 0 || cam >= g_cam.num_cameras)
        return;
    bool last = false;
    pthread_mutex_lock(&g_cam.clients_lock);
    if (c->recording[cam]) {
        c->recording[cam] = false;
        last = (--g_cam.rec_count[cam] == 0);
    }
    pthread_mutex_unlock(&g_cam.clients_lock);
    if (last)
        cam_pause_recording(cam);   /* list empty: put camera in hot standby */
}

static void client_stop_all(struct camera_client *c)
{
    for (int cam = 0; cam < g_cam.num_cameras; cam++)
        client_stop_record(c, cam);
}

/* ---------------------------------------------------------------
 * Control + stream message handling (per client).
 * --------------------------------------------------------------- */

static void ctrl_handle_msg(struct camera_client *c,
                            const struct camera_ctrl_msg *hdr, const uint8_t *payload)
{
    switch (hdr->type) {
    case CAMERA_CTRL_GET_INFO: {
        _Alignas(uint16_t) uint8_t reply[sizeof(struct camera_ctrl_msg) + 1 + MAX_CAMERAS * 4];
        struct camera_ctrl_msg *rh = (struct camera_ctrl_msg *)reply;
        rh->type = CAMERA_CTRL_INFO_REPLY;
        rh->reserved = 0;
        uint8_t *pl = reply + sizeof(struct camera_ctrl_msg);
        int n = g_cam.num_cameras;
        pl[0] = (uint8_t)n;
        size_t off = 1;
        for (int i = 0; i < n; i++) {
            uint16_t w16 = (uint16_t)g_cam.max_w[i];
            uint16_t h16 = (uint16_t)g_cam.max_h[i];
            memcpy(pl + off, &w16, sizeof(w16)); off += sizeof(w16);
            memcpy(pl + off, &h16, sizeof(h16)); off += sizeof(h16);
        }
        rh->len = (uint16_t)off;
        if (send(c->ctrl_local, reply, sizeof(struct camera_ctrl_msg) + off, MSG_NOSIGNAL) < 0)
            LOGE("ctrl: INFO_REPLY send failed: %s", strerror(errno));
        break;
    }
    case CAMERA_CTRL_START_RECORD: {
        if (hdr->len < 5) { LOGE("ctrl: START_RECORD short payload (%u)", hdr->len); break; }
        uint8_t id = payload[0];
        uint16_t w, h;
        memcpy(&w, payload + 1, sizeof(w));
        memcpy(&h, payload + 3, sizeof(h));
        if (id >= g_cam.num_cameras) { LOGE("ctrl: START_RECORD bad id %u", id); break; }
        LOGI("ctrl: START_RECORD cam=%u %ux%u", id, w, h);
        client_start_record(c, id, w, h);
        break;
    }
    case CAMERA_CTRL_STOP_RECORD: {
        if (hdr->len < 1) { LOGE("ctrl: STOP_RECORD short payload"); break; }
        uint8_t id = payload[0];
        if (id >= g_cam.num_cameras) break;
        LOGI("ctrl: STOP_RECORD cam=%u", id);
        client_stop_record(c, id);
        break;
    }
    default:
        LOGE("ctrl: unknown msg type 0x%02x", hdr->type);
        break;
    }
}

static void stream_handle_msg(struct camera_client *c, int cam, const struct cam_stream_msg *m)
{
    switch (m->type) {
    case CAM_STREAM_GET_SHM:
        /* Every recorder of this camera is handed the SAME shared region. */
        send_stream(c->stream_local[cam], CAM_STREAM_SHM_OFFER, 0, 0,
                    (uint32_t)g_cam.slot_bytes[cam], 0, g_cam.shm_fd[cam]);
        LOGI("stream cam=%d: offered shared shm (%zu B/slot)", cam, g_cam.slot_bytes[cam]);
        break;
    case CAM_STREAM_DONE:
        /* One producer finished reading the slot; wake the reader once all have. */
        if (m->slot < CAMERA_SLOTS) {
            pthread_mutex_lock(&g_cam.slot_lock[cam]);
            if (g_cam.slot_pending[cam][m->slot] > 0 &&
                --g_cam.slot_pending[cam][m->slot] == 0)
                pthread_cond_signal(&g_cam.slot_cond[cam]);
            pthread_mutex_unlock(&g_cam.slot_lock[cam]);
        }
        break;
    default:
        LOGE("stream cam=%d: unknown msg type %u", cam, m->type);
        break;
    }
}

/*
 * I/O thread: polls the ctrl + per-camera stream sockets of ALL clients. Each loop
 * snapshots the client set (busy-refcounted so entries survive the poll and handling)
 * and dispatches. Reading DONE here -- a different thread from the reader -- decrements
 * the shared slot's pending count so the reader can overwrite it once all readers finish.
 */
static struct camera_client *camera_client_create_ex(void *owner, bool standalone);

static void cam_accept_standalone_clients(int lfd)
{
    if (lfd < 0)
        return;
    for (;;) {
        int peer = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (peer < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        struct camera_client *c = camera_client_create_ex(NULL, true);
        if (!c) {
            close(peer);
            continue;
        }
        uint32_t ncam_u32 = (uint32_t)g_cam.num_cameras;
        int n_send_fds = 1 + g_cam.num_cameras;
        struct iovec iov = { .iov_base = &ncam_u32, .iov_len = sizeof(ncam_u32) };
        union {
            char buf[CMSG_SPACE(sizeof(int) * (1 + MAX_CAMERAS))];
            struct cmsghdr align;
        } cmsg;
        memset(&cmsg, 0, sizeof(cmsg));
        struct msghdr msg = {
            .msg_iov = &iov,
            .msg_iovlen = 1,
            .msg_control = cmsg.buf,
            .msg_controllen = CMSG_SPACE((size_t)n_send_fds * sizeof(int)),
        };
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN((size_t)n_send_fds * sizeof(int));
        memcpy(CMSG_DATA(cm), c->alloc_fds, (size_t)n_send_fds * sizeof(int));

        ssize_t sent = sendmsg(peer, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        close(peer);

        /* Close remote ends locally so container disconnect triggers immediate EOF/POLLHUP. */
        if (c->ctrl_remote >= 0) {
            close(c->ctrl_remote);
            c->ctrl_remote = -1;
        }
        for (int i = 0; i < g_cam.num_cameras; i++) {
            if (c->stream_remote[i] >= 0) {
                close(c->stream_remote[i]);
                c->stream_remote[i] = -1;
            }
        }

        if (sent != (ssize_t)sizeof(ncam_u32)) {
            LOGE("standalone camera handshake sendmsg failed: %s", strerror(errno));
            camera_release_client(c->owner);
        } else {
            LOGI("standalone camera client accepted (%u cameras)", ncam_u32);
        }
    }
}

static void cam_epoll_sync_fd(int fd, bool add, void *ptr)
{
    if (g_cam.epoll_fd < 0 || fd < 0)
        return;
    if (add) {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = ptr;
        if (epoll_ctl(g_cam.epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0 && errno == EEXIST) {
            (void)epoll_ctl(g_cam.epoll_fd, EPOLL_CTL_MOD, fd, &ev);
        }
    } else {
        (void)epoll_ctl(g_cam.epoll_fd, EPOLL_CTL_DEL, fd, NULL);
    }
}

static void cam_wake_epoll(void)
{
    if (g_cam.wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_cam.wake_efd, &one, sizeof(one));
        (void)r;
    }
}

static bool handle_cam_ctrl_event(int fd, uint32_t mask, struct camera_client *c)
{
    if (!c || !g_cam.running)
        return false;

    if (mask & (WC_EVENT_HANGUP | WC_EVENT_ERROR)) {
        if (c->standalone) {
            LOGI("standalone camera client %p disconnected", c->owner);
            return true;
        }
        return false;
    }

    if (!(mask & WC_EVENT_READABLE))
        return false;

    for (;;) {
        size_t need = sizeof(struct camera_ctrl_msg);
        if (c->ctrl_rx_got >= sizeof(struct camera_ctrl_msg)) {
            struct camera_ctrl_msg hdr;
            memcpy(&hdr, c->ctrl_rx, sizeof(hdr));
            if (hdr.len > 256) {
                LOGE("ctrl: oversized payload %u", hdr.len);
                c->ctrl_rx_got = 0;
                return c->standalone;
            }
            need = sizeof(struct camera_ctrl_msg) + (size_t)hdr.len;
        }
        if (c->ctrl_rx_got < need) {
            ssize_t rn = recv(fd, c->ctrl_rx + c->ctrl_rx_got,
                              need - c->ctrl_rx_got, MSG_DONTWAIT);
            if (rn > 0) {
                c->ctrl_rx_got += (size_t)rn;
                continue;
            }
            if (rn == 0) {
                if (c->standalone) {
                    LOGI("standalone camera client %p EOF", c->owner);
                    return true;
                }
                return false;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return false;
            if (c->standalone) {
                LOGI("standalone camera client %p recv err: %s",
                     c->owner, strerror(errno));
                return true;
            }
            return false;
        }

        struct camera_ctrl_msg hdr;
        memcpy(&hdr, c->ctrl_rx, sizeof(hdr));
        ctrl_handle_msg(c, &hdr, c->ctrl_rx + sizeof(struct camera_ctrl_msg));
        c->ctrl_rx_got = 0;
    }
}

static void on_cam_ctrl_event(int fd, uint32_t mask, void *userdata)
{
    struct camera_client *c = userdata;
    if (handle_cam_ctrl_event(fd, mask, c) && c) {
        camera_release_client(c->owner);
    }
}

static void on_cam_stream_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct cam_stream_watch_ctx *ctx = userdata;
    if (!ctx || !ctx->client || !g_cam.running)
        return;
    struct cam_stream_msg m;
    if (recv(fd, &m, sizeof(m), MSG_DONTWAIT) == (ssize_t)sizeof(m))
        stream_handle_msg(ctx->client, ctx->cam, &m);
}

static void on_cam_listen_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    (void)userdata;
    if (!g_cam.running)
        return;
    cam_accept_standalone_clients(fd);
}

static uint32_t epoll_to_wc_mask(uint32_t ev)
{
    uint32_t m = 0U;
    if (ev & EPOLLIN) m |= WC_EVENT_READABLE;
    if (ev & EPOLLOUT) m |= WC_EVENT_WRITABLE;
    if (ev & EPOLLHUP) m |= WC_EVENT_HANGUP;
    if (ev & EPOLLERR) m |= WC_EVENT_ERROR;
    return m;
}

static void *cam_epoll_thread_main(void *arg)
{
    (void)arg;
    struct epoll_event events[16];
    while (!atomic_load_explicit(&g_cam.epoll_stop, memory_order_acquire)) {
        int nfds = epoll_wait(g_cam.epoll_fd, events, 16, -1);
        if (nfds < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        for (int i = 0; i < nfds; i++) {
            void *ptr = events[i].data.ptr;
            uint32_t mask = epoll_to_wc_mask(events[i].events);
            if (ptr == &g_cam.wake_efd) {
                uint64_t val = 0;
                while (read(g_cam.wake_efd, &val, sizeof(val)) > 0) {}
                continue;
            }
            if (ptr == &g_cam.listen_fd) {
                if (g_cam.listen_fd >= 0 && g_cam.running)
                    cam_accept_standalone_clients(g_cam.listen_fd);
                continue;
            }
            /* Client ctrl or stream event */
            void *release_owner = NULL;
            int n = 0;
            struct camera_client **snap = snapshot_clients(&n);
            bool handled = false;
            for (int k = 0; k < n && !handled; k++) {
                struct camera_client *c = snap[k];
                if (ptr == c) {
                    if (handle_cam_ctrl_event(c->ctrl_local, mask, c)) {
                        release_owner = c->owner;
                    }
                    handled = true;
                    break;
                }
                for (int cam = 0; cam < g_cam.num_cameras; cam++) {
                    if (ptr == &c->stream_ctx[cam]) {
                        on_cam_stream_event(c->stream_local[cam], mask, &c->stream_ctx[cam]);
                        handled = true;
                        break;
                    }
                }
            }
            release_snapshot(snap, n);
            if (release_owner) {
                camera_release_client(release_owner);
            }
        }
    }
    return NULL;
}

static void cam_stop_epoll_thread(void)
{
    if (!g_cam.epoll_running)
        return;
    atomic_store_explicit(&g_cam.epoll_stop, true, memory_order_release);
    cam_wake_epoll();
    pthread_join(g_cam.epoll_thread, NULL);
    g_cam.epoll_running = false;
    if (g_cam.epoll_fd >= 0) {
        close(g_cam.epoll_fd);
        g_cam.epoll_fd = -1;
    }
    if (g_cam.wake_efd >= 0) {
        close(g_cam.wake_efd);
        g_cam.wake_efd = -1;
    }
}

static void cam_start_epoll_thread_if_needed(void)
{
    pthread_mutex_lock(&s_cam_sock_lock);
    if (!g_cam.ready || g_cam.core != NULL || g_cam.listen_fd < 0 || g_cam.epoll_running) {
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int wfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ep < 0 || wfd < 0) {
        if (ep >= 0) close(ep);
        if (wfd >= 0) close(wfd);
        pthread_mutex_unlock(&s_cam_sock_lock);
        return;
    }
    g_cam.epoll_fd = ep;
    g_cam.wake_efd = wfd;
    atomic_store_explicit(&g_cam.epoll_stop, false, memory_order_release);
    cam_epoll_sync_fd(g_cam.wake_efd, true, &g_cam.wake_efd);
    cam_epoll_sync_fd(g_cam.listen_fd, true, &g_cam.listen_fd);
    pthread_mutex_unlock(&s_cam_sock_lock);

    int count = 0;
    struct camera_client **snap = snapshot_clients(&count);
    for (int i = 0; i < count; i++) {
        struct camera_client *c = snap[i];
        if (c->ctrl_local >= 0)
            cam_epoll_sync_fd(c->ctrl_local, true, c);
        for (int cam = 0; cam < g_cam.num_cameras; cam++) {
            if (c->stream_local[cam] >= 0) {
                c->stream_ctx[cam].client = c;
                c->stream_ctx[cam].cam = cam;
                cam_epoll_sync_fd(c->stream_local[cam], true, &c->stream_ctx[cam]);
            }
        }
    }
    release_snapshot(snap, count);

    if (pthread_create(&g_cam.epoll_thread, NULL, cam_epoll_thread_main, NULL) == 0) {
        g_cam.epoll_running = true;
        LOGI("camera standalone zero-polling epoll thread started");
    } else {
        close(g_cam.epoll_fd);
        g_cam.epoll_fd = -1;
        close(g_cam.wake_efd);
        g_cam.wake_efd = -1;
    }
}

static void cam_attach_client_watches(struct camera_client *c, wc_core_t *core)
{
    if (!c)
        return;
    if (!core) {
        if (g_cam.epoll_fd >= 0) {
            if (c->ctrl_local >= 0)
                cam_epoll_sync_fd(c->ctrl_local, true, c);
            for (int i = 0; i < g_cam.num_cameras; i++) {
                if (c->stream_local[i] >= 0) {
                    c->stream_ctx[i].client = c;
                    c->stream_ctx[i].cam = i;
                    cam_epoll_sync_fd(c->stream_local[i], true, &c->stream_ctx[i]);
                }
            }
        }
        return;
    }
    if (c->ctrl_local >= 0 && !c->ctrl_watch) {
        c->ctrl_watch = wc_watch_fd(
            core, c->ctrl_local, WC_EVENT_READABLE, on_cam_ctrl_event, c);
    }
    for (int i = 0; i < g_cam.num_cameras; i++) {
        if (c->stream_local[i] >= 0 && !c->stream_watch[i]) {
            c->stream_ctx[i].client = c;
            c->stream_ctx[i].cam = i;
            c->stream_watch[i] = wc_watch_fd(
                core, c->stream_local[i], WC_EVENT_READABLE,
                on_cam_stream_event, &c->stream_ctx[i]);
        }
    }
}

static void cam_detach_client_watches(struct camera_client *c, wc_core_t *core)
{
    if (!c)
        return;
    if (g_cam.epoll_fd >= 0) {
        if (c->ctrl_local >= 0)
            cam_epoll_sync_fd(c->ctrl_local, false, NULL);
        for (int i = 0; i < MAX_CAMERAS; i++) {
            if (c->stream_local[i] >= 0)
                cam_epoll_sync_fd(c->stream_local[i], false, NULL);
        }
    }
    if (!core)
        return;
    if (c->ctrl_watch) {
        wc_unwatch_fd(core, c->ctrl_watch);
        c->ctrl_watch = NULL;
    }
    for (int i = 0; i < MAX_CAMERAS; i++) {
        if (c->stream_watch[i]) {
            wc_unwatch_fd(core, c->stream_watch[i]);
            c->stream_watch[i] = NULL;
        }
    }
}

/* ---------------------------------------------------------------
 * Shared per-camera frame buffer (created once at init, sized for max res).
 * --------------------------------------------------------------- */

static int cam_shm_create(int cam)
{
    int w = g_cam.max_w[cam];
    int h = g_cam.max_h[cam];
    size_t slot_bytes = (w > 0 && h > 0) ? (size_t)w * h * 3 / 2 : CAM_FALLBACK_BYTES;
    g_cam.slot_bytes[cam] = slot_bytes;

    int fd = ASharedMemory_create("wayshim-camera", CAMERA_SLOTS * slot_bytes);
    if (fd < 0) { LOGE("cam %d shm_create failed", cam); return -1; }
    g_cam.shm_fd[cam] = fd;

    void *p = mmap(NULL, CAMERA_SLOTS * slot_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) { LOGE("cam %d mmap shm failed: %s", cam, strerror(errno)); return -1; }
    g_cam.shm_ptr[cam] = p;
    return 0;
}

static void cam_shm_destroy(int cam)
{
    if (g_cam.shm_ptr[cam]) {
        munmap(g_cam.shm_ptr[cam], CAMERA_SLOTS * g_cam.slot_bytes[cam]);
        g_cam.shm_ptr[cam] = NULL;
    }
    if (g_cam.shm_fd[cam] >= 0) { close(g_cam.shm_fd[cam]); g_cam.shm_fd[cam] = -1; }
}

/* ---------------------------------------------------------------
 * Client channel create / destroy (bound to window lifetime).
 * --------------------------------------------------------------- */

/* Free everything in a client. Caller guarantees it is unlinked and busy==0. */
static void client_destroy_now(struct camera_client *c)
{
    cam_detach_client_watches(c, g_cam.core);
    if (c->ctrl_local  >= 0) close(c->ctrl_local);
    if (c->ctrl_remote >= 0) close(c->ctrl_remote);
    for (int i = 0; i < g_cam.num_cameras; i++) {
        if (c->stream_local[i]  >= 0) close(c->stream_local[i]);
        if (c->stream_remote[i] >= 0) close(c->stream_remote[i]);
    }
    free(c);
}

static struct camera_client *camera_client_create_ex(void *owner, bool standalone)
{
    struct camera_client *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->owner = standalone ? (void *)c : owner;
    c->standalone = standalone;
    c->ctrl_local = c->ctrl_remote = -1;
    for (int i = 0; i < MAX_CAMERAS; i++)
        c->stream_local[i] = c->stream_remote[i] = -1;

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
        LOGE("client: ctrl socketpair failed: %s", strerror(errno));
        free(c);
        return NULL;
    }
    c->ctrl_local = sv[0];
    c->ctrl_remote = sv[1];
    c->alloc_fds[0] = c->ctrl_remote;

    for (int i = 0; i < g_cam.num_cameras; i++) {
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) < 0) {
            LOGE("client: stream socketpair[%d] failed: %s", i, strerror(errno));
            client_destroy_now(c);
            return NULL;
        }
        c->stream_local[i]  = sv[0];
        c->stream_remote[i] = sv[1];
        c->alloc_fds[1 + i] = c->stream_remote[i];
    }

    pthread_mutex_lock(&g_cam.clients_lock);
    registry_add_locked(c);
    pthread_mutex_unlock(&g_cam.clients_lock);
    cam_attach_client_watches(c, g_cam.core);
    LOGI("camera client %p created (%d cameras, standalone=%d)",
         c->owner, g_cam.num_cameras, standalone ? 1 : 0);
    return c;
}

void camera_release_client(void *owner)
{
    pthread_mutex_lock(&g_cam.clients_lock);
    struct camera_client *c = registry_find_locked(owner);
    if (c) registry_remove_locked(c);   /* no new snapshot will include it */
    pthread_mutex_unlock(&g_cam.clients_lock);
    if (!c)
        return;
    client_stop_all(c);   /* leave every recording list (may stop physical capture) */

    pthread_mutex_lock(&g_cam.clients_lock);
    while (c->busy > 0)
        pthread_cond_wait(&g_cam.clients_cond, &g_cam.clients_lock);
    pthread_mutex_unlock(&g_cam.clients_lock);

    client_destroy_now(c);
    LOGI("camera client %p released", owner);
}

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
    struct camera_client **snap = snapshot_clients(&count);
    if (snap) {
        for (int i = 0; i < count; i++)
            cam_attach_client_watches(snap[i], core);
        release_snapshot(snap, count);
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
    struct camera_client **snap = snapshot_clients(&count);
    if (snap) {
        for (int i = 0; i < count; i++)
            cam_detach_client_watches(snap[i], core);
        release_snapshot(snap, count);
    }
    pthread_mutex_lock(&s_cam_sock_lock);
    if (g_cam.core == core)
        g_cam.core = NULL;
    pthread_mutex_unlock(&s_cam_sock_lock);
}

/* Discover cameras via the NDK manager and cache each one's max YUV_420_888 output
 * size. Returns the camera count (capped at MAX_CAMERAS). */
static int discover_cameras(void)
{
    g_cam.cam_mgr = ACameraManager_create();
    if (!g_cam.cam_mgr) { LOGE("init: ACameraManager_create failed"); return 0; }

    ACameraIdList *idList = NULL;
    if (ACameraManager_getCameraIdList(g_cam.cam_mgr, &idList) != ACAMERA_OK || !idList) {
        LOGE("init: getCameraIdList failed");
        return 0;
    }

    int n = idList->numCameras;
    if (n < 0) n = 0;
    if (n > MAX_CAMERAS) n = MAX_CAMERAS;

    for (int i = 0; i < n; i++) {
        g_cam.cam_ids[i] = strdup(idList->cameraIds[i]);

        ACameraMetadata *meta = NULL;
        if (ACameraManager_getCameraCharacteristics(g_cam.cam_mgr,
                idList->cameraIds[i], &meta) != ACAMERA_OK || !meta)
            continue;

        ACameraMetadata_const_entry entry;
        if (ACameraMetadata_getConstEntry(meta,
                ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &entry) == ACAMERA_OK) {
            long bestArea = 0;
            for (uint32_t k = 0; k + 3 < entry.count; k += 4) {
                int32_t fmt = entry.data.i32[k];
                int32_t w   = entry.data.i32[k + 1];
                int32_t h   = entry.data.i32[k + 2];
                int32_t io  = entry.data.i32[k + 3];
                if (fmt != AIMAGE_FORMAT_YUV_420_888 ||
                    io  != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT)
                    continue;
                long area = (long)w * h;
                if (area > bestArea) { bestArea = area; g_cam.max_w[i] = w; g_cam.max_h[i] = h; }
            }
        }
        ACameraMetadata_free(meta);
    }

    {
        char sb[256];
        int off = snprintf(sb, sizeof(sb), "init: cameras=%d", n);
        for (int i = 0; i < n && off < (int)sizeof(sb); i++)
            off += snprintf(sb + off, sizeof(sb) - off, " [%d id=%s max=%dx%d]",
                            i, g_cam.cam_ids[i] ? g_cam.cam_ids[i] : "?",
                            g_cam.max_w[i], g_cam.max_h[i]);
        LOGI("%s", sb);
    }

    ACameraManager_deleteCameraIdList(idList);
    return n;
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
        if (all[i]) client_destroy_now(all[i]);   /* io/reader threads are stopped */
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
