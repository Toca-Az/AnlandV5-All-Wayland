#define _GNU_SOURCE
#include "native_audio.h"
#include "socket_utils.h"
#include "tracy_zones.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define TAG "WayshimAudio"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* Channel-count preferences; the device may override (we read back the actuals).
 * Sample rate is never pinned -- AAudio picks the device-optimal rate and we honour
 * it, telling the producer so PipeWire matches. See protocol.h. */
#define WANT_PLAY_CHANNELS 2
#define WANT_CAP_CHANNELS  1
#define MAX_DGRAM          (64 * 1024)
#define MIC_MAX_FRAMES     1024   /* upper bound on frames per mic read */
#define PLAY_RING_MS       240
#define PLAY_RING_MIN      (48 * 1024)
#define PLAY_RING_MAX      (256 * 1024)
#define PLAY_PREFILL_MS    36
#define PLAY_IDLE_GRACE_MS 80
#define PLAY_KEEPALIVE_AMPLITUDE 1
#define PLAY_WAKE_FADE_MS  12
/* Keep the output stream running while the desktop is producing audio (short
 * UI sounds restart it instantly), but stop it once silence has lasted this
 * long so the audio path can idle instead of holding the codec/HAL on forever
 * (idle power). A fresh PCM datagram restarts it via ensure_play_stream_started(). */
#define PLAY_IDLE_STOP_MS  1500

struct audio_bridge {
    atomic_bool running;
    atomic_bool mic_enabled;
    atomic_bool mic_active;
    bool mic_started;

    wc_core_t *core;
    wc_fd_watch_t *wake_watch;
    wc_fd_watch_t *idle_watch;
    wc_fd_watch_t *listen_watch;
    _Atomic(wc_fd_watch_t *) client_watch;

    AAudioStream *play;   /* output: desktop -> speaker */
    AAudioStream *rec;    /* input:  mic -> producer    */

    /* Actual device-chosen formats, read back after the streams open. */
    int play_rate, play_channels;
    int cap_rate, cap_channels;

    /* Latency presets in ms (0 = engine default), set from the settings UI. */
    atomic_int play_latency_ms;
    atomic_int cap_latency_ms;
    atomic_bool resend_formats;   /* a preset/device change -> re-announce */

    /* User "audio keep-alive" toggle. On: keep the output stream running (fed
     * near-silent keepalive) for maximum burst reliability, at a little standby
     * power. Off (default): the play thread idle-stops the stream after silence
     * so the audio path can sleep. */
    atomic_bool keepalive_enabled;

    /*
     * Playback is pull-driven by an AAudio data callback. The socket thread only
     * appends incoming PCM to this wait-free SPSC ring; the callback feeds an
     * inaudible keepalive on underrun.
     * That keeps Android's audio mixer awake across short Linux sound effects
     * without reconnecting the display pipeline.
     */
    uint8_t *play_ring;
    size_t play_ring_size;
    atomic_size_t play_ring_head;
    atomic_size_t play_ring_tail;
    atomic_bool play_prefilling;
    atomic_bool play_error;
    bool play_idle;
    int play_underrun_frames;
    int play_keepalive_phase;
    int play_wake_fade_frames;

    char socket_path[256];
    int listen_fd;
    int client_fd;
    atomic_int active_fd;
    pthread_mutex_t wake_lock;
    int wake_efd;
    int idle_tfd;

    _Alignas(struct audio_msg) uint8_t rx[MAX_DGRAM];
};

static void audio_wake(struct audio_bridge *b)
{
    if (!b)
        return;
    pthread_mutex_lock(&b->wake_lock);
    if (b->wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(b->wake_efd, &one, sizeof(one));
        (void)r;
    }
    pthread_mutex_unlock(&b->wake_lock);
}

static void audio_arm_idle_timer(struct audio_bridge *b, int delay_ms)
{
    if (!b || b->idle_tfd < 0)
        return;
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    if (delay_ms > 0) {
        its.it_value.tv_sec = delay_ms / 1000;
        its.it_value.tv_nsec = (long)(delay_ms % 1000) * 1000000L;
    }
    (void)timerfd_settime(b->idle_tfd, 0, &its, NULL);
}

/* ---- playback ring helpers ---- */

static size_t align_down(size_t n, size_t align)
{
    return align > 0 ? n - (n % align) : n;
}

static size_t play_frame_bytes(struct audio_bridge *b)
{
    int channels = b && b->play_channels > 0 ? b->play_channels : WANT_PLAY_CHANNELS;
    return (size_t)channels * sizeof(int16_t);
}

