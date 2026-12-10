/* tests/host/vdec_bridge_test.c - IWVD v1 bridge + mock vdec_helper host tests.
 *
 * Build: cc -DVDEC_HOST_MOCK -DVDEC_HELPER_NO_MAIN -iquote libsystem_kernel/src \
 *   tests/host/vdec_bridge_test.c libsystem_kernel/src/vdec_bridge.c android/vdec/vdec_helper.c
 * Optional: VDEC_HELPER_BIN=<mock helper with main> enables the listener/SIGTERM test.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "vdec_bridge.h"

int vdec_helper_serve_fd(int fd);

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const uint8_t AVCC[] = { 1, 0x64, 0, 0x1f, 0xff, 0xe1, 0, 4, 0x67, 0x64, 0, 0x1f, 1, 0, 3, 0x68, 0xee, 0x3c };
static const uint8_t HVCC[] = {
    1, 1, 0x60, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 0x5d, 0xf0, 0, 0xfc, 0xfd, 0xf8, 0xf8, 0, 0, 0x0f, 3,
    0x20, 0, 1, 0, 2, 0x40, 0x01,
    0x21, 0, 1, 0, 2, 0x42, 0x01,
    0x22, 0, 1, 0, 2, 0x44, 0x01,
};

static uint8_t *g_buf;
#define BUFCAP (VDEC_FRAME_FIXED + VDEC_MAX_FRAME_BYTES)

static pid_t spawn_mock(int *cfd) {
    int sv[2];
    pid_t p;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
    p = fork();
    if (p == 0) {
        close(sv[0]);
        _exit(vdec_helper_serve_fd(sv[1]) == 0 ? 0 : 3);
    }
    close(sv[1]);
    *cfd = sv[0];
    return p;
}

static int reap(pid_t p) {
    int st = 0;
    waitpid(p, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 100;
}

static void test_pure(void) {
    uint8_t h[VDEC_HDR_SIZE], out[256], p[64];
    vdec_hdr_t hd;
    uint32_t nls = 0;
    int n;
    vdec_open_t o;
    vdec_decode_t d;
    vdec_frame_t f;
    vdec_surface_layout_t l;
    const char *env[] = { "HOME=/x", "IOSWINE_VDEC_SOCK=/tmp/v.sock", NULL };
    const char *env2[] = { "IOSWINE_VDEC_SOCK=", NULL };

    vdec_hdr_encode(h, VDEC_MSG_DECODE, 100, 7);
    CHECK(vdec_hdr_decode(h, &hd) == 0 && hd.type == VDEC_MSG_DECODE && hd.len == 100 && hd.seq == 7);
    h[0] ^= 1; CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO); h[0] ^= 1;
    h[4] = 2; CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO); h[4] = 1;
    vdec_hdr_encode(h, 0x55, 0, 0); CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO);
    vdec_hdr_encode(h, VDEC_MSG_DECODE, VDEC_DECODE_FIXED + VDEC_MAX_AU + 1, 0);
    CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO);
    vdec_hdr_encode(h, VDEC_MSG_FLUSH, 1, 0); CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO);
    vdec_hdr_encode(h, VDEC_MSG_ERROR, 3, 0); CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO);
    vdec_hdr_encode(h, VDEC_MSG_OPEN, VDEC_OPEN_FIXED + VDEC_MAX_EXTRADATA + 1, 0);
    CHECK(vdec_hdr_decode(h, &hd) == VDEC_E_PROTO);

    n = vdec_config_to_annexb(VDEC_CODEC_H264, AVCC, sizeof(AVCC), out, sizeof(out), &nls);
    CHECK(n == 15 && nls == 4 && out[3] == 1 && out[4] == 0x67 && out[11] == 1 && out[12] == 0x68);
    CHECK(vdec_config_to_annexb(VDEC_CODEC_H264, AVCC, sizeof(AVCC) - 1, out, sizeof(out), &nls) == VDEC_E_PROTO);
    CHECK(vdec_config_to_annexb(VDEC_CODEC_H264, AVCC, sizeof(AVCC), out, 10, &nls) == VDEC_E_ARG);
    n = vdec_config_to_annexb(VDEC_CODEC_HEVC, HVCC, sizeof(HVCC), out, sizeof(out), &nls);
    CHECK(n == 18 && nls == 4 && out[4] == 0x40 && out[10] == 0x42 && out[16] == 0x44);
    CHECK(vdec_config_to_annexb(VDEC_CODEC_HEVC, HVCC, sizeof(HVCC) - 2, out, sizeof(out), &nls) == VDEC_E_PROTO);
    CHECK(vdec_config_to_annexb(9, HVCC, sizeof(HVCC), out, sizeof(out), &nls) == VDEC_E_CODEC);
    {
        static const uint8_t au[] = { 0, 0, 0, 2, 0x65, 0x88, 0, 0, 0, 1, 0x06 };
        static const uint8_t bad[] = { 0, 0, 0, 9, 0x65 };
        static const uint8_t au2[] = { 0, 2, 0x41, 0x9a };
        n = vdec_au_to_annexb(au, sizeof(au), 4, out, sizeof(out));
        CHECK(n == 11 && out[4] == 0x65 && out[10] == 0x06);
        CHECK(vdec_au_to_annexb(bad, sizeof(bad), 4, out, sizeof(out)) == VDEC_E_PROTO);
        CHECK(vdec_au_to_annexb(au, sizeof(au), 3, out, sizeof(out)) == VDEC_E_ARG);
        CHECK(vdec_au_to_annexb(au2, sizeof(au2), 2, out, sizeof(out)) == 6);
        CHECK(vdec_au_to_annexb(au, 0, 4, out, sizeof(out)) == VDEC_E_PROTO);
    }

    memset(&o, 0, sizeof(o));
    o.codec = VDEC_CODEC_H264; o.width = 64; o.height = 32; o.out_fmt = VDEC_FMT_NV12;
    o.nal_len_size = 4; o.extradata = AVCC; o.extradata_len = sizeof(AVCC);
    n = (int)vdec_open_build(p, sizeof(p), &o);
    CHECK(n == (int)(VDEC_OPEN_FIXED + sizeof(AVCC)));
    CHECK(vdec_open_parse(p, (size_t)n, &o) == 0 && o.width == 64 && o.extradata_len == sizeof(AVCC));
    CHECK(vdec_open_parse(p, (size_t)n - 1, &o) == VDEC_E_PROTO);
    p[16] = 3; CHECK(vdec_open_parse(p, (size_t)n, &o) == VDEC_E_PROTO); p[16] = 4;
    p[4] = 63; CHECK(vdec_open_parse(p, (size_t)n, &o) == VDEC_E_PROTO); p[4] = 64;
    p[0] = 7; CHECK(vdec_open_parse(p, (size_t)n, &o) == VDEC_E_CODEC); p[0] = 1;
    CHECK(vdec_open_build(p, 10, &o) == 0);

    d.pts = -5; d.flags = 1; d.au_len = 4; d.au = NULL;
    vdec_decode_build(p, sizeof(p), &d);
    CHECK(vdec_decode_parse(p, VDEC_DECODE_FIXED + 4, &d) == 0 && d.pts == -5 && d.au == p + 16);
    CHECK(vdec_decode_parse(p, VDEC_DECODE_FIXED + 5, &d) == VDEC_E_PROTO);
    p[8] = 2; CHECK(vdec_decode_parse(p, VDEC_DECODE_FIXED + 4, &d) == VDEC_E_PROTO);

    CHECK(vdec_frame_bytes(VDEC_FMT_NV12, 64, 32, 64) == 64 * 48);
    CHECK(vdec_frame_bytes(VDEC_FMT_BGRA, 64, 32, 256) == 256 * 32);
    CHECK(vdec_frame_bytes(VDEC_FMT_BGRA, 64, 32, 255) == 0);
    CHECK(vdec_frame_bytes(VDEC_FMT_NV12, 63, 32, 64) == 0);
    CHECK(vdec_frame_bytes(3, 64, 32, 64) == 0);
    CHECK(vdec_frame_bytes(VDEC_FMT_NV12, VDEC_MAX_DIM + 2, 2, VDEC_MAX_DIM + 2) == 0);
    memset(&f, 0, sizeof(f));
    f.fmt = VDEC_FMT_BGRA; f.width = 2; f.height = 2; f.stride = 8; f.data_len = 16;
    vdec_frame_build_hdr(p, &f);
    CHECK(vdec_frame_parse(p, VDEC_FRAME_FIXED + 16, &f) == 0);
    CHECK(vdec_frame_parse(p, VDEC_FRAME_FIXED + 15, &f) == VDEC_E_PROTO);
    f.uv_offset = 4; vdec_frame_build_hdr(p, &f);
    CHECK(vdec_frame_parse(p, VDEC_FRAME_FIXED + 16, &f) == VDEC_E_PROTO);

    CHECK(vdec_surface_layout(VDEC_FMT_NV12, 100, 50, &l) == 0 && l.planes == 2 && l.bytes_per_row[0] == 128 &&
          l.plane_offset[1] == 128 * 50 && l.alloc_size == 128 * 75 && l.cv_format == 0x34323076u);
    CHECK(vdec_surface_layout(VDEC_FMT_BGRA, 100, 50, &l) == 0 && l.bytes_per_row[0] == 448 && l.cv_format == 0x42475241u);
    CHECK(vdec_surface_layout(VDEC_FMT_NV12, 101, 50, &l) == VDEC_E_ARG);

    CHECK(vdec_sock_from_env(env) && !strcmp(vdec_sock_from_env(env), "/tmp/v.sock"));
    CHECK(vdec_sock_from_env(env2) == NULL);
    CHECK(vdec_sock_from_env(NULL) == NULL);
}

static void *fake_lookup(const char *s, void *ctx) {
    int all = *(int *)ctx;
    if (!all && strstr(s, "Invalidate")) return NULL;
    return (void *)s;
}

static void test_hooks(void) {
    vdec_hook_state_t st;
    int all = 1, some = 0;
    vdec_client_t c;
    CHECK(vdec_bridge_install_hooks(fake_lookup, &all, NULL, &st) == VDEC_E_UNAVAILABLE);
    CHECK(st.enabled == 0 && st.fallback_status == VDEC_kVTCouldNotFindVideoDecoderErr && st.found == 0x1F);
    CHECK(vdec_bridge_install_hooks(fake_lookup, &some, "/s", &st) == VDEC_E_UNAVAILABLE && !st.enabled);
    CHECK(vdec_bridge_install_hooks(fake_lookup, &all, "/s", &st) == 0 && st.enabled && st.fallback_status == 0);
    CHECK(vdec_client_connect(&c, NULL) == VDEC_E_UNAVAILABLE && c.fd == -1);
    CHECK(vdec_client_connect(&c, "/nonexistent/vdec.sock") == VDEC_E_UNAVAILABLE);
    CHECK(vdec_client_decode(&c, &(vdec_decode_t){0}) == VDEC_E_UNAVAILABLE);
}

static int open_session(vdec_client_t *c, uint32_t codec, uint32_t fmt, uint32_t w, uint32_t h) {
    vdec_open_t o;
    memset(&o, 0, sizeof(o));
    o.codec = codec; o.width = w; o.height = h; o.out_fmt = fmt; o.nal_len_size = 4;
    o.extradata = codec == VDEC_CODEC_H264 ? AVCC : HVCC;
    o.extradata_len = codec == VDEC_CODEC_H264 ? sizeof(AVCC) : sizeof(HVCC);
    return vdec_client_open(c, &o, g_buf, BUFCAP);
}

static int decode_pts(vdec_client_t *c, int64_t pts) {
    static const uint8_t au[] = { 0, 0, 0, 3, 0x65, 0x88, 0x84 };
    vdec_decode_t d = { pts, pts == 0 ? VDEC_FLAG_KEYFRAME : 0, sizeof(au), au };
    return vdec_client_decode(c, &d);
}

static void run_flow(uint32_t codec, uint32_t fmt) {
    vdec_client_t c;
    int fd, t, nframes = 0, ok = 1;
    int64_t last = -1;
    static const int64_t order[] = { 0, 3000, 1000, 2000, 6000, 4000, 5000 };
    vdec_frame_t f;
    pid_t p = spawn_mock(&fd);
    unsigned i;
    vdec_client_attach(&c, fd);
    CHECK(open_session(&c, codec, fmt, 64, 32) == 0);
    for (i = 0; i < sizeof(order) / sizeof(order[0]); i++) CHECK(decode_pts(&c, order[i]) == 0);
    CHECK(vdec_client_flush(&c) == 0);
    for (;;) {
        t = vdec_client_next(&c, g_buf, BUFCAP, &f, NULL);
        if (t != VDEC_MSG_FRAME) break;
        nframes++;
        if (f.pts <= last || f.fmt != fmt || f.width != 64 || f.height != 32) ok = 0;
        if (fmt == VDEC_FMT_NV12 && (f.data[0] != (uint8_t)f.pts || f.data[f.uv_offset] != 128)) ok = 0;
        if (fmt == VDEC_FMT_BGRA && (f.data[0] != (uint8_t)f.pts || f.data[2] != codec || f.data[3] != 255)) ok = 0;
        last = f.pts;
    }
    CHECK(t == VDEC_MSG_FLUSH_DONE);
    CHECK(nframes == 7 && ok && last == 6000);
    /* decode after flush keeps working */
    CHECK(decode_pts(&c, 7000) == 0 && vdec_client_flush(&c) == 0);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_FRAME && f.pts == 7000);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_FLUSH_DONE);
    CHECK(vdec_client_close(&c) == 0);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_CLOSE_OK);
    vdec_client_shutdown(&c);
    CHECK(reap(p) == 0);
}

