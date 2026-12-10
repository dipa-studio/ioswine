/*
 * audio_bridge_test.c - Host unit & integration tests for audio_bridge.{c,h}.
 *
 * Exercises:
 *   1. Wire codec round-trips & strict validation (format, rate, channels, overflow).
 *   2. Missing helper, stale socket, silent helper timeout, and AUTO seqpacket/stream fallback.
 *   3. Real socketpair PCM streaming (both SOCK_SEQPACKET and SOCK_STREAM) with
 *      48 kHz stereo S16LE & multi-chunk F32LE 440 Hz sine wave validation
 *      (byte identity, RMS, DC offset, zero-crossings, and Goertzel DFT tone purity).
 *   4. Bad headers (bad magic, version, unknown type, bad seq, bad READY, oversize).
 *   5. Truncation (short seqpacket, truncated/trailing payload, mid-header/mid-payload stream EOF).
 *   6. Backpressure (non-blocking EAGAIN + bounded ETIMEDOUT + clean resume after drain).
 *   7. Abrupt helper disconnect (no SIGPIPE, clean EDISCONN, safe double-close).
 *   8. Interleaved async events (underrun, route change, focus loss/gain, ring overflow).
 *
 * Build (plain):
 *   clang -std=c11 -O1 -g -Wall -Wextra -Werror -iquote libsystem_kernel/src \
 *     tests/host/audio_bridge_test.c libsystem_kernel/src/audio_bridge.c \
 *     -lpthread -lm -o build/audio_bridge_test_plain
 *
 * Build (ASan + UBSan):
 *   clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 *     -fno-sanitize-recover=all -iquote libsystem_kernel/src \
 *     tests/host/audio_bridge_test.c libsystem_kernel/src/audio_bridge.c \
 *     -lpthread -lm -o build/audio_bridge_test_asan
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "audio_bridge.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------ */
/* Minimal test harness                                               */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ_I(a, b) do { \
    long long _a = (long long)(a); \
    long long _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %lld, want %lld\n", \
                __FILE__, __LINE__, #a, _a, _b); \
    } \
} while (0)

#define CHECK_EQ_U(a, b) do { \
    unsigned long long _a = (unsigned long long)(a); \
    unsigned long long _b = (unsigned long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %llu, want %llu\n", \
                __FILE__, __LINE__, #a, _a, _b); \
    } \
} while (0)

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

/* ------------------------------------------------------------------ */
/* Peer wire helpers for mock helper threads                          */
/* ------------------------------------------------------------------ */

static int peer_send_raw(int fd, int is_stream, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
        if (!is_stream && sent != len) return -1;
    }
    return 0;
}

static int peer_send_msg(int fd, int is_stream, uint16_t type, uint32_t flags,
                         uint32_t seq, const uint8_t *payload, uint32_t len) {
    uint8_t frame[AUDIO_WIRE_HDR_SIZE + 256];
    if (len > 256u) return -1;
    audio_wire_encode_hdr(frame, type, flags, seq, len);
    if (payload && len > 0u) memcpy(frame + AUDIO_WIRE_HDR_SIZE, payload, len);
    return peer_send_raw(fd, is_stream, frame, AUDIO_WIRE_HDR_SIZE + len);
}

static int peer_recv_exact(int fd, uint8_t *buf, size_t want) {
    size_t got = 0;
    while (got < want) {
        ssize_t n = recv(fd, buf + got, want - got, 0);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) return (got == 0) ? 0 : -1;
        if (errno == EINTR) continue;
        return -1;
    }
    return 1;
}

static int peer_recv_msg(int fd, int is_stream, audio_wire_hdr_t *hdr,
                         uint8_t *rx_buf, size_t rx_cap, uint8_t **payload_out) {
    if (!is_stream) {
        ssize_t n;
        do {
            n = recv(fd, rx_buf, rx_cap, MSG_TRUNC);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) return 0;
        if ((size_t)n > rx_cap || (size_t)n < AUDIO_WIRE_HDR_SIZE) return -1;
        if (audio_wire_decode_hdr(rx_buf, (size_t)n, hdr) != AUDIO_ERR_NONE) return -1;
        if ((size_t)n != AUDIO_WIRE_HDR_SIZE + hdr->payload_bytes) return -1;
        *payload_out = rx_buf + AUDIO_WIRE_HDR_SIZE;
        return 1;
    } else {
        int r = peer_recv_exact(fd, rx_buf, AUDIO_WIRE_HDR_SIZE);
        if (r <= 0) return r;
        if (audio_wire_decode_hdr(rx_buf, AUDIO_WIRE_HDR_SIZE, hdr) != AUDIO_ERR_NONE) return -1;
        if (AUDIO_WIRE_HDR_SIZE + hdr->payload_bytes > rx_cap) return -1;
        if (hdr->payload_bytes > 0u) {
            r = peer_recv_exact(fd, rx_buf + AUDIO_WIRE_HDR_SIZE, hdr->payload_bytes);
            if (r <= 0) return -1;
        }
        *payload_out = rx_buf + AUDIO_WIRE_HDR_SIZE;
        return 1;
    }
}

/* ------------------------------------------------------------------ */
/* Test 1: Wire codec round-trips & validation                        */
/* ------------------------------------------------------------------ */

