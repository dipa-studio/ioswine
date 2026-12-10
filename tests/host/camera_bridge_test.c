/* tests/host/camera_bridge_test.c - IWCM v1 camera bridge + mock Camera2 helper.
 *
 *   cc -std=c11 -Wall -Wextra -Werror -pthread -iquote libsystem_kernel/src \
 *      tests/host/camera_bridge_test.c libsystem_kernel/src/camera_bridge.c
 */
#define _GNU_SOURCE
#include "camera_bridge.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define W 64
#define H 32
#define NFRAMES 5

/* ---- mock Android Camera2 helper ---- */
typedef struct {
    int fd;
    int trickle;        /* write every message one byte at a time */
    int die_mid_frame;  /* close after half a frame (disconnect) */
    int frames_after_stop;
    int served_frames;
} mock_t;

static int raw_send(mock_t *m, uint32_t op, int32_t st, uint32_t seq, const uint8_t *p, size_t n) {
    uint8_t *buf = malloc(CAM_HDR_SIZE + n);
    size_t i, tot = CAM_HDR_SIZE + n;
    cam_hdr_encode(buf, op, st, seq, (uint32_t)n);
    if (n) memcpy(buf + CAM_HDR_SIZE, p, n);
    if (m->trickle) {
        for (i = 0; i < tot; i++) if (send(m->fd, buf + i, 1, MSG_NOSIGNAL) != 1) { free(buf); return -1; }
    } else if (send(m->fd, buf, tot, MSG_NOSIGNAL) != (ssize_t)tot) { free(buf); return -1; }
    free(buf);
    return 0;
}

static int send_frame(mock_t *m, uint32_t seq, const cam_open_t *cfg, int idx) {
    cam_frame_t f;
    size_t len, i;
    uint8_t *msg;
    memset(&f, 0, sizeof(f));
    f.pts_ns = 1000000000LL + (int64_t)idx * 33333333LL;
    f.fmt = cfg->fmt; f.width = cfg->width; f.height = cfg->height;
    f.facing = CAM_FACING_BACK; f.orientation = 90;
    f.stride = cfg->fmt == CAM_FMT_NV12 ? cfg->width : cfg->width * 4u;
    f.uv_stride = cfg->fmt == CAM_FMT_NV12 ? cfg->width : 0;
    len = cam_frame_bytes(f.fmt, f.width, f.height, f.stride, f.uv_stride);
    f.data_len = (uint32_t)len;
    msg = malloc(CAM_FRAME_FIXED + len);
    cam_frame_build_hdr(msg, &f);
    for (i = 0; i < len; i++) msg[CAM_FRAME_FIXED + i] = (uint8_t)(i + (size_t)idx);
    if (m->die_mid_frame) {
        uint8_t h[CAM_HDR_SIZE];
        cam_hdr_encode(h, CAM_OP_FRAME, 0, seq, (uint32_t)(CAM_FRAME_FIXED + len));
        (void)!send(m->fd, h, sizeof(h), MSG_NOSIGNAL);
        (void)!send(m->fd, msg, (CAM_FRAME_FIXED + len) / 2, MSG_NOSIGNAL);
        free(msg);
        return -1;
    }
    i = (size_t)raw_send(m, CAM_OP_FRAME, 0, seq, msg, CAM_FRAME_FIXED + len);
    free(msg);
    return (int)i;
}

