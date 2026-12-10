/*
 * AudioProbe - Freestanding iOS guest Mach-O PCM playback acceptance fixture.
 *
 * Uses the real audio_bridge ISWA v1 client (libsystem_kernel/src/audio_bridge.c)
 * to stream a bounded 120-200 ms (default 160 ms = 7,680 frames @ 48 kHz stereo)
 * 440 Hz PCM sine wave to Android's audio_helper (--serve <sock>) and verifies:
 *   1. Negative: absent helper fails fast with AUDIO_BRIDGE_ENOHELPER (-2).
 *   2. Negative: unsupported rate/channel/format rejected with AUDIO_BRIDGE_EINVAL (-1).
 *   3. Positive: OPEN -> READY (negotiated device_id/rate/ch/fmt/burst) ->
 *      frame-aligned PCM write (want_ack=1, sent == total_frames) ->
 *      DRAIN -> STATUS (hw_written >= total_frames) -> CLOSE (clean EOF + post-close EDISCONN).
 *
 * Links ONLY against tests/libsys/libSystem.tbd (no UIKit, no AudioToolbox, no libm,
 * no raw svc #0 outside libsystem_kernel.dylib). Also compiles as a plain Linux host
 * executable for local end-to-end verification.
 */
#include <stdint.h>
#include <stddef.h>
#include "audio_bridge.h"

#if defined(__APPLE__) && defined(__aarch64__)
extern int printf(const char *, ...);
extern int fflush(void *);
extern char *getenv(const char *);
extern int strcmp(const char *, const char *);
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

/* Static PCM buffer: up to 24,000 frames of 8-byte stereo F32LE (500 ms @ 48 kHz). */
#define PROBE_MAX_PCM_BYTES (24000u * 8u)
static uint8_t g_pcm_buf[PROBE_MAX_PCM_BYTES];

/* Freestanding decimal parser (returns 1 on valid non-empty digits, 0 otherwise). */
static int parse_u32(const char *s, uint32_t *out) {
    uint64_t acc = 0;
    if (!s || s[0] == '\0') return 0;
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        acc = acc * 10u + (uint64_t)(s[i] - '0');
        if (acc > 0xffffffffu) return 0;
    }
    *out = (uint32_t)acc;
    return 1;
}

/* Freestanding sin(x) for x >= 0 without libm: range-reduce to [-pi/2, pi/2]
 * and evaluate 9th-order Taylor polynomial (max error < 1e-7, bit-exact for S16). */
static double probe_sin(double x) {
    const double pi = 3.14159265358979323846;
    const double two_pi = 6.28318530717958647692;
    const double half_pi = 1.57079632679489661923;
    int64_t k = (int64_t)(x / two_pi);
    x -= (double)k * two_pi;
    if (x < 0.0) x += two_pi;
    if (x > pi) x -= two_pi;
    if (x > half_pi) x = pi - x;
    else if (x < -half_pi) x = -pi - x;
    double x2 = x * x;
    return x * (1.0 - (x2 / 6.0) * (1.0 - (x2 / 20.0) * (1.0 - (x2 / 42.0) * (1.0 - (x2 / 72.0)))));
}

static void generate_sine_pcm(uint8_t *dst, uint32_t frames, uint32_t rate,
                              uint32_t channels, uint32_t format,
                              uint32_t freq_hz) {
    const double two_pi = 6.28318530717958647692;
    uint32_t fade = rate / 200u; /* 5 ms fade-in / fade-out envelope */
    if (fade * 2u > frames) fade = frames / 2u;

    for (uint32_t i = 0; i < frames; i++) {
        double env = 1.0;
        if (fade > 0u) {
            if (i < fade) env = (double)i / (double)fade;
            else if (i >= frames - fade) env = (double)(frames - i) / (double)fade;
        }
        double phase = two_pi * (double)freq_hz * (double)i / (double)rate;
        double sample = 0.25 * env * probe_sin(phase);
        if (format == AUDIO_FMT_PCM_S16LE) {
            double scaled = sample * 32767.0;
            int16_t v = (int16_t)(scaled >= 0.0 ? (scaled + 0.5) : (scaled - 0.5));
            uint32_t off = i * channels * 2u;
            for (uint32_t c = 0; c < channels; c++) {
                uint16_t u = (uint16_t)v;
                dst[off + c * 2u + 0u] = (uint8_t)(u & 0xffu);
                dst[off + c * 2u + 1u] = (uint8_t)((u >> 8) & 0xffu);
            }
        } else {
            float v = (float)sample;
            union { float f; uint32_t u; } bits;
            bits.f = v;
            uint32_t off = i * channels * 4u;
            for (uint32_t c = 0; c < channels; c++) {
                dst[off + c * 4u + 0u] = (uint8_t)(bits.u & 0xffu);
                dst[off + c * 4u + 1u] = (uint8_t)((bits.u >> 8) & 0xffu);
                dst[off + c * 4u + 2u] = (uint8_t)((bits.u >> 16) & 0xffu);
                dst[off + c * 4u + 3u] = (uint8_t)((bits.u >> 24) & 0xffu);
            }
        }
    }
}