static size_t playback_ring_bytes(int rate, int channels)
{
    if (rate <= 0)
        rate = 48000;
    if (channels <= 0)
        channels = WANT_PLAY_CHANNELS;

    size_t frame_bytes = (size_t)channels * sizeof(int16_t);
    size_t bytes = (size_t)rate * (size_t)channels * sizeof(int16_t) * PLAY_RING_MS / 1000;
    if (bytes < PLAY_RING_MIN)
        bytes = PLAY_RING_MIN;
    if (bytes > PLAY_RING_MAX)
        bytes = PLAY_RING_MAX;
    bytes = align_down(bytes, frame_bytes);
    if (bytes < frame_bytes)
        bytes = frame_bytes;
    return bytes;
}

static void play_ring_reset_stopped(struct audio_bridge *b)
{
    atomic_store_explicit(&b->play_ring_head, 0, memory_order_relaxed);
    atomic_store_explicit(&b->play_ring_tail, 0, memory_order_relaxed);
    atomic_store_explicit(&b->play_prefilling, true, memory_order_release);
}

static bool play_ring_resize_stopped(struct audio_bridge *b, size_t size, bool reset)
{
    if (b->play_ring && b->play_ring_size == size) {
        if (reset)
            play_ring_reset_stopped(b);
        return true;
    }

    uint8_t *ring = malloc(size);
    if (!ring)
        return false;

    free(b->play_ring);
    b->play_ring = ring;
    b->play_ring_size = size;
    play_ring_reset_stopped(b);
    return true;
}

static size_t play_ring_avail_consumer(const struct audio_bridge *b)
{
    if (!b->play_ring || b->play_ring_size == 0)
        return 0;
    size_t head = atomic_load_explicit(&b->play_ring_head, memory_order_acquire);
    size_t tail = atomic_load_explicit(&b->play_ring_tail, memory_order_relaxed);
    return (head >= tail) ? (head - tail) : (b->play_ring_size - tail + head);
}

static size_t play_ring_read_spsc(struct audio_bridge *b, uint8_t *dst, size_t n)
{
    if (!b->play_ring || b->play_ring_size == 0)
        return 0;

    size_t frame_bytes = play_frame_bytes(b);
    size_t head = atomic_load_explicit(&b->play_ring_head, memory_order_acquire);
    size_t tail = atomic_load_explicit(&b->play_ring_tail, memory_order_relaxed);
    size_t avail = (head >= tail) ? (head - tail) : (b->play_ring_size - tail + head);

    n = align_down(n, frame_bytes);
    size_t got = n < avail ? n : avail;
    got = align_down(got, frame_bytes);
    if (got == 0)
        return 0;

    size_t first = b->play_ring_size - tail;
    if (first > got)
        first = got;

    memcpy(dst, b->play_ring + tail, first);
    memcpy(dst + first, b->play_ring, got - first);
    size_t next_tail = (tail + got) % b->play_ring_size;
    atomic_store_explicit(&b->play_ring_tail, next_tail, memory_order_release);
    return got;
}

static void play_ring_write_spsc(struct audio_bridge *b, const uint8_t *src, size_t n)
{
    if (!b->play_ring || b->play_ring_size == 0 || n == 0)
        return;

    size_t frame_bytes = play_frame_bytes(b);
    n = align_down(n, frame_bytes);
    if (n == 0)
        return;

    size_t head = atomic_load_explicit(&b->play_ring_head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&b->play_ring_tail, memory_order_acquire);
    size_t avail = (head >= tail) ? (head - tail) : (b->play_ring_size - tail + head);
    size_t free_bytes = (b->play_ring_size > frame_bytes + avail)
                            ? (b->play_ring_size - frame_bytes - avail)
                            : 0;
    free_bytes = align_down(free_bytes, frame_bytes);
    if (free_bytes == 0)
        return;
    if (n > free_bytes)
        n = free_bytes;

    size_t first = b->play_ring_size - head;
    if (first > n)
        first = n;

    memcpy(b->play_ring + head, src, first);
    memcpy(b->play_ring, src + first, n - first);
    size_t next_head = (head + n) % b->play_ring_size;
    atomic_store_explicit(&b->play_ring_head, next_head, memory_order_release);
}

static void queue_playback_bytes(struct audio_bridge *b, const uint8_t *data, size_t bytes)
{
    if (!b || !data || bytes == 0)
        return;

    play_ring_write_spsc(b, data, bytes);
}