static void *mock_main(void *arg) {
    mock_t *m = arg;
    static __thread uint8_t buf[4096];
    cam_hdr_t h;
    cam_open_t cfg;
    int k;
    memset(&cfg, 0, sizeof(cfg));
    while (cam_recv_msg(m->fd, &h, buf, sizeof(buf)) == CAM_OK) {
        switch (h.op) {
        case CAM_OP_ENUMERATE: {
            cam_device_t d[2] = {
                { 0, CAM_FACING_BACK, 1920, 1080, CAM_FMT_MASK_ALL, 90 },
                { 1, CAM_FACING_FRONT, 1280, 720, CAM_FMT_MASK_ALL, 270 },
            };
            uint8_t out[128];
            size_t n = cam_enum_build(out, sizeof(out), d, 2);
            raw_send(m, CAM_OP_ENUM_REPLY, 0, h.seq, out, n);
            break;
        }
        case CAM_OP_OPEN: {
            uint8_t out[CAM_OPEN_OK_SIZE];
            if (cam_open_parse(buf, h.len, &cfg) || cfg.device_id > 1) {
                raw_send(m, CAM_OP_ERROR, CAM_E_DEVICE, h.seq, NULL, 0);
                break;
            }
            cfg.width = W; cfg.height = H; /* negotiate down */
            cam_open_ok_build(out, &cfg);
            raw_send(m, CAM_OP_OPEN_OK, 0, h.seq, out, sizeof(out));
            break;
        }
        case CAM_OP_START:
            raw_send(m, CAM_OP_START_OK, 0, h.seq, NULL, 0);
            for (k = 0; k < NFRAMES; k++) {
                if (send_frame(m, h.seq, &cfg, k)) { close(m->fd); return NULL; }
                m->served_frames++;
            }
            break;
        case CAM_OP_STOP:
            for (k = 0; k < m->frames_after_stop; k++) send_frame(m, h.seq, &cfg, NFRAMES + k);
            raw_send(m, CAM_OP_STOP_OK, 0, h.seq, NULL, 0);
            break;
        case CAM_OP_CLOSE:
            raw_send(m, CAM_OP_CLOSE_OK, 0, h.seq, NULL, 0);
            break;
        default:
            raw_send(m, CAM_OP_ERROR, CAM_E_PROTO, h.seq, NULL, 0);
        }
    }
    close(m->fd);
    return NULL;
}

static size_t frame_cap(void) { return CAM_FRAME_FIXED + (size_t)W * H * 4u + 64; }

static int stop_frames;
static void count_frame(const cam_frame_t *f, void *ctx) { (void)f; (void)ctx; stop_frames++; }

static void test_roundtrip(int trickle, uint32_t fmt) {
    int sv[2], r, k;
    pthread_t th;
    mock_t m;
    cam_client_t c;
    cam_device_t devs[CAM_MAX_DEVICES];
    uint32_t n = 0;
    size_t cap = frame_cap();
    uint8_t *buf = malloc(cap);
    cam_open_t req = { 0, 1280, 720, fmt, 30 };
    cam_frame_t f;
    int64_t last = -1;

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    memset(&m, 0, sizeof(m));
    m.fd = sv[1]; m.trickle = trickle; m.frames_after_stop = 2;
    pthread_create(&th, NULL, mock_main, &m);
    cam_client_attach(&c, sv[0]);

    CHECK(cam_client_start(&c, buf, cap) == CAM_E_STATE);
    CHECK(cam_client_enumerate(&c, devs, CAM_MAX_DEVICES, &n, buf, cap) == CAM_OK);
    CHECK(n == 2 && devs[0].facing == CAM_FACING_BACK && devs[1].facing == CAM_FACING_FRONT);
    CHECK(devs[1].sensor_orientation == 270);
    CHECK(cam_client_open(&c, &req, buf, cap) == CAM_OK);
    CHECK(c.cfg.width == W && c.cfg.height == H && c.cfg.fmt == fmt);
    CHECK(cam_client_start(&c, buf, cap) == CAM_OK);
    for (k = 0; k < NFRAMES; k++) {
        size_t i, bad = 0;
        r = cam_client_next(&c, buf, cap, &f);
        CHECK(r == (int)CAM_OP_FRAME);
        if (r != (int)CAM_OP_FRAME) break;
        CHECK(f.width == W && f.height == H && f.fmt == fmt && f.orientation == 90);
        CHECK(f.pts_ns > last);
        last = f.pts_ns;
        for (i = 0; i < f.data_len; i++) bad += f.data[i] != (uint8_t)(i + (size_t)k);
        CHECK(bad == 0);
        if (fmt == CAM_FMT_NV12) CHECK(f.data_len == W * H * 3u / 2u);
        else CHECK(f.data_len == W * H * 4u);
    }
    stop_frames = 0;
    CHECK(cam_client_stop(&c, buf, cap, count_frame, NULL) == CAM_OK);
    CHECK(stop_frames == 2);
    CHECK(c.frames == NFRAMES + 2);
    CHECK(c.state == CAM_ST_OPEN);
    CHECK(cam_client_close(&c, buf, cap) == CAM_OK);
    CHECK(c.state == CAM_ST_IDLE);
    /* bad device -> helper ERROR, connection survives */
    req.device_id = 7;
    CHECK(cam_client_open(&c, &req, buf, cap) == CAM_E_DEVICE);
    CHECK(c.last_status == CAM_E_DEVICE && c.fd >= 0);
    cam_client_shutdown(&c);
    pthread_join(th, NULL);
    free(buf);
}