static const char *fmt_str(uint32_t fmt) {
    if (fmt == AUDIO_FMT_PCM_S16LE) return "s16le";
    if (fmt == AUDIO_FMT_PCM_F32LE) return "f32le";
    return "unknown";
}

static const char *transport_str(int tr) {
    if (tr == AUDIO_TRANSPORT_SEQPACKET) return "seqpacket";
    if (tr == AUDIO_TRANSPORT_STREAM) return "stream";
    return "auto";
}

static int run_negative_checks(const char *missing_sock) {
    audio_bridge_t ctx;
    audio_bridge_init(&ctx);

    /* 1. Missing helper must fail fast with AUDIO_BRIDGE_ENOHELPER, never hang. */
    int rc = audio_bridge_connect(&ctx, missing_sock, AUDIO_TRANSPORT_AUTO, 200);
    if (rc != AUDIO_BRIDGE_ENOHELPER || audio_bridge_is_connected(&ctx) != 0) {
        printf("AudioProbe: FAIL missing_helper rc=%d connected=%d (sock=%s)\n",
               rc, audio_bridge_is_connected(&ctx), missing_sock);
        return 1;
    }
    printf("AudioProbe: missing_helper OK rc=%d sock=%s\n", rc, missing_sock);

    /* 2. Unsupported stream parameters must be rejected locally. */
    audio_open_params_t bad_rate = { .sample_rate = 999999u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE };
    audio_open_params_t bad_ch   = { .sample_rate = 48000u,  .channels = 0u, .format = AUDIO_FMT_PCM_S16LE };
    audio_open_params_t bad_fmt  = { .sample_rate = 48000u,  .channels = 2u, .format = 99u };
    if (audio_bridge_validate_open(&bad_rate) != AUDIO_ERR_BAD_FORMAT ||
        audio_bridge_validate_open(&bad_ch)   != AUDIO_ERR_BAD_FORMAT ||
        audio_bridge_validate_open(&bad_fmt)  != AUDIO_ERR_BAD_FORMAT) {
        printf("AudioProbe: FAIL bad_format validation\n");
        return 1;
    }
    audio_open_params_t good = { .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE };
    if (audio_bridge_open(&ctx, &good, NULL) != AUDIO_BRIDGE_EDISCONN) {
        printf("AudioProbe: FAIL open while disconnected did not return EDISCONN\n");
        return 1;
    }
    audio_bridge_close(&ctx);
    printf("AudioProbe: bad_format OK\n");
    return 0;
}