static void test_wire_codec(void) {
    /* Format helpers */
    CHECK_EQ_U(audio_bridge_bytes_per_sample(AUDIO_FMT_PCM_S16LE), 2u);
    CHECK_EQ_U(audio_bridge_bytes_per_sample(AUDIO_FMT_PCM_F32LE), 4u);
    CHECK_EQ_U(audio_bridge_bytes_per_sample(0u), 0u);
    CHECK_EQ_U(audio_bridge_bytes_per_sample(99u), 0u);

    CHECK_EQ_U(audio_bridge_frame_bytes(AUDIO_FMT_PCM_S16LE, 2u), 4u);
    CHECK_EQ_U(audio_bridge_frame_bytes(AUDIO_FMT_PCM_F32LE, 2u), 8u);
    CHECK_EQ_U(audio_bridge_frame_bytes(AUDIO_FMT_PCM_F32LE, 8u), 32u);
    CHECK_EQ_U(audio_bridge_frame_bytes(AUDIO_FMT_PCM_S16LE, 0u), 0u);
    CHECK_EQ_U(audio_bridge_frame_bytes(AUDIO_FMT_PCM_S16LE, 9u), 0u);

    /* OPEN validation */
    audio_open_params_t op = {
        .sample_rate = 48000u,
        .channels = 2u,
        .format = AUDIO_FMT_PCM_S16LE,
        .buffer_frames = 960u,
        .usage = AUDIO_USAGE_MEDIA,
        .content_type = AUDIO_CONTENT_MUSIC,
        .open_flags = AUDIO_OPEN_FLAG_LOW_LATENCY,
    };
    CHECK_EQ_U(audio_bridge_validate_open(&op), AUDIO_ERR_NONE);

    uint8_t buf[256];
    audio_open_params_t op_dec;
    CHECK_EQ_U(audio_wire_encode_open(buf, &op), AUDIO_WIRE_OPEN_SIZE);
    CHECK_EQ_U(audio_wire_decode_open(buf, AUDIO_WIRE_OPEN_SIZE, &op_dec), AUDIO_ERR_NONE);
    CHECK_EQ_U(op_dec.sample_rate, 48000u);
    CHECK_EQ_U(op_dec.channels, 2u);
    CHECK_EQ_U(op_dec.format, AUDIO_FMT_PCM_S16LE);
    CHECK_EQ_U(op_dec.buffer_frames, 960u);
    CHECK_EQ_U(op_dec.open_flags, AUDIO_OPEN_FLAG_LOW_LATENCY);

    /* Reject bad OPEN params */
    audio_open_params_t bad = op;
    bad.sample_rate = 7999u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    bad = op; bad.sample_rate = 192001u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    bad = op; bad.channels = 0u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    bad = op; bad.channels = 9u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    bad = op; bad.format = 7u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    bad = op; bad.usage = 99u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    bad = op; bad.open_flags = 0x8000u;
    CHECK_EQ_U(audio_bridge_validate_open(&bad), AUDIO_ERR_BAD_FORMAT);
    CHECK_EQ_U(audio_wire_decode_open(buf, AUDIO_WIRE_OPEN_SIZE - 1u, &op_dec), AUDIO_ERR_BAD_HEADER);

    /* Header encode/decode & rejection */
    audio_wire_hdr_t h;
    CHECK_EQ_U(audio_wire_encode_hdr(buf, AUDIO_MSG_PCM, AUDIO_FLAG_WANT_ACK, 42u, 1024u),
               AUDIO_WIRE_HDR_SIZE);
    CHECK_EQ_U(audio_wire_decode_hdr(buf, AUDIO_WIRE_HDR_SIZE, &h), AUDIO_ERR_NONE);
    CHECK_EQ_U(h.version, AUDIO_WIRE_VERSION);
    CHECK_EQ_U(h.type, AUDIO_MSG_PCM);
    CHECK_EQ_U(h.flags, AUDIO_FLAG_WANT_ACK);
    CHECK_EQ_U(h.seq, 42u);
    CHECK_EQ_U(h.payload_bytes, 1024u);

    CHECK_EQ_U(audio_wire_decode_hdr(buf, 19u, &h), AUDIO_ERR_TRUNCATED);
    buf[0] ^= 0xffu; /* bad magic */
    CHECK_EQ_U(audio_wire_decode_hdr(buf, AUDIO_WIRE_HDR_SIZE, &h), AUDIO_ERR_BAD_MAGIC);

    audio_wire_encode_hdr(buf, AUDIO_MSG_OPEN, 0u, 1u, 28u);
    buf[4] = 2u; /* bad version */
    CHECK_EQ_U(audio_wire_decode_hdr(buf, AUDIO_WIRE_HDR_SIZE, &h), AUDIO_ERR_BAD_VERSION);

    audio_wire_encode_hdr(buf, 0x77u, 0u, 1u, 0u); /* unknown type */
    CHECK_EQ_U(audio_wire_decode_hdr(buf, AUDIO_WIRE_HDR_SIZE, &h), AUDIO_ERR_BAD_HEADER);

    audio_wire_encode_hdr(buf, AUDIO_MSG_OPEN, AUDIO_FLAG_WANT_ACK, 1u, 28u); /* invalid flag on OPEN */
    CHECK_EQ_U(audio_wire_decode_hdr(buf, AUDIO_WIRE_HDR_SIZE, &h), AUDIO_ERR_BAD_HEADER);

    audio_wire_encode_hdr(buf, AUDIO_MSG_PCM, 0u, 1u, AUDIO_MAX_PAYLOAD_BYTES + 1u); /* oversize */
    CHECK_EQ_U(audio_wire_decode_hdr(buf, AUDIO_WIRE_HDR_SIZE, &h), AUDIO_ERR_BAD_HEADER);

    /* PCM header frame-byte alignment and overflow guard */
    audio_pcm_hdr_t ph = { .frames = 480u, .pcm_flags = AUDIO_PCM_FLAG_DISCONTINUITY, .pts_frames = 9600u };
    audio_pcm_hdr_t ph_dec;
    CHECK_EQ_U(audio_wire_encode_pcm_hdr(buf, &ph), AUDIO_WIRE_PCM_HDR_SIZE);
    CHECK_EQ_U(audio_wire_decode_pcm_hdr(buf, AUDIO_WIRE_PCM_HDR_SIZE + 480u * 4u, 4u, &ph_dec),
               AUDIO_ERR_NONE);
    CHECK_EQ_U(ph_dec.frames, 480u);
    CHECK_EQ_U(ph_dec.pcm_flags, AUDIO_PCM_FLAG_DISCONTINUITY);
    CHECK_EQ_U(ph_dec.pts_frames, 9600u);
    /* Unaligned byte count (off by 2 bytes) */
    CHECK_EQ_U(audio_wire_decode_pcm_hdr(buf, AUDIO_WIRE_PCM_HDR_SIZE + 480u * 4u - 2u, 4u, &ph_dec),
               AUDIO_ERR_TRUNCATED);
    /* Zero frames */
    ph.frames = 0u;
    audio_wire_encode_pcm_hdr(buf, &ph);
    CHECK_EQ_U(audio_wire_decode_pcm_hdr(buf, AUDIO_WIRE_PCM_HDR_SIZE, 4u, &ph_dec),
               AUDIO_ERR_BAD_HEADER);
    /* Overflow frames = 0x40000001 * 4 -> wraps uint32 if unchecked */
    ph.frames = 0x40000001u;
    audio_wire_encode_pcm_hdr(buf, &ph);
    CHECK_EQ_U(audio_wire_decode_pcm_hdr(buf, AUDIO_WIRE_PCM_HDR_SIZE + 4u, 4u, &ph_dec),
               AUDIO_ERR_TRUNCATED);

    /* Error message long text truncation + NUL termination */
    char long_msg[200];
    memset(long_msg, 'A', sizeof(long_msg) - 1u);
    long_msg[sizeof(long_msg) - 1u] = '\0';
    size_t elen = audio_wire_encode_error(buf, sizeof(buf), AUDIO_ERR_AAUDIO_OPEN, -895, long_msg);
    CHECK_EQ_U(elen, AUDIO_WIRE_ERROR_MIN_SIZE + AUDIO_WIRE_ERROR_MAX_TEXT);
    audio_error_info_t einfo;
    CHECK_EQ_U(audio_wire_decode_error(buf, elen, &einfo), AUDIO_ERR_NONE);
    CHECK_EQ_U(einfo.error_code, AUDIO_ERR_AAUDIO_OPEN);
    CHECK_EQ_I(einfo.detail, -895);
    CHECK_EQ_U(strlen(einfo.text), AUDIO_WIRE_ERROR_MAX_TEXT);
}

/* ------------------------------------------------------------------ */
/* Test 2: Absent helper, stale socket, silent helper, AUTO fallback  */
/* ------------------------------------------------------------------ */

typedef struct {
    int  lfd;
    int  is_stream;
    int  silent; /* if 1, accept and never reply */
} auto_srv_arg_t;

static void *auto_srv_thread(void *arg) {
    auto_srv_arg_t *a = (auto_srv_arg_t *)arg;
    struct pollfd pfd = { .fd = a->lfd, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 1000) <= 0) return NULL;
    int cfd = accept(a->lfd, NULL, NULL);
    if (cfd < 0) return NULL;
    if (a->silent) {
        sleep_ms(220);
        close(cfd);
        return NULL;
    }
    uint8_t rx[256];
    audio_wire_hdr_t hdr;
    uint8_t *payload = NULL;
    if (peer_recv_msg(cfd, a->is_stream, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_OPEN) {
        audio_ready_info_t ready = {
            .status = AUDIO_ERR_NONE,
            .sample_rate = 48000u,
            .channels = 2u,
            .format = AUDIO_FMT_PCM_S16LE,
            .frames_per_burst = 192u,
            .buffer_size_frames = 384u,
            .buffer_capacity_frames = 1536u,
            .device_id = 7,
            .sharing_mode = AUDIO_SHARING_SHARED,
            .perf_mode = AUDIO_PERF_LOW_LATENCY,
        };
        uint8_t rep[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rep, &ready);
        (void)peer_send_msg(cfd, a->is_stream, AUDIO_MSG_READY, 0u, hdr.seq,
                            rep, AUDIO_WIRE_READY_SIZE);
        /* Expect CLOSE */
        if (peer_recv_msg(cfd, a->is_stream, &hdr, rx, sizeof(rx), &payload) == 1 &&
            hdr.type == AUDIO_MSG_CLOSE) {
            audio_ack_info_t ack;
            memset(&ack, 0, sizeof(ack));
            ack.stream_state = AUDIO_STATE_CLOSED;
            uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
            audio_wire_encode_ack(abuf, &ack);
            (void)peer_send_msg(cfd, a->is_stream, AUDIO_MSG_ACK, 0u, hdr.seq,
                                abuf, AUDIO_WIRE_ACK_SIZE);
        }
    }
    close(cfd);
    return NULL;
}

