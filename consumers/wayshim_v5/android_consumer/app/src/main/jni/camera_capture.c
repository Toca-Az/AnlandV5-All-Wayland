#define _GNU_SOURCE
#include "camera_service_internal.h"

#include <android/hardware_buffer.h>
#include <android/sharedmem.h>
#include <camera/NdkCameraMetadata.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "tracy_zones.h"

#ifdef TRACY_ENABLE
/* Per-camera frame-mark names for Tracy (one frame sequence per reader thread). */
static const char *const cam_framemark[MAX_CAMERAS] = {
    "cam0", "cam1", "cam2", "cam3", "cam4", "cam5", "cam6", "cam7",
};
#endif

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
        struct camera_client **snap = cam_snapshot_clients(&n);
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
        cam_release_snapshot(snap, n);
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

void cam_start_recording(int id, int w, int h)
{
    if (id < 0 || id >= g_cam.num_cameras) return;
    pthread_mutex_lock(&g_cam.cap_lock);
    cam_start_locked(id, w, h);
    pthread_mutex_unlock(&g_cam.cap_lock);
}

void cam_pause_recording(int id)
{
    if (id < 0 || id >= g_cam.num_cameras) return;
    pthread_mutex_lock(&g_cam.cap_lock);
    cam_pause_locked(id);
    pthread_mutex_unlock(&g_cam.cap_lock);
}

void cam_stop_recording(int id)
{
    if (id < 0 || id >= g_cam.num_cameras) return;
    pthread_mutex_lock(&g_cam.cap_lock);
    cam_stop_locked(id);
    pthread_mutex_unlock(&g_cam.cap_lock);
}

/* ---------------------------------------------------------------
 * Shared per-camera frame buffer (created once at init, sized for max res).
 * --------------------------------------------------------------- */

int cam_shm_create(int cam)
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

void cam_shm_destroy(int cam)
{
    if (g_cam.shm_ptr[cam]) {
        munmap(g_cam.shm_ptr[cam], CAMERA_SLOTS * g_cam.slot_bytes[cam]);
        g_cam.shm_ptr[cam] = NULL;
    }
    if (g_cam.shm_fd[cam] >= 0) { close(g_cam.shm_fd[cam]); g_cam.shm_fd[cam] = -1; }
}

/* Discover cameras via the NDK manager and cache each one's max YUV_420_888 output
 * size. Returns the camera count (capped at MAX_CAMERAS). */
int discover_cameras(void)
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
