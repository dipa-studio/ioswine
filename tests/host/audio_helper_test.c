/*
 * audio_helper_test.c - Host protocol & behaviour tests for
 * android/audio/audio_helper.c against the AAudio mock in tests/host/aaudio-mock.
 *
 * Covers: ISWA v1 framing (SEQPACKET + STREAM) and every malformed-frame
 * path, SO_PEERCRED UID pinning, CLOSE + reconnect on one helper instance
 * (AudioRemoteIOProbe --restart, mpv loadfile reloads), overlapping sessions,
 * 44.1/48/24/22.05 kHz x S16/F32 x mono/stereo byte-exact playback, ring
 * wraparound, primed start / padded drain with zero xruns, underrun events and
 * adaptive buffer growth, flood backpressure, idle auto-pause, silence, PAUSE /
 * RESUME / FLUSH, focus signals, route-change rebuild via error callback and
 * via write/state, rebuild failure + backoff recovery, SIGTERM/SIGINT/SIGHUP
 * teardown, socket path safety, CLI parsing and --probe.
 *
 * Build & run: android/audio/test_audio_helper.sh (plain + ASan/UBSan).
 */
#define _GNU_SOURCE
#define AUDIO_HELPER_NO_MAIN
#include "../../android/audio/audio_helper.c"

#include "aaudio_mock.h"

#include <fcntl.h>

/* ------------------------------------------------------------------ */
/* Harness                                                            */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;
static const char *g_test = "";

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s] %s:%d: %s\n", g_test, __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_EQ(a, b) do { \
    long long _a = (long long)(a), _b = (long long)(b); \
    g_checks++; \
    if (_a != _b) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s] %s:%d: %s == %s (%lld vs %lld)\n", g_test, __FILE__, \
                __LINE__, #a, #b, _a, _b); \
    } \
} while (0)

#define WAIT_FOR(cond, ms) do { \
    int64_t _deadline = monotonic_ms() + (ms); \
    while (!(cond) && monotonic_ms() < _deadline) sleep_ms(5); \
} while (0)

static char g_dir[256];
static int g_seq = 0;
static int g_verbose = 0;

typedef struct {
    pthread_t   tid;
    char        path[108];
    helper_cfg_t cfg;
    int         rc;
    atomic_int  done;
} srv_t;

static void *srv_main(void *arg) {
    srv_t *s = arg;
    s->rc = run_serve(s->path, &s->cfg);
    atomic_store(&s->done, 1);
    return NULL;
}

static void cfg_quiet(helper_cfg_t *cfg) {
    helper_cfg_init(cfg);
    cfg->quiet = !g_verbose;
}

static void srv_path(srv_t *s, bool fs) {
    g_seq++;
    if (fs) {
        if (snprintf(s->path, sizeof(s->path), "%s/h%d.sock", g_dir, g_seq) >= (int)sizeof(s->path)) {
            fprintf(stderr, "socket path too long; set AUDIO_HELPER_TEST_DIR\n");
            abort();
        }
    } else {
        snprintf(s->path, sizeof(s->path), "@ioswine-ah-test-%d-%d", (int)getpid(), g_seq);
    }
}

static bool srv_start_at(srv_t *s, const helper_cfg_t *cfg) {
    s->cfg = *cfg;
    s->rc = -100;
    atomic_init(&s->done, 0);
    g_stop = 0;
    atomic_store(&g_serve_listening, 0);
    if (pthread_create(&s->tid, NULL, srv_main, s) != 0) return false;
    WAIT_FOR(atomic_load(&g_serve_listening) == 1 || atomic_load(&s->done), 2000);
    return atomic_load(&g_serve_listening) == 1;
}

static bool srv_start(srv_t *s, const helper_cfg_t *cfg, bool fs) {
    memset(s->path, 0, sizeof(s->path));
    srv_path(s, fs);
    return srv_start_at(s, cfg);
}

static int srv_stop(srv_t *s) {
    g_stop = 1;
    pthread_join(s->tid, NULL);
    g_stop = 0;
    return s->rc;
}

static bool path_exists(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}

/* ------------------------------------------------------------------ */
/* PCM fixtures                                                       */
/* ------------------------------------------------------------------ */

static uint32_t fmt_bytes(uint32_t fmt) { return fmt == AUDIO_FMT_PCM_S16LE ? 2u : 4u; }

/* Deterministic, never-silent pattern so byte-exact checks catch reordering. */
static uint8_t *make_pcm(uint32_t fmt, uint32_t ch, uint32_t frames, uint32_t seed) {
    size_t n = (size_t)frames * ch;
    uint8_t *buf = malloc(n * fmt_bytes(fmt) + 1);
    uint32_t x = seed * 2654435761u + 12345u;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        if (fmt == AUDIO_FMT_PCM_S16LE) {
            int16_t v = (int16_t)((int32_t)(x >> 16) - 32768);
            if (v == 0) v = 1;
            memcpy(buf + i * 2, &v, 2);
        } else {
            float v = (float)((double)(x >> 8) / 16777216.0 - 0.5);
            if (v == 0.0f) v = 0.25f;
            memcpy(buf + i * 4, &v, 4);
        }
    }
    return buf;
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i]) return false;
    return true;
}

/* Device consumed exactly `sent` (in order), followed only by silence. */
static bool capture_matches(int idx, const uint8_t *sent, size_t sent_bytes) {
    size_t cap = sent_bytes + 4u * 1024u * 1024u;
    uint8_t *buf = malloc(cap);
    size_t n = aaudio_mock_capture(idx, buf, cap);
    bool ok = n >= sent_bytes && memcmp(buf, sent, sent_bytes) == 0 &&
              all_zero(buf + sent_bytes, n - sent_bytes);
    if (!ok) {
        fprintf(stderr, "  capture mismatch idx=%d captured=%zu sent=%zu\n", idx, n, sent_bytes);
        for (size_t i = 0; i < sent_bytes && i < n; i++) {
            if (buf[i] != sent[i]) {
                fprintf(stderr, "  first diff at byte %zu\n", i);
                break;
            }
        }
    }
    free(buf);
    return ok;
}

static aaudio_mock_stream_info_t minfo(int idx) {
    aaudio_mock_stream_info_t i;
    memset(&i, 0, sizeof(i));
    (void)aaudio_mock_stream_info(idx, &i);
    return i;
}

static audio_open_params_t mkparams(uint32_t rate, uint32_t ch, uint32_t fmt, uint32_t flags) {
    audio_open_params_t p;
    memset(&p, 0, sizeof(p));
    p.sample_rate = rate;
    p.channels = ch;
    p.format = fmt;
    p.usage = AUDIO_USAGE_MEDIA;
    p.content_type = AUDIO_CONTENT_MUSIC;
    p.open_flags = flags;
    return p;
}

static void mock_reset_default(void) {
    aaudio_mock_config_t mc;
    aaudio_mock_config_default(&mc);
    aaudio_mock_reset(&mc);
}

/* ------------------------------------------------------------------ */
/* Raw wire client                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t flags;
    uint32_t seq;
    uint32_t len;
    uint8_t  p[AUDIO_MAX_PAYLOAD_BYTES];
} rmsg_t;

static int raw_connect(const char *path, int is_stream) {
    struct sockaddr_un sa;
    socklen_t alen;
    size_t len = strlen(path);
    int fd = socket(AF_UNIX, (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (path[0] == '@') {
        memcpy(sa.sun_path + 1, path + 1, len - 1);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len);
    } else {
        memcpy(sa.sun_path, path, len + 1);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1);
    }
    if (connect(fd, (struct sockaddr *)&sa, alen) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

static int raw_send_hdr(int fd, uint32_t magic, uint16_t version, uint16_t type, uint32_t flags,
                        uint32_t seq, uint32_t hdr_len, const void *payload, uint32_t len) {
    uint8_t buf[AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES + 64];
    put32(buf, magic);
    put16(buf + 4, version);
    put16(buf + 6, type);
    put32(buf + 8, flags);
    put32(buf + 12, seq);
    put32(buf + 16, hdr_len);
    if (len) memcpy(buf + AUDIO_WIRE_HDR_SIZE, payload, len);
    ssize_t n = send(fd, buf, AUDIO_WIRE_HDR_SIZE + len, MSG_NOSIGNAL);
    return n == (ssize_t)(AUDIO_WIRE_HDR_SIZE + len) ? 0 : -1;
}

static int raw_send(int fd, uint16_t type, uint32_t flags, uint32_t seq, const void *payload,
                    uint32_t len) {
    return raw_send_hdr(fd, AUDIO_WIRE_MAGIC, AUDIO_WIRE_VERSION, type, flags, seq, len,
                        payload, len);
}

static int recv_exact_to(int fd, uint8_t *buf, size_t want, int timeout_ms) {
    size_t got = 0;
    int64_t deadline = monotonic_ms() + timeout_ms;
    while (got < want) {
        int rem = (int)(deadline - monotonic_ms());
        if (rem <= 0) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, rem) <= 0) return -1;
        ssize_t n = recv(fd, buf + got, want - got, 0);
        if (n == 0) return got == 0 ? 0 : -2;
        if (n < 0) return (errno == ECONNRESET && got == 0) ? 0 : -1;
        got += (size_t)n;
    }
    return 1;
}

/* 1 message, 0 EOF, -1 timeout/error. */
static int raw_recv(int fd, int is_stream, rmsg_t *m, int timeout_ms) {
    uint8_t buf[AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES];
    if (!is_stream) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, timeout_ms) <= 0) return -1;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n == 0 || (n < 0 && errno == ECONNRESET)) return 0;
        if (n < (ssize_t)AUDIO_WIRE_HDR_SIZE) return -1;
        m->len = get32(buf + 16);
        if ((size_t)n != AUDIO_WIRE_HDR_SIZE + m->len) return -1;
    } else {
        int r = recv_exact_to(fd, buf, AUDIO_WIRE_HDR_SIZE, timeout_ms);
        if (r <= 0) return r == 0 ? 0 : -1;
        m->len = get32(buf + 16);
        if (m->len > AUDIO_MAX_PAYLOAD_BYTES) return -1;
        if (m->len && recv_exact_to(fd, buf + AUDIO_WIRE_HDR_SIZE, m->len, timeout_ms) != 1) {
            return -1;
        }
    }
    m->magic = get32(buf);
    m->version = get16(buf + 4);
    m->type = get16(buf + 6);
    m->flags = get32(buf + 8);
    m->seq = get32(buf + 12);
    if (m->len) memcpy(m->p, buf + AUDIO_WIRE_HDR_SIZE, m->len);
    return 1;
}