static int bind_unix_listener(const char *path, int is_stream) {
    struct sockaddr_un sa;
    int fd = socket(AF_UNIX, (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    socklen_t alen;
    if (path[0] == '@') {
        size_t n = strlen(path + 1);
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path + 1, n);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + n);
    } else {
        (void)unlink(path);
        size_t n = strlen(path);
        memcpy(sa.sun_path, path, n + 1u);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1u);
    }
    if (bind(fd, (const struct sockaddr *)&sa, alen) != 0 || listen(fd, 2) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void test_absent_and_connect(void) {
    audio_bridge_t ctx;
    audio_bridge_init(&ctx);

    /* 1. Missing filesystem socket fails fast, never hangs */
    int64_t t0 = now_ms();
    int rc = audio_bridge_connect(&ctx, "build/tmp/definitely-absent-audio.sock",
                                  AUDIO_TRANSPORT_AUTO, 200);
    int64_t dt = now_ms() - t0;
    CHECK_EQ_I(rc, AUDIO_BRIDGE_ENOHELPER);
    CHECK(dt < 100);
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 0);

    /* 2. Missing abstract socket fails fast */
    char abs_name[64];
    snprintf(abs_name, sizeof(abs_name), "@ioswine-audio-absent-%ld", (long)getpid());
    t0 = now_ms();
    rc = audio_bridge_connect(&ctx, abs_name, AUDIO_TRANSPORT_AUTO, 200);
    dt = now_ms() - t0;
    CHECK_EQ_I(rc, AUDIO_BRIDGE_ENOHELPER);
    CHECK(dt < 100);

    /* 3. Stale filesystem socket file fails fast with ENOHELPER */
    (void)mkdir("build", 0755);
    (void)mkdir("build/tmp", 0755);
    char stale_path[96];
    snprintf(stale_path, sizeof(stale_path), "build/tmp/audio-stale-%ld.sock", (long)getpid());
    int sfd = bind_unix_listener(stale_path, 0);
    CHECK(sfd >= 0);
    close(sfd); /* leave stale socket node on disk */
    t0 = now_ms();
    rc = audio_bridge_connect(&ctx, stale_path, AUDIO_TRANSPORT_AUTO, 200);
    dt = now_ms() - t0;
    CHECK_EQ_I(rc, AUDIO_BRIDGE_ENOHELPER);
    CHECK(dt < 100);
    (void)unlink(stale_path);

    /* 4. Calling write/drain/open when not connected never crashes */
    audio_open_params_t op = {
        .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    int16_t dummy[8] = {0};
    CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_EDISCONN);
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, dummy, 4u, 0u, 0u, 0, NULL), AUDIO_BRIDGE_EDISCONN);
    CHECK_EQ_I(audio_bridge_drain(&ctx, 50), AUDIO_BRIDGE_EDISCONN);
    audio_bridge_close(&ctx); /* idempotent on closed ctx */

    /* 5. AUTO transport connects to SOCK_SEQPACKET and falls back to SOCK_STREAM
     *    on both abstract (@name -> ECONNREFUSED) and filesystem (path -> EPROTOTYPE). */
    for (int kind = 0; kind < 4; kind++) {
        int mode = kind & 1;
        int is_fs = (kind >= 2);
        char path[112];
        if (is_fs) {
            snprintf(path, sizeof(path), "build/tmp/audio-auto-%ld-%d.sock", (long)getpid(), mode);
        } else {
            snprintf(path, sizeof(path), "@ioswine-audio-auto-%ld-%d", (long)getpid(), mode);
        }
        int lfd = bind_unix_listener(path, mode);
        CHECK(lfd >= 0);
        auto_srv_arg_t arg = { .lfd = lfd, .is_stream = mode, .silent = 0 };
        pthread_t th;
        CHECK_EQ_I(pthread_create(&th, NULL, auto_srv_thread, &arg), 0);

        rc = audio_bridge_connect(&ctx, path, AUDIO_TRANSPORT_AUTO, 500);
        CHECK_EQ_I(rc, AUDIO_BRIDGE_OK);
        CHECK_EQ_I(ctx.transport, mode ? AUDIO_TRANSPORT_STREAM : AUDIO_TRANSPORT_SEQPACKET);

        audio_ready_info_t ready;
        CHECK_EQ_I(audio_bridge_open(&ctx, &op, &ready), AUDIO_BRIDGE_OK);
        CHECK_EQ_I(ready.device_id, 7);
        audio_bridge_close(&ctx);

        pthread_join(th, NULL);
        close(lfd);
        if (is_fs) (void)unlink(path);
    }

    /* 6. Silent helper times out cleanly in bounded time, and pre-connect timeout is preserved */
    {
        char path[96];
        snprintf(path, sizeof(path), "@ioswine-audio-silent-%ld", (long)getpid());
        int lfd = bind_unix_listener(path, 0);
        CHECK(lfd >= 0);
        auto_srv_arg_t arg = { .lfd = lfd, .is_stream = 0, .silent = 1 };
        pthread_t th;
        CHECK_EQ_I(pthread_create(&th, NULL, auto_srv_thread, &arg), 0);

        audio_bridge_init(&ctx);
        audio_bridge_set_io_timeout(&ctx, 70);
        CHECK_EQ_I(audio_bridge_connect(&ctx, path, AUDIO_TRANSPORT_SEQPACKET, 200),
                   AUDIO_BRIDGE_OK);
        CHECK_EQ_I(ctx.io_timeout_ms, 70);
        t0 = now_ms();
        rc = audio_bridge_open(&ctx, &op, NULL);
        dt = now_ms() - t0;
        CHECK_EQ_I(rc, AUDIO_BRIDGE_ETIMEDOUT);
        CHECK(dt >= 50 && dt < 500);
        audio_bridge_close(&ctx);

        pthread_join(th, NULL);
        close(lfd);
    }
}

/* ------------------------------------------------------------------ */
/* Test 3: Real socketpair PCM 48 kHz stereo sine wave validation     */
/* ------------------------------------------------------------------ */

typedef struct {
    int       fd;
    int       is_stream;
    uint32_t  expected_rate;
    uint32_t  expected_channels;
    uint32_t  expected_format;
    uint8_t  *captured;
    size_t    captured_cap;
    size_t    captured_bytes;
    uint64_t  frames_received;
    uint32_t  chunks_received;
    int       saw_drain;
    int       saw_pause;
    int       saw_resume;
    int       saw_flush;
    int       saw_status;
    int       saw_close;
    int       proto_errors;
} sine_helper_t;

static void *sine_helper_thread(void *arg) {
    sine_helper_t *h = (sine_helper_t *)arg;
    uint8_t *rx = malloc(AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES);
    uint32_t frame_bytes = 0;
    uint32_t state = AUDIO_STATE_CLOSED;
    uint64_t expected_pts = 0;

    if (!rx) return NULL;

    for (;;) {
        audio_wire_hdr_t hdr;
        uint8_t *payload = NULL;
        int rr = peer_recv_msg(h->fd, h->is_stream, &hdr, rx,
                               AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES, &payload);
        if (rr == 0) break;
        if (rr < 0) {
            h->proto_errors++;
            break;
        }
        if (hdr.type == AUDIO_MSG_OPEN) {
            audio_open_params_t op;
            if (audio_wire_decode_open(payload, hdr.payload_bytes, &op) != AUDIO_ERR_NONE) {
                h->proto_errors++;
                break;
            }
            frame_bytes = audio_bridge_frame_bytes(op.format, op.channels);
            state = AUDIO_STATE_STARTED;
            audio_ready_info_t ready = {
                .status = AUDIO_ERR_NONE,
                .sample_rate = op.sample_rate,
                .channels = op.channels,
                .format = op.format,
                .frames_per_burst = 192u,
                .buffer_size_frames = 384u,
                .buffer_capacity_frames = 1536u,
                .device_id = 11,
                .sharing_mode = AUDIO_SHARING_SHARED,
                .perf_mode = AUDIO_PERF_LOW_LATENCY,
            };
            uint8_t rep[AUDIO_WIRE_READY_SIZE];
            audio_wire_encode_ready(rep, &ready);
            (void)peer_send_msg(h->fd, h->is_stream, AUDIO_MSG_READY, 0u, hdr.seq,
                                rep, AUDIO_WIRE_READY_SIZE);
        } else if (hdr.type == AUDIO_MSG_PCM) {
            audio_pcm_hdr_t ph;
            if (audio_wire_decode_pcm_hdr(payload, hdr.payload_bytes, frame_bytes, &ph) != AUDIO_ERR_NONE) {
                h->proto_errors++;
                break;
            }
            if (ph.pts_frames != expected_pts) h->proto_errors++;
            size_t pcm_bytes = (size_t)ph.frames * (size_t)frame_bytes;
            if (h->captured_bytes + pcm_bytes <= h->captured_cap) {
                memcpy(h->captured + h->captured_bytes,
                       payload + AUDIO_WIRE_PCM_HDR_SIZE, pcm_bytes);
                h->captured_bytes += pcm_bytes;
            } else {
                h->proto_errors++;
            }
            h->frames_received += ph.frames;
            expected_pts += ph.frames;
            h->chunks_received++;
            if (hdr.flags & AUDIO_FLAG_WANT_ACK) {
                audio_ack_info_t ack = {
                    .status = AUDIO_ERR_NONE,
                    .stream_state = state,
                    .xrun_count = 0u,
                    .focus_state = AUDIO_FOCUS_GAIN,
                    .device_id = 11,
                    .frames_written = h->frames_received,
                    .frames_read = h->frames_received,
                };
                uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
                audio_wire_encode_ack(abuf, &ack);
                (void)peer_send_msg(h->fd, h->is_stream, AUDIO_MSG_ACK, 0u, hdr.seq,
                                    abuf, AUDIO_WIRE_ACK_SIZE);
            }
        } else {
            if (hdr.type == AUDIO_MSG_DRAIN) h->saw_drain++;
            else if (hdr.type == AUDIO_MSG_PAUSE) { h->saw_pause++; state = AUDIO_STATE_PAUSED; }
            else if (hdr.type == AUDIO_MSG_RESUME) { h->saw_resume++; state = AUDIO_STATE_STARTED; }
            else if (hdr.type == AUDIO_MSG_FLUSH) { h->saw_flush++; state = AUDIO_STATE_FLUSHED; }
            else if (hdr.type == AUDIO_MSG_STATUS) h->saw_status++;
            else if (hdr.type == AUDIO_MSG_CLOSE) { h->saw_close++; state = AUDIO_STATE_CLOSED; }

            audio_ack_info_t ack = {
                .status = AUDIO_ERR_NONE,
                .stream_state = state,
                .xrun_count = 0u,
                .focus_state = AUDIO_FOCUS_GAIN,
                .device_id = 11,
                .frames_written = h->frames_received,
                .frames_read = h->frames_received,
            };
            uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
            audio_wire_encode_ack(abuf, &ack);
            (void)peer_send_msg(h->fd, h->is_stream, AUDIO_MSG_ACK, 0u, hdr.seq,
                                abuf, AUDIO_WIRE_ACK_SIZE);
            if (hdr.type == AUDIO_MSG_CLOSE) break;
        }
    }
    free(rx);
    return NULL;
}