int main(int argc, char **argv) {
    const char *sock_path = AUDIO_BRIDGE_DEFAULT_SOCKET;
    const char *missing_sock = "/data/local/tmp/ioswine/audio-missing-probe.sock";
    uint32_t rate = 48000u;
    uint32_t channels = 2u;
    uint32_t format = AUDIO_FMT_PCM_S16LE;
    uint32_t duration_ms = 160u; /* bounded 120-200 ms default */
    uint32_t freq_hz = 440u;
    int transport = AUDIO_TRANSPORT_AUTO;
    int low_latency = 0;
    int expect_missing = 0;
    int skip_negative = 0;

    const char *env_sock = getenv("IOSWINE_AUDIO_SOCK");
    if (env_sock && env_sock[0] != '\0') sock_path = env_sock;
    const char *env_missing = getenv("IOSWINE_AUDIO_MISSING_SOCK");
    if (env_missing && env_missing[0] != '\0') missing_sock = env_missing;
    const char *env_ms = getenv("IOSWINE_AUDIO_MS");
    if (env_ms && env_ms[0] != '\0') (void)parse_u32(env_ms, &duration_ms);
    const char *env_fmt = getenv("IOSWINE_AUDIO_FORMAT");
    if (env_fmt) {
        if (strcmp(env_fmt, "f32") == 0 || strcmp(env_fmt, "f32le") == 0) {
            format = AUDIO_FMT_PCM_F32LE;
        } else if (strcmp(env_fmt, "s16") == 0 || strcmp(env_fmt, "s16le") == 0) {
            format = AUDIO_FMT_PCM_S16LE;
        }
    }
    const char *env_exp_miss = getenv("IOSWINE_AUDIO_EXPECT_MISSING");
    if (env_exp_miss && strcmp(env_exp_miss, "1") == 0) expect_missing = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--missing-sock") == 0 && i + 1 < argc) {
            missing_sock = argv[++i];
        } else if (strcmp(argv[i], "--ms") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &duration_ms)) {
                printf("AudioProbe: invalid --ms\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &rate)) {
                printf("AudioProbe: invalid --rate\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--channels") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &channels)) {
                printf("AudioProbe: invalid --channels\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--freq") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], &freq_hz)) {
                printf("AudioProbe: invalid --freq\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
            const char *f = argv[++i];
            if (strcmp(f, "s16") == 0 || strcmp(f, "s16le") == 0) format = AUDIO_FMT_PCM_S16LE;
            else if (strcmp(f, "f32") == 0 || strcmp(f, "f32le") == 0) format = AUDIO_FMT_PCM_F32LE;
            else {
                printf("AudioProbe: unsupported --format %s\n", f);
                return 2;
            }
        } else if (strcmp(argv[i], "--low-latency") == 0) {
            low_latency = 1;
        } else if (strcmp(argv[i], "--stream") == 0) {
            transport = AUDIO_TRANSPORT_STREAM;
        } else if (strcmp(argv[i], "--seqpacket") == 0) {
            transport = AUDIO_TRANSPORT_SEQPACKET;
        } else if (strcmp(argv[i], "--expect-missing") == 0) {
            expect_missing = 1;
        } else if (strcmp(argv[i], "--skip-negative") == 0) {
            skip_negative = 1;
        } else {
            printf("AudioProbe: unknown arg %s\n", argv[i]);
            return 2;
        }
    }

    if (duration_ms < 20u || duration_ms > 500u) {
        printf("AudioProbe: --ms must be in 20..500 (got %u)\n", duration_ms);
        return 2;
    }

    if (!skip_negative && run_negative_checks(missing_sock) != 0) {
        return 1;
    }

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    int rc = audio_bridge_connect(&ctx, sock_path, transport, 500);
    if (expect_missing) {
        if (rc != AUDIO_BRIDGE_ENOHELPER || audio_bridge_is_connected(&ctx) != 0) {
            printf("AudioProbe: FAIL expect_missing got rc=%d connected=%d (sock=%s)\n",
                   rc, audio_bridge_is_connected(&ctx), sock_path);
            audio_bridge_close(&ctx);
            return 1;
        }
        printf("AudioProbe: PASS expect_missing rc=%d sock=%s\n", rc, sock_path);
        return 0;
    }

    if (rc != AUDIO_BRIDGE_OK) {
        printf("AudioProbe: FAIL connect sock=%s rc=%d\n", sock_path, rc);
        return 1;
    }
    audio_bridge_set_io_timeout(&ctx, 2000);

    /* Connected negative check: invalid OPEN params rejected without dropping socket. */
    audio_open_params_t bad_open = {
        .sample_rate = 100u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    if (audio_bridge_open(&ctx, &bad_open, NULL) != AUDIO_BRIDGE_EINVAL ||
        audio_bridge_is_connected(&ctx) != 1) {
        printf("AudioProbe: FAIL connected bad_open check\n");
        audio_bridge_close(&ctx);
        return 1;
    }

    audio_open_params_t params = {
        .sample_rate = rate,
        .channels = channels,
        .format = format,
        .buffer_frames = 0u,
        .usage = AUDIO_USAGE_MEDIA,
        .content_type = AUDIO_CONTENT_MUSIC,
        .open_flags = low_latency ? AUDIO_OPEN_FLAG_LOW_LATENCY : 0u,
    };
    audio_ready_info_t ready;
    rc = audio_bridge_open(&ctx, &params, &ready);
    if (rc != AUDIO_BRIDGE_OK) {
        printf("AudioProbe: FAIL open rc=%d wire_err=%u detail=%d text=%s\n",
               rc, ctx.last_wire_error, ctx.last_wire_detail, ctx.last_error_text);
        audio_bridge_close(&ctx);
        return 1;
    }
    printf("AudioProbe: open OK transport=%s device_id=%d rate=%u ch=%u fmt=%s burst=%u buf=%u cap=%u\n",
           transport_str(ctx.transport), ready.device_id, ready.sample_rate,
           ready.channels, fmt_str(ready.format), ready.frames_per_burst,
           ready.buffer_size_frames, ready.buffer_capacity_frames);

    uint32_t frame_bytes = audio_bridge_frame_bytes(ready.format, ready.channels);
    uint32_t total_frames = (uint32_t)(((uint64_t)ready.sample_rate * (uint64_t)duration_ms) / 1000u);
    uint32_t max_frames = (frame_bytes > 0u) ? (PROBE_MAX_PCM_BYTES / frame_bytes) : 0u;
    if (frame_bytes == 0u || total_frames == 0u || total_frames > max_frames) {
        printf("AudioProbe: FAIL negotiated buffer bounds frames=%u frame_bytes=%u\n",
               total_frames, frame_bytes);
        audio_bridge_close(&ctx);
        return 1;
    }

    generate_sine_pcm(g_pcm_buf, total_frames, ready.sample_rate,
                      ready.channels, ready.format, freq_hz);

    uint32_t sent_frames = 0;
    rc = audio_bridge_write_pcm(&ctx, g_pcm_buf, total_frames, 0u,
                                /*want_ack=*/1u, 2000, &sent_frames);
    if (rc != AUDIO_BRIDGE_OK || sent_frames != total_frames) {
        printf("AudioProbe: FAIL write rc=%d sent=%u want=%u wire_err=%u text=%s\n",
               rc, sent_frames, total_frames, ctx.last_wire_error, ctx.last_error_text);
        audio_bridge_close(&ctx);
        return 1;
    }
    printf("AudioProbe: write OK frames=%u bytes=%u hw_written=%llu hw_read=%llu xruns=%u\n",
           sent_frames, sent_frames * frame_bytes,
           (unsigned long long)ctx.frames_written_hw,
           (unsigned long long)ctx.frames_read_hw, ctx.xrun_count);

    rc = audio_bridge_drain(&ctx, 3000);
    if (rc != AUDIO_BRIDGE_OK) {
        printf("AudioProbe: FAIL drain rc=%d\n", rc);
        audio_bridge_close(&ctx);
        return 1;
    }

    audio_ack_info_t st;
    rc = audio_bridge_status(&ctx, &st);
    if (rc != AUDIO_BRIDGE_OK || st.status != AUDIO_ERR_NONE ||
        st.frames_written < (uint64_t)total_frames) {
        printf("AudioProbe: FAIL status rc=%d status=%u hw_written=%llu want>=%u\n",
               rc, st.status, (unsigned long long)st.frames_written, total_frames);
        audio_bridge_close(&ctx);
        return 1;
    }
    printf("AudioProbe: drain OK hw_written=%llu hw_read=%llu xruns=%u state=%u focus=%u device_id=%d\n",
           (unsigned long long)st.frames_written, (unsigned long long)st.frames_read,
           st.xrun_count, st.stream_state, st.focus_state, st.device_id);

    audio_event_info_t ev;
    while (audio_bridge_pop_event(&ctx, &ev)) {
        printf("AudioProbe: event kind=%u xruns=%u device_id=%d focus=%u frames_read=%llu\n",
               ev.event_kind, ev.xrun_count, ev.device_id, ev.focus_state,
               (unsigned long long)ev.frames_read);
    }

    audio_bridge_close(&ctx);
    if (audio_bridge_is_connected(&ctx) != 0) {
        printf("AudioProbe: FAIL still connected after close\n");
        return 1;
    }
    /* Post-close write must fail cleanly with EDISCONN (no SIGPIPE). */
    if (audio_bridge_write_pcm(&ctx, g_pcm_buf, 16u, 0u, 0u, 0, NULL) != AUDIO_BRIDGE_EDISCONN) {
        printf("AudioProbe: FAIL post-close write did not return EDISCONN\n");
        return 1;
    }
    printf("AudioProbe: close OK (clean EOF)\n");
    printf("AudioProbe: PASS frames=%u hw_written=%llu hw_read=%llu xruns=%u device_id=%d\n",
           total_frames, (unsigned long long)st.frames_written,
           (unsigned long long)st.frames_read, st.xrun_count, st.device_id);
    fflush(NULL);
    return 0;
}
