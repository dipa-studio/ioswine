/*
 * audio_helper.c - Android AAudio PCM playback helper for ioswine.
 *
 * Runs as a normal Android NDK ELF process (linking bionic + libaaudio.so)
 * outside the bionic-free iOS guest process. Serves framed ISWA v1 PCM
 * streams from libsystem_kernel/src/audio_bridge.c over an AF_UNIX
 * SOCK_SEQPACKET (default) or SOCK_STREAM socket.
 *
 * Cross-compile (Android API 29+, arm64):
 *   $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang \
 *     -std=c11 -O2 -Wall -Wextra -Werror -iquote libsystem_kernel/src \
 *     android/audio/audio_helper.c libsystem_kernel/src/audio_bridge.c \
 *     -laaudio -lm -o build/android/audio_helper
 *
 * Host tests (mock AAudio, plain + ASan/UBSan): android/audio/test_audio_helper.sh
 *
 * Usage on device:
 *   audio_helper --probe [--rate 48000] [--channels 2] [--format s16|f32] \
 *                        [--tone-ms 0] [--freq 440] [--low-latency]
 *   audio_helper --serve <socket_path> [--stream] [--once] [--max-sessions N]
 *                        [--max-clients N] [--allow-uid UID]... [--quiet]
 *
 * Serving model:
 *   - Every accepted connection is one ISWA session on its own thread with
 *     its own AAudio stream (AAudio mixes them), so AURemoteIO stop/restart,
 *     mpv `loadfile` reloads and overlapping units never wait on each other.
 *     CLOSE is acknowledged and ends that connection; the helper keeps
 *     listening on the same socket for the next one.
 *   - Peers are authenticated with SO_PEERCRED before any byte is read.
 *     Default allow list: root and the helper's own effective UID. Each
 *     --allow-uid replaces the default with an explicit list.
 *   - Output streams are primed before AAudioStream_requestStart(), padded
 *     with silence on DRAIN and paused once drained or idle, so normal
 *     start/stop/pause transitions do not register underruns. Real underruns
 *     emit AUDIO_EV_UNDERRUN and grow the AAudio buffer by one burst.
 *   - Route changes (headphones, Bluetooth, USB) are taken from the AAudio
 *     error callback or a DISCONNECTED write/state. The stream is rebuilt with
 *     the same negotiated format (AUDIO_EV_ROUTE_CHANGED) or retried with
 *     backoff while PCM is dropped (AUDIO_EV_DISCONNECTED); the session stays up.
 *
 * Focus / interruption signals while serving (applied to every session):
 *   SIGUSR1  Simulate/apply transient audio focus loss (pause AAudio + notify guest).
 *   SIGUSR2  Regain audio focus (resume AAudio + notify guest).
 *   SIGINT/SIGTERM/SIGHUP  Clean shutdown (stop/close AAudio, unlink socket).
 */
#define _GNU_SOURCE

#include <aaudio/AAudio.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "audio_bridge.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HELPER_STATE_WAIT_NS       500000000LL  /* 500 ms */
#define HELPER_STOP_WAIT_NS        200000000LL  /* 200 ms */
#define HELPER_WRITE_SLICE_NS      100000000LL  /* 100 ms per blocking AAudio write */
#define HELPER_WRITE_STALL_MS      2000         /* no progress at all -> AUDIO_ERR_TIMEOUT */
#define HELPER_IDLE_POLL_MS        50
#define HELPER_PLAY_POLL_MS        20
#define HELPER_PRIME_POLL_MS       10
#define HELPER_PRIME_IDLE_MS       30           /* start a partly primed stream after this gap */
#define HELPER_MAX_DRAIN_MS        5000
#define HELPER_DRAIN_STALL_MS      250
#define HELPER_MIN_BUFFER_MS       30           /* default AAudio buffer (jitter headroom) */
#define HELPER_MAX_BUFFER_MS       200          /* adaptive growth limit after underruns */
#define HELPER_REOPEN_MIN_MS       100
#define HELPER_REOPEN_MAX_MS       1000
#define HELPER_DEFAULT_MAX_CLIENTS 8
#define HELPER_MAX_CLIENTS_LIMIT   32
#define HELPER_MAX_ALLOWED_UIDS    16
#define HELPER_SOCKBUF_BYTES       262144

/* Positive session_write() results (AAudio errors are negative). */
#define HELPER_WR_FOCUS            1
#define HELPER_WR_STOPPED          2

/* Tunables (host tests shorten them). */
static int g_sock_timeout_ms = 2000;   /* per-message receive/send timeout */
static int g_open_timeout_ms = 10000;  /* connection must send OPEN within this */
static int g_idle_pause_ms = 200;      /* pause a drained stream after client silence */

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_focus_lost_gen = 0;
static volatile sig_atomic_t g_focus_gained_gen = 0;
static atomic_int g_serve_listening;   /* 1 while the listening socket is ready */

static void on_term_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_focus_lost_signal(int sig) {
    (void)sig;
    g_focus_lost_gen = (g_focus_lost_gen + 1) & 0x3fffffff;
}

static void on_focus_gained_signal(int sig) {
    (void)sig;
    g_focus_gained_gen = (g_focus_gained_gen + 1) & 0x3fffffff;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static void sleep_ms(int ms) {
    struct timespec ts;
    if (ms <= 0) return;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR && !g_stop) {}
}

/* ------------------------------------------------------------------ */
/* Format & enum conversions between ISWA wire and AAudio             */
/* ------------------------------------------------------------------ */

static aaudio_format_t wire_to_aaudio_format(uint32_t fmt) {
    switch (fmt) {
        case AUDIO_FMT_PCM_S16LE: return AAUDIO_FORMAT_PCM_I16;
        case AUDIO_FMT_PCM_F32LE: return AAUDIO_FORMAT_PCM_FLOAT;
        default: return AAUDIO_FORMAT_INVALID;
    }
}

static uint32_t aaudio_to_wire_format(aaudio_format_t fmt) {
    switch (fmt) {
        case AAUDIO_FORMAT_PCM_I16:   return AUDIO_FMT_PCM_S16LE;
        case AAUDIO_FORMAT_PCM_FLOAT: return AUDIO_FMT_PCM_F32LE;
        default: return 0u;
    }
}

static const char *format_name(uint32_t fmt) {
    switch (fmt) {
        case AUDIO_FMT_PCM_S16LE: return "s16le";
        case AUDIO_FMT_PCM_F32LE: return "f32le";
        default: return "unknown";
    }
}

static aaudio_usage_t wire_to_aaudio_usage(uint32_t usage) {
    switch (usage) {
        case AUDIO_USAGE_GAME:         return AAUDIO_USAGE_GAME;
        case AUDIO_USAGE_VOICE:        return AAUDIO_USAGE_VOICE_COMMUNICATION;
        case AUDIO_USAGE_SONIFICATION: return AAUDIO_USAGE_NOTIFICATION;
        case AUDIO_USAGE_MEDIA:
        default:                       return AAUDIO_USAGE_MEDIA;
    }
}

static aaudio_content_type_t wire_to_aaudio_content(uint32_t ct) {
    switch (ct) {
        case AUDIO_CONTENT_MOVIE:        return AAUDIO_CONTENT_TYPE_MOVIE;
        case AUDIO_CONTENT_SPEECH:       return AAUDIO_CONTENT_TYPE_SPEECH;
        case AUDIO_CONTENT_SONIFICATION: return AAUDIO_CONTENT_TYPE_SONIFICATION;
        case AUDIO_CONTENT_MUSIC:
        default:                         return AAUDIO_CONTENT_TYPE_MUSIC;
    }
}

static uint32_t aaudio_to_wire_sharing(aaudio_sharing_mode_t m) {
    return (m == AAUDIO_SHARING_MODE_EXCLUSIVE) ? AUDIO_SHARING_EXCLUSIVE
                                                : AUDIO_SHARING_SHARED;
}

static uint32_t aaudio_to_wire_perf(aaudio_performance_mode_t m) {
    switch (m) {
        case AAUDIO_PERFORMANCE_MODE_LOW_LATENCY:  return AUDIO_PERF_LOW_LATENCY;
        case AAUDIO_PERFORMANCE_MODE_POWER_SAVING: return AUDIO_PERF_POWER_SAVING;
        default:                                   return AUDIO_PERF_NONE;
    }
}

/* ------------------------------------------------------------------ */
/* Configuration                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    int   is_stream;
    int   max_sessions;     /* 0 = unlimited */
    int   max_clients;      /* concurrent sessions */
    int   quiet;
    int   n_allowed_uids;   /* 0 = root + own euid */
    uid_t allowed_uids[HELPER_MAX_ALLOWED_UIDS];
} helper_cfg_t;

static void helper_cfg_init(helper_cfg_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->max_clients = HELPER_DEFAULT_MAX_CLIENTS;
}