/* Goertzel single-bin DFT power for tone frequency validation */
static double goertzel_power(const double *samples, size_t n, double sample_rate, double freq_hz) {
    double omega = 2.0 * M_PI * freq_hz / sample_rate;
    double coeff = 2.0 * cos(omega);
    double s_prev = 0.0, s_prev2 = 0.0;
    for (size_t i = 0; i < n; i++) {
        double s = samples[i] + coeff * s_prev - s_prev2;
        s_prev2 = s_prev;
        s_prev = s;
    }
    return s_prev2 * s_prev2 + s_prev * s_prev - coeff * s_prev * s_prev2;
}

static void validate_stereo_sine(const uint8_t *pcm, uint32_t frames,
                                 uint32_t format, double rate, double freq_hz,
                                 double amp) {
    double *ch_buf = malloc(frames * sizeof(double));
    CHECK(ch_buf != NULL);
    if (!ch_buf) return;

    for (uint32_t ch = 0; ch < 2u; ch++) {
        double sum = 0.0;
        double sum_sq = 0.0;
        uint32_t zero_crossings = 0;
        for (uint32_t i = 0; i < frames; i++) {
            double v;
            if (format == AUDIO_FMT_PCM_S16LE) {
                const int16_t *s = (const int16_t *)pcm;
                v = (double)s[i * 2u + ch] / 32767.0;
            } else {
                const float *f = (const float *)pcm;
                v = (double)f[i * 2u + ch];
            }
            ch_buf[i] = v;
            sum += v;
            sum_sq += v * v;
            if (i > 0u && ((ch_buf[i - 1u] <= 0.0 && v > 0.0) ||
                           (ch_buf[i - 1u] >= 0.0 && v < 0.0))) {
                zero_crossings++;
            }
        }
        double mean = sum / (double)frames;
        double rms = sqrt(sum_sq / (double)frames);
        double expected_rms = amp / sqrt(2.0);
        double expected_zc = 2.0 * freq_hz * ((double)frames / rate);
        double p_tone = goertzel_power(ch_buf, frames, rate, freq_hz);
        double p_off = goertzel_power(ch_buf, frames, rate, 1000.0);

        CHECK(fabs(mean) < 0.01);
        CHECK(fabs(rms - expected_rms) < 0.01);
        CHECK(fabs((double)zero_crossings - expected_zc) <= 2.0);
        CHECK(p_tone > p_off * 10000.0); /* > 40 dB SNR vs 1 kHz bin */
    }
    free(ch_buf);
}

static void run_sine_test_case(int is_stream, uint32_t format, uint32_t frames, uint32_t want_ack) {
    int sv[2];
    int sock_type = (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC;
    CHECK_EQ_I(socketpair(AF_UNIX, sock_type, 0, sv), 0);

    uint32_t frame_bytes = audio_bridge_frame_bytes(format, 2u);
    size_t total_bytes = (size_t)frames * (size_t)frame_bytes;
    uint8_t *tx_pcm = malloc(total_bytes);
    uint8_t *rx_pcm = calloc(1, total_bytes);
    CHECK(tx_pcm != NULL && rx_pcm != NULL);

    /* Generate 48 kHz stereo 440 Hz sine wave (L = +sin, R = -sin to verify both channels) */
    const double rate = 48000.0;
    const double freq = 440.0;
    const double amp = 0.5;
    for (uint32_t i = 0; i < frames; i++) {
        double s = amp * sin(2.0 * M_PI * freq * (double)i / rate);
        if (format == AUDIO_FMT_PCM_S16LE) {
            int16_t *p = (int16_t *)tx_pcm;
            p[i * 2u + 0u] = (int16_t)llround(s * 32767.0);
            p[i * 2u + 1u] = (int16_t)llround(-s * 32767.0);
        } else {
            float *p = (float *)tx_pcm;
            p[i * 2u + 0u] = (float)s;
            p[i * 2u + 1u] = (float)(-s);
        }
    }

    sine_helper_t helper;
    memset(&helper, 0, sizeof(helper));
    helper.fd = sv[1];
    helper.is_stream = is_stream;
    helper.expected_rate = 48000u;
    helper.expected_channels = 2u;
    helper.expected_format = format;
    helper.captured = rx_pcm;
    helper.captured_cap = total_bytes;

    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, sine_helper_thread, &helper), 0);

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0],
                                      is_stream ? AUDIO_TRANSPORT_STREAM : AUDIO_TRANSPORT_SEQPACKET),
               AUDIO_BRIDGE_OK);

    audio_open_params_t op = {
        .sample_rate = 48000u,
        .channels = 2u,
        .format = format,
        .buffer_frames = 960u,
        .usage = AUDIO_USAGE_MEDIA,
        .content_type = AUDIO_CONTENT_MUSIC,
        .open_flags = AUDIO_OPEN_FLAG_LOW_LATENCY,
    };
    audio_ready_info_t ready;
    CHECK_EQ_I(audio_bridge_open(&ctx, &op, &ready), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(ready.sample_rate, 48000u);
    CHECK_EQ_U(ready.channels, 2u);
    CHECK_EQ_U(ready.format, format);
    CHECK_EQ_I(ready.device_id, 11);

    uint32_t sent = 0;
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, tx_pcm, frames, 0u, want_ack, 1000, &sent),
               AUDIO_BRIDGE_OK);
    CHECK_EQ_U(sent, frames);
    CHECK_EQ_I(audio_bridge_drain(&ctx, 1000), AUDIO_BRIDGE_OK);
    CHECK_EQ_I(audio_bridge_pause(&ctx), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_PAUSED);
    CHECK_EQ_I(audio_bridge_resume(&ctx), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_STARTED);
    CHECK_EQ_I(audio_bridge_flush(&ctx), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_FLUSHED);
    audio_ack_info_t st;
    CHECK_EQ_I(audio_bridge_status(&ctx, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(st.frames_written, frames);
    audio_bridge_close(&ctx);

    pthread_join(th, NULL);
    close(sv[1]);

    CHECK_EQ_I(helper.proto_errors, 0);
    CHECK_EQ_U(helper.frames_received, frames);
    CHECK_EQ_U(helper.captured_bytes, total_bytes);
    if (total_bytes > AUDIO_MAX_PCM_BYTES) {
        CHECK(helper.chunks_received >= 3u); /* multi-chunk splitting verified */
    }
    CHECK_EQ_I(helper.saw_drain, 1);
    CHECK_EQ_I(helper.saw_pause, 1);
    CHECK_EQ_I(helper.saw_resume, 1);
    CHECK_EQ_I(helper.saw_flush, 1);
    CHECK_EQ_I(helper.saw_status, 1);
    CHECK_EQ_I(helper.saw_close, 1);
    CHECK_EQ_I(memcmp(tx_pcm, rx_pcm, total_bytes), 0);

    validate_stereo_sine(rx_pcm, frames, format, rate, freq, amp);

    free(tx_pcm);
    free(rx_pcm);
}

static void test_sine_pcm_streaming(void) {
    /* S16LE 100ms (4800 frames = 19,200B, single chunk) on SEQPACKET + STREAM */
    run_sine_test_case(0, AUDIO_FMT_PCM_S16LE, 4800u, 1u);
    run_sine_test_case(1, AUDIO_FMT_PCM_S16LE, 4800u, 0u);
    /* F32LE 250ms (12000 frames = 96,000B -> 3 chunks!) on SEQPACKET + STREAM */
    run_sine_test_case(0, AUDIO_FMT_PCM_F32LE, 12000u, 1u);
    run_sine_test_case(1, AUDIO_FMT_PCM_F32LE, 12000u, 1u);
}

/* ------------------------------------------------------------------ */
/* Test 4 & 5: Bad headers & truncation (SEQPACKET + STREAM)          */
/* ------------------------------------------------------------------ */

enum bad_case_kind {
    BAD_MAGIC = 1,
    BAD_VERSION,
    BAD_TYPE_FROM_SERVER,
    BAD_SEQ,
    BAD_READY_RATE,
    BAD_OVERSIZE_HDR,
    TRUNC_SHORT_HDR,
    TRUNC_PAYLOAD,
    TRAILING_GARBAGE_SEQPKT,
};

typedef struct {
    int fd;
    int is_stream;
    enum bad_case_kind kind;
} bad_peer_arg_t;

static void *bad_peer_thread(void *arg) {
    bad_peer_arg_t *b = (bad_peer_arg_t *)arg;
    uint8_t rx[256];
    audio_wire_hdr_t hdr;
    uint8_t *payload = NULL;
    if (peer_recv_msg(b->fd, b->is_stream, &hdr, rx, sizeof(rx), &payload) != 1) {
        close(b->fd);
        return NULL;
    }

    uint8_t out[128];
    memset(out, 0, sizeof(out));

    switch (b->kind) {
        case BAD_MAGIC:
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_WIRE_READY_SIZE);
            out[0] = 0xde; out[1] = 0xad;
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_READY_SIZE);
            break;
        case BAD_VERSION:
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_WIRE_READY_SIZE);
            out[4] = 99u;
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_READY_SIZE);
            break;
        case BAD_TYPE_FROM_SERVER:
            audio_wire_encode_hdr(out, AUDIO_MSG_PCM, 0u, hdr.seq, 0u);
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE);
            break;
        case BAD_SEQ: {
            audio_ready_info_t r = {
                .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
            };
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq + 77u, AUDIO_WIRE_READY_SIZE);
            audio_wire_encode_ready(out + AUDIO_WIRE_HDR_SIZE, &r);
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_READY_SIZE);
            break;
        }
        case BAD_READY_RATE: {
            audio_ready_info_t r = {
                .status = 0u, .sample_rate = 0u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
            };
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_WIRE_READY_SIZE);
            audio_wire_encode_ready(out + AUDIO_WIRE_HDR_SIZE, &r);
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_READY_SIZE);
            break;
        }
        case BAD_OVERSIZE_HDR:
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_MAX_PAYLOAD_BYTES + 16u);
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE);
            break;
        case TRUNC_SHORT_HDR:
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_WIRE_READY_SIZE);
            (void)peer_send_raw(b->fd, b->is_stream, out, 10u); /* only 10 bytes */
            break;
        case TRUNC_PAYLOAD:
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_WIRE_READY_SIZE);
            (void)peer_send_raw(b->fd, b->is_stream, out, AUDIO_WIRE_HDR_SIZE + 12u); /* 12/40 bytes */
            break;
        case TRAILING_GARBAGE_SEQPKT: {
            audio_ready_info_t r = {
                .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
            };
            audio_wire_encode_hdr(out, AUDIO_MSG_READY, 0u, hdr.seq, AUDIO_WIRE_READY_SIZE);
            audio_wire_encode_ready(out + AUDIO_WIRE_HDR_SIZE, &r);
            (void)peer_send_raw(b->fd, 0, out, AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_READY_SIZE + 8u);
            break;
        }
    }
    close(b->fd);
    return NULL;
}