/* Next non-EVENT message (events are counted). */
static int raw_next(int fd, int is_stream, rmsg_t *m, int timeout_ms, int *events) {
    int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        int rem = (int)(deadline - monotonic_ms());
        if (rem < 1) rem = 1;
        int r = raw_recv(fd, is_stream, m, rem);
        if (r != 1) return r;
        if (m->type == AUDIO_MSG_EVENT) {
            if (events) (*events)++;
            continue;
        }
        return 1;
    }
}

static bool raw_expect_error(int fd, int is_stream, uint32_t code, uint32_t seq,
                             audio_error_info_t *out) {
    rmsg_t m;
    audio_error_info_t e;
    if (raw_next(fd, is_stream, &m, 2000, NULL) != 1) return false;
    if (m.magic != AUDIO_WIRE_MAGIC || m.version != AUDIO_WIRE_VERSION) return false;
    if (m.type != AUDIO_MSG_ERROR || m.seq != seq) {
        fprintf(stderr, "  expected ERROR(%u) seq %u, got type 0x%x seq %u\n", code, seq,
                m.type, m.seq);
        return false;
    }
    if (audio_wire_decode_error(m.p, m.len, &e) != AUDIO_ERR_NONE) return false;
    if (out) *out = e;
    if (e.error_code != code) {
        fprintf(stderr, "  expected error %u, got %u (%s)\n", code, e.error_code, e.text);
        return false;
    }
    return true;
}

static bool raw_expect_ack(int fd, int is_stream, uint32_t seq, audio_ack_info_t *out) {
    rmsg_t m;
    audio_ack_info_t a;
    if (raw_next(fd, is_stream, &m, 3000, NULL) != 1) return false;
    if (m.type != AUDIO_MSG_ACK || m.seq != seq) {
        fprintf(stderr, "  expected ACK seq %u, got type 0x%x seq %u\n", seq, m.type, m.seq);
        return false;
    }
    if (audio_wire_decode_ack(m.p, m.len, &a) != AUDIO_ERR_NONE) return false;
    if (out) *out = a;
    return true;
}

static bool raw_expect_eof(int fd, int is_stream, int timeout_ms) {
    rmsg_t m;
    int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        int rem = (int)(deadline - monotonic_ms());
        if (rem <= 0) return false;
        int r = raw_recv(fd, is_stream, &m, rem);
        if (r == 0) return true;
        if (r < 0) return false;
    }
}

static bool raw_open(int fd, int is_stream, uint32_t rate, uint32_t ch, uint32_t fmt,
                     uint32_t seq, audio_ready_info_t *ready) {
    uint8_t p[AUDIO_WIRE_OPEN_SIZE];
    audio_open_params_t op = mkparams(rate, ch, fmt, 0u);
    rmsg_t m;
    audio_ready_info_t r;
    audio_wire_encode_open(p, &op);
    if (raw_send(fd, AUDIO_MSG_OPEN, 0, seq, p, sizeof(p)) != 0) return false;
    if (raw_next(fd, is_stream, &m, 3000, NULL) != 1) return false;
    if (m.type != AUDIO_MSG_READY || m.seq != seq) return false;
    if (audio_wire_decode_ready(m.p, m.len, &r) != AUDIO_ERR_NONE) return false;
    if (ready) *ready = r;
    return true;
}

static int raw_pcm(int fd, uint32_t flags, uint32_t seq, uint32_t frames, uint32_t pcm_flags,
                   const uint8_t *pcm, uint32_t bytes) {
    uint8_t p[AUDIO_MAX_PAYLOAD_BYTES];
    audio_pcm_hdr_t h = { frames, pcm_flags, 0 };
    audio_wire_encode_pcm_hdr(p, &h);
    if (bytes) memcpy(p + AUDIO_WIRE_PCM_HDR_SIZE, pcm, bytes);
    return raw_send(fd, AUDIO_MSG_PCM, flags, seq, p, AUDIO_WIRE_PCM_HDR_SIZE + bytes);
}

/* ------------------------------------------------------------------ */
/* Bridge client helpers                                              */
/* ------------------------------------------------------------------ */

static int bridge_open(audio_bridge_t *b, const srv_t *s, const audio_open_params_t *p,
                       audio_ready_info_t *ready) {
    audio_bridge_init(b);
    audio_bridge_set_io_timeout(b, 2000);
    int rc = audio_bridge_connect(b, s->path, s->cfg.is_stream ? AUDIO_TRANSPORT_STREAM
                                                               : AUDIO_TRANSPORT_SEQPACKET, 500);
    if (rc != AUDIO_BRIDGE_OK) return rc;
    return audio_bridge_open(b, p, ready);
}

/* Write `frames` in uneven chunk sizes; every 3rd chunk asks for an ACK. */
static int bridge_write_chunked(audio_bridge_t *b, const uint8_t *pcm, uint32_t frames,
                                uint32_t frame_bytes) {
    static const uint32_t sizes[] = { 97u, 480u, 1u, 333u, 1024u };
    uint32_t off = 0;
    int k = 0;
    while (off < frames) {
        uint32_t n = sizes[k % 5];
        if (n > frames - off) n = frames - off;
        uint32_t sent = 0;
        int rc = audio_bridge_write_pcm(b, pcm + (size_t)off * frame_bytes, n, 0u,
                                        (k % 3) == 2 ? 1u : 0u, 2000, &sent);
        if (rc != AUDIO_BRIDGE_OK) return rc;
        if (sent != n) return -100;
        off += n;
        k++;
    }
    return AUDIO_BRIDGE_OK;
}