static void test_codec(void) {
    uint8_t h[CAM_HDR_SIZE], p[CAM_FRAME_FIXED + 16];
    cam_hdr_t d;
    cam_frame_t f;
    cam_device_t dev = { 0, 0, 640, 480, CAM_FMT_MASK_ALL, 0 }, outd;
    uint8_t eb[64];
    uint32_t cnt;
    cam_open_t o;

    cam_hdr_encode(h, CAM_OP_START_OK, 0, 9, 0);
    CHECK(cam_hdr_decode(h, &d) == CAM_OK && d.op == CAM_OP_START_OK && d.seq == 9);
    h[0] ^= 1; CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO); h[0] ^= 1;
    h[4] = 2; CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO); h[4] = 1;
    cam_hdr_encode(h, 0x77, 0, 1, 0); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_START, 0, 1, 4); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_OPEN, 0, 1, CAM_OPEN_SIZE - 1); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_FRAME, 0, 1, CAM_MAX_PAYLOAD + 1); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_FRAME, 0, 1, 0xFFFFFFFFu); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_ERROR, 0, 1, 0); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_ERROR, -3, 1, 0); CHECK(cam_hdr_decode(h, &d) == CAM_OK && d.status == -3);
    cam_hdr_encode(h, CAM_OP_STOP_OK, 5, 1, 0); CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);
    cam_hdr_encode(h, CAM_OP_STOP_OK, 0, 1, 0); h[12] = 1; CHECK(cam_hdr_decode(h, &d) == CAM_E_PROTO);

    CHECK(cam_frame_bytes(CAM_FMT_NV12, 4, 2, 4, 4) == 12);
    CHECK(cam_frame_bytes(CAM_FMT_NV12, 3, 2, 4, 4) == 0);
    CHECK(cam_frame_bytes(CAM_FMT_NV12, 4, 2, 2, 4) == 0);
    CHECK(cam_frame_bytes(CAM_FMT_BGRA, 4, 2, 16, 0) == 32);
    CHECK(cam_frame_bytes(CAM_FMT_BGRA, 4, 2, 16, 4) == 0);
    CHECK(cam_frame_bytes(CAM_FMT_BGRA, CAM_MAX_W + 2, 2, (CAM_MAX_W + 2) * 4, 0) == 0);
    CHECK(cam_frame_bytes(9, 4, 2, 16, 0) == 0);

    memset(&f, 0, sizeof(f));
    f.fmt = CAM_FMT_NV12; f.width = 4; f.height = 2; f.stride = 4; f.uv_stride = 4; f.data_len = 12;
    cam_frame_build_hdr(p, &f);
    CHECK(cam_frame_parse(p, CAM_FRAME_FIXED + 12, &f) == CAM_OK);
    CHECK(cam_frame_parse(p, CAM_FRAME_FIXED + 11, &f) == CAM_E_PROTO);
    CHECK(cam_frame_parse(p, CAM_FRAME_FIXED + 13, &f) == CAM_E_PROTO);
    CHECK(cam_frame_parse(p, 10, &f) == CAM_E_PROTO);
    f.data_len = 12; f.orientation = 45; cam_frame_build_hdr(p, &f);
    CHECK(cam_frame_parse(p, CAM_FRAME_FIXED + 12, &f) == CAM_E_PROTO);
    f.orientation = 0; f.facing = 9; cam_frame_build_hdr(p, &f);
    CHECK(cam_frame_parse(p, CAM_FRAME_FIXED + 12, &f) == CAM_E_PROTO);
    f.facing = 0; f.pts_ns = -1; cam_frame_build_hdr(p, &f);
    CHECK(cam_frame_parse(p, CAM_FRAME_FIXED + 12, &f) == CAM_E_PROTO);

    CHECK(cam_enum_build(eb, sizeof(eb), &dev, 1) == CAM_ENUM_FIXED + CAM_DEV_REC_SIZE);
    CHECK(cam_enum_parse(eb, CAM_ENUM_FIXED + CAM_DEV_REC_SIZE, &outd, 1, &cnt) == CAM_OK && cnt == 1);
    CHECK(outd.max_w == 640);
    CHECK(cam_enum_parse(eb, CAM_ENUM_FIXED + CAM_DEV_REC_SIZE - 1, &outd, 1, &cnt) == CAM_E_PROTO);
    eb[0] = 9; CHECK(cam_enum_parse(eb, sizeof(eb), &outd, 1, &cnt) == CAM_E_PROTO);
    eb[0] = 1; eb[CAM_ENUM_FIXED + 16] = 0x80; /* unknown fmt bit */
    CHECK(cam_enum_parse(eb, CAM_ENUM_FIXED + CAM_DEV_REC_SIZE, &outd, 1, &cnt) == CAM_E_PROTO);
    CHECK(cam_enum_build(eb, sizeof(eb), &dev, CAM_MAX_DEVICES + 1) == 0);

    o.device_id = 0; o.width = 640; o.height = 480; o.fmt = CAM_FMT_BGRA; o.fps = 0;
    cam_open_build(eb, &o); CHECK(cam_open_parse(eb, CAM_OPEN_SIZE, &o) == CAM_E_PROTO);
    o.fps = 30; o.fmt = 3; cam_open_build(eb, &o); CHECK(cam_open_parse(eb, CAM_OPEN_SIZE, &o) == CAM_E_PROTO);
    o.fmt = 1; o.width = 641; cam_open_build(eb, &o); CHECK(cam_open_parse(eb, CAM_OPEN_SIZE, &o) == CAM_E_PROTO);

    CHECK(cam_cv_format(CAM_FMT_NV12) == 0x34323066u && cam_cv_format(CAM_FMT_BGRA) == 0x42475241u);
    CHECK(cam_cv_format(0) == 0);
}