static void run_bad_case(int is_stream, enum bad_case_kind kind) {
    int sv[2];
    CHECK_EQ_I(socketpair(AF_UNIX, (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC, 0, sv), 0);

    bad_peer_arg_t arg = { .fd = sv[1], .is_stream = is_stream, .kind = kind };
    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, bad_peer_thread, &arg), 0);

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0],
                                      is_stream ? AUDIO_TRANSPORT_STREAM : AUDIO_TRANSPORT_SEQPACKET),
               AUDIO_BRIDGE_OK);
    audio_bridge_set_io_timeout(&ctx, 300);

    audio_open_params_t op = {
        .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    int rc = audio_bridge_open(&ctx, &op, NULL);
    CHECK_EQ_I(rc, AUDIO_BRIDGE_EPROTO);
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 0);
    audio_bridge_close(&ctx);

    pthread_join(th, NULL);
}

static void test_bad_headers_and_truncation(void) {
    for (int mode = 0; mode < 2; mode++) {
        run_bad_case(mode, BAD_MAGIC);
        run_bad_case(mode, BAD_VERSION);
        run_bad_case(mode, BAD_TYPE_FROM_SERVER);
        run_bad_case(mode, BAD_SEQ);
        run_bad_case(mode, BAD_READY_RATE);
        run_bad_case(mode, BAD_OVERSIZE_HDR);
        run_bad_case(mode, TRUNC_SHORT_HDR);
        run_bad_case(mode, TRUNC_PAYLOAD);
    }
    run_bad_case(0, TRAILING_GARBAGE_SEQPKT);

    /* Helper AUDIO_MSG_ERROR on OPEN keeps socket alive & populates last_wire_error,
     * allowing a subsequent retry on the same connection. */
    {
        int sv[2];
        CHECK_EQ_I(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);
        audio_bridge_t ctx;
        audio_bridge_init(&ctx);
        CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0], AUDIO_TRANSPORT_SEQPACKET), AUDIO_BRIDGE_OK);

        uint8_t ebuf[64];
        size_t elen = audio_wire_encode_error(ebuf, sizeof(ebuf), AUDIO_ERR_AAUDIO_OPEN,
                                              -895, "AAUDIO_ERROR_UNAVAILABLE");
        CHECK_EQ_I(peer_send_msg(sv[1], 0, AUDIO_MSG_ERROR, 0u, 1u, ebuf, (uint32_t)elen), 0);

        audio_open_params_t op = {
            .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
        };
        CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_EHELPER);
        CHECK_EQ_U(ctx.last_wire_error, AUDIO_ERR_AAUDIO_OPEN);
        CHECK_EQ_I(ctx.last_wire_detail, -895);
        CHECK_EQ_I(strcmp(ctx.last_error_text, "AAUDIO_ERROR_UNAVAILABLE"), 0);
        CHECK_EQ_I(ctx.opened, 0);
        CHECK_EQ_I(audio_bridge_is_connected(&ctx), 1);

        /* Retry OPEN (seq=2) succeeds on the same socket */
        audio_ready_info_t r = {
            .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE,
            .device_id = 5
        };
        uint8_t rbuf[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rbuf, &r);
        CHECK_EQ_I(peer_send_msg(sv[1], 0, AUDIO_MSG_READY, 0u, 2u, rbuf, AUDIO_WIRE_READY_SIZE), 0);
        CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ_I(ctx.device_id, 5);

        /* Drain peer's queued OPEN packets before closing */
        audio_bridge_close(&ctx);
        close(sv[1]);
    }
}

/* ------------------------------------------------------------------ */
/* Test 6: Backpressure (EAGAIN, ETIMEDOUT, clean recovery)           */
/* ------------------------------------------------------------------ */

typedef struct {
    int             fd;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             allow_drain;
    uint64_t        frames_drained;
    int             errors;
} bp_peer_t;