static bool helper_uid_allowed(const helper_cfg_t *cfg, uid_t uid) {
    if (cfg->n_allowed_uids <= 0) return uid == 0 || uid == geteuid();
    for (int i = 0; i < cfg->n_allowed_uids; i++) {
        if (cfg->allowed_uids[i] == uid) return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Session state                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    int                 id;
    int                 fd;              /* client socket, -1 for --probe */
    int                 is_stream;
    int                 quiet;

    AAudioStream       *stream;
    bool                opened;          /* OPEN accepted; params/format fixed */
    audio_open_params_t params;
    uint32_t            actual_rate;
    uint32_t            actual_channels;
    uint32_t            actual_format;
    uint32_t            frame_bytes;
    int32_t             device_id;
    int32_t             burst;
    int32_t             buffer_max;      /* adaptive growth limit (frames) */
    uint32_t            stream_state;    /* logical AUDIO_STATE_* reported to the guest */
    uint32_t            focus_state;
    bool                hw_started;      /* requestStart issued, not paused since */
    bool                want_play;       /* client wants playback (not PAUSE/FLUSH) */

    /* Totals preserved across route-change reopens */
    uint64_t            client_frames;   /* PCM frames accepted into AAudio */
    uint64_t            pad_frames;      /* helper-generated drain silence */
    uint64_t            dropped_frames;  /* PCM dropped while no device was available */
    uint64_t            hw_read_base;
    uint64_t            read_floor;      /* monotonic reported frames_read */
    uint32_t            xrun_base;
    int32_t             last_stream_xruns;

    int64_t             accepted_ms;
    int64_t             last_pcm_ms;
    int64_t             next_reopen_ms;
    int                 reopen_backoff_ms;
    bool                outage_error_sent;
    bool                focus_error_sent;
    bool                idle_paused;
    sig_atomic_t        seen_lost_gen;
    sig_atomic_t        seen_gained_gen;
    atomic_int          async_error;     /* set from the AAudio error callback thread */
} session_t;

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void slog(const session_t *s, const char *fmt, ...) {
    va_list ap;
    if (s->quiet) return;
    if (s->id > 0) {
        fprintf(stderr, "audio_helper: [#%d] ", s->id);
    } else {
        fputs("audio_helper: ", stderr);
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void session_init(session_t *s, int id, int fd, int is_stream, int quiet) {
    memset(s, 0, sizeof(*s));
    s->id = id;
    s->fd = fd;
    s->is_stream = is_stream;
    s->quiet = quiet;
    s->stream_state = AUDIO_STATE_CLOSED;
    s->focus_state = AUDIO_FOCUS_GAIN;
    s->accepted_ms = monotonic_ms();
    s->last_pcm_ms = s->accepted_ms;
    s->seen_lost_gen = g_focus_lost_gen;
    s->seen_gained_gen = g_focus_gained_gen;
    atomic_init(&s->async_error, 0);
}

static void on_aaudio_error(AAudioStream *stream, void *user, aaudio_result_t error) {
    session_t *s = (session_t *)user;
    (void)stream;
    /* Only flag it: AAudio forbids stop/close/reopen from this callback. */
    atomic_store(&s->async_error, error != AAUDIO_OK ? (int)error : (int)AAUDIO_ERROR_DISCONNECTED);
}

static int64_t stream_written(const session_t *s) {
    if (!s->stream) return 0;
    int64_t v = AAudioStream_getFramesWritten(s->stream);
    return v < 0 ? 0 : v;
}

static int64_t stream_read(const session_t *s) {
    if (!s->stream) return 0;
    int64_t v = AAudioStream_getFramesRead(s->stream);
    return v < 0 ? 0 : v;
}

static int64_t stream_pending(const session_t *s) {
    int64_t p = stream_written(s) - stream_read(s);
    return p > 0 ? p : 0;
}

static uint32_t session_xrun_count(const session_t *s) {
    int32_t cur = s->stream ? AAudioStream_getXRunCount(s->stream) : 0;
    if (cur < 0) cur = 0;
    return s->xrun_base + (uint32_t)cur;
}

/* Frames of guest PCM the device has consumed (excludes helper padding). */
static uint64_t session_frames_read(session_t *s) {
    uint64_t hw = s->hw_read_base + (uint64_t)stream_read(s);
    uint64_t v = (hw > s->pad_frames) ? hw - s->pad_frames : 0u;
    if (v > s->client_frames) v = s->client_frames;
    if (v < s->read_floor) v = s->read_floor;
    s->read_floor = v;
    return v;
}

static uint32_t session_wire_state(const session_t *s) {
    if (s->opened && !s->stream) return AUDIO_STATE_DISCONNECTED;
    return s->stream_state;
}

static void session_close_stream(session_t *s) {
    if (!s->stream) return;
    s->hw_read_base += (uint64_t)stream_read(s);
    s->xrun_base = session_xrun_count(s);
    aaudio_stream_state_t st = AAudioStream_getState(s->stream);
    if (st == AAUDIO_STREAM_STATE_STARTING || st == AAUDIO_STREAM_STATE_STARTED ||
        st == AAUDIO_STREAM_STATE_PAUSING || st == AAUDIO_STREAM_STATE_PAUSED) {
        if (AAudioStream_requestStop(s->stream) == AAUDIO_OK) {
            aaudio_stream_state_t next = AAUDIO_STREAM_STATE_UNKNOWN;
            (void)AAudioStream_waitForStateChange(s->stream, st, &next, HELPER_STOP_WAIT_NS);
        }
    }
    (void)AAudioStream_close(s->stream);
    s->stream = NULL;
    s->hw_started = false;
    s->last_stream_xruns = 0;
    atomic_store(&s->async_error, 0);
}

static aaudio_result_t wait_target_state(AAudioStream *stream,
                                         aaudio_stream_state_t transitional,
                                         aaudio_stream_state_t target,
                                         int64_t timeout_ns) {
    aaudio_stream_state_t cur = AAudioStream_getState(stream);
    aaudio_stream_state_t next = AAUDIO_STREAM_STATE_UNKNOWN;
    if (cur == target) return AAUDIO_OK;
    if (cur == AAUDIO_STREAM_STATE_DISCONNECTED) return AAUDIO_ERROR_DISCONNECTED;
    if (cur != transitional) return AAUDIO_ERROR_INVALID_STATE;
    aaudio_result_t r = AAudioStream_waitForStateChange(stream, cur, &next, timeout_ns);
    if (r != AAUDIO_OK) return r;
    if (next == target) return AAUDIO_OK;
    if (next == AAUDIO_STREAM_STATE_DISCONNECTED) return AAUDIO_ERROR_DISCONNECTED;
    cur = AAudioStream_getState(stream);
    if (cur == target) return AAUDIO_OK;
    if (cur == AAUDIO_STREAM_STATE_DISCONNECTED) return AAUDIO_ERROR_DISCONNECTED;
    return AAUDIO_ERROR_INVALID_STATE;
}

static int32_t round_up_frames(int32_t frames, int32_t burst) {
    if (burst <= 0 || frames <= 0) return frames;
    int64_t r = (((int64_t)frames + burst - 1) / burst) * burst;
    return r > INT32_MAX ? INT32_MAX : (int32_t)r;
}

typedef struct {
    aaudio_sharing_mode_t     sharing;
    aaudio_performance_mode_t perf;
} open_attempt_t;

static aaudio_result_t open_one_stream(session_t *s, const audio_open_params_t *p,
                                       const open_attempt_t *att, AAudioStream **out) {
    AAudioStreamBuilder *builder = NULL;
    aaudio_result_t res = AAudio_createStreamBuilder(&builder);
    if (res != AAUDIO_OK) return res;

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, (int32_t)p->sample_rate);
    AAudioStreamBuilder_setChannelCount(builder, (int32_t)p->channels);
    AAudioStreamBuilder_setFormat(builder, wire_to_aaudio_format(p->format));
    AAudioStreamBuilder_setSharingMode(builder, att->sharing);
    AAudioStreamBuilder_setPerformanceMode(builder, att->perf);
    AAudioStreamBuilder_setUsage(builder, wire_to_aaudio_usage(p->usage));
    AAudioStreamBuilder_setContentType(builder, wire_to_aaudio_content(p->content_type));
    AAudioStreamBuilder_setAllowedCapturePolicy(builder, AAUDIO_ALLOW_CAPTURE_BY_ALL);
    if (p->buffer_frames > 0u) {
        /* buffer_frames is clamped to <= 1 s, so doubling cannot overflow. */
        AAudioStreamBuilder_setBufferCapacityInFrames(builder, (int32_t)(p->buffer_frames * 2u));
    }
    AAudioStreamBuilder_setErrorCallback(builder, on_aaudio_error, s);

    res = AAudioStreamBuilder_openStream(builder, out);
    AAudioStreamBuilder_delete(builder);
    if (res == AAUDIO_OK && !*out) res = AAUDIO_ERROR_INTERNAL;
    return res;
}

static bool stream_matches(AAudioStream *st, const audio_open_params_t *p) {
    return AAudioStream_getSampleRate(st) == (int32_t)p->sample_rate &&
           AAudioStream_getChannelCount(st) == (int32_t)p->channels &&
           aaudio_to_wire_format(AAudioStream_getFormat(st)) == p->format;
}

static bool stream_usable(AAudioStream *st) {
    int32_t rate = AAudioStream_getSampleRate(st);
    int32_t ch = AAudioStream_getChannelCount(st);
    uint32_t fmt = aaudio_to_wire_format(AAudioStream_getFormat(st));
    return rate >= (int32_t)AUDIO_MIN_SAMPLE_RATE && rate <= (int32_t)AUDIO_MAX_SAMPLE_RATE &&
           ch >= (int32_t)AUDIO_MIN_CHANNELS && ch <= (int32_t)AUDIO_MAX_CHANNELS &&
           fmt != 0u;
}

/* Opens (but does not start) an AAudio output stream. Tries the requested
 * sharing/performance mode first, then shared, then shared without the
 * low-latency path. With must_match, only a stream of exactly the requested
 * rate/channels/format is accepted (route-change reopen: the guest keeps
 * sending the negotiated format). */
static aaudio_result_t open_aaudio_stream(session_t *s, const audio_open_params_t *p,
                                          bool must_match, audio_ready_info_t *ready_out) {
    bool want_exclusive = (p->open_flags & AUDIO_OPEN_FLAG_EXCLUSIVE) != 0u;
    bool want_low_lat = (p->open_flags & AUDIO_OPEN_FLAG_LOW_LATENCY) != 0u;
    aaudio_performance_mode_t perf = want_low_lat ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY
                                                  : AAUDIO_PERFORMANCE_MODE_NONE;
    open_attempt_t att[3];
    int n_att = 0;
    AAudioStream *stream = NULL;
    AAudioStream *fallback = NULL;
    aaudio_result_t last = AAUDIO_ERROR_INTERNAL;

    if (wire_to_aaudio_format(p->format) == AAUDIO_FORMAT_INVALID) {
        return AAUDIO_ERROR_INVALID_FORMAT;
    }
    att[n_att++] = (open_attempt_t){ want_exclusive ? AAUDIO_SHARING_MODE_EXCLUSIVE
                                                    : AAUDIO_SHARING_MODE_SHARED, perf };
    if (want_exclusive) att[n_att++] = (open_attempt_t){ AAUDIO_SHARING_MODE_SHARED, perf };
    if (perf != AAUDIO_PERFORMANCE_MODE_NONE) {
        att[n_att++] = (open_attempt_t){ AAUDIO_SHARING_MODE_SHARED, AAUDIO_PERFORMANCE_MODE_NONE };
    }

    for (int i = 0; i < n_att; i++) {
        AAudioStream *cand = NULL;
        aaudio_result_t res = open_one_stream(s, p, &att[i], &cand);
        if (res != AAUDIO_OK) {
            last = res;
            slog(s, "AAudio open attempt %d (%s, perf=%d) failed: %s\n", i + 1,
                 att[i].sharing == AAUDIO_SHARING_MODE_EXCLUSIVE ? "exclusive" : "shared",
                 (int)att[i].perf, AAudio_convertResultToText(res));
            continue;
        }
        if (!stream_usable(cand)) {
            last = AAUDIO_ERROR_INVALID_FORMAT;
            (void)AAudioStream_close(cand);
            continue;
        }
        if (stream_matches(cand, p)) {
            stream = cand;
            break;
        }
        slog(s, "AAudio attempt %d gave rate=%d ch=%d fmt=%d (wanted %u/%u/%s)\n", i + 1,
             (int)AAudioStream_getSampleRate(cand), (int)AAudioStream_getChannelCount(cand),
             (int)AAudioStream_getFormat(cand), p->sample_rate, p->channels,
             format_name(p->format));
        last = AAUDIO_ERROR_INVALID_FORMAT;
        if (!must_match && !fallback) {
            fallback = cand;
        } else {
            (void)AAudioStream_close(cand);
        }
    }
    if (stream) {
        if (fallback) (void)AAudioStream_close(fallback);
    } else if (fallback) {
        stream = fallback;  /* READY reports the actual format; the guest adopts it. */
    } else {
        return last != AAUDIO_OK ? last : AAUDIO_ERROR_INTERNAL;
    }

    int32_t actual_rate = AAudioStream_getSampleRate(stream);
    int32_t actual_ch = AAudioStream_getChannelCount(stream);
    uint32_t actual_wfmt = aaudio_to_wire_format(AAudioStream_getFormat(stream));
    int32_t burst = AAudioStream_getFramesPerBurst(stream);
    int32_t cap = AAudioStream_getBufferCapacityInFrames(stream);

    if (burst > 0 && cap > 0) {
        int32_t target;
        if (p->buffer_frames > 0u) {
            target = (int32_t)p->buffer_frames;
        } else {
            int32_t min_frames = (int32_t)(((int64_t)actual_rate * HELPER_MIN_BUFFER_MS) / 1000);
            target = want_low_lat ? burst * 2 : burst * 4;
            if (target < min_frames) target = min_frames;
        }
        target = round_up_frames(target, burst);
        if (target < burst * 2) target = burst * 2;
        if (target > cap) target = cap;
        (void)AAudioStream_setBufferSizeInFrames(stream, target);

        int32_t max_frames = round_up_frames(
            (int32_t)(((int64_t)actual_rate * HELPER_MAX_BUFFER_MS) / 1000), burst);
        if (max_frames < target) max_frames = target;
        if (max_frames > cap) max_frames = cap;
        s->buffer_max = max_frames;
    } else {
        s->buffer_max = cap > 0 ? cap : 0;
    }

    s->stream = stream;
    s->actual_rate = (uint32_t)actual_rate;
    s->actual_channels = (uint32_t)actual_ch;
    s->actual_format = actual_wfmt;
    s->frame_bytes = audio_bridge_frame_bytes(actual_wfmt, (uint32_t)actual_ch);
    s->burst = burst > 0 ? burst : 0;
    s->device_id = AAudioStream_getDeviceId(stream);
    s->hw_started = false;
    s->idle_paused = false;
    s->last_stream_xruns = AAudioStream_getXRunCount(stream);
    if (s->last_stream_xruns < 0) s->last_stream_xruns = 0;

    if (ready_out) {
        int32_t bsz = AAudioStream_getBufferSizeInFrames(stream);
        memset(ready_out, 0, sizeof(*ready_out));
        ready_out->status = AUDIO_ERR_NONE;
        ready_out->sample_rate = s->actual_rate;
        ready_out->channels = s->actual_channels;
        ready_out->format = s->actual_format;
        ready_out->frames_per_burst = burst > 0 ? (uint32_t)burst : 0u;
        ready_out->buffer_size_frames = bsz > 0 ? (uint32_t)bsz : 0u;
        ready_out->buffer_capacity_frames = cap > 0 ? (uint32_t)cap : 0u;
        ready_out->device_id = s->device_id;
        ready_out->sharing_mode = aaudio_to_wire_sharing(AAudioStream_getSharingMode(stream));
        ready_out->perf_mode = aaudio_to_wire_perf(AAudioStream_getPerformanceMode(stream));
    }
    return AAUDIO_OK;
}

/* ------------------------------------------------------------------ */
/* Socket framing helpers (SOCK_SEQPACKET & SOCK_STREAM)              */
/* ------------------------------------------------------------------ */

static int send_msg_flags(int fd, int is_stream, uint16_t type, uint32_t flags,
                          uint32_t seq, const uint8_t *payload, uint32_t len,
                          int send_flags) {
    uint8_t hdr[AUDIO_WIRE_HDR_SIZE];
    struct iovec iov[2];
    size_t iov_cnt = 1u;
    size_t total = AUDIO_WIRE_HDR_SIZE + len;
    size_t sent = 0;

    if (fd < 0) return -1;
    audio_wire_encode_hdr(hdr, type, flags, seq, len);
    iov[0].iov_base = hdr;
    iov[0].iov_len = AUDIO_WIRE_HDR_SIZE;
    if (payload && len > 0u) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = len;
        iov_cnt = 2u;
    }

    while (sent < total) {
        struct iovec cur[2];
        size_t cur_cnt = 0;
        size_t skip = sent;
        for (size_t i = 0; i < iov_cnt; i++) {
            if (skip >= iov[i].iov_len) {
                skip -= iov[i].iov_len;
                continue;
            }
            cur[cur_cnt].iov_base = (uint8_t *)iov[i].iov_base + skip;
            cur[cur_cnt].iov_len = iov[i].iov_len - skip;
            cur_cnt++;
            skip = 0;
        }
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = cur;
        mh.msg_iovlen = cur_cnt;
        ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL | send_flags);
        if (n < 0) {
            if (errno == EINTR && !g_stop) continue;
            return -1;  /* includes SO_SNDTIMEO expiry or EAGAIN on non-blocking event */
        }
        if (n == 0) return -1;
        sent += (size_t)n;
        if (!is_stream && sent != total) return -1;
    }
    return 0;
}

