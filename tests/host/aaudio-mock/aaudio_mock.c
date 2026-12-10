/*
 * aaudio_mock.c - Host AAudio output-device model for audio_helper tests.
 *
 * Every API call on a closed stream aborts (catches use-after-close in the
 * helper). The device clock only runs in STARTED and consumes frames lazily
 * whenever the stream is touched; starved time counts as an xrun.
 */
#define _GNU_SOURCE

#include "aaudio_mock.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MOCK_MAX_STREAMS 512
#define MOCK_MAX_CAPTURE (8u * 1024u * 1024u)

struct AAudioStreamBuilderStruct {
    int32_t                   rate;
    int32_t                   channels;
    aaudio_format_t           format;
    aaudio_sharing_mode_t     sharing;
    aaudio_performance_mode_t perf;
    int32_t                   capacity;
    AAudioStream_errorCallback cb;
    void                     *cb_user;
};

struct AAudioStreamStruct {
    int                       idx;
    aaudio_mock_stream_info_t info;
    int32_t                   frame_bytes;
    uint8_t                  *ring;
    bool                      starved;
    int64_t                   last_ns;
    double                    frac;
    AAudioStream_errorCallback cb;
    void                     *cb_user;
    int                       cb_in_flight;
    int                       set_calls;
    uint8_t                  *cap;
    size_t                    cap_len;
    size_t                    cap_cap;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static aaudio_mock_config_t g_cfg;
static bool g_cfg_set;
static AAudioStream *g_streams[MOCK_MAX_STREAMS];
static int g_nstreams;
static int g_nopen;
static int g_open_attempts;
static int g_fail_opens;
static aaudio_result_t g_fail_result = AAUDIO_ERROR_UNAVAILABLE;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void nap_ns(int64_t ns) {
    if (ns <= 0) return;
    struct timespec ts = { (time_t)(ns / 1000000000LL), (long)(ns % 1000000000LL) };
    while (nanosleep(&ts, &ts) != 0) {}
}

void aaudio_mock_config_default(aaudio_mock_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->burst_frames = 192;
    cfg->device_id = 3;
    cfg->speed = 1.0;
}

static void ensure_cfg(void) {
    if (!g_cfg_set) {
        aaudio_mock_config_default(&g_cfg);
        g_cfg_set = true;
    }
}

static void mock_die(const char *what) {
    fprintf(stderr, "aaudio_mock: FATAL %s\n", what);
    abort();
}

static void check_live(AAudioStream *s) {
    if (!s) mock_die("NULL stream");
    if (s->info.closed) mock_die("API call on a closed stream");
}

static int64_t pending_of(const AAudioStream *s) {
    return s->info.frames_written - s->info.frames_read;
}

static void capture_bytes(AAudioStream *s, const uint8_t *src, size_t n) {
    if (s->cap_len + n > MOCK_MAX_CAPTURE) {
        n = MOCK_MAX_CAPTURE > s->cap_len ? MOCK_MAX_CAPTURE - s->cap_len : 0;
    }
    if (n == 0) return;
    if (s->cap_len + n > s->cap_cap) {
        size_t nc = s->cap_cap ? s->cap_cap : 65536u;
        while (nc < s->cap_len + n) nc *= 2u;
        uint8_t *p = realloc(s->cap, nc);
        if (!p) mock_die("capture realloc");
        s->cap = p;
        s->cap_cap = nc;
    }
    memcpy(s->cap + s->cap_len, src, n);
    s->cap_len += n;
    s->info.captured_bytes = s->cap_len;
}

/* Copy `frames` from ring position `pos` (frame counter) out to capture. */
static void consume_frames(AAudioStream *s, int64_t frames) {
    int32_t cap = s->info.capacity;
    while (frames > 0) {
        int64_t at = s->info.frames_read % cap;
        int64_t n = cap - at;
        if (n > frames) n = frames;
        capture_bytes(s, s->ring + (size_t)at * (size_t)s->frame_bytes,
                      (size_t)n * (size_t)s->frame_bytes);
        s->info.frames_read += n;
        frames -= n;
    }
}

/* Lazily run the device clock up to now. Caller holds g_mu. */
static void advance(AAudioStream *s) {
    int64_t t = now_ns();
    if (s->info.state != AAUDIO_STREAM_STATE_STARTED) {
        s->last_ns = t;
        return;
    }
    double due = (double)(t - s->last_ns) * (double)s->info.rate * g_cfg.speed / 1e9 + s->frac;
    int64_t prev_ns = s->last_ns;
    s->last_ns = t;
    int64_t want = (int64_t)due;
    s->frac = due - (double)want;
    if (want <= 0) return;
    int64_t avail = pending_of(s);
    int64_t take = want < avail ? want : avail;
    if (take > 0) consume_frames(s, take);
    if (want > avail) {
        int64_t missing = want - avail;
        if (getenv("AAUDIO_MOCK_TRACE") && !s->starved) {
            fprintf(stderr, "aaudio_mock: stream %d starved: read=%lld written=%lld buf=%d "
                    "gap_ms=%.1f missing=%lld\n", s->idx, (long long)s->info.frames_read,
                    (long long)s->info.frames_written, s->info.buffer_size,
                    (double)(t - prev_ns) / 1e6, (long long)missing);
        }
        s->info.underflow_frames += missing;
        if (g_cfg.xrun_per_burst) {
            s->info.xruns += (int32_t)((missing + s->info.burst - 1) / s->info.burst);
        } else if (!s->starved) {
            s->info.xruns++;
        }
        s->starved = true;
    }
}

/* ------------------------------------------------------------------ */
/* Control API                                                        */
/* ------------------------------------------------------------------ */

void aaudio_mock_reset(const aaudio_mock_config_t *cfg) {
    pthread_mutex_lock(&g_mu);
    if (g_nopen != 0) mock_die("reset with open streams");
    for (int i = 0; i < g_nstreams; i++) {
        free(g_streams[i]->ring);
        free(g_streams[i]->cap);
        free(g_streams[i]);
        g_streams[i] = NULL;
    }
    g_nstreams = 0;
    g_open_attempts = 0;
    g_fail_opens = 0;
    g_fail_result = AAUDIO_ERROR_UNAVAILABLE;
    if (cfg) {
        g_cfg = *cfg;
    } else {
        aaudio_mock_config_default(&g_cfg);
    }
    if (g_cfg.burst_frames <= 0) g_cfg.burst_frames = 192;
    if (g_cfg.speed <= 0.0) g_cfg.speed = 1.0;
    g_cfg_set = true;
    pthread_mutex_unlock(&g_mu);
}

void aaudio_mock_set_fail_opens(int count, aaudio_result_t result) {
    pthread_mutex_lock(&g_mu);
    g_fail_opens = count;
    g_fail_result = result;
    pthread_mutex_unlock(&g_mu);
}

void aaudio_mock_set_force_rate(int32_t rate) {
    pthread_mutex_lock(&g_mu);
    ensure_cfg();
    g_cfg.force_rate = rate;
    pthread_mutex_unlock(&g_mu);
}

void aaudio_mock_set_device(int32_t device_id) {
    pthread_mutex_lock(&g_mu);
    ensure_cfg();
    g_cfg.device_id = device_id;
    pthread_mutex_unlock(&g_mu);
}

int aaudio_mock_disconnect_all(int32_t new_device_id) {
    AAudioStream *victims[MOCK_MAX_STREAMS];
    int nv = 0;
    pthread_mutex_lock(&g_mu);
    ensure_cfg();
    g_cfg.device_id = new_device_id;
    for (int i = 0; i < g_nstreams; i++) {
        AAudioStream *s = g_streams[i];
        if (s->info.closed || s->info.state == AAUDIO_STREAM_STATE_DISCONNECTED) continue;
        advance(s);
        s->info.state = AAUDIO_STREAM_STATE_DISCONNECTED;
        if (s->cb && !g_cfg.no_error_callback) {
            s->cb_in_flight++;
            victims[nv++] = s;
        }
    }
    int count = 0;
    for (int i = 0; i < g_nstreams; i++) {
        if (!g_streams[i]->info.closed &&
            g_streams[i]->info.state == AAUDIO_STREAM_STATE_DISCONNECTED) count++;
    }
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < nv; i++) {
        victims[i]->cb(victims[i], victims[i]->cb_user, AAUDIO_ERROR_DISCONNECTED);
        pthread_mutex_lock(&g_mu);
        victims[i]->cb_in_flight--;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    return count;
}

int aaudio_mock_stream_count(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_nstreams;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int aaudio_mock_open_count(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_nopen;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int aaudio_mock_open_attempts(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_open_attempts;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int aaudio_mock_last_stream(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_nstreams - 1;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int aaudio_mock_stream_info(int idx, aaudio_mock_stream_info_t *out) {
    pthread_mutex_lock(&g_mu);
    if (idx < 0 || idx >= g_nstreams) {
        pthread_mutex_unlock(&g_mu);
        return -1;
    }
    AAudioStream *s = g_streams[idx];
    if (!s->info.closed) advance(s);
    *out = s->info;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

size_t aaudio_mock_capture(int idx, uint8_t *out, size_t cap) {
    pthread_mutex_lock(&g_mu);
    if (idx < 0 || idx >= g_nstreams) {
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    AAudioStream *s = g_streams[idx];
    if (!s->info.closed) advance(s);
    size_t n = s->cap_len < cap ? s->cap_len : cap;
    if (n) memcpy(out, s->cap, n);
    pthread_mutex_unlock(&g_mu);
    return n;
}

/* ------------------------------------------------------------------ */
/* AAudio API                                                         */
/* ------------------------------------------------------------------ */

const char *AAudio_convertResultToText(aaudio_result_t r) {
    switch (r) {
        case AAUDIO_OK: return "AAUDIO_OK";
        case AAUDIO_ERROR_DISCONNECTED: return "AAUDIO_ERROR_DISCONNECTED";
        case AAUDIO_ERROR_ILLEGAL_ARGUMENT: return "AAUDIO_ERROR_ILLEGAL_ARGUMENT";
        case AAUDIO_ERROR_INTERNAL: return "AAUDIO_ERROR_INTERNAL";
        case AAUDIO_ERROR_INVALID_STATE: return "AAUDIO_ERROR_INVALID_STATE";
        case AAUDIO_ERROR_UNAVAILABLE: return "AAUDIO_ERROR_UNAVAILABLE";
        case AAUDIO_ERROR_TIMEOUT: return "AAUDIO_ERROR_TIMEOUT";
        case AAUDIO_ERROR_INVALID_FORMAT: return "AAUDIO_ERROR_INVALID_FORMAT";
        case AAUDIO_ERROR_NO_SERVICE: return "AAUDIO_ERROR_NO_SERVICE";
        default: return "AAUDIO_ERROR_UNKNOWN";
    }
}

const char *AAudio_convertStreamStateToText(aaudio_stream_state_t st) {
    switch (st) {
        case AAUDIO_STREAM_STATE_OPEN: return "AAUDIO_STREAM_STATE_OPEN";
        case AAUDIO_STREAM_STATE_STARTED: return "AAUDIO_STREAM_STATE_STARTED";
        case AAUDIO_STREAM_STATE_PAUSED: return "AAUDIO_STREAM_STATE_PAUSED";
        case AAUDIO_STREAM_STATE_FLUSHED: return "AAUDIO_STREAM_STATE_FLUSHED";
        case AAUDIO_STREAM_STATE_STOPPED: return "AAUDIO_STREAM_STATE_STOPPED";
        case AAUDIO_STREAM_STATE_CLOSED: return "AAUDIO_STREAM_STATE_CLOSED";
        case AAUDIO_STREAM_STATE_DISCONNECTED: return "AAUDIO_STREAM_STATE_DISCONNECTED";
        default: return "AAUDIO_STREAM_STATE_UNKNOWN";
    }
}

aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder) {
    if (!builder) return AAUDIO_ERROR_NULL;
    *builder = calloc(1, sizeof(**builder));
    if (!*builder) return AAUDIO_ERROR_NO_MEMORY;
    (*builder)->sharing = AAUDIO_SHARING_MODE_SHARED;
    (*builder)->perf = AAUDIO_PERFORMANCE_MODE_NONE;
    return AAUDIO_OK;
}

void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *b, aaudio_direction_t d) {
    if (d != AAUDIO_DIRECTION_OUTPUT) mock_die("only output streams are modelled");
    (void)b;
}
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder *b, int32_t v) { b->rate = v; }
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *b, int32_t v) { b->channels = v; }
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *b, aaudio_format_t v) { b->format = v; }
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *b, aaudio_sharing_mode_t v) { b->sharing = v; }
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *b, aaudio_performance_mode_t v) { b->perf = v; }
void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *b, aaudio_usage_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *b, aaudio_content_type_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setAllowedCapturePolicy(AAudioStreamBuilder *b,
                                                 aaudio_allowed_capture_policy_t v) { (void)b; (void)v; }