static void *bp_peer_thread(void *arg) {
    bp_peer_t *p = (bp_peer_t *)arg;
    uint8_t *rx = malloc(AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES);
    audio_wire_hdr_t hdr;
    uint8_t *payload = NULL;

    /* Handle OPEN immediately */
    if (peer_recv_msg(p->fd, 0, &hdr, rx, AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES, &payload) == 1 &&
        hdr.type == AUDIO_MSG_OPEN) {
        audio_ready_info_t r = {
            .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
        };
        uint8_t rep[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rep, &r);
        (void)peer_send_msg(p->fd, 0, AUDIO_MSG_READY, 0u, hdr.seq, rep, AUDIO_WIRE_READY_SIZE);
    }

    /* Stall reading until main thread fills socket buffer and verifies EAGAIN + ETIMEDOUT */
    pthread_mutex_lock(&p->mu);
    while (!p->allow_drain) pthread_cond_wait(&p->cv, &p->mu);
    pthread_mutex_unlock(&p->mu);

    for (;;) {
        int rr = peer_recv_msg(p->fd, 0, &hdr, rx,
                               AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES, &payload);
        if (rr == 0) break;
        if (rr < 0) { p->errors++; break; }
        if (hdr.type == AUDIO_MSG_PCM) {
            audio_pcm_hdr_t ph;
            if (audio_wire_decode_pcm_hdr(payload, hdr.payload_bytes, 4u, &ph) != AUDIO_ERR_NONE) {
                p->errors++;
                break;
            }
            p->frames_drained += ph.frames;
            if (hdr.flags & AUDIO_FLAG_WANT_ACK) {
                audio_ack_info_t ack = {
                    .status = 0u, .stream_state = AUDIO_STATE_STARTED,
                    .frames_written = p->frames_drained, .frames_read = p->frames_drained
                };
                uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
                audio_wire_encode_ack(abuf, &ack);
                (void)peer_send_msg(p->fd, 0, AUDIO_MSG_ACK, 0u, hdr.seq, abuf, AUDIO_WIRE_ACK_SIZE);
            }
        } else if (hdr.type == AUDIO_MSG_DRAIN || hdr.type == AUDIO_MSG_CLOSE) {
            audio_ack_info_t ack = {
                .status = 0u, .stream_state = AUDIO_STATE_STARTED,
                .frames_written = p->frames_drained, .frames_read = p->frames_drained
            };
            uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
            audio_wire_encode_ack(abuf, &ack);
            (void)peer_send_msg(p->fd, 0, AUDIO_MSG_ACK, 0u, hdr.seq, abuf, AUDIO_WIRE_ACK_SIZE);
            if (hdr.type == AUDIO_MSG_CLOSE) break;
        }
    }
    free(rx);
    return NULL;
}

static void test_backpressure(void) {
    int sv[2];
    CHECK_EQ_I(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);

    /* Shrink socket buffers so backpressure triggers reliably in a few packets */
    int small_buf = 16384;
    (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small_buf, sizeof(small_buf));
    (void)setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small_buf, sizeof(small_buf));

    bp_peer_t bp;
    memset(&bp, 0, sizeof(bp));
    bp.fd = sv[1];
    pthread_mutex_init(&bp.mu, NULL);
    pthread_cond_init(&bp.cv, NULL);

    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, bp_peer_thread, &bp), 0);

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0], AUDIO_TRANSPORT_SEQPACKET), AUDIO_BRIDGE_OK);

    audio_open_params_t op = {
        .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_OK);

    /* Push 1024-frame (4 KiB) chunks non-blockingly until EAGAIN */
    int16_t chunk[1024 * 2];
    memset(chunk, 0x11, sizeof(chunk));
    uint64_t total_accepted = 0;
    int hit_eagain = 0;
    for (int i = 0; i < 200; i++) {
        uint32_t sent = 0;
        int rc = audio_bridge_write_pcm(&ctx, chunk, 1024u, 0u, 0u, 0, &sent);
        total_accepted += sent;
        if (rc == AUDIO_BRIDGE_EAGAIN) {
            hit_eagain = 1;
            break;
        }
        CHECK_EQ_I(rc, AUDIO_BRIDGE_OK);
    }
    CHECK_EQ_I(hit_eagain, 1);
    CHECK(total_accepted > 0u);
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 1); /* framing stays alive on EAGAIN! */

    /* Bounded write while full must return ETIMEDOUT cleanly */
    int64_t t0 = now_ms();
    uint32_t sent_tmo = 999u;
    int rc_tmo = audio_bridge_write_pcm(&ctx, chunk, 1024u, 0u, 0u, 40, &sent_tmo);
    int64_t dt = now_ms() - t0;
    CHECK_EQ_I(rc_tmo, AUDIO_BRIDGE_ETIMEDOUT);
    CHECK_EQ_U(sent_tmo, 0u);
    CHECK(dt >= 30 && dt < 400);
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 1);

    /* Release reader, then verify subsequent write + drain recover 100% cleanly */
    pthread_mutex_lock(&bp.mu);
    bp.allow_drain = 1;
    pthread_cond_signal(&bp.cv);
    pthread_mutex_unlock(&bp.mu);

    uint32_t sent_after = 0;
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, chunk, 1024u, 0u, 1u, 1000, &sent_after),
               AUDIO_BRIDGE_OK);
    CHECK_EQ_U(sent_after, 1024u);
    total_accepted += sent_after;
    CHECK_EQ_I(audio_bridge_drain(&ctx, 1000), AUDIO_BRIDGE_OK);
    audio_bridge_close(&ctx);

    pthread_join(th, NULL);
    close(sv[1]);
    pthread_cond_destroy(&bp.cv);
    pthread_mutex_destroy(&bp.mu);

    CHECK_EQ_I(bp.errors, 0);
    CHECK_EQ_U(bp.frames_drained, total_accepted);

    /* Also exercise SOCK_STREAM backpressure with non-blocking timeout_ms=0:
     * must return EAGAIN or cleanly disconnect on mid-frame stall, never hang. */
    {
        int ssv[2];
        CHECK_EQ_I(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ssv), 0);
        int sb = 8192;
        (void)setsockopt(ssv[0], SOL_SOCKET, SO_SNDBUF, &sb, sizeof(sb));
        (void)setsockopt(ssv[1], SOL_SOCKET, SO_RCVBUF, &sb, sizeof(sb));

        audio_bridge_t sctx;
        audio_bridge_init(&sctx);
        CHECK_EQ_I(audio_bridge_attach_fd(&sctx, ssv[0], AUDIO_TRANSPORT_STREAM), AUDIO_BRIDGE_OK);

        /* Handshake OPEN/READY inline on ssv[1] */
        audio_ready_info_t r = {
            .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
        };
        uint8_t rep[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rep, &r);
        /* Pre-queue READY for seq=1 so audio_bridge_open completes without a peer thread */
        CHECK_EQ_I(peer_send_msg(ssv[1], 1, AUDIO_MSG_READY, 0u, 1u, rep, AUDIO_WIRE_READY_SIZE), 0);
        CHECK_EQ_I(audio_bridge_open(&sctx, &op, NULL), AUDIO_BRIDGE_OK);

        int stopped = 0;
        for (int i = 0; i < 400; i++) {
            int rc = audio_bridge_write_pcm(&sctx, chunk, 1024u, 0u, 0u, 0, NULL);
            if (rc == AUDIO_BRIDGE_EAGAIN || rc == AUDIO_BRIDGE_EDISCONN) {
                stopped = 1;
                break;
            }
            CHECK_EQ_I(rc, AUDIO_BRIDGE_OK);
        }
        CHECK_EQ_I(stopped, 1);
        audio_bridge_close(&sctx);
        close(ssv[1]);
    }
}

/* ------------------------------------------------------------------ */
/* Test 7: Abrupt helper disconnect (no SIGPIPE, clean EDISCONN)      */
/* ------------------------------------------------------------------ */

static void *disconnect_peer_thread(void *arg) {
    int fd = *(int *)arg;
    uint8_t rx[AUDIO_WIRE_HDR_SIZE + 4096];
    audio_wire_hdr_t hdr;
    uint8_t *payload = NULL;

    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_OPEN) {
        audio_ready_info_t r = {
            .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
        };
        uint8_t rep[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rep, &r);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_READY, 0u, hdr.seq, rep, AUDIO_WIRE_READY_SIZE);
    }
    /* Read 1 PCM packet, then crash/close abruptly without ACK */
    (void)peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload);
    close(fd);
    return NULL;
}

static void test_helper_disconnect(void) {
    int sv[2];
    CHECK_EQ_I(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);

    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, disconnect_peer_thread, &sv[1]), 0);

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0], AUDIO_TRANSPORT_SEQPACKET), AUDIO_BRIDGE_OK);
    audio_open_params_t op = {
        .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_OK);

    int16_t pcm[256 * 2];
    memset(pcm, 0, sizeof(pcm));
    /* Request ACK; peer reads packet then closes without replying -> EDISCONN */
    int rc = audio_bridge_write_pcm(&ctx, pcm, 256u, 0u, 1u, 500, NULL);
    CHECK_EQ_I(rc, AUDIO_BRIDGE_EDISCONN);
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 0);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_DISCONNECTED);

    /* Subsequent writes/drain must cleanly return EDISCONN without SIGPIPE */
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, pcm, 256u, 0u, 0u, 0, NULL), AUDIO_BRIDGE_EDISCONN);
    CHECK_EQ_I(audio_bridge_drain(&ctx, 100), AUDIO_BRIDGE_EDISCONN);

    /* Double-close is safe & idempotent */
    audio_bridge_close(&ctx);
    audio_bridge_close(&ctx);

    pthread_join(th, NULL);
}