static int send_msg(int fd, int is_stream, uint16_t type, uint32_t flags,
                    uint32_t seq, const uint8_t *payload, uint32_t len) {
    return send_msg_flags(fd, is_stream, type, flags, seq, payload, len, 0);
}

static int send_ack(session_t *s, uint32_t seq) {
    uint8_t payload[AUDIO_WIRE_ACK_SIZE];
    audio_ack_info_t ack;
    memset(&ack, 0, sizeof(ack));
    ack.status = AUDIO_ERR_NONE;
    ack.stream_state = session_wire_state(s);
    ack.xrun_count = session_xrun_count(s);
    ack.focus_state = s->focus_state;
    ack.device_id = s->device_id;
    ack.frames_written = s->client_frames;
    ack.frames_read = session_frames_read(s);
    audio_wire_encode_ack(payload, &ack);
    return send_msg(s->fd, s->is_stream, AUDIO_MSG_ACK, AUDIO_FLAG_NONE, seq,
                    payload, AUDIO_WIRE_ACK_SIZE);
}

static int send_event(session_t *s, uint32_t kind) {
    uint8_t payload[AUDIO_WIRE_EVENT_SIZE];
    audio_event_info_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.event_kind = kind;
    ev.xrun_count = session_xrun_count(s);
    ev.device_id = s->device_id;
    ev.focus_state = s->focus_state;
    ev.frames_read = session_frames_read(s);
    audio_wire_encode_event(payload, &ev);
    /* For SOCK_SEQPACKET (atomic datagrams), never stall the AAudio write
     * loop if a client stops reading unsolicited events. */
    int extra_flags = s->is_stream ? 0 : MSG_DONTWAIT;
    return send_msg_flags(s->fd, s->is_stream, AUDIO_MSG_EVENT, AUDIO_FLAG_NONE, 0u,
                          payload, AUDIO_WIRE_EVENT_SIZE, extra_flags);
}

static int send_error_fd(int fd, int is_stream, uint32_t seq,
                         uint32_t code, int32_t detail, const char *text) {
    uint8_t payload[AUDIO_WIRE_ERROR_MIN_SIZE + AUDIO_WIRE_ERROR_MAX_TEXT];
    size_t plen = audio_wire_encode_error(payload, sizeof(payload), code, detail, text);
    return send_msg(fd, is_stream, AUDIO_MSG_ERROR, AUDIO_FLAG_NONE, seq,
                    payload, (uint32_t)plen);
}

static int send_error(session_t *s, uint32_t seq, uint32_t code, int32_t detail,
                      const char *text) {
    return send_error_fd(s->fd, s->is_stream, seq, code, detail, text);
}

/* Returns 1 complete, 0 clean EOF before any byte (when allowed) or stop,
 * -2 truncated (EOF or receive timeout mid-message), -1 socket error. */
static int recv_stream_exact(int fd, uint8_t *buf, size_t want, int allow_eof_at_zero) {
    size_t got = 0;
    while (got < want) {
        ssize_t n = recv(fd, buf + got, want - got, 0);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) {
            return (got == 0 && allow_eof_at_zero) ? 0 : -2;
        }
        if (errno == EINTR) {
            if (g_stop) return 0;
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return (got == 0 && allow_eof_at_zero) ? -1 : -2;
        }
        return -1;
    }
    return 1;
}

/* Receive one client message.
 * Returns:
 *   1  : message decoded into *hdr_out + payload_buf
 *   0  : clean client disconnect / stop signal
 *  <0  : wire error (AUDIO_ERR_* negated) */