/* Malformed / oversized messages from the helper drop the connection. */
static void test_malformed(void) {
    int sv[2];
    cam_client_t c;
    uint8_t buf[256], h[CAM_HDR_SIZE], open_ok[CAM_OPEN_OK_SIZE], fx[CAM_FRAME_FIXED];
    cam_open_t req = { 0, 64, 32, CAM_FMT_BGRA, 30 }, neg = { 0, 64, 32, CAM_FMT_BGRA, 30 };
    cam_frame_t f;

    /* oversized frame (exceeds caller cap) */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    cam_client_attach(&c, sv[0]);
    cam_open_ok_build(open_ok, &neg);
    cam_hdr_encode(h, CAM_OP_OPEN_OK, 0, 1, sizeof(open_ok));
    (void)!write(sv[1], h, sizeof(h)); (void)!write(sv[1], open_ok, sizeof(open_ok));
    cam_hdr_encode(h, CAM_OP_START_OK, 0, 2, 0); (void)!write(sv[1], h, sizeof(h));
    cam_hdr_encode(h, CAM_OP_FRAME, 0, 2, CAM_FRAME_FIXED + 64 * 32 * 4); (void)!write(sv[1], h, sizeof(h));
    CHECK(cam_client_open(&c, &req, buf, sizeof(buf)) == CAM_OK);
    CHECK(cam_client_start(&c, buf, sizeof(buf)) == CAM_OK);
    CHECK(cam_client_next(&c, buf, sizeof(buf), &f) == CAM_E_PROTO);
    CHECK(c.fd == -1 && c.state == CAM_ST_IDLE);
    CHECK(cam_client_next(&c, buf, sizeof(buf), &f) == CAM_E_UNAVAILABLE);
    close(sv[1]);

    /* frame whose dims don't match negotiated cfg */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    cam_client_attach(&c, sv[0]);
    c.state = CAM_ST_RUNNING; c.cfg = neg;
    memset(&f, 0, sizeof(f));
    f.fmt = CAM_FMT_BGRA; f.width = 2; f.height = 2; f.stride = 8; f.data_len = 16;
    cam_frame_build_hdr(fx, &f);
    cam_hdr_encode(h, CAM_OP_FRAME, 0, 1, CAM_FRAME_FIXED + 16);
    (void)!write(sv[1], h, sizeof(h)); (void)!write(sv[1], fx, sizeof(fx)); (void)!write(sv[1], buf, 16);
    CHECK(cam_client_next(&c, buf, sizeof(buf), &f) == CAM_E_PROTO && c.fd == -1);
    close(sv[1]);

    /* garbage header bytes */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    cam_client_attach(&c, sv[0]);
    memset(h, 0x41, sizeof(h)); (void)!write(sv[1], h, sizeof(h));
    { uint32_t n; CHECK(cam_client_enumerate(&c, NULL, 0, &n, buf, sizeof(buf)) == CAM_E_PROTO && c.fd == -1); }
    close(sv[1]);

    /* unexpected reply op */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    cam_client_attach(&c, sv[0]);
    cam_hdr_encode(h, CAM_OP_CLOSE_OK, 0, 1, 0); (void)!write(sv[1], h, sizeof(h));
    CHECK(cam_client_start(&c, buf, sizeof(buf)) == CAM_E_STATE);
    { uint32_t n; CHECK(cam_client_enumerate(&c, NULL, 0, &n, buf, sizeof(buf)) == CAM_E_PROTO); }
    close(sv[1]);

    /* client-side argument validation */
    cam_client_attach(&c, -1);
    CHECK(cam_client_open(&c, &req, buf, sizeof(buf)) == CAM_E_UNAVAILABLE);
    CHECK(cam_send_msg(-1, CAM_OP_START, 0, 0, NULL, 0, NULL, 0) == CAM_E_STATE);
}