/* ------------------------------------------------------------------ */
/* Test 8: Interleaved async events (xrun, route, focus) & ring cap   */
/* ------------------------------------------------------------------ */

static void *events_peer_thread(void *arg) {
    int fd = *(int *)arg;
    uint8_t rx[AUDIO_WIRE_HDR_SIZE + 4096];
    audio_wire_hdr_t hdr;
    uint8_t *payload = NULL;

    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_OPEN) {
        audio_ready_info_t r = {
            .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE,
            .device_id = 3
        };
        uint8_t rep[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rep, &r);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_READY, 0u, hdr.seq, rep, AUDIO_WIRE_READY_SIZE);
    }

    /* On first PCM (with WANT_ACK), send 2 async events BEFORE the ACK */
    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_PCM) {
        uint8_t ebuf[AUDIO_WIRE_EVENT_SIZE];
        audio_event_info_t ev1 = {
            .event_kind = AUDIO_EV_UNDERRUN, .xrun_count = 3u,
            .device_id = 3, .focus_state = AUDIO_FOCUS_GAIN, .frames_read = 128u
        };
        audio_wire_encode_event(ebuf, &ev1);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_EVENT, 0u, 0u, ebuf, AUDIO_WIRE_EVENT_SIZE);

        audio_event_info_t ev2 = {
            .event_kind = AUDIO_EV_ROUTE_CHANGED, .xrun_count = 3u,
            .device_id = 42, .focus_state = AUDIO_FOCUS_GAIN, .frames_read = 256u
        };
        audio_wire_encode_event(ebuf, &ev2);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_EVENT, 0u, 0u, ebuf, AUDIO_WIRE_EVENT_SIZE);

        audio_ack_info_t ack = {
            .status = 0u, .stream_state = AUDIO_STATE_STARTED, .xrun_count = 3u,
            .focus_state = AUDIO_FOCUS_GAIN, .device_id = 42,
            .frames_written = 256u, .frames_read = 256u
        };
        uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
        audio_wire_encode_ack(abuf, &ack);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_ACK, 0u, hdr.seq, abuf, AUDIO_WIRE_ACK_SIZE);
    }

    /* On second PCM, simulate audio focus loss error */
    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_PCM) {
        uint8_t ebuf[AUDIO_WIRE_EVENT_SIZE];
        audio_event_info_t ev = {
            .event_kind = AUDIO_EV_FOCUS_LOST, .xrun_count = 3u,
            .device_id = 42, .focus_state = AUDIO_FOCUS_LOSS_TRANSIENT, .frames_read = 256u
        };
        audio_wire_encode_event(ebuf, &ev);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_EVENT, 0u, 0u, ebuf, AUDIO_WIRE_EVENT_SIZE);

        uint8_t errbuf[64];
        size_t elen = audio_wire_encode_error(errbuf, sizeof(errbuf), AUDIO_ERR_FOCUS_LOST,
                                              0, "focus stolen by phone call");
        (void)peer_send_msg(fd, 0, AUDIO_MSG_ERROR, 0u, hdr.seq, errbuf, (uint32_t)elen);
    }

    /* Push 20 events to exercise ring overflow (capacity = 16 -> 4 dropped) */
    for (uint32_t i = 0; i < 20u; i++) {
        uint8_t ebuf[AUDIO_WIRE_EVENT_SIZE];
        audio_event_info_t ev = {
            .event_kind = AUDIO_EV_UNDERRUN, .xrun_count = 10u + i,
            .device_id = 42, .focus_state = AUDIO_FOCUS_GAIN, .frames_read = 500u + i
        };
        audio_wire_encode_event(ebuf, &ev);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_EVENT, 0u, 0u, ebuf, AUDIO_WIRE_EVENT_SIZE);
    }

    /* Wait for CLOSE */
    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_CLOSE) {
        audio_ack_info_t ack;
        memset(&ack, 0, sizeof(ack));
        uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
        audio_wire_encode_ack(abuf, &ack);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_ACK, 0u, hdr.seq, abuf, AUDIO_WIRE_ACK_SIZE);
    }
    close(fd);
    return NULL;
}

static void test_events_and_focus(void) {
    int sv[2];
    CHECK_EQ_I(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);

    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, events_peer_thread, &sv[1]), 0);

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0], AUDIO_TRANSPORT_SEQPACKET), AUDIO_BRIDGE_OK);

    audio_open_params_t op = {
        .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ_I(ctx.device_id, 3);

    int16_t pcm[256 * 2];
    memset(pcm, 0, sizeof(pcm));
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, pcm, 256u, 0u, 1u, 500, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(ctx.xrun_count, 3u);
    CHECK_EQ_I(ctx.device_id, 42);

    audio_event_info_t ev;
    CHECK_EQ_I(audio_bridge_pop_event(&ctx, &ev), 1);
    CHECK_EQ_U(ev.event_kind, AUDIO_EV_UNDERRUN);
    CHECK_EQ_U(ev.xrun_count, 3u);
    CHECK_EQ_I(audio_bridge_pop_event(&ctx, &ev), 1);
    CHECK_EQ_U(ev.event_kind, AUDIO_EV_ROUTE_CHANGED);
    CHECK_EQ_I(ev.device_id, 42);
    CHECK_EQ_I(audio_bridge_pop_event(&ctx, &ev), 0);

    /* Focus loss on second PCM */
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, pcm, 256u, 0u, 1u, 500, NULL), AUDIO_BRIDGE_EFOCUS);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_INTERRUPTED);
    CHECK_EQ_U(ctx.focus_state, AUDIO_FOCUS_LOSS_TRANSIENT);
    CHECK_EQ_U(ctx.last_wire_error, AUDIO_ERR_FOCUS_LOST);
    CHECK_EQ_I(strcmp(ctx.last_error_text, "focus stolen by phone call"), 0);
    CHECK_EQ_I(audio_bridge_pop_event(&ctx, &ev), 1);
    CHECK_EQ_U(ev.event_kind, AUDIO_EV_FOCUS_LOST);

    /* Poll burst of 20 events -> ring holds newest 16 (xrun 14..29), 4 dropped */
    sleep_ms(30);
    CHECK_EQ_I(audio_bridge_poll_events(&ctx, 100), AUDIO_BRIDGE_OK);
    CHECK_EQ_U(ctx.events_dropped, 4u);
    CHECK_EQ_U(ctx.xrun_count, 29u);
    for (uint32_t i = 0; i < AUDIO_BRIDGE_EVENT_QUEUE_LEN; i++) {
        CHECK_EQ_I(audio_bridge_pop_event(&ctx, &ev), 1);
        CHECK_EQ_U(ev.xrun_count, 14u + i);
    }
    CHECK_EQ_I(audio_bridge_pop_event(&ctx, &ev), 0);

    audio_bridge_close(&ctx);
    pthread_join(th, NULL);
}

/* ------------------------------------------------------------------ */
/* Test 8b: Transient route disconnect preserves transport socket     */
/* ------------------------------------------------------------------ */

static void *transient_route_peer_thread(void *arg) {
    int fd = *(int *)arg;
    uint8_t rx[AUDIO_WIRE_HDR_SIZE + 4096];
    audio_wire_hdr_t hdr;
    uint8_t *payload = NULL;

    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_OPEN) {
        audio_ready_info_t r = {
            .status = 0u, .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE,
            .device_id = 3
        };
        uint8_t rep[AUDIO_WIRE_READY_SIZE];
        audio_wire_encode_ready(rep, &r);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_READY, 0u, hdr.seq, rep, AUDIO_WIRE_READY_SIZE);
    }

    /* First PCM triggers transient route disconnect (socket stays open) */
    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_PCM) {
        uint8_t ebuf[AUDIO_WIRE_EVENT_SIZE];
        audio_event_info_t ev = {
            .event_kind = AUDIO_EV_DISCONNECTED, .xrun_count = 0u,
            .device_id = 3, .focus_state = AUDIO_FOCUS_GAIN, .frames_read = 0u
        };
        audio_wire_encode_event(ebuf, &ev);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_EVENT, 0u, 0u, ebuf, AUDIO_WIRE_EVENT_SIZE);

        uint8_t errbuf[64];
        size_t elen = audio_wire_encode_error(errbuf, sizeof(errbuf), AUDIO_ERR_DISCONNECTED,
                                              0, "audio device unavailable; PCM dropped");
        (void)peer_send_msg(fd, 0, AUDIO_MSG_ERROR, 0u, hdr.seq, errbuf, (uint32_t)elen);
    }

    /* Second PCM succeeds after route rebuild */
    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_PCM) {
        uint8_t ebuf[AUDIO_WIRE_EVENT_SIZE];
        audio_event_info_t ev = {
            .event_kind = AUDIO_EV_ROUTE_CHANGED, .xrun_count = 0u,
            .device_id = 17, .focus_state = AUDIO_FOCUS_GAIN, .frames_read = 256u
        };
        audio_wire_encode_event(ebuf, &ev);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_EVENT, 0u, 0u, ebuf, AUDIO_WIRE_EVENT_SIZE);

        audio_ack_info_t ack = {
            .status = 0u, .stream_state = AUDIO_STATE_STARTED, .xrun_count = 0u,
            .focus_state = AUDIO_FOCUS_GAIN, .device_id = 17,
            .frames_written = 256u, .frames_read = 256u
        };
        uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
        audio_wire_encode_ack(abuf, &ack);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_ACK, 0u, hdr.seq, abuf, AUDIO_WIRE_ACK_SIZE);
    }

    if (peer_recv_msg(fd, 0, &hdr, rx, sizeof(rx), &payload) == 1 &&
        hdr.type == AUDIO_MSG_CLOSE) {
        audio_ack_info_t ack;
        memset(&ack, 0, sizeof(ack));
        ack.stream_state = AUDIO_STATE_CLOSED;
        uint8_t abuf[AUDIO_WIRE_ACK_SIZE];
        audio_wire_encode_ack(abuf, &ack);
        (void)peer_send_msg(fd, 0, AUDIO_MSG_ACK, 0u, hdr.seq, abuf, AUDIO_WIRE_ACK_SIZE);
    }
    close(fd);
    return NULL;
}