static bool bridge_wait_event(audio_bridge_t *b, uint32_t kind, int timeout_ms,
                              audio_event_info_t *out) {
    int64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        (void)audio_bridge_poll_events(b, 20);
        audio_event_info_t ev;
        while (audio_bridge_pop_event(b, &ev)) {
            if (ev.event_kind == kind) {
                if (out) *out = ev;
                return true;
            }
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 1. Pure helpers                                                    */
/* ------------------------------------------------------------------ */

static void test_units(void) {
    g_test = "units";
    CHECK_EQ(wire_to_aaudio_format(AUDIO_FMT_PCM_S16LE), AAUDIO_FORMAT_PCM_I16);
    CHECK_EQ(wire_to_aaudio_format(AUDIO_FMT_PCM_F32LE), AAUDIO_FORMAT_PCM_FLOAT);
    CHECK_EQ(wire_to_aaudio_format(0u), AAUDIO_FORMAT_INVALID);
    CHECK_EQ(wire_to_aaudio_format(3u), AAUDIO_FORMAT_INVALID);
    CHECK_EQ(aaudio_to_wire_format(AAUDIO_FORMAT_PCM_I16), AUDIO_FMT_PCM_S16LE);
    CHECK_EQ(aaudio_to_wire_format(AAUDIO_FORMAT_PCM_FLOAT), AUDIO_FMT_PCM_F32LE);
    CHECK_EQ(aaudio_to_wire_format(AAUDIO_FORMAT_PCM_I32), 0);
    CHECK_EQ(wire_to_aaudio_usage(AUDIO_USAGE_GAME), AAUDIO_USAGE_GAME);
    CHECK_EQ(wire_to_aaudio_usage(AUDIO_USAGE_VOICE), AAUDIO_USAGE_VOICE_COMMUNICATION);
    CHECK_EQ(wire_to_aaudio_usage(AUDIO_USAGE_SONIFICATION), AAUDIO_USAGE_NOTIFICATION);
    CHECK_EQ(wire_to_aaudio_usage(99u), AAUDIO_USAGE_MEDIA);
    CHECK_EQ(wire_to_aaudio_content(AUDIO_CONTENT_MOVIE), AAUDIO_CONTENT_TYPE_MOVIE);
    CHECK_EQ(wire_to_aaudio_content(AUDIO_CONTENT_SPEECH), AAUDIO_CONTENT_TYPE_SPEECH);
    CHECK_EQ(wire_to_aaudio_content(AUDIO_CONTENT_SONIFICATION), AAUDIO_CONTENT_TYPE_SONIFICATION);
    CHECK_EQ(wire_to_aaudio_content(AUDIO_CONTENT_MUSIC), AAUDIO_CONTENT_TYPE_MUSIC);
    CHECK_EQ(aaudio_to_wire_sharing(AAUDIO_SHARING_MODE_EXCLUSIVE), AUDIO_SHARING_EXCLUSIVE);
    CHECK_EQ(aaudio_to_wire_sharing(AAUDIO_SHARING_MODE_SHARED), AUDIO_SHARING_SHARED);
    CHECK_EQ(aaudio_to_wire_perf(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY), AUDIO_PERF_LOW_LATENCY);
    CHECK_EQ(aaudio_to_wire_perf(AAUDIO_PERFORMANCE_MODE_POWER_SAVING), AUDIO_PERF_POWER_SAVING);
    CHECK_EQ(aaudio_to_wire_perf(AAUDIO_PERFORMANCE_MODE_NONE), AUDIO_PERF_NONE);
    CHECK(strcmp(format_name(AUDIO_FMT_PCM_F32LE), "f32le") == 0);
    CHECK(strcmp(format_name(7u), "unknown") == 0);

    uint32_t v = 0;
    CHECK(parse_u32("48000", 8000, 192000, &v) && v == 48000u);
    CHECK(!parse_u32("7999", 8000, 192000, &v));
    CHECK(!parse_u32("48k", 8000, 192000, &v));
    CHECK(!parse_u32("", 0, 10, &v));
    CHECK(!parse_u32("-1", 0, 10, &v));
    CHECK(!parse_u32("+1", 0, 10, &v));
    CHECK(!parse_u32("99999999999999999999", 0, 0xffffffffu, &v));
    CHECK(parse_u32("0", 0, 10, &v) && v == 0u);

    CHECK_EQ(round_up_frames(1440, 192), 1536);
    CHECK_EQ(round_up_frames(384, 192), 384);
    CHECK_EQ(round_up_frames(5, 0), 5);

    helper_cfg_t cfg;
    helper_cfg_init(&cfg);
    CHECK_EQ(cfg.max_clients, HELPER_DEFAULT_MAX_CLIENTS);
    CHECK(helper_uid_allowed(&cfg, 0));
    CHECK(helper_uid_allowed(&cfg, geteuid()));
    CHECK(!helper_uid_allowed(&cfg, geteuid() + 4242u));
    cfg.allowed_uids[cfg.n_allowed_uids++] = 1012345;
    CHECK(helper_uid_allowed(&cfg, 1012345));
    CHECK(!helper_uid_allowed(&cfg, 0));
    CHECK(!helper_uid_allowed(&cfg, geteuid()) || geteuid() == 1012345);
}

/* ------------------------------------------------------------------ */
/* 2. CLI & --probe                                                   */
/* ------------------------------------------------------------------ */

static int call_main(int argc, const char **argv) {
    return helper_main(argc, (char **)argv);
}

static void test_cli_probe(void) {
    g_test = "cli";
    const char *a0[] = { "audio_helper" };
    const char *a1[] = { "audio_helper", "--bogus" };
    const char *a2[] = { "audio_helper", "--probe", "--rate", "7000" };
    const char *a3[] = { "audio_helper", "--probe", "--rate", "48k" };
    const char *a4[] = { "audio_helper", "--serve", "@x", "--max-clients", "0" };
    const char *a5[] = { "audio_helper", "--probe", "--format", "s24" };
    const char *a6[] = { "audio_helper", "--serve" };
    const char *a7[] = { "audio_helper", "--probe", "--channels", "9" };
    const char *a8[] = { "audio_helper", "--serve", "@x", "--allow-uid", "-5" };
    const char *a9[] = { "audio_helper", "--probe", "--freq", "abc" };
    CHECK_EQ(call_main(1, a0), 2);
    CHECK_EQ(call_main(2, a1), 2);
    CHECK_EQ(call_main(4, a2), 2);
    CHECK_EQ(call_main(4, a3), 2);
    CHECK_EQ(call_main(5, a4), 2);
    CHECK_EQ(call_main(4, a5), 2);
    CHECK_EQ(call_main(2, a6), 2);
    CHECK_EQ(call_main(4, a7), 2);
    CHECK_EQ(call_main(5, a8), 2);
    CHECK_EQ(call_main(4, a9), 2);
    CHECK_EQ(aaudio_mock_stream_count(), 0);
    char empty[] = "";
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK_EQ(run_serve(empty, &cfg), 2);
    char toolong[200];
    memset(toolong, 'a', sizeof(toolong) - 1);
    toolong[0] = '@';
    toolong[sizeof(toolong) - 1] = '\0';
    CHECK_EQ(run_serve(toolong, &cfg), 2);
    toolong[0] = 'a';
    CHECK_EQ(run_serve(toolong, &cfg), 2);

    g_test = "probe";
    mock_reset_default();
    const char *p1[] = { "audio_helper", "--probe" };
    CHECK_EQ(call_main(2, p1), 0);
    aaudio_mock_stream_info_t i = minfo(0);
    CHECK_EQ(aaudio_mock_stream_count(), 1);
    CHECK(i.closed);
    CHECK_EQ(i.rate, 48000);
    CHECK_EQ(i.channels, 2);
    CHECK_EQ(i.format, AAUDIO_FORMAT_PCM_I16);
    CHECK_EQ(i.starts, 1);
    CHECK(i.has_error_callback);

    mock_reset_default();
    const char *p2[] = { "audio_helper", "--probe", "--tone-ms", "120", "--format", "f32",
                         "--low-latency", "--rate", "44100", "--channels", "1" };
    CHECK_EQ(call_main(11, p2), 0);
    i = minfo(0);
    CHECK(i.closed);
    CHECK_EQ(i.rate, 44100);
    CHECK_EQ(i.channels, 1);
    CHECK_EQ(i.perf, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    CHECK_EQ(i.starts_empty, 0);
    CHECK_EQ(i.xruns, 0);
    CHECK(i.frames_written >= 5292);
    CHECK(i.frames_read >= 5292);
    {
        uint8_t *cap = malloc(1 << 20);
        size_t n = aaudio_mock_capture(0, cap, 1 << 20);
        double sum = 0.0;
        for (size_t k = 0; k + 4 <= n; k += 4) {
            float f;
            memcpy(&f, cap + k, 4);
            sum += (double)f * f;
        }
        double rms = n >= 4 ? sqrt(sum / (double)(n / 4)) : 0.0;
        CHECK(n >= 5292u * 4u);
        CHECK(rms > 0.12 && rms < 0.2);  /* 0.25 sine -> 0.177 */
        free(cap);
    }

    mock_reset_default();
    aaudio_mock_set_fail_opens(10, AAUDIO_ERROR_NO_SERVICE);
    CHECK_EQ(call_main(2, p1), 1);
    CHECK_EQ(aaudio_mock_stream_count(), 0);
    aaudio_mock_set_fail_opens(0, AAUDIO_OK);

    /* Device ignores the requested rate: probe still succeeds on the actual rate. */
    mock_reset_default();
    aaudio_mock_set_force_rate(48000);
    const char *p3[] = { "audio_helper", "--probe", "--rate", "22050", "--tone-ms", "40" };
    CHECK_EQ(call_main(6, p3), 0);
    CHECK_EQ(aaudio_mock_open_count(), 0);
    CHECK_EQ(minfo(aaudio_mock_last_stream()).rate, 48000);
    CHECK_EQ(minfo(aaudio_mock_last_stream()).starts_empty, 0);
}

/* ------------------------------------------------------------------ */
/* 3. Format matrix, byte exact, both transports, one helper instance */
/* ------------------------------------------------------------------ */

static void test_matrix(void) {
    static const uint32_t rates[] = { 44100u, 48000u, 24000u, 22050u };
    static const uint32_t fmts[] = { AUDIO_FMT_PCM_S16LE, AUDIO_FMT_PCM_F32LE };
    static const uint32_t chans[] = { 1u, 2u };
    for (int tr = 0; tr < 2; tr++) {
        g_test = tr ? "matrix-stream" : "matrix-seqpacket";
        mock_reset_default();
        srv_t sv;
        helper_cfg_t cfg;
        cfg_quiet(&cfg);
        cfg.is_stream = tr;
        CHECK(srv_start(&sv, &cfg, tr == 1));
        int sessions = 0;
        for (int r = 0; r < 4; r++) {
            for (int f = 0; f < 2; f++) {
                for (int c = 0; c < 2; c++) {
                    uint32_t rate = rates[r], fmt = fmts[f], ch = chans[c];
                    uint32_t fb = fmt_bytes(fmt) * ch;
                    uint32_t frames = rate / 20u;
                    uint8_t *pcm = make_pcm(fmt, ch, frames, (uint32_t)(r * 8 + f * 2 + c + 1));
                    audio_bridge_t b;
                    audio_ready_info_t ready;
                    audio_open_params_t p = mkparams(rate, ch, fmt,
                                                     (r + c) % 2 ? AUDIO_OPEN_FLAG_LOW_LATENCY : 0u);
                    /* Buffer larger than the clip: playback starts on DRAIN with
                     * everything primed, so host scheduling cannot cause xruns. */
                    p.buffer_frames = frames * 2u;
                    int rc = bridge_open(&b, &sv, &p, &ready);
                    CHECK_EQ(rc, AUDIO_BRIDGE_OK);
                    if (rc != AUDIO_BRIDGE_OK) {
                        audio_bridge_close(&b);
                        free(pcm);
                        continue;
                    }
                    sessions++;
                    CHECK_EQ(ready.sample_rate, rate);
                    CHECK_EQ(ready.channels, ch);
                    CHECK_EQ(ready.format, fmt);
                    CHECK_EQ(ready.frames_per_burst, 192);
                    CHECK_EQ(ready.buffer_capacity_frames, frames * 4u);
                    CHECK_EQ(ready.buffer_size_frames,
                             (uint32_t)round_up_frames((int32_t)(frames * 2u), 192));
                    CHECK(ready.buffer_size_frames <= ready.buffer_capacity_frames);
                    CHECK_EQ(ready.device_id, 3);
                    CHECK_EQ(bridge_write_chunked(&b, pcm, frames, fb), AUDIO_BRIDGE_OK);
                    CHECK(minfo(aaudio_mock_last_stream()).starts <= 1);
                    CHECK_EQ(audio_bridge_drain(&b, 3000), AUDIO_BRIDGE_OK);
                    audio_ack_info_t st;
                    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
                    CHECK_EQ(st.frames_written, frames);
                    CHECK_EQ(st.frames_read, frames);
                    CHECK_EQ(st.xrun_count, 0);
                    CHECK_EQ(st.stream_state, AUDIO_STATE_STARTED);
                    CHECK_EQ(st.focus_state, AUDIO_FOCUS_GAIN);
                    audio_bridge_close(&b);
                    CHECK(!audio_bridge_is_connected(&b));
                    WAIT_FOR(aaudio_mock_open_count() == 0, 2000);
                    CHECK_EQ(aaudio_mock_open_count(), 0);
                    int idx = aaudio_mock_last_stream();
                    aaudio_mock_stream_info_t i = minfo(idx);
                    CHECK(i.closed);
                    CHECK_EQ(i.rate, (int32_t)rate);
                    CHECK_EQ(i.channels, (int32_t)ch);
                    CHECK_EQ(i.format, wire_to_aaudio_format(fmt));
                    CHECK_EQ(i.starts_empty, 0);
                    CHECK_EQ(i.xruns, 0);
                    CHECK(i.frames_written >= (int64_t)frames);
                    CHECK(capture_matches(idx, pcm, (size_t)frames * fb));
                    free(pcm);
                }
            }
        }
        CHECK_EQ(sessions, 16);
        CHECK_EQ(aaudio_mock_stream_count(), 16);
        CHECK(!atomic_load(&sv.done));
        CHECK_EQ(srv_stop(&sv), 0);
        if (tr == 1) CHECK(!path_exists(sv.path));
    }
}

/* ------------------------------------------------------------------ */
/* 4. Ring wraparound on a tiny device buffer                         */
/* ------------------------------------------------------------------ */

static void test_ring_wrap(void) {
    g_test = "ring-wrap";
    aaudio_mock_config_t mc;
    aaudio_mock_config_default(&mc);
    mc.capacity_frames = 256;
    mc.burst_frames = 64;
    mc.speed = 2.0;
    aaudio_mock_reset(&mc);
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    const uint32_t frames = 24000u;
    uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 2, frames, 99);
    audio_bridge_t b;
    audio_ready_info_t ready;
    audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
    p.buffer_frames = 5000000u;  /* absurd request is clamped */
    CHECK_EQ(bridge_open(&b, &sv, &p, &ready), AUDIO_BRIDGE_OK);
    CHECK_EQ(ready.buffer_capacity_frames, 256);
    CHECK_EQ(ready.buffer_size_frames, 256);
    CHECK_EQ(bridge_write_chunked(&b, pcm, frames, 4), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 3000), AUDIO_BRIDGE_OK);
    audio_ack_info_t st;
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.frames_written, frames);
    CHECK_EQ(st.frames_read, frames);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 2000);
    aaudio_mock_stream_info_t i = minfo(0);
    CHECK(i.max_pending <= 256);
    CHECK(i.frames_written > 256 * 50);  /* wrapped many times */
    CHECK_EQ(i.starts_empty, 0);
    CHECK(capture_matches(0, pcm, (size_t)frames * 4u));
    free(pcm);
    CHECK_EQ(srv_stop(&sv), 0);
}