static void test_errors(void) {
    vdec_client_t c;
    vdec_frame_t f;
    int fd, sv[2];
    int32_t st = 0;
    pid_t p = spawn_mock(&fd);
    vdec_open_t o;
    uint8_t h[VDEC_HDR_SIZE];
    static const uint8_t bad_au[] = { 0, 0, 0, 9, 0x65 };

    vdec_client_attach(&c, fd);
    /* FLUSH before OPEN -> ERROR(STATE) but connection survives. */
    CHECK(vdec_send_msg(fd, VDEC_MSG_FLUSH, 1, NULL, 0, NULL, 0) == 0);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, &st) == VDEC_MSG_ERROR && st == VDEC_E_STATE);
    /* Bad avcC rejected. */
    memset(&o, 0, sizeof(o));
    o.codec = VDEC_CODEC_H264; o.width = 64; o.height = 32; o.out_fmt = VDEC_FMT_NV12; o.nal_len_size = 4;
    o.extradata = AVCC; o.extradata_len = 5;
    CHECK(vdec_client_open(&c, &o, g_buf, BUFCAP) == VDEC_E_CODEC && !c.open);
    CHECK(open_session(&c, VDEC_CODEC_H264, VDEC_FMT_NV12, 64, 32) == 0);
    CHECK(open_session(&c, VDEC_CODEC_H264, VDEC_FMT_NV12, 64, 32) == VDEC_E_STATE);
    {
        vdec_decode_t d = { 1, 0, sizeof(bad_au), bad_au };
        CHECK(vdec_client_decode(&c, &d) == 0);
        CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, &st) == VDEC_MSG_ERROR && st == VDEC_E_PROTO);
    }
    /* Oversized DECODE header -> helper drops the connection -> client sees EOF. */
    vdec_hdr_encode(h, VDEC_MSG_DECODE, 0x7fffffffu, 9);
    CHECK(write(fd, h, sizeof(h)) == (ssize_t)sizeof(h));
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_E_EOF && c.fd == -1);
    CHECK(reap(p) == 3);

    /* Bad magic -> drop. */
    p = spawn_mock(&fd);
    vdec_client_attach(&c, fd);
    memset(h, 0xAB, sizeof(h));
    CHECK(write(fd, h, sizeof(h)) == (ssize_t)sizeof(h));
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_E_EOF);
    CHECK(reap(p) == 3);

    /* Server->client type sent by client -> drop. */
    p = spawn_mock(&fd);
    vdec_client_attach(&c, fd);
    CHECK(vdec_send_msg(fd, VDEC_MSG_CLOSE_OK, 1, NULL, 0, NULL, 0) == 0);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_E_EOF);
    CHECK(reap(p) == 3);

    /* Truncated payload from a fake server -> PROTO; malformed FRAME -> PROTO. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    vdec_client_attach(&c, sv[0]);
    vdec_hdr_encode(h, VDEC_MSG_FRAME, VDEC_FRAME_FIXED + 16, 1);
    CHECK(write(sv[1], h, sizeof(h)) == (ssize_t)sizeof(h) && write(sv[1], "short", 5) == 5);
    close(sv[1]);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_E_PROTO && c.fd == -1);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    vdec_client_attach(&c, sv[0]);
    {
        uint8_t fx[VDEC_FRAME_FIXED + 16];
        vdec_frame_t bf;
        memset(&bf, 0, sizeof(bf)); memset(fx, 0, sizeof(fx));
        bf.fmt = VDEC_FMT_BGRA; bf.width = 2; bf.height = 2; bf.stride = 8; bf.data_len = 99;
        vdec_frame_build_hdr(fx, &bf);
        CHECK(vdec_send_msg(sv[1], VDEC_MSG_FRAME, 1, fx, sizeof(fx), NULL, 0) == 0);
    }
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_E_PROTO && c.fd == -1);
    close(sv[1]);
    /* Payload larger than the caller's buffer -> PROTO, no overflow. */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(vdec_send_msg(sv[1], VDEC_MSG_OPEN_OK, 1, g_buf, VDEC_OPEN_OK_SIZE, NULL, 0) == 0);
    {
        vdec_hdr_t hd;
        uint8_t small[8];
        CHECK(vdec_recv_msg(sv[0], &hd, small, sizeof(small)) == VDEC_E_PROTO);
    }
    close(sv[0]); close(sv[1]);
}

