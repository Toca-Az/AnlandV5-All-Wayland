#ifndef CAMERA_SERVICE_INTERNAL_H
#define CAMERA_SERVICE_INTERNAL_H

#include "camera_service.h"

#include <android/log.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCaptureRequest.h>
#include <media/NdkImageReader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TAG "WayshimCam"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* Fallback slot size when a camera's max resolution is unknown (1080p I420). */
#define CAM_FALLBACK_BYTES (1920 * 1080 * 3 / 2)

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

struct camera_hw {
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
};

extern struct camera_hw g_cam;
extern pthread_mutex_t s_cam_sock_lock;
extern char s_cam_socket_path[256];

/* camera_capture.c */
void cam_start_recording(int id, int w, int h);
void cam_pause_recording(int id);
void cam_stop_recording(int id);
int  cam_shm_create(int cam);
void cam_shm_destroy(int cam);
int  discover_cameras(void);

/* camera_transport.c */
struct camera_client **cam_snapshot_clients(int *out_n);
void cam_release_snapshot(struct camera_client **arr, int n);
void cam_frame_ready(struct camera_client *c, int cam, int slot, int w, int h, int fmt);
void on_cam_listen_event(int fd, uint32_t mask, void *userdata);
void cam_stop_epoll_thread(void);
void cam_start_epoll_thread_if_needed(void);
void cam_attach_client_watches(struct camera_client *c, wc_core_t *core);
void cam_detach_client_watches(struct camera_client *c, wc_core_t *core);
void cam_client_destroy_now(struct camera_client *c);

#endif /* CAMERA_SERVICE_INTERNAL_H */