/* ------------------------------------------------------------------ */
/* 5. Stop / restart / reload / overlap / limits                      */
/* ------------------------------------------------------------------ */

static void test_restart(void) {
    g_test = "restart";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, true));

    /* AudioRemoteIOProbe --restart: Start/Stop twice, 160 ms each, same socket. */
    for (int k = 0; k < 2; k++) {
        uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_F32LE, 2, 7680, 500 + (uint32_t)k);
        audio_bridge_t b;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_F32LE, AUDIO_OPEN_FLAG_LOW_LATENCY);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ(bridge_write_chunked(&b, pcm, 7680, 8), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_drain(&b, 400), AUDIO_BRIDGE_OK);
        int64_t t0 = monotonic_ms();
        audio_bridge_close(&b);
        CHECK(monotonic_ms() - t0 < 150);  /* CLOSE ACK arrives inside the client's 100 ms */
        CHECK(capture_matches(aaudio_mock_last_stream(), pcm, 7680u * 8u));
        free(pcm);
    }

    /* mpv loadfile reloads: rapid stop (no drain) + reopen with new formats. */
    static const uint32_t rr[] = { 48000u, 44100u, 48000u, 22050u, 24000u };
    static const uint32_t ff[] = { AUDIO_FMT_PCM_F32LE, AUDIO_FMT_PCM_S16LE, AUDIO_FMT_PCM_F32LE,
                                   AUDIO_FMT_PCM_S16LE, AUDIO_FMT_PCM_F32LE };
    static const uint32_t cc[] = { 2u, 2u, 2u, 1u, 1u };
    for (int k = 0; k < 5; k++) {
        audio_bridge_t b;
        audio_ready_info_t ready;
        audio_open_params_t p = mkparams(rr[k], cc[k], ff[k], AUDIO_OPEN_FLAG_LOW_LATENCY);
        uint32_t frames = rr[k] / 50u;
        uint8_t *pcm = make_pcm(ff[k], cc[k], frames, 600 + (uint32_t)k);
        CHECK_EQ(bridge_open(&b, &sv, &p, &ready), AUDIO_BRIDGE_OK);
        CHECK_EQ(ready.sample_rate, rr[k]);
        CHECK_EQ(ready.format, ff[k]);
        CHECK_EQ(audio_bridge_write_pcm(&b, pcm, frames, 0u, 0u, 1000, NULL), AUDIO_BRIDGE_OK);
        audio_bridge_close(&b);
        free(pcm);
    }
    WAIT_FOR(aaudio_mock_open_count() == 0, 2000);
    CHECK_EQ(aaudio_mock_open_count(), 0);
    CHECK_EQ(aaudio_mock_stream_count(), 7);

    /* Overlapping sessions: a second unit starts while the first still plays. */
    {
        audio_bridge_t a, b;
        uint8_t *pa = make_pcm(AUDIO_FMT_PCM_S16LE, 2, 4800, 700);
        uint8_t *pb = make_pcm(AUDIO_FMT_PCM_F32LE, 1, 4800, 701);
        audio_open_params_t p1 = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        audio_open_params_t p2 = mkparams(48000, 1, AUDIO_FMT_PCM_F32LE, 0u);
        CHECK_EQ(bridge_open(&a, &sv, &p1, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_write_pcm(&a, pa, 2400, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
        int64_t t0 = monotonic_ms();
        CHECK_EQ(bridge_open(&b, &sv, &p2, NULL), AUDIO_BRIDGE_OK);
        CHECK(monotonic_ms() - t0 < 500);
        CHECK_EQ(aaudio_mock_open_count(), 2);
        CHECK_EQ(audio_bridge_write_pcm(&b, pb, 4800, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_write_pcm(&a, pa + 2400 * 4, 2400, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_drain(&a, 2000), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_drain(&b, 2000), AUDIO_BRIDGE_OK);
        int ia = aaudio_mock_last_stream() - 1, ib = aaudio_mock_last_stream();
        audio_bridge_close(&a);
        audio_bridge_close(&b);
        WAIT_FOR(aaudio_mock_open_count() == 0, 2000);
        CHECK(capture_matches(ia, pa, 4800u * 4u));
        CHECK(capture_matches(ib, pb, 4800u * 4u));
        free(pa);
        free(pb);
    }

    /* Raw CLOSE: ACK (CLOSED, seq echoed) then EOF; the listener survives. */
    {
        int fd = raw_connect(sv.path, 0);
        CHECK(fd >= 0);
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 41, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_CLOSE, 0, 42, NULL, 0) == 0);
        audio_ack_info_t ack;
        CHECK(raw_expect_ack(fd, 0, 42, &ack));
        CHECK_EQ(ack.stream_state, AUDIO_STATE_CLOSED);
        CHECK(raw_expect_eof(fd, 0, 2000));
        close(fd);
        /* CLOSE before OPEN is also acknowledged. */
        fd = raw_connect(sv.path, 0);
        CHECK(raw_send(fd, AUDIO_MSG_CLOSE, 0, 1, NULL, 0) == 0);
        CHECK(raw_expect_ack(fd, 0, 1, NULL));
        CHECK(raw_expect_eof(fd, 0, 2000));
        close(fd);
    }
    CHECK(path_exists(sv.path));
    CHECK_EQ(srv_stop(&sv), 0);
    CHECK(!path_exists(sv.path));

    /* --max-sessions 2: listener closes after the 2nd accept, process exits after both end. */
    g_test = "max-sessions";
    mock_reset_default();
    cfg_quiet(&cfg);
    cfg.max_sessions = 2;
    CHECK(srv_start(&sv, &cfg, true));
    {
        audio_bridge_t a, b, c;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        CHECK_EQ(bridge_open(&a, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        WAIT_FOR(!path_exists(sv.path), 1000);
        CHECK(!path_exists(sv.path));
        audio_bridge_init(&c);
        CHECK_EQ(audio_bridge_connect(&c, sv.path, AUDIO_TRANSPORT_SEQPACKET, 200),
                 AUDIO_BRIDGE_ENOHELPER);
        CHECK(!atomic_load(&sv.done));
        audio_bridge_close(&a);
        sleep_ms(100);
        CHECK(!atomic_load(&sv.done));
        audio_bridge_close(&b);
        WAIT_FOR(atomic_load(&sv.done), 2000);
        CHECK(atomic_load(&sv.done));
        pthread_join(sv.tid, NULL);
        CHECK_EQ(sv.rc, 0);
        CHECK_EQ(aaudio_mock_open_count(), 0);
    }

    /* --max-clients 1: an extra concurrent client is refused with EBUSY, not queued. */
    g_test = "max-clients";
    mock_reset_default();
    cfg_quiet(&cfg);
    cfg.max_clients = 1;
    CHECK(srv_start(&sv, &cfg, false));
    {
        audio_bridge_t a;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        CHECK_EQ(bridge_open(&a, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        int fd = raw_connect(sv.path, 0);
        audio_error_info_t e;
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_INTERNAL, 0, &e));
        CHECK_EQ(e.detail, -EBUSY);
        CHECK(raw_expect_eof(fd, 0, 1000));
        close(fd);
        audio_ack_info_t st;
        CHECK_EQ(audio_bridge_status(&a, &st), AUDIO_BRIDGE_OK);
        audio_bridge_close(&a);
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
        sleep_ms(150);  /* let the accept loop reap the finished slot */
        CHECK_EQ(bridge_open(&a, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        audio_bridge_close(&a);
    }
    CHECK_EQ(srv_stop(&sv), 0);
}

/* ------------------------------------------------------------------ */
/* 6. Malformed / out-of-order wire traffic                           */
/* ------------------------------------------------------------------ */

static void test_protocol_edges(void) {
    g_test = "protocol";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    uint8_t openp[AUDIO_WIRE_OPEN_SIZE];
    audio_open_params_t op = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
    audio_wire_encode_open(openp, &op);
    int fd;

#define FRESH() do { fd = raw_connect(sv.path, 0); CHECK(fd >= 0); } while (0)
    /* bad magic / version / type / flags / sizes: ERROR then disconnect */
    FRESH();
    CHECK(raw_send_hdr(fd, 0x12345678u, 1, AUDIO_MSG_OPEN, 0, 1, 28, openp, 28) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_MAGIC, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();
    CHECK(raw_send_hdr(fd, AUDIO_WIRE_MAGIC, 2, AUDIO_MSG_OPEN, 0, 1, 28, openp, 28) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_VERSION, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();
    CHECK(raw_send(fd, 0x55, 0, 1, NULL, 0) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();  /* helper->client type sent by a client */
    CHECK(raw_send(fd, AUDIO_MSG_READY, 0, 9, NULL, 0) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 9, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();  /* flags on a control message */
    CHECK(raw_send(fd, AUDIO_MSG_STATUS, 1, 1, NULL, 0) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();  /* header claims more payload than the datagram carries */
    CHECK(raw_send_hdr(fd, AUDIO_WIRE_MAGIC, 1, AUDIO_MSG_OPEN, 0, 1, 28, openp, 10) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_TRUNCATED, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();  /* oversize payload_bytes */
    CHECK(raw_send_hdr(fd, AUDIO_WIRE_MAGIC, 1, AUDIO_MSG_PCM, 0, 1, 40000, NULL, 0) == 0);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();  /* datagram shorter than a header */
    CHECK(send(fd, "ISWA", 4, 0) == 4);
    CHECK(raw_expect_error(fd, 0, AUDIO_ERR_TRUNCATED, 0, NULL));
    CHECK(raw_expect_eof(fd, 0, 1000));
    close(fd);

    FRESH();  /* datagram larger than the max frame */
    {
        uint8_t *big = calloc(1, AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES + 100);
        CHECK(send(fd, big, AUDIO_WIRE_HDR_SIZE + AUDIO_MAX_PAYLOAD_BYTES + 100, 0) > 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_TRUNCATED, 0, NULL));
        CHECK(raw_expect_eof(fd, 0, 1000));
        free(big);
    }
    close(fd);

    /* Recoverable state errors keep the connection. */
    FRESH();
    {
        uint8_t pcm[64] = { 1 };
        CHECK(raw_pcm(fd, AUDIO_FLAG_WANT_ACK, 5, 16, 0, pcm, 64) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_NOT_OPEN, 5, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_STATUS, 0, 6, NULL, 0) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_NOT_OPEN, 6, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_PAUSE, 0, 7, NULL, 0) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_NOT_OPEN, 7, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_DRAIN, 0, 8, NULL, 0) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_NOT_OPEN, 8, NULL));
        audio_open_params_t bad = mkparams(7000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        uint8_t badp[AUDIO_WIRE_OPEN_SIZE];
        audio_wire_encode_open(badp, &bad);
        CHECK(raw_send(fd, AUDIO_MSG_OPEN, 0, 9, badp, sizeof(badp)) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_FORMAT, 9, NULL));
        bad = mkparams(48000, 2, 9u, 0u);
        audio_wire_encode_open(badp, &bad);
        CHECK(raw_send(fd, AUDIO_MSG_OPEN, 0, 10, badp, sizeof(badp)) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_FORMAT, 10, NULL));
        bad = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0x80u);
        audio_wire_encode_open(badp, &bad);
        CHECK(raw_send(fd, AUDIO_MSG_OPEN, 0, 11, badp, sizeof(badp)) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_FORMAT, 11, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_OPEN, 0, 12, openp, 10) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 12, NULL));
        CHECK_EQ(aaudio_mock_open_attempts(), 0);
        audio_ready_info_t ready;
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 77, &ready));
        CHECK(raw_send(fd, AUDIO_MSG_OPEN, 0, 78, openp, sizeof(openp)) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_ALREADY_OPEN, 78, NULL));
        CHECK_EQ(aaudio_mock_open_count(), 1);
        CHECK(raw_pcm(fd, AUDIO_FLAG_WANT_ACK, 0x12345678u, 16, AUDIO_PCM_FLAG_DISCONTINUITY,
                      pcm, 64) == 0);
        audio_ack_info_t ack;
        CHECK(raw_expect_ack(fd, 0, 0x12345678u, &ack));
        CHECK_EQ(ack.frames_written, 16);
        CHECK(raw_send(fd, AUDIO_MSG_STATUS, 0, 79, NULL, 0) == 0);
        CHECK(raw_expect_ack(fd, 0, 79, &ack));
        /* A pipelined burst of messages is answered in order. */
        CHECK(raw_send(fd, AUDIO_MSG_PAUSE, 0, 80, NULL, 0) == 0);
        CHECK(raw_send(fd, AUDIO_MSG_RESUME, 0, 81, NULL, 0) == 0);
        CHECK(raw_send(fd, AUDIO_MSG_STATUS, 0, 82, NULL, 0) == 0);
        CHECK(raw_expect_ack(fd, 0, 80, &ack));
        CHECK_EQ(ack.stream_state, AUDIO_STATE_PAUSED);
        CHECK(raw_expect_ack(fd, 0, 81, &ack));
        CHECK_EQ(ack.stream_state, AUDIO_STATE_STARTED);
        CHECK(raw_expect_ack(fd, 0, 82, NULL));
    }
    close(fd);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    CHECK_EQ(aaudio_mock_open_count(), 0);

    /* PCM framing violations after OPEN disconnect. */
    {
        uint8_t pcm[64] = { 0 };
        struct { uint32_t frames, flags, bytes, hflags, err; } cases[] = {
            { 10, 0, 39, 0, AUDIO_ERR_TRUNCATED },     /* unaligned */
            { 10, 0, 44, 0, AUDIO_ERR_TRUNCATED },     /* trailing bytes */
            { 0, 0, 0, 0, AUDIO_ERR_BAD_HEADER },      /* zero frames */
            { 4, 0x10, 16, 0, AUDIO_ERR_BAD_HEADER },  /* unknown pcm_flags */
        };
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
            FRESH();
            CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 1, NULL));
            CHECK(raw_pcm(fd, cases[k].hflags, 2, cases[k].frames, cases[k].flags, pcm,
                          cases[k].bytes) == 0);
            CHECK(raw_expect_error(fd, 0, cases[k].err, 2, NULL));
            CHECK(raw_expect_eof(fd, 0, 1000));
            close(fd);
        }
        FRESH();  /* PCM payload shorter than its sub-header */
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 1, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_PCM, 0, 2, pcm, 8) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_TRUNCATED, 2, NULL));
        CHECK(raw_expect_eof(fd, 0, 1000));
        close(fd);
        FRESH();  /* unknown header flag on PCM */
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 1, NULL));
        CHECK(raw_pcm(fd, 4u, 2, 4, 0, pcm, 16) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 0, NULL));
        CHECK(raw_expect_eof(fd, 0, 1000));
        close(fd);
        FRESH();  /* DRAIN/STATUS with a payload */
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 1, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_DRAIN, 0, 3, pcm, 4) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 3, NULL));
        CHECK(raw_expect_eof(fd, 0, 1000));
        close(fd);
        FRESH();
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 1, NULL));
        CHECK(raw_send(fd, AUDIO_MSG_FLUSH, 0, 4, pcm, 4) == 0);
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_BAD_HEADER, 4, NULL));
        CHECK(raw_expect_eof(fd, 0, 1000));
        close(fd);
    }

    /* Abrupt client death mid-stream: session and AAudio stream cleaned up. */
    {
        uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 2, 4000, 3);
        FRESH();
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 1, NULL));
        CHECK(raw_pcm(fd, 0, 2, 4000, 0, pcm, 16000) == 0);
        close(fd);
        free(pcm);
        WAIT_FOR(aaudio_mock_open_count() == 0, 2000);
        CHECK_EQ(aaudio_mock_open_count(), 0);
    }

    /* No OPEN within the deadline -> helper hangs up. */
    {
        int saved = g_open_timeout_ms;
        g_open_timeout_ms = 300;
        FRESH();
        int64_t t0 = monotonic_ms();
        CHECK(raw_expect_eof(fd, 0, 2000));
        CHECK(monotonic_ms() - t0 >= 250);
        close(fd);
        g_open_timeout_ms = saved;
    }

    /* AAudio cannot open at all -> ERROR AAUDIO_OPEN, connection stays usable. */
    {
        aaudio_mock_set_fail_opens(2, AAUDIO_ERROR_NO_SERVICE);
        FRESH();
        audio_open_params_t ll = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, AUDIO_OPEN_FLAG_LOW_LATENCY);
        uint8_t llp[AUDIO_WIRE_OPEN_SIZE];
        audio_wire_encode_open(llp, &ll);
        CHECK(raw_send(fd, AUDIO_MSG_OPEN, 0, 3, llp, sizeof(llp)) == 0);
        audio_error_info_t e;
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_AAUDIO_OPEN, 3, &e));
        CHECK_EQ(e.detail, AAUDIO_ERROR_NO_SERVICE);
        CHECK(raw_open(fd, 0, 48000, 2, AUDIO_FMT_PCM_S16LE, 4, NULL));
        close(fd);
    }

    /* Exclusive request falls back to shared. */
    {
        aaudio_mock_config_t mc;
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
        aaudio_mock_config_default(&mc);
        mc.exclusive_unavailable = 1;
        aaudio_mock_reset(&mc);
        audio_bridge_t b;
        audio_ready_info_t ready;
        audio_open_params_t ex = mkparams(48000, 2, AUDIO_FMT_PCM_F32LE,
                                          AUDIO_OPEN_FLAG_EXCLUSIVE | AUDIO_OPEN_FLAG_LOW_LATENCY);
        CHECK_EQ(bridge_open(&b, &sv, &ex, &ready), AUDIO_BRIDGE_OK);
        CHECK_EQ(ready.sharing_mode, AUDIO_SHARING_SHARED);
        CHECK_EQ(ready.perf_mode, AUDIO_PERF_LOW_LATENCY);
        CHECK_EQ(aaudio_mock_open_attempts(), 2);
        audio_bridge_close(&b);
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
        aaudio_mock_set_force_rate(44100);  /* device rejects 48k on every path */
        CHECK_EQ(bridge_open(&b, &sv, &ex, &ready), AUDIO_BRIDGE_OK);
        CHECK_EQ(ready.sample_rate, 44100);  /* guest adopts the actual rate */
        CHECK_EQ(aaudio_mock_open_count(), 1);
        audio_bridge_close(&b);
        aaudio_mock_set_force_rate(0);
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    }
    CHECK_EQ(srv_stop(&sv), 0);