/* Helper dies mid-frame; client reports error, then reconnects to a fresh helper. */
static void test_disconnect_recovery(void) {
    int sv[2];
    pthread_t th;
    mock_t m;
    cam_client_t c;
    size_t cap = frame_cap();
    uint8_t *buf = malloc(cap);
    cam_open_t req = { 0, 64, 32, CAM_FMT_NV12, 30 };
    cam_frame_t f;
    uint32_t n;
    int r;

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    memset(&m, 0, sizeof(m)); m.fd = sv[1]; m.die_mid_frame = 1;
    pthread_create(&th, NULL, mock_main, &m);
    cam_client_attach(&c, sv[0]);
    CHECK(cam_client_open(&c, &req, buf, cap) == CAM_OK);
    CHECK(cam_client_start(&c, buf, cap) == CAM_OK);
    r = cam_client_next(&c, buf, cap, &f);
    CHECK(r == CAM_E_PROTO || r == CAM_E_EOF);
    CHECK(c.fd == -1 && c.state == CAM_ST_IDLE);
    CHECK(cam_client_stop(&c, buf, cap, NULL, NULL) == CAM_E_UNAVAILABLE);
    pthread_join(th, NULL);

    /* clean EOF at message boundary */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    cam_client_attach(&c, sv[0]); c.state = CAM_ST_RUNNING; c.cfg = req;
    close(sv[1]);
    CHECK(cam_client_next(&c, buf, cap, &f) == CAM_E_EOF && c.fd == -1);

    /* send into a dead peer -> EOF/IO, no SIGPIPE */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    cam_client_attach(&c, sv[0]);
    close(sv[1]);
    r = cam_client_enumerate(&c, NULL, 0, &n, buf, cap);
    CHECK(r == CAM_E_EOF || r == CAM_E_IO);

    /* recover */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    memset(&m, 0, sizeof(m)); m.fd = sv[1];
    pthread_create(&th, NULL, mock_main, &m);
    cam_client_attach(&c, sv[0]);
    CHECK(cam_client_open(&c, &req, buf, cap) == CAM_OK);
    CHECK(cam_client_start(&c, buf, cap) == CAM_OK);
    CHECK(cam_client_next(&c, buf, cap, &f) == (int)CAM_OP_FRAME);
    CHECK(cam_client_stop(&c, buf, cap, NULL, NULL) == CAM_OK);
    CHECK(c.frames == NFRAMES);
    CHECK(cam_client_close(&c, buf, cap) == CAM_OK);
    cam_client_shutdown(&c);
    pthread_join(th, NULL);
    free(buf);
}