void AAudioStreamBuilder_setBufferCapacityInFrames(AAudioStreamBuilder *b, int32_t v) { b->capacity = v; }
void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, AAudioStream_errorCallback cb,
                                          void *user) {
    b->cb = cb;
    b->cb_user = user;
}

aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b) {
    free(b);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **out) {
    if (!b || !out) return AAUDIO_ERROR_NULL;
    *out = NULL;
    pthread_mutex_lock(&g_mu);
    ensure_cfg();
    g_open_attempts++;
    if (g_fail_opens > 0) {
        g_fail_opens--;
        aaudio_result_t r = g_fail_result;
        pthread_mutex_unlock(&g_mu);
        return r;
    }
    if (b->sharing == AAUDIO_SHARING_MODE_EXCLUSIVE && g_cfg.exclusive_unavailable) {
        pthread_mutex_unlock(&g_mu);
        return AAUDIO_ERROR_UNAVAILABLE;
    }
    if (g_nstreams >= MOCK_MAX_STREAMS) {
        pthread_mutex_unlock(&g_mu);
        return AAUDIO_ERROR_NO_FREE_HANDLES;
    }
    AAudioStream *s = calloc(1, sizeof(*s));
    if (!s) mock_die("calloc stream");
    s->info.rate = g_cfg.force_rate ? g_cfg.force_rate : (b->rate ? b->rate : 48000);
    s->info.channels = g_cfg.force_channels ? g_cfg.force_channels : (b->channels ? b->channels : 2);
    s->info.format = g_cfg.force_format != AAUDIO_FORMAT_UNSPECIFIED
                         ? g_cfg.force_format
                         : (b->format != AAUDIO_FORMAT_UNSPECIFIED ? b->format : AAUDIO_FORMAT_PCM_FLOAT);
    int32_t bps = s->info.format == AAUDIO_FORMAT_PCM_I16 ? 2 : 4;
    s->frame_bytes = bps * s->info.channels;
    s->info.sharing = b->sharing;
    s->info.perf = b->perf;
    s->info.device_id = g_cfg.device_id;
    s->info.burst = g_cfg.burst_frames;
    int32_t cap = g_cfg.capacity_frames > 0 ? g_cfg.capacity_frames
                  : (b->capacity > 0 ? b->capacity : 16 * s->info.burst);
    if (cap < 2 * s->info.burst) cap = 2 * s->info.burst;
    s->info.capacity = cap;
    s->info.buffer_size = b->perf == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? 2 * s->info.burst : cap;
    if (s->info.buffer_size > cap) s->info.buffer_size = cap;
    s->info.initial_buffer_size = s->info.buffer_size;
    s->info.max_buffer_size = s->info.buffer_size;
    s->info.state = AAUDIO_STREAM_STATE_OPEN;
    s->info.has_error_callback = b->cb != NULL;
    s->ring = calloc((size_t)cap, (size_t)s->frame_bytes);
    if (!s->ring) mock_die("calloc ring");
    s->cb = b->cb;
    s->cb_user = b->cb_user;
    s->last_ns = now_ns();
    s->idx = g_nstreams;
    g_streams[g_nstreams++] = s;
    g_nopen++;
    *out = s;
    pthread_mutex_unlock(&g_mu);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_close(AAudioStream *s) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    while (s->cb_in_flight > 0) pthread_cond_wait(&g_cv, &g_mu);
    advance(s);
    s->info.closed = 1;
    s->info.state = AAUDIO_STREAM_STATE_CLOSED;
    g_nopen--;
    pthread_mutex_unlock(&g_mu);
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_requestStart(AAudioStream *s) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    advance(s);
    aaudio_result_t r = AAUDIO_OK;
    switch (s->info.state) {
        case AAUDIO_STREAM_STATE_DISCONNECTED:
            r = AAUDIO_ERROR_DISCONNECTED;
            break;
        case AAUDIO_STREAM_STATE_OPEN:
        case AAUDIO_STREAM_STATE_PAUSED:
        case AAUDIO_STREAM_STATE_FLUSHED:
        case AAUDIO_STREAM_STATE_STOPPED:
            s->info.starts++;
            if (pending_of(s) <= 0) s->info.starts_empty++;
            s->info.state = AAUDIO_STREAM_STATE_STARTED;
            s->last_ns = now_ns();
            s->frac = 0.0;
            break;
        case AAUDIO_STREAM_STATE_STARTED:
            break;
        default:
            r = AAUDIO_ERROR_INVALID_STATE;
            break;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

aaudio_result_t AAudioStream_requestPause(AAudioStream *s) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    advance(s);
    aaudio_result_t r = AAUDIO_OK;
    if (s->info.state == AAUDIO_STREAM_STATE_STARTED) {
        s->info.state = AAUDIO_STREAM_STATE_PAUSED;
        s->info.pauses++;
    } else if (s->info.state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        r = AAUDIO_ERROR_DISCONNECTED;
    } else if (s->info.state != AAUDIO_STREAM_STATE_PAUSED) {
        r = AAUDIO_ERROR_INVALID_STATE;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

aaudio_result_t AAudioStream_requestFlush(AAudioStream *s) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    advance(s);
    aaudio_result_t r = AAUDIO_OK;
    switch (s->info.state) {
        case AAUDIO_STREAM_STATE_OPEN:
        case AAUDIO_STREAM_STATE_PAUSED:
        case AAUDIO_STREAM_STATE_STOPPED:
        case AAUDIO_STREAM_STATE_FLUSHED:
            s->info.frames_read = s->info.frames_written;  /* counters advance */
            s->info.state = AAUDIO_STREAM_STATE_FLUSHED;
            s->info.flushes++;
            break;
        case AAUDIO_STREAM_STATE_DISCONNECTED:
            r = AAUDIO_ERROR_DISCONNECTED;
            break;
        default:
            r = AAUDIO_ERROR_INVALID_STATE;
            break;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

aaudio_result_t AAudioStream_requestStop(AAudioStream *s) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    advance(s);
    aaudio_result_t r = AAUDIO_OK;
    if (s->info.state == AAUDIO_STREAM_STATE_DISCONNECTED) {
        r = AAUDIO_ERROR_DISCONNECTED;
    } else {
        s->info.state = AAUDIO_STREAM_STATE_STOPPED;
        s->info.stops++;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

aaudio_stream_state_t AAudioStream_getState(AAudioStream *s) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    advance(s);
    aaudio_stream_state_t st = s->info.state;
    pthread_mutex_unlock(&g_mu);
    return st;
}

aaudio_result_t AAudioStream_waitForStateChange(AAudioStream *s, aaudio_stream_state_t input,
                                                aaudio_stream_state_t *next, int64_t timeout_ns) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    aaudio_stream_state_t st = s->info.state;
    pthread_mutex_unlock(&g_mu);
    if (st == input) {
        /* Transitions are instantaneous; an unchanged state is a timeout. */
        nap_ns(timeout_ns < 1000000LL ? timeout_ns : 1000000LL);
        if (next) *next = st;
        return AAUDIO_ERROR_TIMEOUT;
    }
    if (next) *next = st;
    return AAUDIO_OK;
}

aaudio_result_t AAudioStream_write(AAudioStream *s, const void *buffer, int32_t frames,
                                   int64_t timeout_ns) {
    if (!buffer || frames < 0) return AAUDIO_ERROR_ILLEGAL_ARGUMENT;
    int64_t deadline = now_ns() + (timeout_ns > 0 ? timeout_ns : 0);
    const uint8_t *src = buffer;
    int32_t done = 0;

    pthread_mutex_lock(&g_mu);
    check_live(s);
    for (;;) {
        advance(s);
        if (s->info.state == AAUDIO_STREAM_STATE_DISCONNECTED) {
            pthread_mutex_unlock(&g_mu);
            return done > 0 ? done : AAUDIO_ERROR_DISCONNECTED;
        }
        if (s->info.state == AAUDIO_STREAM_STATE_CLOSED) mock_die("write after close");
        int64_t free_frames = (int64_t)s->info.buffer_size - pending_of(s);
        int64_t n = frames - done;
        if (n > free_frames) n = free_frames;
        while (n > 0) {
            int32_t cap = s->info.capacity;
            int64_t at = s->info.frames_written % cap;
            int64_t k = cap - at;
            if (k > n) k = n;
            memcpy(s->ring + (size_t)at * (size_t)s->frame_bytes,
                   src + (size_t)done * (size_t)s->frame_bytes, (size_t)k * (size_t)s->frame_bytes);
            s->info.frames_written += k;
            done += (int32_t)k;
            n -= k;
            s->starved = false;
        }
        if (pending_of(s) > s->info.max_pending) s->info.max_pending = pending_of(s);
        if (pending_of(s) > s->info.capacity) mock_die("ring overrun");
        if (done >= frames) break;
        int64_t t = now_ns();
        if (t >= deadline) break;
        int64_t wait = deadline - t;
        if (s->info.state == AAUDIO_STREAM_STATE_STARTED) {
            int64_t burst_ns = (int64_t)((double)s->info.burst * 1e9 /
                                         ((double)s->info.rate * g_cfg.speed));
            if (burst_ns < 100000) burst_ns = 100000;
            if (wait > burst_ns) wait = burst_ns;
        }
        pthread_mutex_unlock(&g_mu);
        nap_ns(wait);
        pthread_mutex_lock(&g_mu);
        check_live(s);
    }
    pthread_mutex_unlock(&g_mu);
    return done;
}

#define MOCK_GETTER(type, name, expr)                  \
    type name(AAudioStream *s) {                       \
        pthread_mutex_lock(&g_mu);                     \
        check_live(s);                                 \
        advance(s);                                    \
        type v = (expr);                               \
        pthread_mutex_unlock(&g_mu);                   \
        return v;                                      \
    }

MOCK_GETTER(int32_t, AAudioStream_getBufferSizeInFrames, s->info.buffer_size)
MOCK_GETTER(int32_t, AAudioStream_getFramesPerBurst, s->info.burst)
MOCK_GETTER(int32_t, AAudioStream_getBufferCapacityInFrames, s->info.capacity)
MOCK_GETTER(int32_t, AAudioStream_getXRunCount, s->info.xruns)
MOCK_GETTER(int32_t, AAudioStream_getSampleRate, s->info.rate)
MOCK_GETTER(int32_t, AAudioStream_getChannelCount, s->info.channels)
MOCK_GETTER(int32_t, AAudioStream_getDeviceId, s->info.device_id)
MOCK_GETTER(aaudio_format_t, AAudioStream_getFormat, s->info.format)
MOCK_GETTER(aaudio_sharing_mode_t, AAudioStream_getSharingMode, s->info.sharing)
MOCK_GETTER(aaudio_performance_mode_t, AAudioStream_getPerformanceMode, s->info.perf)
MOCK_GETTER(int64_t, AAudioStream_getFramesWritten, s->info.frames_written)
MOCK_GETTER(int64_t, AAudioStream_getFramesRead, s->info.frames_read)
MOCK_GETTER(aaudio_session_id_t, AAudioStream_getSessionId, 1000 + s->idx)

aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream *s, int32_t frames) {
    pthread_mutex_lock(&g_mu);
    check_live(s);
    advance(s);
    if (frames < 1) frames = 1;
    if (frames > s->info.capacity) frames = s->info.capacity;
    s->info.buffer_size = frames;
    if (s->set_calls++ == 0) {
        /* The first call is the client's initial sizing, not adaptive growth. */
        s->info.initial_buffer_size = frames;
        s->info.max_buffer_size = frames;
    }
    if (frames > s->info.max_buffer_size) s->info.max_buffer_size = frames;
    pthread_mutex_unlock(&g_mu);
    return frames;
}