#undef FRESH

    /* SOCK_STREAM framing: split headers, stalls, EOF mid-frame. */
    g_test = "protocol-stream";
    mock_reset_default();
    cfg_quiet(&cfg);
    cfg.is_stream = 1;
    int saved_to = g_sock_timeout_ms;
    g_sock_timeout_ms = 200;
    CHECK(srv_start(&sv, &cfg, false));
    {
        uint8_t frame[AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_OPEN_SIZE];
        audio_wire_encode_hdr(frame, AUDIO_MSG_OPEN, 0, 5, AUDIO_WIRE_OPEN_SIZE);
        memcpy(frame + AUDIO_WIRE_HDR_SIZE, openp, sizeof(openp));
        fd = raw_connect(sv.path, 1);
        for (size_t k = 0; k < sizeof(frame); k++) {
            CHECK(send(fd, frame + k, 1, MSG_NOSIGNAL) == 1);
            if (k % 7 == 0) sleep_ms(2);
        }
        rmsg_t m;
        CHECK(raw_next(fd, 1, &m, 2000, NULL) == 1 && m.type == AUDIO_MSG_READY && m.seq == 5);
        /* Two messages in one write. */
        uint8_t two[2 * AUDIO_WIRE_HDR_SIZE];
        audio_wire_encode_hdr(two, AUDIO_MSG_STATUS, 0, 6, 0);
        audio_wire_encode_hdr(two + AUDIO_WIRE_HDR_SIZE, AUDIO_MSG_STATUS, 0, 7, 0);
        CHECK(send(fd, two, sizeof(two), MSG_NOSIGNAL) == (ssize_t)sizeof(two));
        CHECK(raw_expect_ack(fd, 1, 6, NULL));
        CHECK(raw_expect_ack(fd, 1, 7, NULL));
        /* Partial header, then silence: receive timeout -> TRUNCATED. */
        int64_t t0 = monotonic_ms();
        CHECK(send(fd, frame, 7, MSG_NOSIGNAL) == 7);
        CHECK(raw_expect_error(fd, 1, AUDIO_ERR_TRUNCATED, 0, NULL));
        CHECK(raw_expect_eof(fd, 1, 1000));
        CHECK(monotonic_ms() - t0 < 1500);
        close(fd);

        fd = raw_connect(sv.path, 1);  /* partial payload then stall */
        CHECK(send(fd, frame, AUDIO_WIRE_HDR_SIZE + 5, MSG_NOSIGNAL) == AUDIO_WIRE_HDR_SIZE + 5);
        CHECK(raw_expect_error(fd, 1, AUDIO_ERR_TRUNCATED, 0, NULL));
        CHECK(raw_expect_eof(fd, 1, 1000));
        close(fd);

        fd = raw_connect(sv.path, 1);  /* EOF inside the header */
        CHECK(send(fd, frame, 9, MSG_NOSIGNAL) == 9);
        shutdown(fd, SHUT_WR);
        CHECK(raw_expect_error(fd, 1, AUDIO_ERR_TRUNCATED, 0, NULL));
        close(fd);

        fd = raw_connect(sv.path, 1);  /* oversize length on a stream */
        uint8_t hdr[AUDIO_WIRE_HDR_SIZE];
        audio_wire_encode_hdr(hdr, AUDIO_MSG_PCM, 0, 1, 0);
        put32(hdr + 16, 1u << 20);
        CHECK(send(fd, hdr, sizeof(hdr), MSG_NOSIGNAL) == (ssize_t)sizeof(hdr));
        CHECK(raw_expect_error(fd, 1, AUDIO_ERR_BAD_HEADER, 0, NULL));
        CHECK(raw_expect_eof(fd, 1, 1000));
        close(fd);

        /* Still serving normally afterwards. */
        audio_bridge_t b;
        audio_open_params_t p = mkparams(24000, 1, AUDIO_FMT_PCM_S16LE, 0u);
        uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 1, 2400, 8);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        CHECK_EQ(bridge_write_chunked(&b, pcm, 2400, 2), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_drain(&b, 2000), AUDIO_BRIDGE_OK);
        audio_bridge_close(&b);
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
        CHECK(capture_matches(aaudio_mock_last_stream(), pcm, 4800));
        free(pcm);
    }
    CHECK_EQ(srv_stop(&sv), 0);
    g_sock_timeout_ms = saved_to;
}