static int recv_client_msg(int fd, int is_stream, audio_wire_hdr_t *hdr_out,
                           uint8_t *rx_buf, size_t rx_cap, uint8_t **payload_out) {
    if (!is_stream) {
        struct iovec iov = { rx_buf, rx_cap };
        struct msghdr mh;
        for (;;) {
            memset(&mh, 0, sizeof(mh));
            mh.msg_iov = &iov;
            mh.msg_iovlen = 1;
            ssize_t n = recvmsg(fd, &mh, MSG_TRUNC);
            if (n < 0) {
                if (errno == EINTR && !g_stop) continue;
                return 0;
            }
            if (n == 0) return 0;
            if ((mh.msg_flags & MSG_TRUNC) || (size_t)n > rx_cap) {
                return -(int)AUDIO_ERR_TRUNCATED;
            }
            uint32_t err = audio_wire_decode_hdr(rx_buf, (size_t)n, hdr_out);
            if (err != AUDIO_ERR_NONE) return -(int)err;
            if ((size_t)n != AUDIO_WIRE_HDR_SIZE + hdr_out->payload_bytes) {
                return -(int)AUDIO_ERR_TRUNCATED;
            }
            *payload_out = rx_buf + AUDIO_WIRE_HDR_SIZE;
            return 1;
        }
    }

    int r = recv_stream_exact(fd, rx_buf, AUDIO_WIRE_HDR_SIZE, 1);
    if (r == 0) return 0;
    if (r == -2) return -(int)AUDIO_ERR_TRUNCATED;
    if (r < 0) return 0;

    uint32_t err = audio_wire_decode_hdr(rx_buf, AUDIO_WIRE_HDR_SIZE, hdr_out);
    if (err != AUDIO_ERR_NONE) return -(int)err;
    if ((size_t)AUDIO_WIRE_HDR_SIZE + hdr_out->payload_bytes > rx_cap) {
        return -(int)AUDIO_ERR_BAD_HEADER;
    }
    if (hdr_out->payload_bytes > 0u) {
        r = recv_stream_exact(fd, rx_buf + AUDIO_WIRE_HDR_SIZE, hdr_out->payload_bytes, 0);
        if (r <= 0 && g_stop) return 0;
        if (r <= 0) return -(int)AUDIO_ERR_TRUNCATED;
    }
    *payload_out = rx_buf + AUDIO_WIRE_HDR_SIZE;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Playback control: priming, focus, underruns, route changes         */
/* ------------------------------------------------------------------ */

static aaudio_result_t session_start_hw(session_t *s) {
    if (!s->stream || s->hw_started) return AAUDIO_OK;
    aaudio_result_t r = AAudioStream_requestStart(s->stream);
    if (r != AAUDIO_OK) {
        slog(s, "AAudio requestStart failed: %s\n", AAudio_convertResultToText(r));
        if (r == AAUDIO_ERROR_DISCONNECTED) atomic_store(&s->async_error, (int)r);
        return r;
    }
    (void)wait_target_state(s->stream, AAUDIO_STREAM_STATE_STARTING,
                            AAUDIO_STREAM_STATE_STARTED, HELPER_STATE_WAIT_NS);
    s->hw_started = true;
    s->idle_paused = false;
    return AAUDIO_OK;
}

static aaudio_result_t session_pause_hw(session_t *s) {
    if (!s->stream || !s->hw_started) return AAUDIO_OK;
    aaudio_result_t r = AAudioStream_requestPause(s->stream);
    if (r != AAUDIO_OK) {
        slog(s, "AAudio requestPause failed: %s\n", AAudio_convertResultToText(r));
        if (r == AAUDIO_ERROR_DISCONNECTED) atomic_store(&s->async_error, (int)r);
        return r;
    }
    r = wait_target_state(s->stream, AAUDIO_STREAM_STATE_PAUSING,
                          AAUDIO_STREAM_STATE_PAUSED, HELPER_STATE_WAIT_NS);
    if (r != AAUDIO_OK) {
        slog(s, "AAudio pause did not reach PAUSED: %s\n", AAudio_convertResultToText(r));
        if (r == AAUDIO_ERROR_DISCONNECTED) atomic_store(&s->async_error, (int)r);
        return r;
    }
    s->hw_started = false;
    return AAUDIO_OK;
}

static bool session_can_play(const session_t *s) {
    return s->stream && s->want_play && s->focus_state == AUDIO_FOCUS_GAIN;
}

static int64_t session_start_threshold(const session_t *s) {
    int32_t b = s->stream ? AAudioStream_getBufferSizeInFrames(s->stream) : 0;
    if (b > 0) return b;
    return s->burst > 0 ? (int64_t)s->burst * 2 : 1;
}

/* Start only once data is buffered ("write to the stream to fill the buffer
 * before starting. Otherwise it will underflow", AAudio.h). */
static void session_maybe_start(session_t *s, bool force) {
    if (!session_can_play(s) || s->hw_started) return;
    int64_t pending = stream_pending(s);
    if (pending <= 0) return;
    if (force || pending >= session_start_threshold(s)) (void)session_start_hw(s);
}

static void session_handle_focus(session_t *s) {
    sig_atomic_t lost = g_focus_lost_gen;
    sig_atomic_t gained = g_focus_gained_gen;
    if (lost != s->seen_lost_gen) {
        s->seen_lost_gen = lost;
        if (s->opened && s->focus_state == AUDIO_FOCUS_GAIN) {
            session_pause_hw(s);
            s->focus_state = AUDIO_FOCUS_LOSS_TRANSIENT;
            s->stream_state = AUDIO_STATE_INTERRUPTED;
            s->focus_error_sent = false;
            slog(s, "focus lost (SIGUSR1): paused AAudio stream\n");
            (void)send_event(s, AUDIO_EV_FOCUS_LOST);
        }
    }
    if (gained != s->seen_gained_gen) {
        s->seen_gained_gen = gained;
        if (s->opened && s->focus_state != AUDIO_FOCUS_GAIN) {
            s->focus_state = AUDIO_FOCUS_GAIN;
            s->stream_state = s->want_play ? AUDIO_STATE_STARTED : AUDIO_STATE_PAUSED;
            session_maybe_start(s, true);
            slog(s, "focus regained (SIGUSR2): resumed AAudio stream\n");
            (void)send_event(s, AUDIO_EV_FOCUS_GAINED);
        }
    }
}

static void session_check_xrun(session_t *s) {
    if (!s->stream) return;
    int32_t cur = AAudioStream_getXRunCount(s->stream);
    if (cur <= s->last_stream_xruns) return;
    s->last_stream_xruns = cur;
    int32_t bs = AAudioStream_getBufferSizeInFrames(s->stream);
    if (bs > 0 && s->burst > 0 && bs < s->buffer_max) {
        int32_t nb = bs + s->burst;
        if (nb > s->buffer_max) nb = s->buffer_max;
        int32_t actual = AAudioStream_setBufferSizeInFrames(s->stream, nb);
        slog(s, "underrun (xruns=%u): AAudio buffer %d -> %d frames\n",
             session_xrun_count(s), (int)bs, (int)(actual > 0 ? actual : bs));
    }
    (void)send_event(s, AUDIO_EV_UNDERRUN);
}

/* Reopen on the current route with the negotiated format. */
static bool session_try_reopen(session_t *s, bool force) {
    int64_t now = monotonic_ms();
    if (s->stream || !s->opened) return s->stream != NULL;
    if (!force && now < s->next_reopen_ms) return false;

    audio_open_params_t p = s->params;
    p.sample_rate = s->actual_rate;
    p.channels = s->actual_channels;
    p.format = s->actual_format;
    int32_t old_dev = s->device_id;
    aaudio_result_t r = open_aaudio_stream(s, &p, true, NULL);
    if (r != AAUDIO_OK) {
        s->reopen_backoff_ms = s->reopen_backoff_ms > 0 ? s->reopen_backoff_ms * 2
                                                        : HELPER_REOPEN_MIN_MS;
        if (s->reopen_backoff_ms > HELPER_REOPEN_MAX_MS) s->reopen_backoff_ms = HELPER_REOPEN_MAX_MS;
        s->next_reopen_ms = now + s->reopen_backoff_ms;
        slog(s, "AAudio rebuild failed: %s (retry in %d ms)\n",
             AAudio_convertResultToText(r), s->reopen_backoff_ms);
        return false;
    }
    s->reopen_backoff_ms = 0;
    s->next_reopen_ms = 0;
    s->outage_error_sent = false;
    if (s->focus_state != AUDIO_FOCUS_GAIN) {
        s->stream_state = AUDIO_STATE_INTERRUPTED;
    } else {
        s->stream_state = s->want_play ? AUDIO_STATE_STARTED : AUDIO_STATE_PAUSED;
    }
    slog(s, "AAudio stream rebuilt: device_id %d -> %d (rate=%u ch=%u)\n",
         (int)old_dev, (int)s->device_id, s->actual_rate, s->actual_channels);
    (void)send_event(s, AUDIO_EV_ROUTE_CHANGED);
    return true;
}

static void session_handle_disconnect(session_t *s, int err) {
    slog(s, "AAudio stream disconnected (device_id=%d, %s), attempting rebuild\n",
         (int)s->device_id, AAudio_convertResultToText(err));
    session_close_stream(s);
    s->reopen_backoff_ms = 0;
    if (!session_try_reopen(s, true)) {
        (void)send_event(s, AUDIO_EV_DISCONNECTED);
    }
}

static void session_check_async(session_t *s) {
    if (!s->opened) return;
    if (!s->stream) {
        if (!g_stop) (void)session_try_reopen(s, false);
        return;
    }
    int err = atomic_exchange(&s->async_error, 0);
    if (err == 0 && AAudioStream_getState(s->stream) == AAUDIO_STREAM_STATE_DISCONNECTED) {
        err = AAUDIO_ERROR_DISCONNECTED;
    }
    if (err != 0) session_handle_disconnect(s, err);
}

/* Write guest PCM (or drain padding). Primes a stopped stream without
 * blocking and starts it once the buffer is full or the start threshold is
 * reached. Returns AAUDIO_OK, a negative AAudio error, or HELPER_WR_*. */
static aaudio_result_t session_write(session_t *s, const uint8_t *data, uint32_t frames,
                                     bool is_pad, uint32_t *done_out) {
    uint32_t done = 0;
    int64_t stall_start = -1;
    aaudio_result_t rc = AAUDIO_OK;

    while (done < frames) {
        if (g_stop) { rc = HELPER_WR_STOPPED; break; }
        if (!is_pad) session_handle_focus(s);
        if (!s->stream) { rc = AAUDIO_ERROR_DISCONNECTED; break; }
        if (atomic_load(&s->async_error) != 0) { rc = AAUDIO_ERROR_DISCONNECTED; break; }
        if (s->focus_state != AUDIO_FOCUS_GAIN) { rc = HELPER_WR_FOCUS; break; }

        int64_t timeout = s->hw_started ? HELPER_WRITE_SLICE_NS : 0;
        aaudio_result_t w = AAudioStream_write(s->stream, data + (size_t)done * s->frame_bytes,
                                               (int32_t)(frames - done), timeout);
        if (w < 0) {
            rc = w;
            if (w == AAUDIO_ERROR_DISCONNECTED) atomic_store(&s->async_error, (int)w);
            break;
        }
        if (w > 0) {
            uint32_t n = (uint32_t)w;
            if (n > frames - done) n = frames - done;
            done += n;
            if (is_pad) s->pad_frames += n; else s->client_frames += n;
            stall_start = -1;
        }
        if (done >= frames) break;

        if (!s->hw_started) {
            /* Buffer full while priming: start the device and keep writing. */
            if (!s->want_play) s->want_play = true;
            aaudio_result_t sr = session_start_hw(s);
            if (sr != AAUDIO_OK) { rc = sr; break; }
            continue;
        }
        if (w == 0) {
            if (atomic_load(&s->async_error) != 0 ||
                AAudioStream_getState(s->stream) == AAUDIO_STREAM_STATE_DISCONNECTED) {
                rc = AAUDIO_ERROR_DISCONNECTED;
                atomic_store(&s->async_error, (int)rc);
                break;
            }
            int64_t now = monotonic_ms();
            if (stall_start < 0) {
                stall_start = now;
            } else if (now - stall_start >= HELPER_WRITE_STALL_MS) {
                rc = AAUDIO_ERROR_TIMEOUT;
                break;
            }
        }
    }
    if (done_out) *done_out = done;
    if (!s->hw_started) session_maybe_start(s, false);
    return rc;
}

static void session_write_padding(session_t *s, uint32_t frames) {
    static const uint8_t zeros[4096];
    if (!s->stream || s->frame_bytes == 0u || s->frame_bytes > sizeof(zeros)) return;
    uint32_t per = (uint32_t)(sizeof(zeros) / s->frame_bytes);
    while (frames > 0u) {
        uint32_t n = frames > per ? per : frames;
        aaudio_result_t w = AAudioStream_write(s->stream, zeros, (int32_t)n, 0);
        if (w <= 0) break;
        s->pad_frames += (uint64_t)w;
        frames -= (uint32_t)w;
        if ((uint32_t)w < n) break;
    }
}

/* Plays out buffered guest PCM. Pads a little silence behind it so the device
 * never runs dry at the end, then pauses once everything was heard.
 * Returns 1 drained, 0 not drained (deadline/focus/route), -1 client hung up. */
static int session_drain(session_t *s) {
    if (!s->stream) return 0;
    if (!session_can_play(s) || stream_pending(s) <= 0) {
        return stream_pending(s) <= 0 ? 1 : 0;
    }
    if (!s->hw_started && session_start_hw(s) != AAUDIO_OK) return 0;

    int64_t end_mark = stream_written(s);
    int64_t read_now = stream_read(s);
    int64_t pending = end_mark > read_now ? end_mark - read_now : 0;
    int64_t pad_target = s->burst > 0 ? (int64_t)s->burst * 2 : 0;
    int64_t pad_min = ((int64_t)s->actual_rate * HELPER_MIN_BUFFER_MS) / 1000;
    if (pad_target < pad_min) pad_target = pad_min;
    /* Same jitter tolerance as steady playback: keep the buffer full. */
    if (pad_target < session_start_threshold(s)) pad_target = session_start_threshold(s);

    int64_t est_ms = s->actual_rate > 0u ? (pending * 1000LL) / (int64_t)s->actual_rate : 0;
    int64_t budget_ms = est_ms + 300LL;
    if (budget_ms > HELPER_MAX_DRAIN_MS) budget_ms = HELPER_MAX_DRAIN_MS;
    int64_t start = monotonic_ms();
    int64_t deadline = start + budget_ms;
    int64_t last_progress_ms = start;
    int64_t last_read = read_now;
    int result = 0;

    while (!g_stop) {
        session_handle_focus(s);
        if (!s->hw_started || !s->stream) break;
        if (atomic_load(&s->async_error) != 0 ||
            AAudioStream_getState(s->stream) == AAUDIO_STREAM_STATE_DISCONNECTED) {
            session_check_async(s);
            break;
        }
        read_now = stream_read(s);
        if (read_now >= end_mark) { result = 1; break; }
        /* Keep silence queued behind the guest's last frame as room frees up,
         * so the device never starves before the pause below. */
        int64_t written_now = stream_written(s);
        int64_t padded = written_now - end_mark;
        if (padded < pad_target) session_write_padding(s, (uint32_t)(pad_target - padded));
        int64_t now = monotonic_ms();
        if (read_now > last_read) {
            last_read = read_now;
            last_progress_ms = now;
        } else if (now - last_progress_ms >= HELPER_DRAIN_STALL_MS) {
            break;  /* hardware stopped advancing; do not hang drain */
        }
        if (now >= deadline) break;

        if (s->fd >= 0) {
            struct pollfd pfd = { .fd = s->fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, 5);
            if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) return -1;
        } else {
            sleep_ms(5);
        }
    }
    if (result == 1) {
        if (s->read_floor < s->client_frames) s->read_floor = s->client_frames;
        if (session_pause_hw(s) == AAUDIO_OK && s->stream) {
            /* Drop the leftover padding so the next PCM starts without extra latency. */
            if (AAudioStream_requestFlush(s->stream) == AAUDIO_OK) {
                (void)wait_target_state(s->stream, AAUDIO_STREAM_STATE_FLUSHING,
                                        AAUDIO_STREAM_STATE_FLUSHED, HELPER_STATE_WAIT_NS);
            }
            s->idle_paused = true;
        }
    }
    return result;
}