static int play_wake_fade_frame_count(struct audio_bridge *b)
{
    int rate = b && b->play_rate > 0 ? b->play_rate : 48000;
    int frames = rate * PLAY_WAKE_FADE_MS / 1000;
    return frames > 0 ? frames : 1;
}

static void fill_keepalive_frames(struct audio_bridge *b, int16_t *dst,
                                  int32_t frames, int channels)
{
    if (frames <= 0 || channels <= 0)
        return;

    for (int32_t f = 0; f < frames; ++f) {
        int16_t v = b->play_keepalive_phase ? PLAY_KEEPALIVE_AMPLITUDE
                                            : -PLAY_KEEPALIVE_AMPLITUDE;
        b->play_keepalive_phase ^= 1;
        for (int ch = 0; ch < channels; ++ch)
            *dst++ = v;
    }
}

static void apply_wake_fade(struct audio_bridge *b, int16_t *samples,
                            int32_t frames, int channels)
{
    if (frames <= 0 || channels <= 0 || b->play_wake_fade_frames <= 0)
        return;

    int total = play_wake_fade_frame_count(b);
    for (int32_t f = 0; f < frames && b->play_wake_fade_frames > 0; ++f) {
        int gain = total - b->play_wake_fade_frames + 1;
        for (int ch = 0; ch < channels; ++ch) {
            int32_t s = samples[f * channels + ch];
            samples[f * channels + ch] = (int16_t)((s * gain) / total);
        }
        b->play_wake_fade_frames--;
    }
}