/* ------------------------------------------------------------------ */
/* 7. SO_PEERCRED UID pinning                                         */
/* ------------------------------------------------------------------ */

static void test_peer_uid(void) {
    g_test = "peer-uid";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    cfg.allowed_uids[cfg.n_allowed_uids++] = geteuid() + 4242u;
    cfg.max_sessions = 1;
    CHECK(srv_start(&sv, &cfg, true));
    for (int k = 0; k < 3; k++) {
        int fd = raw_connect(sv.path, 0);
        CHECK(fd >= 0);
        audio_error_info_t e;
        CHECK(raw_expect_error(fd, 0, AUDIO_ERR_INTERNAL, 0, &e));
        CHECK_EQ(e.detail, -EACCES);
        CHECK(strstr(e.text, "uid") != NULL);
        CHECK(raw_expect_eof(fd, 0, 1000));
        close(fd);
    }
    {
        audio_bridge_t b;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        CHECK(bridge_open(&b, &sv, &p, NULL) != AUDIO_BRIDGE_OK);
        audio_bridge_close(&b);
    }
    sleep_ms(150);
    CHECK_EQ(aaudio_mock_open_attempts(), 0);
    CHECK(!atomic_load(&sv.done));      /* rejections do not use up --once */
    CHECK(path_exists(sv.path));
    CHECK_EQ(srv_stop(&sv), 0);

    cfg_quiet(&cfg);
    cfg.allowed_uids[cfg.n_allowed_uids++] = 0;
    cfg.allowed_uids[cfg.n_allowed_uids++] = geteuid();
    CHECK(srv_start(&sv, &cfg, false));
    {
        audio_bridge_t b;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        audio_bridge_close(&b);
    }
    CHECK_EQ(srv_stop(&sv), 0);

    cfg_quiet(&cfg);  /* default: root + own euid */
    CHECK(srv_start(&sv, &cfg, false));
    {
        audio_bridge_t b;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        audio_bridge_close(&b);
    }
    CHECK_EQ(srv_stop(&sv), 0);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
}

/* ------------------------------------------------------------------ */
/* 8. Focus loss / regain signals                                     */
/* ------------------------------------------------------------------ */

static void test_focus(void) {
    g_test = "focus";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    audio_bridge_t b;
    audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
    p.buffer_frames = 9600u;  /* 200 ms headroom: immune to host scheduling */
    uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 2, 9600, 31);
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 4800, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    int idx = aaudio_mock_last_stream();
    WAIT_FOR(minfo(idx).state == AAUDIO_STREAM_STATE_STARTED, 1000);  /* idle start */
    CHECK_EQ(minfo(idx).state, AAUDIO_STREAM_STATE_STARTED);

    kill(getpid(), SIGUSR1);
    audio_event_info_t ev;
    CHECK(bridge_wait_event(&b, AUDIO_EV_FOCUS_LOST, 1500, &ev));
    CHECK_EQ(ev.focus_state, AUDIO_FOCUS_LOSS_TRANSIENT);
    CHECK_EQ(minfo(idx).state, AAUDIO_STREAM_STATE_PAUSED);
    int64_t w_before = minfo(idx).frames_written;
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm + 4800 * 4, 960, 0u, 1u, 1000, NULL),
             AUDIO_BRIDGE_EFOCUS);
    CHECK_EQ(audio_bridge_resume(&b), AUDIO_BRIDGE_EFOCUS);
    audio_ack_info_t st;
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.focus_state, AUDIO_FOCUS_LOSS_TRANSIENT);
    CHECK_EQ(st.stream_state, AUDIO_STATE_INTERRUPTED);
    CHECK_EQ(minfo(idx).frames_written, w_before);
    sleep_ms(100);
    CHECK_EQ(minfo(idx).xruns, 0);  /* paused, not starving */

    kill(getpid(), SIGUSR2);
    CHECK(bridge_wait_event(&b, AUDIO_EV_FOCUS_GAINED, 1500, &ev));
    CHECK_EQ(ev.focus_state, AUDIO_FOCUS_GAIN);
    CHECK_EQ(minfo(idx).state, AAUDIO_STREAM_STATE_STARTED);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm + 4800 * 4, 4800, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 2000), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.focus_state, AUDIO_FOCUS_GAIN);
    CHECK_EQ(st.stream_state, AUDIO_STATE_STARTED);
    CHECK_EQ(st.frames_written, 9600);
    CHECK_EQ(st.frames_read, 9600);
    CHECK_EQ(st.xrun_count, 0);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    CHECK(capture_matches(idx, pcm, 9600u * 4u));

    /* Signals before a session do not leak into the next one. */
    kill(getpid(), SIGUSR1);
    sleep_ms(50);
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 960, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    audio_bridge_close(&b);
    free(pcm);
    CHECK_EQ(srv_stop(&sv), 0);
}

/* ------------------------------------------------------------------ */
/* 9. Route change / device disconnect                                */
/* ------------------------------------------------------------------ */

static void route_case(const char *name, int no_callback, int idle) {
    g_test = name;
    aaudio_mock_config_t mc;
    aaudio_mock_config_default(&mc);
    mc.no_error_callback = no_callback;
    aaudio_mock_reset(&mc);
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    audio_bridge_t b;
    audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_F32LE, AUDIO_OPEN_FLAG_LOW_LATENCY);
    p.buffer_frames = 9600u;  /* 200 ms headroom: immune to host scheduling */
    uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_F32LE, 2, 9600, 41);
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 4800, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    CHECK_EQ(aaudio_mock_disconnect_all(7), 1);
    audio_event_info_t ev;
    if (!idle) {
        /* Next PCM finds the dead stream (callback flag or DISCONNECTED write). */
        CHECK_EQ(audio_bridge_write_pcm(&b, pcm + 4800 * 8, 4800, 0u, 1u, 2000, NULL),
                 AUDIO_BRIDGE_OK);
    }
    CHECK(bridge_wait_event(&b, AUDIO_EV_ROUTE_CHANGED, 2000, &ev));
    CHECK_EQ(ev.device_id, 7);
    CHECK_EQ(aaudio_mock_stream_count(), 2);
    CHECK(minfo(0).closed);
    aaudio_mock_stream_info_t n = minfo(1);
    CHECK(!n.closed);
    CHECK_EQ(n.device_id, 7);
    CHECK_EQ(n.rate, 48000);
    CHECK_EQ(n.format, AAUDIO_FORMAT_PCM_FLOAT);
    CHECK_EQ(n.channels, 2);
    if (idle) {
        CHECK_EQ(audio_bridge_write_pcm(&b, pcm + 4800 * 8, 4800, 0u, 1u, 2000, NULL),
                 AUDIO_BRIDGE_OK);
    }
    CHECK_EQ(audio_bridge_drain(&b, 2000), AUDIO_BRIDGE_OK);
    audio_ack_info_t st;
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.frames_written, 9600);   /* totals survive the reopen */
    CHECK_EQ(st.frames_read, 9600);
    CHECK_EQ(st.device_id, 7);
    CHECK_EQ(st.stream_state, AUDIO_STATE_STARTED);
    CHECK_EQ(st.xrun_count, 0);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    CHECK_EQ(minfo(1).starts_empty, 0);
    CHECK(capture_matches(0, pcm, 4800u * 8u));
    CHECK(capture_matches(1, pcm + 4800 * 8, 4800u * 8u));
    free(pcm);
    CHECK_EQ(srv_stop(&sv), 0);
}