static void test_transient_route_disconnect(void) {
    int sv[2];
    CHECK_EQ_I(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);

    pthread_t th;
    CHECK_EQ_I(pthread_create(&th, NULL, transient_route_peer_thread, &sv[1]), 0);

    audio_bridge_t ctx;
    audio_bridge_init(&ctx);
    CHECK_EQ_I(audio_bridge_attach_fd(&ctx, sv[0], AUDIO_TRANSPORT_SEQPACKET), AUDIO_BRIDGE_OK);

    audio_open_params_t op = {
        .sample_rate = 48000u, .channels = 2u, .format = AUDIO_FMT_PCM_S16LE
    };
    CHECK_EQ_I(audio_bridge_open(&ctx, &op, NULL), AUDIO_BRIDGE_OK);

    int16_t pcm[256 * 2];
    memset(pcm, 0, sizeof(pcm));
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, pcm, 256u, 0u, 1u, 500, NULL), AUDIO_BRIDGE_EDISCONN);
    /* Socket stays connected across transient AUDIO_ERR_DISCONNECTED */
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 1);
    CHECK_EQ_U(ctx.last_wire_error, AUDIO_ERR_DISCONNECTED);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_DISCONNECTED);

    /* Next write succeeds on the same socket after AUDIO_EV_ROUTE_CHANGED */
    CHECK_EQ_I(audio_bridge_write_pcm(&ctx, pcm, 256u, 0u, 1u, 500, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ_I(audio_bridge_is_connected(&ctx), 1);
    CHECK_EQ_I(ctx.device_id, 17);
    CHECK_EQ_U(ctx.stream_state, AUDIO_STATE_STARTED);

    audio_bridge_close(&ctx);
    pthread_join(th, NULL);
}

/* ------------------------------------------------------------------ */
/* Test 9: End-to-end AudioProbe fixture (positive + negative runs)   */
/* ------------------------------------------------------------------ */

typedef struct {
    int           lfd;
    sine_helper_t helper;
} probe_srv_t;

static void *probe_srv_thread(void *arg) {
    probe_srv_t *s = (probe_srv_t *)arg;
    struct pollfd pfd = { .fd = s->lfd, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 3000) <= 0) return NULL;
    int cfd = accept(s->lfd, NULL, NULL);
    if (cfd < 0) return NULL;
    s->helper.fd = cfd;
    (void)sine_helper_thread(&s->helper);
    close(cfd);
    return NULL;
}

static int run_child_argv(const char *bin, char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(bin, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR) continue;
        return -1;
    }
    if (!WIFEXITED(status)) return -2;
    return WEXITSTATUS(status);
}

static void test_audio_probe_e2e(void) {
    const char *bin = getenv("AUDIO_PROBE_BIN");
    if (!bin || bin[0] == '\0') return;

    (void)mkdir("build", 0755);
    (void)mkdir("build/tmp", 0755);

    /* 1. Positive S16LE 160 ms (7,680 frames) over SOCK_SEQPACKET +
     *    Positive F32LE 140 ms (6,720 frames) over SOCK_STREAM (AUTO fallback). */
    const struct {
        int         is_stream;
        uint32_t    format;
        const char *fmt_arg;
        const char *ms_arg;
        uint32_t    want_frames;
    } cases[2] = {
        { 0, AUDIO_FMT_PCM_S16LE, "s16", "160", 7680u },
        { 1, AUDIO_FMT_PCM_F32LE, "f32", "140", 6720u },
    };

    char missing_path[112];
    snprintf(missing_path, sizeof(missing_path),
             "build/tmp/audio-probe-missing-%ld.sock", (long)getpid());
    (void)unlink(missing_path);

    for (int i = 0; i < 2; i++) {
        char sock_path[112];
        snprintf(sock_path, sizeof(sock_path),
                 "build/tmp/audio-probe-srv-%ld-%d.sock", (long)getpid(), i);
        int lfd = bind_unix_listener(sock_path, cases[i].is_stream);
        CHECK(lfd >= 0);

        uint32_t fb = audio_bridge_frame_bytes(cases[i].format, 2u);
        size_t cap = (size_t)cases[i].want_frames * (size_t)fb;
        uint8_t *captured = calloc(1, cap);
        CHECK(captured != NULL);

        probe_srv_t srv;
        memset(&srv, 0, sizeof(srv));
        srv.lfd = lfd;
        srv.helper.is_stream = cases[i].is_stream;
        srv.helper.expected_rate = 48000u;
        srv.helper.expected_channels = 2u;
        srv.helper.expected_format = cases[i].format;
        srv.helper.captured = captured;
        srv.helper.captured_cap = cap;

        pthread_t th;
        CHECK_EQ_I(pthread_create(&th, NULL, probe_srv_thread, &srv), 0);

        char *argv[] = {
            (char *)bin,
            "--sock", sock_path,
            "--missing-sock", missing_path,
            "--format", (char *)cases[i].fmt_arg,
            "--ms", (char *)cases[i].ms_arg,
            NULL
        };
        int exit_rc = run_child_argv(bin, argv);
        pthread_join(th, NULL);
        close(lfd);
        (void)unlink(sock_path);

        CHECK_EQ_I(exit_rc, 0);
        CHECK_EQ_I(srv.helper.proto_errors, 0);
        CHECK_EQ_U(srv.helper.frames_received, cases[i].want_frames);
        CHECK_EQ_U(srv.helper.captured_bytes, cap);
        CHECK_EQ_I(srv.helper.saw_drain, 1);
        CHECK_EQ_I(srv.helper.saw_status, 1);
        CHECK_EQ_I(srv.helper.saw_close, 1);

        /* Validate freestanding polynomial sine inside steady-state center (skip 5 ms fade). */
        uint32_t trim = 480u; /* 10 ms trimmed each end */
        validate_stereo_sine(captured + (size_t)trim * fb,
                             cases[i].want_frames - 2u * trim,
                             cases[i].format, 48000.0, 440.0, 0.25);
        free(captured);
    }

    /* 2. Negative arm: --expect-missing against absent socket -> exit 0. */
    {
        char *argv[] = {
            (char *)bin,
            "--sock", missing_path,
            "--missing-sock", missing_path,
            "--expect-missing",
            NULL
        };
        CHECK_EQ_I(run_child_argv(bin, argv), 0);
    }

    /* 3. Negative arm: positive mode against absent socket -> MUST exit non-zero (never fake OK). */
    {
        char *argv[] = {
            (char *)bin,
            "--sock", missing_path,
            "--missing-sock", missing_path,
            NULL
        };
        CHECK_EQ_I(run_child_argv(bin, argv), 1);
    }
}

int main(void) {
    /* Do NOT ignore SIGPIPE here: audio_bridge itself must pass MSG_NOSIGNAL
     * so disconnected helpers never raise SIGPIPE. */
    test_wire_codec();
    test_absent_and_connect();
    test_sine_pcm_streaming();
    test_bad_headers_and_truncation();
    test_backpressure();
    test_helper_disconnect();
    test_events_and_focus();
    test_transient_route_disconnect();
    test_audio_probe_e2e();

    if (g_failures != 0) {
        fprintf(stderr, "audio_bridge_test: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("audio_bridge_test: PASS (%d checks)\n", g_checks);
    return 0;
}