static aaudio_data_callback_result_t play_data_cb(
    AAudioStream *stream, void *userdata, void *audio_data, int32_t num_frames)
{
    (void)stream;
    TracyCZoneN(zCb, "audio play callback", 1);
    struct audio_bridge *b = userdata;
    uint8_t *dst = audio_data;
    int16_t *samples = audio_data;
    int channels = b->play_channels > 0 ? b->play_channels : WANT_PLAY_CHANNELS;
    int rate = b->play_rate > 0 ? b->play_rate : 48000;
    size_t frame_bytes = (size_t)channels * sizeof(int16_t);
    size_t need = (size_t)num_frames * frame_bytes;
    size_t got = 0;
    int32_t got_frames = 0;

    if (atomic_load_explicit(&b->play_prefilling, memory_order_acquire)) {
        int prefill_ms = PLAY_PREFILL_MS;
        if (b->play_latency_ms > 0) {
            prefill_ms = b->play_latency_ms;
            if (prefill_ms < 16)
                prefill_ms = 16;
            if (prefill_ms > 64)
                prefill_ms = 64;
        }
        size_t prefill_bytes =
            align_down((size_t)rate * (size_t)prefill_ms / 1000 * frame_bytes, frame_bytes);
        if (prefill_bytes < need)
            prefill_bytes = need;
        if (play_ring_avail_consumer(b) >= prefill_bytes) {
            atomic_store_explicit(&b->play_prefilling, false, memory_order_release);
            got = play_ring_read_spsc(b, dst, need);
        }
    } else {
        got = play_ring_read_spsc(b, dst, need);
    }

    got_frames = (int32_t)(got / frame_bytes);
    if (got_frames > 0) {
        if (b->play_idle)
            b->play_wake_fade_frames = play_wake_fade_frame_count(b);
        b->play_idle = false;
        b->play_underrun_frames = 0;
        apply_wake_fade(b, samples, got_frames, channels);
    }

    if (got < need) {
        if (got_frames > 0) {
            int32_t tail_fade = got_frames < 64 ? got_frames : 64;
            int32_t start_f = got_frames - tail_fade;
            for (int32_t f = 0; f < tail_fade; ++f) {
                int32_t gain = tail_fade - f - 1;
                for (int ch = 0; ch < channels; ++ch) {
                    int32_t s = samples[(start_f + f) * channels + ch];
                    samples[(start_f + f) * channels + ch] = (int16_t)((s * gain) / tail_fade);
                }
            }
        }
        int32_t keepalive_frames = num_frames - got_frames;
        fill_keepalive_frames(b, (int16_t *)(dst + got), keepalive_frames, channels);
        if (got_frames == 0) {
            b->play_underrun_frames += keepalive_frames;
            int grace_frames = rate * PLAY_IDLE_GRACE_MS / 1000;
            if (b->play_underrun_frames >= grace_frames) {
                b->play_idle = true;
                atomic_store_explicit(&b->play_prefilling, true, memory_order_release);
            }
        }
    }
    TracyCPlot("audio underrun frames", (float)(num_frames - got_frames));
    TracyCZoneEnd(zCb);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static aaudio_data_callback_result_t cap_data_cb(
    AAudioStream *stream, void *userdata, void *audio_data, int32_t num_frames)
{
    (void)stream;
    struct audio_bridge *b = userdata;
    if (!b || !b->running || !b->mic_enabled || !b->mic_active || num_frames <= 0)
        return AAUDIO_CALLBACK_RESULT_CONTINUE;

    int fd = atomic_load_explicit(&b->active_fd, memory_order_acquire);
    if (fd < 0)
        return AAUDIO_CALLBACK_RESULT_CONTINUE;

    int cap_channels = b->cap_channels > 0 ? b->cap_channels : WANT_CAP_CHANNELS;
    uint32_t bytes = (uint32_t)num_frames * (uint32_t)sizeof(int16_t) * (uint32_t)cap_channels;
    struct audio_msg h = { .type = AUDIO_MSG_PCM, .size = bytes };
    struct iovec iov[2] = {
        { .iov_base = &h, .iov_len = sizeof(h) },
        { .iov_base = audio_data, .iov_len = bytes },
    };
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2 };
    TracyCZoneN(zMicSend, "mic send", 1);
    (void)sendmsg(fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
    TracyCZoneEnd(zMicSend);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void cap_error_cb(AAudioStream *stream, void *userdata, aaudio_result_t error)
{
    (void)stream;
    struct audio_bridge *b = userdata;
    LOGE("input stream error: %s", AAudio_convertResultToText(error));
    if (b) {
        b->mic_started = false;
        audio_wake(b);
    }
}

static void play_error_cb(AAudioStream *stream, void *userdata, aaudio_result_t error)
{
    (void)stream;
    struct audio_bridge *b = userdata;
    if (b) {
        b->play_error = true;
        audio_wake(b);
        LOGE("output stream error: %s", AAudio_convertResultToText(error));
    }
}

/* ---- AAudio stream helpers ---- */

static AAudioStream *open_stream(struct audio_bridge *bridge,
                                 aaudio_direction_t dir, int channels)
{
    AAudioStreamBuilder *bld = NULL;
    if (AAudio_createStreamBuilder(&bld) != AAUDIO_OK || !bld)
        return NULL;

    AAudioStreamBuilder_setDirection(bld, dir);
    /* UNSPECIFIED rate: let the device pick its optimal/native rate; we read it back. */
    AAudioStreamBuilder_setSampleRate(bld, AAUDIO_UNSPECIFIED);
    AAudioStreamBuilder_setChannelCount(bld, channels);
    AAudioStreamBuilder_setFormat(bld, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSharingMode(bld, AAUDIO_SHARING_MODE_SHARED);

    if (dir == AAUDIO_DIRECTION_OUTPUT) {
        AAudioStreamBuilder_setUsage(bld, AAUDIO_USAGE_MEDIA);
        AAudioStreamBuilder_setContentType(bld, AAUDIO_CONTENT_TYPE_MUSIC);
        aaudio_performance_mode_t perf =
            (bridge && bridge->play_latency_ms > 0 && bridge->play_latency_ms <= 30)
                ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY
                : AAUDIO_PERFORMANCE_MODE_NONE;
        AAudioStreamBuilder_setPerformanceMode(bld, perf);
        AAudioStreamBuilder_setDataCallback(bld, play_data_cb, bridge);
        AAudioStreamBuilder_setErrorCallback(bld, play_error_cb, bridge);
    } else {
        AAudioStreamBuilder_setInputPreset(bld, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
        AAudioStreamBuilder_setPerformanceMode(bld, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setDataCallback(bld, cap_data_cb, bridge);
        AAudioStreamBuilder_setErrorCallback(bld, cap_error_cb, bridge);
    }

    AAudioStream *stream = NULL;
    aaudio_result_t r = AAudioStreamBuilder_openStream(bld, &stream);
    AAudioStreamBuilder_delete(bld);
    if (r != AAUDIO_OK || !stream) {
        LOGE("open %s stream failed: %s",
             dir == AAUDIO_DIRECTION_OUTPUT ? "output" : "input",
             AAudio_convertResultToText(r));
        return NULL;
    }
    return stream;
}

static void close_play_stream(struct audio_bridge *b, bool reset_ring)
{
    if (!b || !b->play)
        return;
    AAudioStream_requestStop(b->play);
    AAudioStream_close(b->play);
    b->play = NULL;
    b->play_error = false;

    if (reset_ring) {
        play_ring_reset_stopped(b);
    }
}

static bool open_play_stream(struct audio_bridge *b, bool reset_ring)
{
    int old_rate = b->play_rate;
    int old_channels = b->play_channels;
    close_play_stream(b, reset_ring);

    if (b->play_rate <= 0)
        b->play_rate = 48000;
    if (b->play_channels <= 0)
        b->play_channels = WANT_PLAY_CHANNELS;

    b->play = open_stream(b, AAUDIO_DIRECTION_OUTPUT, WANT_PLAY_CHANNELS);
    if (!b->play)
        return false;

    int rate = AAudioStream_getSampleRate(b->play);
    int channels = AAudioStream_getChannelCount(b->play);
    if (rate > 0)
        b->play_rate = rate;
    if (channels > 0)
        b->play_channels = channels;

    bool format_changed = old_rate != b->play_rate || old_channels != b->play_channels;
    bool ring_ok = play_ring_resize_stopped(
        b, playback_ring_bytes(b->play_rate, b->play_channels),
        reset_ring || format_changed);
    if (!ring_ok) {
        LOGE("allocate playback ring failed");
        close_play_stream(b, true);
        return false;
    }

    b->play_idle = true;
    b->play_underrun_frames = 0;
    b->play_keepalive_phase = 0;
    b->play_wake_fade_frames = 0;

    aaudio_result_t r = AAudioStream_requestStart(b->play);
    if (r != AAUDIO_OK) {
        LOGE("start output stream failed: %s", AAudio_convertResultToText(r));
        close_play_stream(b, true);
        return false;
    }

    b->play_error = false;
    b->resend_formats = true;
    LOGI("output stream ready: %d Hz x%d ring=%zu",
         b->play_rate, b->play_channels, b->play_ring_size);
    return true;
}

static bool ensure_play_stream_started(struct audio_bridge *b)
{
    if (!b->play || b->play_error)
        return open_play_stream(b, false);

    aaudio_stream_state_t state = AAudioStream_getState(b->play);
    if (state == AAUDIO_STREAM_STATE_STARTED || state == AAUDIO_STREAM_STATE_STARTING)
        return true;

    if (state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        LOGE("output stream disconnected, reopening");
        return open_play_stream(b, false);
    }

    aaudio_result_t r = AAudioStream_requestStart(b->play);
    if (r == AAUDIO_OK)
        return true;

    LOGE("restart output stream from %s failed: %s",
         AAudio_convertStreamStateToText(state),
         AAudio_convertResultToText(r));

    if (r == AAUDIO_ERROR_DISCONNECTED || r == AAUDIO_ERROR_INVALID_STATE)
        return open_play_stream(b, false);

    return false;
}

static void queue_playback_frames(struct audio_bridge *b, const uint8_t *data,
                                  int32_t frames, int packet_channels)
{
    if (!ensure_play_stream_started(b))
        return;

    int channels = b->play_channels > 0 ? b->play_channels : WANT_PLAY_CHANNELS;
    if (channels != packet_channels)
        return;

    size_t bytes = (size_t)frames * (size_t)packet_channels * sizeof(int16_t);
    queue_playback_bytes(b, data, bytes);
}

/* Convert a latency preset (ms) to a frame count at the given rate. 0 ms -> 0 (let
 * the producer pick the default quantum). */
static uint32_t ms_to_frames(int ms, int rate)
{
    if (ms <= 0 || rate <= 0)
        return 0;
    return (uint32_t)(((long)ms * rate) / 1000);
}

/* Tell the producer the device-chosen format + latency preset for one direction. */
static void send_format(int fd, uint32_t role, uint32_t rate, uint32_t channels,
                        uint32_t quantum)
{
    struct audio_format f = {
        .rate = rate,
        .channels = channels,
        .format = AUDIO_FORMAT_S16LE,
        .role = role,
        .quantum = quantum,
    };
    struct audio_msg h = { .type = AUDIO_MSG_FORMAT, .size = sizeof(f) };
    struct iovec iov[2] = {
        { .iov_base = &h, .iov_len = sizeof(h) },
        { .iov_base = &f, .iov_len = sizeof(f) },
    };
    struct msghdr m = { .msg_iov = iov, .msg_iovlen = 2 };
    sendmsg(fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
}

/* ---- unified wayland_core epoll callbacks ---- */

static void sync_mic_state(struct audio_bridge *b)
{
    if (!b || !b->rec)
        return;
    bool want = atomic_load_explicit(&b->running, memory_order_acquire)
        && atomic_load_explicit(&b->mic_enabled, memory_order_acquire)
        && atomic_load_explicit(&b->mic_active, memory_order_acquire)
        && (b->client_fd >= 0);
    if (want && !b->mic_started) {
        if (AAudioStream_requestStart(b->rec) == AAUDIO_OK) {
            b->mic_started = true;
            LOGI("mic capture active (AAudioStream_requestStart, yellow dot on)");
        } else {
            LOGE("AAudioStream_requestStart failed");
            atomic_store_explicit(&b->mic_active, false, memory_order_release);
        }
    } else if (!want && b->mic_started) {
        AAudioStream_requestStop(b->rec);
        b->mic_started = false;
        LOGI("mic capture sleeping (AAudioStream_requestStop, yellow dot off)");
    }
}

static void audio_announce_formats(struct audio_bridge *b)
{
    if (!b || b->client_fd < 0)
        return;
    ensure_play_stream_started(b);
    b->resend_formats = false;
    send_format(b->client_fd, AUDIO_ROLE_PLAYBACK, b->play_rate, b->play_channels,
                ms_to_frames(b->play_latency_ms, b->play_rate));
    send_format(b->client_fd, AUDIO_ROLE_CAPTURE, b->cap_rate, b->cap_channels,
                ms_to_frames(b->cap_latency_ms, b->cap_rate));
    if (!b->keepalive_enabled)
        audio_arm_idle_timer(b, PLAY_IDLE_STOP_MS);
}

static void audio_disconnect_client(struct audio_bridge *b)
{
    if (!b)
        return;
    atomic_store_explicit(&b->active_fd, -1, memory_order_release);
    wc_fd_watch_t *cw = atomic_exchange_explicit(&b->client_watch, NULL, memory_order_acq_rel);
    if (cw && b->core) {
        wc_unwatch_fd(b->core, cw);
    }
    atomic_store_explicit(&b->mic_active, false, memory_order_release);
    bool was_mic_started = b->mic_started;
    sync_mic_state(b);
    if (was_mic_started && b->rec) {
        aaudio_stream_state_t cur_state = AAudioStream_getState(b->rec);
        aaudio_stream_state_t next_state = cur_state;
        if (cur_state != AAUDIO_STREAM_STATE_STOPPED &&
            cur_state != AAUDIO_STREAM_STATE_CLOSED &&
            cur_state != AAUDIO_STREAM_STATE_DISCONNECTED) {
            (void)AAudioStream_waitForStateChange(
                b->rec, cur_state, &next_state, 50000000LL);
        }
    }
    if (b->client_fd >= 0) {
        close(b->client_fd);
        b->client_fd = -1;
    }
    atomic_store_explicit(&b->play_prefilling, true, memory_order_release);
}

static void on_audio_wake_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct audio_bridge *b = userdata;
    uint64_t cnt = 0;
    while (read(fd, &cnt, sizeof(cnt)) > 0) {}
    if (!b || !b->running)
        return;
    if (b->play_error)
        open_play_stream(b, false);
    if (b->client_fd >= 0 && b->resend_formats)
        audio_announce_formats(b);
    sync_mic_state(b);
}

static void on_audio_idle_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct audio_bridge *b = userdata;
    uint64_t exp = 0;
    while (read(fd, &exp, sizeof(exp)) > 0) {}
    if (!b || !b->running)
        return;
    if (!b->keepalive_enabled && b->play) {
        aaudio_stream_state_t st = AAudioStream_getState(b->play);
        if (st == AAUDIO_STREAM_STATE_STARTED || st == AAUDIO_STREAM_STATE_STARTING)
            AAudioStream_requestStop(b->play);
    }
}

static void on_audio_client_event(int fd, uint32_t mask, void *userdata)
{
    struct audio_bridge *b = userdata;
    if (!b || !b->running || fd != b->client_fd)
        return;

    if (mask & (WC_EVENT_HANGUP | WC_EVENT_ERROR)) {
        LOGI("independent audio client disconnected");
        audio_disconnect_client(b);
        return;
    }

    for (;;) {
        TracyCZoneN(zRecv, "audio recv PCM", 1);
        ssize_t n = recv(fd, b->rx, sizeof(b->rx), MSG_DONTWAIT);
        TracyCZoneEnd(zRecv);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0) {
            LOGI("independent audio client EOF");
            audio_disconnect_client(b);
            return;
        }
        if (n < (ssize_t)sizeof(struct audio_msg))
            continue;

        const struct audio_msg *h = (const struct audio_msg *)(const void *)b->rx;
        if (h->type == AUDIO_MSG_MIC_START) {
            LOGI("mic remote active: START (wake up mic)");
            b->mic_active = true;
            sync_mic_state(b);
            continue;
        }
        if (h->type == AUDIO_MSG_MIC_STOP) {
            LOGI("mic remote idle: STOP (sleep mic)");
            b->mic_active = false;
            sync_mic_state(b);
            continue;
        }
        if (h->type != AUDIO_MSG_PCM)
            continue;

        size_t avail = (size_t)n - sizeof(struct audio_msg);
        size_t bytes = h->size < avail ? h->size : avail;
        int play_channels = b->play_channels > 0 ? b->play_channels : WANT_PLAY_CHANNELS;
        size_t frame_bytes = sizeof(int16_t) * (size_t)play_channels;
        bytes -= bytes % frame_bytes;
        int32_t frames = (int32_t)(bytes / frame_bytes);
        if (frames <= 0)
            continue;

        TracyCZoneN(zQueue, "audio queue PCM", 1);
        queue_playback_frames(b, b->rx + sizeof(struct audio_msg), frames, play_channels);
        TracyCZoneEnd(zQueue);
        TracyCPlot("audio packet frames", (float)frames);
        if (!b->keepalive_enabled)
            audio_arm_idle_timer(b, PLAY_IDLE_STOP_MS);
    }
}

static void audio_close_streams(struct audio_bridge *b)
{
    if (!b)
        return;
    close_play_stream(b, true);
    if (b->rec) {
        AAudioStream_requestStop(b->rec);
        AAudioStream_close(b->rec);
        b->rec = NULL;
    }
    b->mic_started = false;
}

static void audio_ensure_streams(struct audio_bridge *b)
{
    if (!b)
        return;
    if (!b->play) {
        b->play_rate = 48000;
        b->play_channels = WANT_PLAY_CHANNELS;
        b->resend_formats = true;
        b->play_error = false;
        open_play_stream(b, true);
    }
    if (!b->rec) {
        b->cap_rate = 48000;
        b->cap_channels = WANT_CAP_CHANNELS;
        b->rec = open_stream(b, AAUDIO_DIRECTION_INPUT, WANT_CAP_CHANNELS);
        if (b->rec) {
            b->cap_rate = AAudioStream_getSampleRate(b->rec);
            b->cap_channels = AAudioStream_getChannelCount(b->rec);
        }
    }
    LOGI("device formats: playback %d Hz x%d, capture %d Hz x%d",
         b->play_rate, b->play_channels, b->cap_rate, b->cap_channels);
}

static void on_audio_listen_event(int fd, uint32_t mask, void *userdata)
{
    (void)mask;
    struct audio_bridge *b = userdata;
    if (!b || !b->running)
        return;
    int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0)
        return;

    audio_disconnect_client(b);
    b->client_fd = cfd;
    atomic_store_explicit(&b->active_fd, cfd, memory_order_release);
    wc_fd_watch_t *w = wc_watch_fd(b->core, cfd, WC_EVENT_READABLE, on_audio_client_event, b);
    if (!w) {
        audio_disconnect_client(b);
        return;
    }
    atomic_store_explicit(&b->client_watch, w, memory_order_release);
    LOGI("independent audio client connected (fd=%d)", cfd);
    audio_ensure_streams(b);
    audio_announce_formats(b);
    sync_mic_state(b);
}

/* ---- public API ---- */

audio_bridge *audio_create(void)
{
    audio_bridge *b = calloc(1, sizeof(struct audio_bridge));
    if (!b)
        return NULL;
    b->listen_fd = -1;
    b->client_fd = -1;
    atomic_init(&b->active_fd, -1);
    atomic_init(&b->client_watch, NULL);
    pthread_mutex_init(&b->wake_lock, NULL);
    b->wake_efd = -1;
    b->idle_tfd = -1;
    atomic_init(&b->running, false);
    atomic_init(&b->mic_enabled, false);
    atomic_init(&b->mic_active, false);
    atomic_init(&b->play_latency_ms, 0);
    atomic_init(&b->cap_latency_ms, 0);
    atomic_init(&b->resend_formats, false);
    atomic_init(&b->keepalive_enabled, false);
    atomic_init(&b->play_error, false);
    atomic_init(&b->play_ring_head, 0);
    atomic_init(&b->play_ring_tail, 0);
    atomic_init(&b->play_prefilling, true);
    return b;
}

void audio_destroy(audio_bridge *b)
{
    if (!b)
        return;
    audio_stop(b);
    free(b->play_ring);
    pthread_mutex_destroy(&b->wake_lock);
    free(b);
}

void audio_set_socket_path(audio_bridge *b, const char *path)
{
    if (!b)
        return;
    if (path && path[0] != '\0')
        snprintf(b->socket_path, sizeof(b->socket_path), "%s", path);
    else
        b->socket_path[0] = '\0';
}

void audio_start(audio_bridge *b, wc_core_t *core)
{
    if (!b || !core || b->running)
        return;

    b->core = core;
    b->wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    b->idle_tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (b->socket_path[0] != '\0')
        b->listen_fd = open_unix_listener(b->socket_path, SOCK_SEQPACKET, TAG);

    b->running = true;
    if (b->wake_efd >= 0)
        b->wake_watch = wc_watch_fd(core, b->wake_efd, WC_EVENT_READABLE, on_audio_wake_event, b);
    if (b->idle_tfd >= 0)
        b->idle_watch = wc_watch_fd(core, b->idle_tfd, WC_EVENT_READABLE, on_audio_idle_event, b);
    if (b->listen_fd >= 0)
        b->listen_watch = wc_watch_fd(core, b->listen_fd, WC_EVENT_READABLE, on_audio_listen_event, b);

    LOGI("audio bridge listening on wayland_core epoll (lazy streams, listen=%d)",
         b->listen_fd);
}

void audio_stop(audio_bridge *b)
{
    if (!b || !atomic_exchange_explicit(&b->running, false, memory_order_acq_rel))
        return;

    /* 1. Unwatch listen first, atomically steal client_watch, then unwatch
     *    idle & wake last as an event-loop barrier before closing streams/FDs. */
    if (b->core) {
        if (b->listen_watch) {
            wc_unwatch_fd(b->core, b->listen_watch);
            b->listen_watch = NULL;
        }
        wc_fd_watch_t *cw = atomic_exchange_explicit(&b->client_watch, NULL, memory_order_acq_rel);
        if (cw) {
            wc_unwatch_fd(b->core, cw);
        }
        if (b->idle_watch) {
            wc_unwatch_fd(b->core, b->idle_watch);
            b->idle_watch = NULL;
        }
        if (b->wake_watch) {
            wc_unwatch_fd(b->core, b->wake_watch);
            b->wake_watch = NULL;
        }
        b->core = NULL;
    }

    /* 2. Close AAudio streams before closing client_fd or freeing play_ring
     *    so real-time play_data_cb / cap_data_cb callbacks have fully stopped. */
    atomic_store_explicit(&b->active_fd, -1, memory_order_release);
    atomic_store_explicit(&b->mic_active, false, memory_order_release);
    audio_close_streams(b);

    /* 3. Close FDs and release playback ring buffer. */
    if (b->client_fd >= 0) {
        close(b->client_fd);
        b->client_fd = -1;
    }
    if (b->listen_fd >= 0) {
        close(b->listen_fd);
        b->listen_fd = -1;
        if (b->socket_path[0] != '\0')
            unlink(b->socket_path);
    }
    if (b->idle_tfd >= 0) {
        close(b->idle_tfd);
        b->idle_tfd = -1;
    }
    pthread_mutex_lock(&b->wake_lock);
    if (b->wake_efd >= 0) {
        close(b->wake_efd);
        b->wake_efd = -1;
    }
    pthread_mutex_unlock(&b->wake_lock);

    free(b->play_ring);
    b->play_ring = NULL;
    b->play_ring_size = 0;
    play_ring_reset_stopped(b);
    LOGI("audio bridge stopped");
}

void audio_set_mic_enabled(audio_bridge *b, int enabled)
{
    if (!b)
        return;
    b->mic_enabled = enabled != 0;
    if (!b->mic_enabled)
        b->mic_active = false;
    audio_wake(b);
    LOGI("mic %s", b->mic_enabled ? "enabled" : "disabled");
}

void audio_set_latency(audio_bridge *b, int speaker_ms, int mic_ms)
{
    if (!b)
        return;
    b->play_latency_ms = speaker_ms;
    b->cap_latency_ms = mic_ms;
    b->resend_formats = true;
    audio_wake(b);
    LOGI("latency preset: speaker=%dms mic=%dms", speaker_ms, mic_ms);
}

void audio_set_keepalive(audio_bridge *b, int enabled)
{
    if (!b)
        return;
    b->keepalive_enabled = enabled != 0;
    if (b->keepalive_enabled)
        audio_arm_idle_timer(b, 0);
    audio_wake(b);
    LOGI("audio keep-alive %s", b->keepalive_enabled ? "enabled" : "disabled");
}