static void test_route(void) {
    route_case("route-callback-pcm", 0, 0);
    route_case("route-callback-idle", 0, 1);
    route_case("route-nocallback-pcm", 1, 0);
    route_case("route-nocallback-idle", 1, 1);

    /* Rebuild fails for a while (device busy): DISCONNECTED, PCM dropped, then recovery. */
    g_test = "route-outage";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    audio_bridge_t b;
    audio_open_params_t p = mkparams(44100, 2, AUDIO_FMT_PCM_S16LE, AUDIO_OPEN_FLAG_LOW_LATENCY);
    uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 2, 8820, 51);
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 2205, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    aaudio_mock_set_fail_opens(4, AAUDIO_ERROR_UNAVAILABLE);  /* 2 attempts per rebuild */
    CHECK_EQ(aaudio_mock_disconnect_all(9), 1);
    audio_event_info_t ev;
    CHECK(bridge_wait_event(&b, AUDIO_EV_DISCONNECTED, 1000, &ev));
    audio_ack_info_t st;
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK(st.stream_state == AUDIO_STATE_DISCONNECTED || st.device_id == 9);
    /* Streaming during the outage: no ACK wanted -> at most one error, session survives. */
    int errs = 0;
    for (int k = 0; k < 5; k++) {
        if (audio_bridge_write_pcm(&b, pcm + 2205 * 4, 441, 0u, 0u, 1000, NULL) != AUDIO_BRIDGE_OK) errs++;
        if (audio_bridge_poll_events(&b, 5) == AUDIO_BRIDGE_EDISCONN) errs++;
    }
    CHECK(errs <= 1);
    CHECK(audio_bridge_is_connected(&b));
    CHECK(bridge_wait_event(&b, AUDIO_EV_ROUTE_CHANGED, 2500, &ev));
    CHECK_EQ(ev.device_id, 9);
    CHECK_EQ(aaudio_mock_open_count(), 1);
    CHECK(aaudio_mock_open_attempts() >= 6);
    uint64_t before = 0;
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    before = st.frames_written;
    CHECK(before >= 2205u && before <= 2205u + 5u * 441u);
    CHECK_EQ(st.device_id, 9);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm + 4410 * 4, 4410, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 2000), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.frames_written, before + 4410u);
    CHECK_EQ(st.frames_read, st.frames_written);
    CHECK_EQ(st.stream_state, AUDIO_STATE_STARTED);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    CHECK(capture_matches(aaudio_mock_last_stream(), pcm + 4410 * 4, 4410u * 4u));

    /* The new route cannot provide the negotiated format: wait, never switch format. */
    g_test = "route-format";
    mock_reset_default();
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 2205, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    aaudio_mock_set_force_rate(48000);
    CHECK_EQ(aaudio_mock_disconnect_all(11), 1);
    CHECK(bridge_wait_event(&b, AUDIO_EV_DISCONNECTED, 1000, &ev));
    CHECK_EQ(aaudio_mock_open_count(), 0);
    CHECK_EQ(audio_bridge_drain(&b, 500), AUDIO_BRIDGE_EDISCONN);
    aaudio_mock_set_force_rate(0);
    CHECK(bridge_wait_event(&b, AUDIO_EV_ROUTE_CHANGED, 2500, &ev));
    CHECK_EQ(minfo(aaudio_mock_last_stream()).rate, 44100);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 2205, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);

    /* Disconnect while paused by the client: rebuilt, stays paused until RESUME. */
    g_test = "route-paused";
    mock_reset_default();
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 4410, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_pause(&b), AUDIO_BRIDGE_OK);
    CHECK_EQ(aaudio_mock_disconnect_all(12), 1);
    CHECK(bridge_wait_event(&b, AUDIO_EV_ROUTE_CHANGED, 2000, &ev));
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.stream_state, AUDIO_STATE_PAUSED);
    CHECK_EQ(minfo(1).starts, 0);
    CHECK_EQ(audio_bridge_resume(&b), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 4410, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    CHECK_EQ(minfo(1).starts_empty, 0);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    free(pcm);
    CHECK_EQ(srv_stop(&sv), 0);
}

/* ------------------------------------------------------------------ */
/* 10. Underruns, adaptive buffer, backpressure, idle pause           */
/* ------------------------------------------------------------------ */