static void session_idle(session_t *s) {
    session_handle_focus(s);
    session_check_async(s);
    if (!s->stream) return;
    int64_t now = monotonic_ms();
    if (!s->hw_started) {
        if (session_can_play(s) && !s->idle_paused && stream_pending(s) > 0 &&
            now - s->last_pcm_ms >= HELPER_PRIME_IDLE_MS) {
            (void)session_start_hw(s);
        }
    } else if (stream_pending(s) == 0 && now - s->last_pcm_ms >= g_idle_pause_ms) {
        session_check_xrun(s);
        if (session_pause_hw(s) == AAUDIO_OK) {
            s->idle_paused = true;
            slog(s, "client idle: paused drained AAudio stream\n");
        }
    }
    session_check_xrun(s);
}

static int session_poll_timeout(const session_t *s) {
    if (!s->opened) return HELPER_IDLE_POLL_MS;
    if (!s->stream) return HELPER_IDLE_POLL_MS;
    if (!s->hw_started && stream_pending(s) > 0) return HELPER_PRIME_POLL_MS;
    if (s->hw_started) return HELPER_PLAY_POLL_MS;
    return HELPER_IDLE_POLL_MS;
}

/* ------------------------------------------------------------------ */
/* Client message handlers                                            */
/* ------------------------------------------------------------------ */

static int handle_open(session_t *s, const audio_wire_hdr_t *hdr, const uint8_t *payload) {
    audio_open_params_t params;
    audio_ready_info_t ready;
    uint8_t rep[AUDIO_WIRE_READY_SIZE];

    if (s->opened) {
        (void)send_error(s, hdr->seq, AUDIO_ERR_ALREADY_OPEN, 0, "stream already open");
        return 0;
    }
    uint32_t dec_err = audio_wire_decode_open(payload, hdr->payload_bytes, &params);
    if (dec_err != AUDIO_ERR_NONE) {
        (void)send_error(s, hdr->seq, dec_err, 0, "invalid OPEN parameters");
        return 0;
    }
    if (params.buffer_frames > params.sample_rate) params.buffer_frames = params.sample_rate;

    aaudio_result_t ar = open_aaudio_stream(s, &params, false, &ready);
    if (ar != AAUDIO_OK) {
        slog(s, "open failed rate=%u ch=%u fmt=%s: %s\n", params.sample_rate,
             params.channels, format_name(params.format), AAudio_convertResultToText(ar));
        (void)send_error(s, hdr->seq, AUDIO_ERR_AAUDIO_OPEN, (int32_t)ar,
                         AAudio_convertResultToText(ar));
        return 0;
    }
    s->params = params;
    s->opened = true;
    s->want_play = true;
    s->stream_state = AUDIO_STATE_STARTED;
    s->last_pcm_ms = monotonic_ms();
    slog(s, "open ok rate=%u ch=%u fmt=%s device_id=%d burst=%u buf=%u cap=%u sharing=%u perf=%u\n",
         ready.sample_rate, ready.channels, format_name(ready.format), (int)ready.device_id,
         ready.frames_per_burst, ready.buffer_size_frames, ready.buffer_capacity_frames,
         ready.sharing_mode, ready.perf_mode);
    audio_wire_encode_ready(rep, &ready);
    return send_msg(s->fd, s->is_stream, AUDIO_MSG_READY, AUDIO_FLAG_NONE,
                    hdr->seq, rep, AUDIO_WIRE_READY_SIZE) == 0 ? 0 : -1;
}