static void *lookup_all(const char *sym, void *ctx) { (void)ctx; return (void *)sym; }
static void *lookup_none(const char *sym, void *ctx) { (void)sym; (void)ctx; return NULL; }

static void test_fallback_and_hooks(void) {
    const char *env1[] = { "PATH=/bin", "IOSWINE_CAMERA_SOCKX=1", NULL };
    const char *env2[] = { "IOSWINE_CAMERA_SOCK=", NULL };
    const char *env3[] = { "A=b", "IOSWINE_CAMERA_SOCK=/tmp/x.sock", NULL };
    cam_client_t c;
    cam_hook_state_t st;
    uint32_t i;

    CHECK(cam_sock_from_env(NULL) == NULL);
    CHECK(cam_sock_from_env(env1) == NULL);
    CHECK(cam_sock_from_env(env2) == NULL);
    CHECK(cam_sock_from_env(env3) && strcmp(cam_sock_from_env(env3), "/tmp/x.sock") == 0);

    CHECK(cam_client_connect(&c, NULL) == CAM_E_UNAVAILABLE && c.fd == -1);
    CHECK(cam_client_connect(&c, "") == CAM_E_UNAVAILABLE);
    CHECK(cam_client_connect(&c, "/tmp/opencode/nonexistent-iwcm.sock") == CAM_E_UNAVAILABLE);

    for (i = 0; i < CAM_HOOK_COUNT; i++) CHECK(cam_hook_symbol(i) != NULL);
    CHECK(cam_hook_symbol(CAM_HOOK_COUNT) == NULL);

    CHECK(cam_bridge_install_hooks(lookup_all, NULL, NULL, &st) == CAM_E_UNAVAILABLE);
    CHECK(st.found == CAM_HOOK_REQUIRED && !st.enabled && st.device_count == 0);
    CHECK(cam_bridge_install_hooks(lookup_none, NULL, "/tmp/x", &st) == CAM_E_UNAVAILABLE);
    CHECK(st.found == 0 && !st.enabled);
    CHECK(cam_bridge_install_hooks(lookup_all, NULL, "/tmp/opencode/nonexistent-iwcm.sock", &st)
          == CAM_E_UNAVAILABLE && !st.enabled);
    CHECK(cam_bridge_install_hooks(NULL, NULL, NULL, NULL) == CAM_E_ARG);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_codec();
    test_roundtrip(0, CAM_FMT_NV12);
    test_roundtrip(0, CAM_FMT_BGRA);
    test_roundtrip(1, CAM_FMT_NV12); /* partial reads */
    test_malformed();
    test_disconnect_recovery();
    test_fallback_and_hooks();
    if (failures) { fprintf(stderr, "camera_bridge_test: %d failure(s)\n", failures); return 1; }
    printf("camera_bridge_test: OK\n");
    return 0;
}