static void test_eof_reconnect(void) {
    vdec_client_t c;
    vdec_frame_t f;
    int fd;
    pid_t p = spawn_mock(&fd);
    vdec_client_attach(&c, fd);
    CHECK(open_session(&c, VDEC_CODEC_HEVC, VDEC_FMT_BGRA, 32, 16) == 0);
    CHECK(decode_pts(&c, 0) == 0);
    kill(p, SIGKILL);
    reap(p);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_E_EOF && c.fd == -1 && !c.open);
    CHECK(decode_pts(&c, 1) == VDEC_E_UNAVAILABLE);
    p = spawn_mock(&fd);
    vdec_client_attach(&c, fd);
    CHECK(open_session(&c, VDEC_CODEC_HEVC, VDEC_FMT_BGRA, 32, 16) == 0);
    CHECK(decode_pts(&c, 0) == 0 && vdec_client_flush(&c) == 0);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_FRAME && f.pts == 0 && f.stride == 128);
    CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_FLUSH_DONE);
    vdec_client_shutdown(&c); /* EOF without CLOSE: helper exits cleanly */
    CHECK(reap(p) == 0);
}

static void test_helper_bin(const char *bin) {
    char path[128];
    pid_t p;
    vdec_client_t c;
    vdec_frame_t f;
    struct stat sb;
    int i, r = -1, round;
    snprintf(path, sizeof(path), "/tmp/opencode/vdec-test-%d.sock", (int)getpid());
    p = fork();
    if (p == 0) {
        int dn = open("/dev/null", 1);
        if (dn >= 0) dup2(dn, 2);
        execl(bin, bin, "--socket", path, (char *)NULL);
        _exit(127);
    }
    for (i = 0; i < 200 && r; i++) {
        struct timespec ts = { 0, 10000000 };
        r = vdec_client_connect(&c, path);
        if (r) nanosleep(&ts, NULL);
    }
    CHECK(r == 0);
    for (round = 0; round < 2 && r == 0; round++) {
        if (round) CHECK(vdec_client_connect(&c, path) == 0); /* reconnect after close */
        CHECK(open_session(&c, VDEC_CODEC_H264, VDEC_FMT_NV12, 16, 16) == 0);
        CHECK(decode_pts(&c, 42) == 0 && vdec_client_flush(&c) == 0);
        CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_FRAME && f.pts == 42);
        CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_FLUSH_DONE);
        CHECK(vdec_client_close(&c) == 0);
        CHECK(vdec_client_next(&c, g_buf, BUFCAP, &f, NULL) == VDEC_MSG_CLOSE_OK);
        vdec_client_shutdown(&c);
    }
    kill(p, SIGTERM);
    CHECK(reap(p) == 0);
    CHECK(stat(path, &sb) != 0); /* socket unlinked on SIGTERM */
}

int main(void) {
    const char *bin = getenv("VDEC_HELPER_BIN");
    signal(SIGPIPE, SIG_IGN);
    g_buf = malloc(BUFCAP);
    if (!g_buf) return 1;
    test_pure();
    test_hooks();
    run_flow(VDEC_CODEC_H264, VDEC_FMT_NV12);
    run_flow(VDEC_CODEC_H264, VDEC_FMT_BGRA);
    run_flow(VDEC_CODEC_HEVC, VDEC_FMT_NV12);
    run_flow(VDEC_CODEC_HEVC, VDEC_FMT_BGRA);
    test_errors();
    test_eof_reconnect();
    if (bin && *bin) test_helper_bin(bin);
    else printf("vdec_bridge_test: VDEC_HELPER_BIN unset, listener test skipped\n");
    free(g_buf);
    printf("vdec_bridge_test: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