static int handle_pcm(session_t *s, const audio_wire_hdr_t *hdr, const uint8_t *payload) {
    bool want_ack = (hdr->flags & AUDIO_FLAG_WANT_ACK) != 0u;
    audio_pcm_hdr_t ph;

    if (!s->opened) {
        (void)send_error(s, hdr->seq, AUDIO_ERR_NOT_OPEN, 0, "stream not open");
        return 0;
    }
    uint32_t err = audio_wire_decode_pcm_hdr(payload, hdr->payload_bytes, s->frame_bytes, &ph);
    if (err != AUDIO_ERR_NONE) {
        (void)send_error(s, hdr->seq, err, 0, "invalid PCM header or unaligned frame count");
        return -1;
    }
    s->last_pcm_ms = monotonic_ms();
    s->idle_paused = false;

    session_handle_focus(s);
    if (s->focus_state != AUDIO_FOCUS_GAIN) {
        s->dropped_frames += ph.frames;
        /* Streaming clients get one error per interruption, not one per chunk. */
        if (want_ack || !s->focus_error_sent) {
            (void)send_error(s, hdr->seq, AUDIO_ERR_FOCUS_LOST, 0, "audio focus lost");
            s->focus_error_sent = true;
        }
        return 0;
    }
    session_check_async(s);
    s->want_play = true;
    if (s->stream_state == AUDIO_STATE_PAUSED || s->stream_state == AUDIO_STATE_FLUSHED ||
        s->stream_state == AUDIO_STATE_DISCONNECTED) {
        s->stream_state = AUDIO_STATE_STARTED;
    }

    const uint8_t *pcm = payload + AUDIO_WIRE_PCM_HDR_SIZE;
    uint32_t remaining = ph.frames;
    int rebuilds = 0;
    while (remaining > 0u) {
        if (!s->stream) {
            s->dropped_frames += remaining;
            if (want_ack || !s->outage_error_sent) {
                (void)send_error(s, hdr->seq, AUDIO_ERR_DISCONNECTED, 0,
                                 "audio device unavailable; PCM dropped");
                s->outage_error_sent = true;
            }
            return 0;
        }
        uint32_t done = 0;
        aaudio_result_t r = session_write(s, pcm, remaining, false, &done);
        pcm += (size_t)done * s->frame_bytes;
        remaining -= done;
        if (r == AAUDIO_OK) break;
        if (r == HELPER_WR_STOPPED) return -1;
        if (r == HELPER_WR_FOCUS) {
            s->dropped_frames += remaining;
            (void)send_error(s, hdr->seq, AUDIO_ERR_FOCUS_LOST, 0, "audio focus lost during write");
            s->focus_error_sent = true;
            return 0;
        }
        if (r == AAUDIO_ERROR_TIMEOUT) {
            s->dropped_frames += remaining;
            (void)send_error(s, hdr->seq, AUDIO_ERR_TIMEOUT, 0, "AAudio write timed out");
            return 0;
        }
        if (r == AAUDIO_ERROR_DISCONNECTED && rebuilds++ < 2) {
            atomic_store(&s->async_error, 0);
            session_handle_disconnect(s, r);
            continue;
        }
        s->dropped_frames += remaining;
        (void)send_error(s, hdr->seq, r == AAUDIO_ERROR_DISCONNECTED ? AUDIO_ERR_DISCONNECTED
                                                                     : AUDIO_ERR_AAUDIO_WRITE,
                         (int32_t)r, AAudio_convertResultToText(r));
        return 0;
    }

    session_check_xrun(s);
    if (want_ack && send_ack(s, hdr->seq) != 0) return -1;
    return 0;
}

static int handle_drain(session_t *s, uint32_t seq) {
    if (!s->opened) {
        (void)send_error(s, seq, AUDIO_ERR_NOT_OPEN, 0, "stream not open");
        return 0;
    }
    session_handle_focus(s);
    session_check_async(s);
    if (!s->stream) {
        (void)send_error(s, seq, AUDIO_ERR_DISCONNECTED, 0, "audio device unavailable");
        return 0;
    }
    if (session_drain(s) < 0) return -1;
    session_check_xrun(s);
    return send_ack(s, seq) == 0 ? 0 : -1;
}

static int handle_control(session_t *s, const audio_wire_hdr_t *hdr) {
    const char *what = hdr->type == AUDIO_MSG_FLUSH ? "FLUSH" :
                       hdr->type == AUDIO_MSG_PAUSE ? "PAUSE" :
                       hdr->type == AUDIO_MSG_RESUME ? "RESUME" : "STATUS";
    char text[48];
    if (hdr->payload_bytes != 0u) {
        snprintf(text, sizeof(text), "%s expects empty payload", what);
        (void)send_error(s, hdr->seq, AUDIO_ERR_BAD_HEADER, 0, text);
        return -1;
    }
    if (!s->opened) {
        snprintf(text, sizeof(text), "cannot %s: stream not open", what);
        (void)send_error(s, hdr->seq, AUDIO_ERR_NOT_OPEN, 0, text);
        return 0;
    }
    session_handle_focus(s);
    session_check_async(s);

    switch (hdr->type) {
        case AUDIO_MSG_FLUSH: {
            aaudio_result_t fr = session_pause_hw(s);
            if (fr == AAUDIO_OK && s->stream) {
                fr = AAudioStream_requestFlush(s->stream);
                if (fr == AAUDIO_OK) {
                    fr = wait_target_state(s->stream, AAUDIO_STREAM_STATE_FLUSHING,
                                           AAUDIO_STREAM_STATE_FLUSHED, HELPER_STATE_WAIT_NS);
                }
                if (fr == AAUDIO_ERROR_DISCONNECTED) {
                    atomic_store(&s->async_error, (int)fr);
                }
            }
            if (fr != AAUDIO_OK) {
                uint32_t code = (fr == AAUDIO_ERROR_TIMEOUT) ? AUDIO_ERR_TIMEOUT
                              : (fr == AAUDIO_ERROR_DISCONNECTED) ? AUDIO_ERR_DISCONNECTED
                              : AUDIO_ERR_INTERNAL;
                (void)send_error(s, hdr->seq, code, (int32_t)fr,
                                 AAudio_convertResultToText(fr));
                return 0;
            }
            s->want_play = false;
            if (s->focus_state == AUDIO_FOCUS_GAIN) s->stream_state = AUDIO_STATE_FLUSHED;
            break;
        }
        case AUDIO_MSG_PAUSE: {
            aaudio_result_t pr = session_pause_hw(s);
            if (pr != AAUDIO_OK) {
                uint32_t code = (pr == AAUDIO_ERROR_TIMEOUT) ? AUDIO_ERR_TIMEOUT
                              : (pr == AAUDIO_ERROR_DISCONNECTED) ? AUDIO_ERR_DISCONNECTED
                              : AUDIO_ERR_INTERNAL;
                (void)send_error(s, hdr->seq, code, (int32_t)pr,
                                 AAudio_convertResultToText(pr));
                return 0;
            }
            s->want_play = false;
            if (s->focus_state == AUDIO_FOCUS_GAIN) s->stream_state = AUDIO_STATE_PAUSED;
            break;
        }
        case AUDIO_MSG_RESUME:
            if (s->focus_state != AUDIO_FOCUS_GAIN) {
                (void)send_error(s, hdr->seq, AUDIO_ERR_FOCUS_LOST, 0,
                                 "cannot resume while focus lost");
                return 0;
            }
            s->want_play = true;
            s->stream_state = AUDIO_STATE_STARTED;
            session_maybe_start(s, true);
            break;
        default: /* STATUS */
            if (s->stream) {
                s->device_id = AAudioStream_getDeviceId(s->stream);
                session_check_xrun(s);
            }
            break;
    }
    return send_ack(s, hdr->seq) == 0 ? 0 : -1;
}

static void serve_client(int client_fd, int id, const helper_cfg_t *cfg) {
    uint8_t *rx_buf = malloc(AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES);
    session_t *s = malloc(sizeof(*s));
    if (!rx_buf || !s) {
        free(rx_buf);
        free(s);
        return;
    }
    session_init(s, id, client_fd, cfg->is_stream, cfg->quiet);

    while (!g_stop) {
        session_handle_focus(s);

        struct pollfd pfd = { .fd = client_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, session_poll_timeout(s));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            if (!s->opened && monotonic_ms() - s->accepted_ms >= g_open_timeout_ms) {
                slog(s, "no OPEN within %d ms, closing\n", g_open_timeout_ms);
                break;
            }
            session_idle(s);
            continue;
        }

        audio_wire_hdr_t hdr;
        uint8_t *payload = NULL;
        int rr = recv_client_msg(client_fd, cfg->is_stream, &hdr, rx_buf,
                                 AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES, &payload);
        if (rr == 0) break; /* clean EOF */
        if (rr < 0) {
            uint32_t err_code = (uint32_t)(-rr);
            slog(s, "malformed wire frame (error %u), closing\n", err_code);
            (void)send_error(s, 0u, err_code, 0, "malformed wire frame");
            break;
        }

        int hr = 0;
        switch (hdr.type) {
            case AUDIO_MSG_OPEN:
                hr = handle_open(s, &hdr, payload);
                break;
            case AUDIO_MSG_PCM:
                hr = handle_pcm(s, &hdr, payload);
                break;
            case AUDIO_MSG_DRAIN:
                if (hdr.payload_bytes != 0u) {
                    (void)send_error(s, hdr.seq, AUDIO_ERR_BAD_HEADER, 0,
                                     "DRAIN expects empty payload");
                    hr = -1;
                    break;
                }
                hr = handle_drain(s, hdr.seq);
                break;
            case AUDIO_MSG_FLUSH:
            case AUDIO_MSG_PAUSE:
            case AUDIO_MSG_RESUME:
            case AUDIO_MSG_STATUS:
                hr = handle_control(s, &hdr);
                break;
            case AUDIO_MSG_CLOSE: {
                /* Acknowledge before tearing AAudio down so the client's short
                 * CLOSE wait never races the stop/close latency. */
                s->stream_state = AUDIO_STATE_CLOSED;
                uint8_t payload_ack[AUDIO_WIRE_ACK_SIZE];
                audio_ack_info_t ack;
                memset(&ack, 0, sizeof(ack));
                ack.stream_state = AUDIO_STATE_CLOSED;
                ack.xrun_count = session_xrun_count(s);
                ack.focus_state = s->focus_state;
                ack.device_id = s->device_id;
                ack.frames_written = s->client_frames;
                ack.frames_read = session_frames_read(s);
                audio_wire_encode_ack(payload_ack, &ack);
                (void)send_msg(client_fd, cfg->is_stream, AUDIO_MSG_ACK, AUDIO_FLAG_NONE,
                               hdr.seq, payload_ack, AUDIO_WIRE_ACK_SIZE);
                hr = -1;
                break;
            }
            default:
                (void)send_error(s, hdr.seq, AUDIO_ERR_BAD_HEADER, 0,
                                 "unsupported client message type");
                hr = -1;
                break;
        }
        if (hr != 0) break;
    }

    slog(s, "session ended written=%llu read=%llu dropped=%llu xruns=%u\n",
         (unsigned long long)s->client_frames,
         (unsigned long long)session_frames_read(s),
         (unsigned long long)s->dropped_frames, session_xrun_count(s));
    session_close_stream(s);
    free(rx_buf);
    free(s);
}