static void test_xruns(void) {
    g_test = "paced-zero-xrun";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    audio_bridge_t b;
    audio_ready_info_t ready;
    audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, AUDIO_OPEN_FLAG_LOW_LATENCY);
    const uint32_t total = 19200;  /* 400 ms, written one 192-frame burst per 4 ms */
    uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 2, total, 61);
    CHECK_EQ(bridge_open(&b, &sv, &p, &ready), AUDIO_BRIDGE_OK);
    CHECK_EQ(ready.buffer_size_frames, 1536);  /* 30 ms rounded to bursts */
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    /* Real-time producer: the only xrun source left is host scheduling, so
     * one clean pass out of three proves there is no structural underrun. */
    int clean_pass = 0;
    for (int attempt = 0; attempt < 3 && !clean_pass; attempt++) {
        mock_reset_default();
        if (bridge_open(&b, &sv, &p, &ready) != AUDIO_BRIDGE_OK) continue;
        bool wrote_all = true;
        struct timespec next;
        clock_gettime(CLOCK_MONOTONIC, &next);
        for (uint32_t off = 0; off < total; off += 192) {
            if (audio_bridge_write_pcm(&b, pcm + (size_t)off * 4, 192, 0u, 0u, 1000, NULL) !=
                AUDIO_BRIDGE_OK) wrote_all = false;
            next.tv_nsec += 4000000L;
            if (next.tv_nsec >= 1000000000L) { next.tv_sec++; next.tv_nsec -= 1000000000L; }
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
        }
        audio_ack_info_t st;
        bool ok = wrote_all && audio_bridge_drain(&b, 2000) == AUDIO_BRIDGE_OK &&
                  audio_bridge_status(&b, &st) == AUDIO_BRIDGE_OK &&
                  st.xrun_count == 0 && st.frames_read == total;
        audio_bridge_close(&b);
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
        aaudio_mock_stream_info_t i = minfo(0);
        CHECK_EQ(i.starts_empty, 0);  /* structural: never started empty */
        CHECK(capture_matches(0, pcm, (size_t)total * 4u));
        if (ok && i.xruns == 0 && i.underflow_frames == 0) clean_pass = 1;
        else fprintf(stderr, "  paced attempt %d: xruns=%d (host scheduling)\n", attempt + 1, i.xruns);
    }
    CHECK(clean_pass);
    aaudio_mock_stream_info_t i;
    audio_ack_info_t st;

    g_test = "underrun";
    mock_reset_default();
    CHECK_EQ(bridge_open(&b, &sv, &p, &ready), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 2880, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    sleep_ms(150);  /* producer stalls: the device runs dry */
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm + 2880 * 4, 2880, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    audio_event_info_t ev;
    CHECK(bridge_wait_event(&b, AUDIO_EV_UNDERRUN, 1000, &ev));
    CHECK(ev.xrun_count >= 1);
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK(st.xrun_count >= 1);
    i = minfo(0);
    CHECK_EQ(i.initial_buffer_size, 1536);
    CHECK(i.max_buffer_size >= 1536 + 192);  /* grew by a burst */
    CHECK(i.max_buffer_size <= 9600);          /* within the 200 ms ceiling */
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    CHECK(capture_matches(0, pcm, 5760u * 4u));  /* no data lost, only time */
    CHECK_EQ(srv_stop(&sv), 0);

    g_test = "flood";
    aaudio_mock_config_t mc;
    aaudio_mock_config_default(&mc);
    mc.speed = 4.0;
    aaudio_mock_reset(&mc);
    CHECK(srv_start(&sv, &cfg, false));
    {
        const uint32_t n = 48000;
        uint8_t *big = make_pcm(AUDIO_FMT_PCM_F32LE, 2, n, 71);
        audio_open_params_t pf = mkparams(48000, 2, AUDIO_FMT_PCM_F32LE, 0u);
        CHECK_EQ(bridge_open(&b, &sv, &pf, &ready), AUDIO_BRIDGE_OK);
        uint32_t sent = 0;
        CHECK_EQ(audio_bridge_write_pcm(&b, big, n, 0u, 0u, 2000, &sent), AUDIO_BRIDGE_OK);
        CHECK_EQ(sent, n);
        CHECK_EQ(audio_bridge_drain(&b, 5000), AUDIO_BRIDGE_OK);
        CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
        CHECK_EQ(st.frames_written, n);
        CHECK_EQ(st.frames_read, n);
        audio_bridge_close(&b);
        WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
        i = minfo(0);
        CHECK(i.max_pending <= i.max_buffer_size);
        CHECK(i.max_pending <= i.capacity);
        CHECK(capture_matches(0, big, (size_t)n * 8u));
        free(big);
    }
    CHECK_EQ(srv_stop(&sv), 0);

    g_test = "idle-pause";
    aaudio_mock_config_default(&mc);
    mc.xrun_per_burst = 1;  /* shared-mixer style: one xrun per starved burst */
    aaudio_mock_reset(&mc);
    CHECK(srv_start(&sv, &cfg, false));
    CHECK_EQ(bridge_open(&b, &sv, &p, &ready), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 960, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(minfo(0).starts, 0);           /* below the start threshold: primed only */
    WAIT_FOR(minfo(0).starts == 1, 500);    /* producer went quiet: start anyway */
    CHECK_EQ(minfo(0).starts, 1);
    CHECK_EQ(minfo(0).starts_empty, 0);
    WAIT_FOR(minfo(0).pauses >= 1, 1500);   /* drained + idle: device paused */
    i = minfo(0);
    CHECK(i.pauses >= 1);
    CHECK_EQ(i.state, AAUDIO_STREAM_STATE_PAUSED);
    int32_t x1 = i.xruns;
    CHECK(x1 <= 80);                        /* bounded by the idle-pause delay */
    sleep_ms(300);
    CHECK_EQ(minfo(0).xruns, x1);           /* paused: no further counting */
    CHECK_EQ(audio_bridge_write_pcm(&b, pcm, 4800, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    i = minfo(0);
    CHECK(i.starts >= 2);
    CHECK_EQ(i.starts_empty, 0);
    CHECK(i.state == AAUDIO_STREAM_STATE_PAUSED || i.state == AAUDIO_STREAM_STATE_FLUSHED);
    CHECK(i.flushes >= 1);  /* leftover drain padding discarded */
    sleep_ms(100);
    CHECK_EQ(minfo(0).xruns, i.xruns);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    free(pcm);
    CHECK_EQ(srv_stop(&sv), 0);
}

/* ------------------------------------------------------------------ */
/* 11. Silence, PAUSE / RESUME / FLUSH transitions                    */
/* ------------------------------------------------------------------ */

static void test_transitions(void) {
    g_test = "transitions";
    mock_reset_default();
    srv_t sv;
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    audio_bridge_t b;
    audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_F32LE, AUDIO_OPEN_FLAG_LOW_LATENCY);
    p.buffer_frames = 9600u;  /* 200 ms headroom: immune to host scheduling */
    uint8_t *silence = calloc(2400, 8);
    uint8_t *tone = make_pcm(AUDIO_FMT_PCM_F32LE, 2, 4800, 81);
    CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, silence, 2400, AUDIO_PCM_FLAG_SILENCE, 1u, 1000, NULL),
             AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, tone, 2400, AUDIO_PCM_FLAG_DISCONTINUITY, 1u, 1000, NULL),
             AUDIO_BRIDGE_OK);
    WAIT_FOR(minfo(0).state == AAUDIO_STREAM_STATE_STARTED, 1000);
    CHECK_EQ(minfo(0).state, AAUDIO_STREAM_STATE_STARTED);
    CHECK_EQ(audio_bridge_pause(&b), AUDIO_BRIDGE_OK);
    CHECK_EQ(b.stream_state, AUDIO_STATE_PAUSED);
    CHECK_EQ(minfo(0).state, AAUDIO_STREAM_STATE_PAUSED);
    int64_t r0 = minfo(0).frames_read;
    sleep_ms(120);
    CHECK_EQ(minfo(0).frames_read, r0);
    CHECK_EQ(minfo(0).xruns, 0);
    audio_ack_info_t st;
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.stream_state, AUDIO_STATE_PAUSED);
    CHECK_EQ(audio_bridge_resume(&b), AUDIO_BRIDGE_OK);
    CHECK_EQ(b.stream_state, AUDIO_STATE_STARTED);
    CHECK_EQ(minfo(0).state, AAUDIO_STREAM_STATE_STARTED);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.frames_read, 4800);
    /* PCM after PAUSE resumes on its own (legacy semantics). */
    CHECK_EQ(audio_bridge_pause(&b), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_write_pcm(&b, tone + 2400 * 8, 2400, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.stream_state, AUDIO_STATE_STARTED);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    /* FLUSH discards queued audio. */
    CHECK_EQ(audio_bridge_write_pcm(&b, tone, 1000, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_flush(&b), AUDIO_BRIDGE_OK);
    CHECK_EQ(b.stream_state, AUDIO_STATE_FLUSHED);
    CHECK(minfo(0).flushes >= 1);
    CHECK_EQ(minfo(0).frames_read, minfo(0).frames_written);
    CHECK_EQ(audio_bridge_write_pcm(&b, tone, 2400, 0u, 1u, 1000, NULL), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_drain(&b, 1000), AUDIO_BRIDGE_OK);
    CHECK_EQ(audio_bridge_status(&b, &st), AUDIO_BRIDGE_OK);
    CHECK_EQ(st.stream_state, AUDIO_STATE_STARTED);
    CHECK_EQ(st.frames_written, 2400 + 2400 + 2400 + 1000 + 2400);
    CHECK(st.frames_read <= st.frames_written);
    CHECK_EQ(st.xrun_count, 0);
    audio_bridge_close(&b);
    WAIT_FOR(aaudio_mock_open_count() == 0, 1000);
    aaudio_mock_stream_info_t i = minfo(0);
    CHECK_EQ(i.starts_empty, 0);
    CHECK_EQ(i.xruns, 0);
    {
        size_t want = 2400u * 8u * 2u;
        uint8_t *cap = malloc(want);
        CHECK_EQ(aaudio_mock_capture(0, cap, want), want);
        CHECK(all_zero(cap, 2400u * 8u));
        CHECK(memcmp(cap + 2400u * 8u, tone, 2400u * 8u) == 0);
        free(cap);
    }
    free(silence);
    free(tone);
    CHECK_EQ(srv_stop(&sv), 0);
}

/* ------------------------------------------------------------------ */
/* 12. Signal teardown & socket path safety                           */
/* ------------------------------------------------------------------ */

static void test_teardown(void) {
    static const int sigs[] = { SIGTERM, SIGINT, SIGHUP };
    for (int k = 0; k < 3; k++) {
        g_test = k == 0 ? "sigterm" : (k == 1 ? "sigint" : "sighup");
        mock_reset_default();
        srv_t sv;
        helper_cfg_t cfg;
        cfg_quiet(&cfg);
        CHECK(srv_start(&sv, &cfg, true));
        audio_bridge_t b;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        uint8_t *pcm = make_pcm(AUDIO_FMT_PCM_S16LE, 2, 24000, 91);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        uint32_t sent = 0;
        (void)audio_bridge_write_pcm(&b, pcm, 24000, 0u, 0u, 1000, &sent);
        CHECK(sent > 0);
        int64_t t0 = monotonic_ms();
        kill(getpid(), sigs[k]);
        WAIT_FOR(atomic_load(&sv.done), 3000);
        CHECK(atomic_load(&sv.done));
        CHECK(monotonic_ms() - t0 < 1500);
        pthread_join(sv.tid, NULL);
        g_stop = 0;
        CHECK_EQ(sv.rc, 0);
        CHECK(!path_exists(sv.path));
        CHECK_EQ(aaudio_mock_open_count(), 0);
        int rc = AUDIO_BRIDGE_OK;
        for (int t = 0; t < 50 && rc == AUDIO_BRIDGE_OK; t++) {
            rc = audio_bridge_poll_events(&b, 20);
        }
        CHECK(rc == AUDIO_BRIDGE_EDISCONN || rc == AUDIO_BRIDGE_EPROTO);
        audio_bridge_close(&b);
        free(pcm);
    }

    g_test = "path-safety";
    mock_reset_default();
    helper_cfg_t cfg;
    cfg_quiet(&cfg);
    char path[sizeof(g_dir) + 32];
    snprintf(path, sizeof(path), "%s/regular.sock", g_dir);
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) { fputs("keep me", f); fclose(f); }
    CHECK_EQ(run_serve(path, &cfg), 1);
    {
        struct stat st;
        CHECK(lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 7);
    }
    unlink(path);

    /* Stale socket left by a crashed helper is replaced. */
    snprintf(path, sizeof(path), "%s/stale.sock", g_dir);
    {
        int s = socket(AF_UNIX, SOCK_SEQPACKET, 0);
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        memcpy(sa.sun_path, path, strlen(path) + 1);
        CHECK(bind(s, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        close(s);
        CHECK(path_exists(path));
    }
    srv_t sv;
    memset(&sv, 0, sizeof(sv));
    memcpy(sv.path, path, strlen(path) + 1);
    CHECK(srv_start_at(&sv, &cfg));
    {
        /* A second helper must not steal a live socket (same or other type). */
        CHECK_EQ(run_serve(path, &cfg), 1);
        helper_cfg_t cs = cfg;
        cs.is_stream = 1;
        CHECK_EQ(run_serve(path, &cs), 1);
        atomic_store(&g_serve_listening, 1);
        audio_bridge_t b;
        audio_open_params_t p = mkparams(48000, 2, AUDIO_FMT_PCM_S16LE, 0u);
        CHECK_EQ(bridge_open(&b, &sv, &p, NULL), AUDIO_BRIDGE_OK);
        audio_bridge_close(&b);
        struct stat st;
        CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0666);
    }
    /* A successor replaced the path: the old helper must not unlink it. */
    unlink(path);
    {
        int s = socket(AF_UNIX, SOCK_SEQPACKET, 0);
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        memcpy(sa.sun_path, path, strlen(path) + 1);
        CHECK(bind(s, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        CHECK_EQ(srv_stop(&sv), 0);
        CHECK(path_exists(path));
        close(s);
        unlink(path);
    }

    /* Abstract name already taken -> bind fails cleanly. */
    cfg_quiet(&cfg);
    CHECK(srv_start(&sv, &cfg, false));
    CHECK_EQ(run_serve(sv.path, &cfg), 1);
    atomic_store(&g_serve_listening, 1);
    CHECK_EQ(srv_stop(&sv), 0);
}

int main(void) {
    g_verbose = getenv("AUDIO_HELPER_TEST_VERBOSE") != NULL;
    const char *base = getenv("AUDIO_HELPER_TEST_DIR");
    snprintf(g_dir, sizeof(g_dir), "%s/ahXXXXXX", base && *base ? base : "build/tests/host");
    if (!mkdtemp(g_dir)) {
        perror("mkdtemp");
        return 2;
    }
    install_signal_handlers();
    g_idle_pause_ms = 200;

    test_units();
    test_cli_probe();
    test_matrix();
    test_ring_wrap();
    test_restart();
    test_protocol_edges();
    test_peer_uid();
    test_focus();
    test_route();
    test_xruns();
    test_transitions();
    test_teardown();

    CHECK_EQ(aaudio_mock_open_count(), 0);
    aaudio_mock_reset(NULL);
    rmdir(g_dir);
    if (g_failures) {
        printf("audio_helper_test: FAIL (%d of %d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("audio_helper_test: PASS (%d checks)\n", g_checks);
    return 0;
}