/* ------------------------------------------------------------------ */
/* --probe mode (stream creation, routing & optional audible tone)    */
/* ------------------------------------------------------------------ */

static void probe_print_ok(session_t *s, const audio_ready_info_t *ready) {
    int32_t session_id = AAudioStream_getSessionId(s->stream);
    aaudio_stream_state_t st = AAudioStream_getState(s->stream);
    printf("audio_helper: probe OK device_id=%d rate=%u channels=%u format=%s "
           "burst=%u buf=%u cap=%u sharing=%u perf=%u session_id=%d state=%s\n",
           (int)ready->device_id, ready->sample_rate, ready->channels,
           format_name(ready->format), ready->frames_per_burst,
           (unsigned)AAudioStream_getBufferSizeInFrames(s->stream),
           ready->buffer_capacity_frames, ready->sharing_mode, ready->perf_mode,
           (int)session_id, AAudio_convertStreamStateToText(st));
    fflush(stdout);
}

static int run_probe(uint32_t rate, uint32_t channels, uint32_t format,
                     int tone_ms, double freq_hz, bool low_latency) {
    audio_open_params_t params;
    audio_ready_info_t ready;
    session_t *s = malloc(sizeof(*s));
    if (!s) return 1;
    session_init(s, 0, -1, 0, 0);

    memset(&params, 0, sizeof(params));
    params.sample_rate = rate;
    params.channels = channels;
    params.format = format;
    params.usage = AUDIO_USAGE_MEDIA;
    params.content_type = AUDIO_CONTENT_MUSIC;
    params.open_flags = low_latency ? AUDIO_OPEN_FLAG_LOW_LATENCY : 0u;

    if (audio_bridge_validate_open(&params) != AUDIO_ERR_NONE) {
        fprintf(stderr, "audio_helper: probe invalid params (rate=%u ch=%u fmt=%u)\n",
                rate, channels, format);
        free(s);
        return 2;
    }

    aaudio_result_t res = open_aaudio_stream(s, &params, false, &ready);
    if (res != AAUDIO_OK) {
        fprintf(stderr, "audio_helper: probe FAILED openStream: %s (%d)\n",
                AAudio_convertResultToText(res), (int)res);
        free(s);
        return 1;
    }
    s->params = params;
    s->opened = true;
    s->want_play = true;
    s->stream_state = AUDIO_STATE_STARTED;

    int rc = 0;
    if (tone_ms <= 0) {
        res = session_start_hw(s);
        if (res != AAUDIO_OK) {
            fprintf(stderr, "audio_helper: probe FAILED requestStart: %s (%d)\n",
                    AAudio_convertResultToText(res), (int)res);
            rc = 1;
        } else {
            probe_print_ok(s, &ready);
        }
    } else {
        uint64_t total_frames = ((uint64_t)ready.sample_rate * (uint64_t)tone_ms) / 1000u;
        uint32_t chunk_frames = ready.frames_per_burst > 0u ? ready.frames_per_burst * 2u : 960u;
        if (chunk_frames > 4096u) chunk_frames = 4096u;
        uint8_t *buf = calloc(chunk_frames, s->frame_bytes);
        uint64_t produced = 0;
        uint64_t fade_frames = (uint64_t)ready.sample_rate / 200u; /* 5 ms envelope */
        bool printed = false;
        if (fade_frames * 2u > total_frames) fade_frames = total_frames / 2u;
        if (!buf) rc = 1;

        while (rc == 0 && produced < total_frames && !g_stop) {
            uint32_t n = (uint32_t)((total_frames - produced > chunk_frames)
                                        ? chunk_frames
                                        : (total_frames - produced));
            for (uint32_t i = 0; i < n; i++) {
                uint64_t idx = produced + i;
                double env = 1.0;
                if (fade_frames > 0u) {
                    if (idx < fade_frames) {
                        env = (double)idx / (double)fade_frames;
                    } else if (idx >= total_frames - fade_frames) {
                        env = (double)(total_frames - idx) / (double)fade_frames;
                    }
                }
                double v = 0.25 * env *
                           sin(2.0 * M_PI * freq_hz * (double)idx / (double)ready.sample_rate);
                if (ready.format == AUDIO_FMT_PCM_S16LE) {
                    int16_t sv = (int16_t)(v * 32767.0);
                    int16_t *dst = (int16_t *)(void *)buf + (size_t)i * ready.channels;
                    for (uint32_t c = 0; c < ready.channels; c++) dst[c] = sv;
                } else {
                    float fv = (float)v;
                    float *dst = (float *)(void *)buf + (size_t)i * ready.channels;
                    for (uint32_t c = 0; c < ready.channels; c++) dst[c] = fv;
                }
            }
            uint32_t done = 0;
            aaudio_result_t w = session_write(s, buf, n, false, &done);
            produced += done;
            if (w != AAUDIO_OK && w != HELPER_WR_STOPPED) {
                fprintf(stderr, "audio_helper: probe tone write failed: %s (%d)\n",
                        w < 0 ? AAudio_convertResultToText(w) : "interrupted", (int)w);
                rc = 1;
            }
            if (!printed && s->hw_started) {
                probe_print_ok(s, &ready);
                printed = true;
            }
        }
        if (rc == 0) {
            int dr = session_drain(s);
            if (!printed) probe_print_ok(s, &ready);
            printf("audio_helper: tone done freq=%.1fHz ms=%d written=%llu read=%llu xruns=%u drained=%d\n",
                   freq_hz, tone_ms, (unsigned long long)s->client_frames,
                   (unsigned long long)session_frames_read(s), session_xrun_count(s),
                   dr == 1 ? 1 : 0);
        }
        free(buf);
    }

    session_close_stream(s);
    free(s);
    return rc;
}

/* ------------------------------------------------------------------ */
/* --serve mode                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int         fd;
    bool        is_abstract;
    bool        have_inode;
    dev_t       dev;
    ino_t       ino;
    char        path[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
} helper_listener_t;

typedef struct {
    pthread_t           tid;
    atomic_int          state;  /* 0 free, 1 running, 2 finished (joinable) */
    int                 fd;
    int                 id;
    const helper_cfg_t *cfg;
} client_slot_t;

static void listener_close(helper_listener_t *l) {
    if (l->fd >= 0) {
        close(l->fd);
        l->fd = -1;
    }
    if (!l->is_abstract && l->have_inode) {
        struct stat st;
        /* Only remove the socket we bound, never a successor's. */
        if (lstat(l->path, &st) == 0 && S_ISSOCK(st.st_mode) &&
            st.st_dev == l->dev && st.st_ino == l->ino) {
            (void)unlink(l->path);
        }
        l->have_inode = false;
    }
    atomic_store(&g_serve_listening, 0);
}

/* Returns 0 if the path is free (or held a stale socket that was removed). */
static int prepare_fs_path(const char *path, int is_stream) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISSOCK(st.st_mode)) {
        fprintf(stderr, "audio_helper: refusing to replace non-socket %s\n", path);
        return -1;
    }
    int probe = socket(AF_UNIX, (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC |
                       SOCK_NONBLOCK, 0);
    if (probe >= 0) {
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        memcpy(sa.sun_path, path, strlen(path) + 1u);
        int cr = connect(probe, (const struct sockaddr *)&sa, sizeof(sa));
        int cerr = errno;
        close(probe);
        if (cr == 0 || cerr == EAGAIN || cerr == EINPROGRESS || cerr == EPROTOTYPE) {
            fprintf(stderr, "audio_helper: another helper is already serving %s\n", path);
            return -1;
        }
    }
    (void)unlink(path);  /* stale socket from a crashed helper */
    return 0;
}

static int listener_open(helper_listener_t *l, const char *sock_path, int is_stream) {
    struct sockaddr_un sa;
    socklen_t alen;
    size_t len = strlen(sock_path);

    memset(l, 0, sizeof(*l));
    l->fd = -1;
    l->is_abstract = (len > 0 && sock_path[0] == '@');
    if (len == 0) {
        fprintf(stderr, "audio_helper: empty socket path\n");
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (l->is_abstract) {
        size_t nlen = len - 1u;
        if (nlen == 0 || nlen >= sizeof(sa.sun_path)) {
            fprintf(stderr, "audio_helper: invalid abstract socket name\n");
            return 2;
        }
        memcpy(sa.sun_path + 1, sock_path + 1, nlen);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + nlen);
    } else {
        if (len >= sizeof(sa.sun_path)) {
            fprintf(stderr, "audio_helper: socket path too long\n");
            return 2;
        }
        memcpy(sa.sun_path, sock_path, len + 1u);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1u);
        memcpy(l->path, sock_path, len + 1u);
        if (prepare_fs_path(sock_path, is_stream) != 0) return 1;
    }

    l->fd = socket(AF_UNIX, (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC, 0);
    if (l->fd < 0) {
        perror("audio_helper: socket");
        return 1;
    }
    int buf_sz = HELPER_SOCKBUF_BYTES;
    (void)setsockopt(l->fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(l->fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));

    if (bind(l->fd, (const struct sockaddr *)&sa, alen) != 0) {
        perror("audio_helper: bind");
        close(l->fd);
        l->fd = -1;
        return 1;
    }
    if (!l->is_abstract) {
        struct stat st;
        if (lstat(sock_path, &st) == 0) {
            l->dev = st.st_dev;
            l->ino = st.st_ino;
            l->have_inode = true;
        }
        /* Access is gated by SO_PEERCRED, so any local UID may connect. */
        (void)chmod(sock_path, 0666);
    }
    if (listen(l->fd, 8) != 0) {
        perror("audio_helper: listen");
        listener_close(l);
        return 1;
    }
    atomic_store(&g_serve_listening, 1);
    return 0;
}

static void *client_thread_main(void *arg) {
    client_slot_t *slot = (client_slot_t *)arg;
    serve_client(slot->fd, slot->id, slot->cfg);
    close(slot->fd);
    slot->fd = -1;
    atomic_store(&slot->state, 2);
    return NULL;
}

static int reap_slots(client_slot_t *slots, int n, bool wait_all) {
    int running = 0;
    for (int i = 0; i < n; i++) {
        int st = atomic_load(&slots[i].state);
        if (st == 2 || (wait_all && st == 1)) {
            (void)pthread_join(slots[i].tid, NULL);
            atomic_store(&slots[i].state, 0);
        } else if (st == 1) {
            running++;
        }
    }
    return running;
}

static void configure_client_fd(int cfd) {
    int buf_sz = HELPER_SOCKBUF_BYTES;
    struct timeval tv;
    tv.tv_sec = g_sock_timeout_ms / 1000;
    tv.tv_usec = (suseconds_t)(g_sock_timeout_ms % 1000) * 1000;
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void reject_client(int cfd, const helper_cfg_t *cfg, int32_t detail, const char *text) {
    struct timeval tv = { 0, 200000 };
    (void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    (void)send_error_fd(cfd, cfg->is_stream, 0u, AUDIO_ERR_INTERNAL, detail, text);
    close(cfd);
}

static int run_serve(const char *sock_path, const helper_cfg_t *cfg) {
    helper_listener_t l;
    int max_clients = cfg->max_clients;
    if (max_clients < 1) max_clients = 1;
    if (max_clients > HELPER_MAX_CLIENTS_LIMIT) max_clients = HELPER_MAX_CLIENTS_LIMIT;

    int lr = listener_open(&l, sock_path, cfg->is_stream);
    if (lr != 0) return lr;

    client_slot_t *slots = calloc((size_t)max_clients, sizeof(*slots));
    if (!slots) {
        listener_close(&l);
        return 1;
    }
    for (int i = 0; i < max_clients; i++) atomic_init(&slots[i].state, 0);

    if (!cfg->quiet) {
        fprintf(stderr, "audio_helper: listening on %s (%s, max_clients=%d, peers=%s)\n",
                sock_path, cfg->is_stream ? "SOCK_STREAM" : "SOCK_SEQPACKET", max_clients,
                cfg->n_allowed_uids > 0 ? "allow-list" : "root+self");
    }

    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGUSR2);

    int sessions = 0;
    while (!g_stop && l.fd >= 0) {
        (void)reap_slots(slots, max_clients, false);
        struct pollfd pfd = { .fd = l.fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        int cfd = accept4(l.fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) continue;
            perror("audio_helper: accept");
            sleep_ms(10);
            continue;
        }

        struct ucred cred;
        socklen_t cred_len = sizeof(cred);
        memset(&cred, 0, sizeof(cred));
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
            cred_len != sizeof(cred) || !helper_uid_allowed(cfg, cred.uid)) {
            if (!cfg->quiet) {
                fprintf(stderr, "audio_helper: rejected client pid=%d uid=%d (not allowed)\n",
                        (int)cred.pid, (int)cred.uid);
            }
            reject_client(cfd, cfg, -EACCES, "peer uid not allowed");
            continue;
        }

        int slot = -1;
        (void)reap_slots(slots, max_clients, false);
        for (int i = 0; i < max_clients; i++) {
            if (atomic_load(&slots[i].state) == 0) { slot = i; break; }
        }
        if (slot < 0) {
            if (!cfg->quiet) {
                fprintf(stderr, "audio_helper: rejected client pid=%d: %d sessions active\n",
                        (int)cred.pid, max_clients);
            }
            reject_client(cfd, cfg, -EBUSY, "too many concurrent audio sessions");
            continue;
        }

        configure_client_fd(cfd);
        sessions++;
        slots[slot].fd = cfd;
        slots[slot].id = sessions;
        slots[slot].cfg = cfg;
        atomic_store(&slots[slot].state, 1);
        if (!cfg->quiet) {
            fprintf(stderr, "audio_helper: accepted client session #%d pid=%d uid=%d\n",
                    sessions, (int)cred.pid, (int)cred.uid);
        }
        /* Session threads never take process signals; the accept loop does. */
        pthread_sigmask(SIG_BLOCK, &block, &old);
        int te = pthread_create(&slots[slot].tid, NULL, client_thread_main, &slots[slot]);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (te != 0) {
            fprintf(stderr, "audio_helper: pthread_create failed: %s\n", strerror(te));
            atomic_store(&slots[slot].state, 0);
            close(cfd);
            sessions--;
            continue;
        }
        if (cfg->max_sessions > 0 && sessions >= cfg->max_sessions) {
            listener_close(&l);  /* later clients fail fast instead of queueing */
        }
    }
    listener_close(&l);

    while (!g_stop && reap_slots(slots, max_clients, false) > 0) {
        sleep_ms(20);
    }
    (void)reap_slots(slots, max_clients, true);
    free(slots);
    if (!cfg->quiet) fprintf(stderr, "audio_helper: served %d session(s), exiting\n", sessions);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Command line                                                       */
/* ------------------------------------------------------------------ */

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --probe [--rate 48000] [--channels 2] [--format s16|f32]\n"
            "             [--tone-ms 0] [--freq 440] [--low-latency]\n"
            "  %s --serve <sock> [--stream] [--once] [--max-sessions N]\n"
            "             [--max-clients N] [--allow-uid UID]... [--quiet]\n",
            prog, prog);
}

static bool parse_u32(const char *str, uint32_t lo, uint32_t hi, uint32_t *out) {
    char *end = NULL;
    if (!str || !*str || *str == '-' || *str == '+') return false;
    errno = 0;
    unsigned long long v = strtoull(str, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < lo || v > hi) return false;
    *out = (uint32_t)v;
    return true;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    signal(SIGPIPE, SIG_IGN);

    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_term_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    sa.sa_handler = on_focus_lost_signal;
    sigaction(SIGUSR1, &sa, NULL);

    sa.sa_handler = on_focus_gained_signal;
    sigaction(SIGUSR2, &sa, NULL);
}

static int helper_main(int argc, char **argv) {
    bool do_probe = false;
    const char *serve_sock = NULL;
    uint32_t rate = 48000u;
    uint32_t channels = 2u;
    uint32_t format = AUDIO_FMT_PCM_S16LE;
    uint32_t tone_ms = 0u;
    double freq_hz = 440.0;
    bool low_latency = false;
    helper_cfg_t cfg;
    uint32_t v;

    helper_cfg_init(&cfg);
    install_signal_handlers();

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *next = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (strcmp(a, "--probe") == 0) {
            do_probe = true;
        } else if (strcmp(a, "--serve") == 0 && next) {
            serve_sock = argv[++i];
        } else if (strcmp(a, "--rate") == 0 && next) {
            if (!parse_u32(argv[++i], AUDIO_MIN_SAMPLE_RATE, AUDIO_MAX_SAMPLE_RATE, &rate)) goto bad;
        } else if (strcmp(a, "--channels") == 0 && next) {
            if (!parse_u32(argv[++i], AUDIO_MIN_CHANNELS, AUDIO_MAX_CHANNELS, &channels)) goto bad;
        } else if (strcmp(a, "--format") == 0 && next) {
            const char *f = argv[++i];
            if (strcmp(f, "s16") == 0 || strcmp(f, "s16le") == 0) {
                format = AUDIO_FMT_PCM_S16LE;
            } else if (strcmp(f, "f32") == 0 || strcmp(f, "f32le") == 0) {
                format = AUDIO_FMT_PCM_F32LE;
            } else {
                fprintf(stderr, "audio_helper: unsupported format '%s'\n", f);
                return 2;
            }
        } else if (strcmp(a, "--tone-ms") == 0 && next) {
            if (!parse_u32(argv[++i], 0u, 60000u, &tone_ms)) goto bad;
        } else if (strcmp(a, "--freq") == 0 && next) {
            char *end = NULL;
            freq_hz = strtod(argv[++i], &end);
            if (!end || *end != '\0' || !(freq_hz > 0.0 && freq_hz < 96000.0)) goto bad;
        } else if (strcmp(a, "--low-latency") == 0) {
            low_latency = true;
        } else if (strcmp(a, "--stream") == 0) {
            cfg.is_stream = 1;
        } else if (strcmp(a, "--once") == 0) {
            cfg.max_sessions = 1;
        } else if (strcmp(a, "--max-sessions") == 0 && next) {
            if (!parse_u32(argv[++i], 0u, 1000000u, &v)) goto bad;
            cfg.max_sessions = (int)v;
        } else if (strcmp(a, "--max-clients") == 0 && next) {
            if (!parse_u32(argv[++i], 1u, HELPER_MAX_CLIENTS_LIMIT, &v)) goto bad;
            cfg.max_clients = (int)v;
        } else if (strcmp(a, "--allow-uid") == 0 && next) {
            if (!parse_u32(argv[++i], 0u, 0x7fffffffu, &v) ||
                cfg.n_allowed_uids >= HELPER_MAX_ALLOWED_UIDS) goto bad;
            cfg.allowed_uids[cfg.n_allowed_uids++] = (uid_t)v;
        } else if (strcmp(a, "--quiet") == 0) {
            cfg.quiet = 1;
        } else {
            goto bad;
        }
    }

    if (do_probe) {
        return run_probe(rate, channels, format, (int)tone_ms, freq_hz, low_latency);
    }
    if (serve_sock) {
        return run_serve(serve_sock, &cfg);
    }
bad:
    usage(argc > 0 ? argv[0] : "audio_helper");
    return 2;
}

#ifndef AUDIO_HELPER_NO_MAIN
int main(int argc, char **argv) {
    return helper_main(argc, argv);
}
#endif
