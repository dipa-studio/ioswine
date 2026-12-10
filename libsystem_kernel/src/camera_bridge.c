/*
 * camera_bridge.c - IWCM v1 client + codec (see camera_bridge.h).
 *
 * Builds as:
 *   1. arm64e iOS libsystem_kernel.dylib (__APPLE__ && __aarch64__): freestanding,
 *      raw Linux arm64 syscalls via linux.h, no libc, no malloc.
 *   2. Linux host / Android NDK: POSIX sockets (host tests, Camera2 helper).
 *
 * No pointer tables in static data: the arm64e build must not emit
 * __DATA,__const relocations.
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "camera_bridge.h"

static void cm_memset(void *dst, uint8_t v, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    while (n--) *d++ = v;
}
static void cm_memcpy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}
static size_t cm_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

/* ------------------------------------------------------------------ */
/* Pure codec                                                          */
/* ------------------------------------------------------------------ */

void cam_hdr_encode(uint8_t out[CAM_HDR_SIZE], uint32_t op, int32_t status, uint32_t seq, uint32_t len) {
    wr32(out, CAM_MAGIC);
    out[4] = (uint8_t)CAM_VERSION; out[5] = 0;
    out[6] = (uint8_t)op; out[7] = (uint8_t)(op >> 8);
    wr32(out + 8, (uint32_t)status);
    wr32(out + 12, 0);
    wr32(out + 16, seq);
    wr32(out + 20, len);
}

/* Returns max payload; sets *exact if payload size is fixed. 0xFFFFFFFF = bad op. */
static uint32_t cam_op_limit(uint32_t op, int *exact) {
    *exact = 1;
    switch (op) {
    case CAM_OP_ENUMERATE: case CAM_OP_START: case CAM_OP_STOP: case CAM_OP_CLOSE:
    case CAM_OP_START_OK: case CAM_OP_STOP_OK: case CAM_OP_CLOSE_OK: case CAM_OP_ERROR:
        return 0;
    case CAM_OP_OPEN:    return CAM_OPEN_SIZE;
    case CAM_OP_OPEN_OK: return CAM_OPEN_OK_SIZE;
    case CAM_OP_ENUM_REPLY: *exact = 0; return CAM_ENUM_FIXED + CAM_MAX_DEVICES * CAM_DEV_REC_SIZE;
    case CAM_OP_FRAME:      *exact = 0; return CAM_MAX_PAYLOAD;
    default: return 0xFFFFFFFFu;
    }
}

int cam_hdr_decode(const uint8_t in[CAM_HDR_SIZE], cam_hdr_t *h) {
    uint32_t op, maxp;
    int exact;
    if (rd32(in) != CAM_MAGIC || in[4] != CAM_VERSION || in[5] != 0) return CAM_E_PROTO;
    op = (uint32_t)in[6] | ((uint32_t)in[7] << 8);
    maxp = cam_op_limit(op, &exact);
    if (maxp == 0xFFFFFFFFu) return CAM_E_PROTO;
    h->op = op;
    h->status = (int32_t)rd32(in + 8);
    h->flags = rd32(in + 12);
    h->seq = rd32(in + 16);
    h->len = rd32(in + 20);
    if (h->flags != 0) return CAM_E_PROTO;
    if (h->len > maxp || (exact && h->len != maxp)) return CAM_E_PROTO;
    if (op == CAM_OP_ERROR ? h->status >= 0 : h->status != 0) return CAM_E_PROTO;
    return CAM_OK;
}

static int dims_ok(uint32_t w, uint32_t h) {
    return w != 0 && h != 0 && w <= CAM_MAX_W && h <= CAM_MAX_H;
}

size_t cam_frame_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_stride) {
    if (!dims_ok(w, h)) return 0;
    if (fmt == CAM_FMT_NV12) {
        if ((w & 1u) || (h & 1u)) return 0;
        if (stride < w || uv_stride < w || stride > CAM_MAX_W * 4u || uv_stride > CAM_MAX_W * 4u) return 0;
        return (size_t)stride * h + (size_t)uv_stride * (h / 2u);
    }
    if (fmt == CAM_FMT_BGRA) {
        if (stride < w * 4u || stride > CAM_MAX_W * 4u || uv_stride != 0) return 0;
        return (size_t)stride * h;
    }
    return 0;
}

static int orient_ok(uint32_t o) { return o == 0 || o == 90 || o == 180 || o == 270; }

int cam_enum_parse(const uint8_t *p, size_t n, cam_device_t *devs, uint32_t cap, uint32_t *count) {
    uint32_t cnt, i;
    if (!count || n < CAM_ENUM_FIXED) return CAM_E_PROTO;
    cnt = rd32(p);
    if (cnt > CAM_MAX_DEVICES || n != CAM_ENUM_FIXED + (size_t)cnt * CAM_DEV_REC_SIZE) return CAM_E_PROTO;
    for (i = 0; i < cnt; i++) {
        const uint8_t *r = p + CAM_ENUM_FIXED + (size_t)i * CAM_DEV_REC_SIZE;
        cam_device_t d;
        d.id = rd32(r); d.facing = rd32(r + 4); d.max_w = rd32(r + 8); d.max_h = rd32(r + 12);
        d.fmt_mask = rd32(r + 16); d.sensor_orientation = rd32(r + 20);
        if (d.facing > CAM_FACING_EXTERNAL || !dims_ok(d.max_w, d.max_h) ||
            (d.fmt_mask & ~CAM_FMT_MASK_ALL) || !d.fmt_mask || !orient_ok(d.sensor_orientation))
            return CAM_E_PROTO;
        if (devs && i < cap) devs[i] = d;
    }
    *count = cnt;
    return CAM_OK;
}

size_t cam_enum_build(uint8_t *out, size_t cap, const cam_device_t *devs, uint32_t count) {
    size_t n = CAM_ENUM_FIXED + (size_t)count * CAM_DEV_REC_SIZE;
    uint32_t i;
    if (count > CAM_MAX_DEVICES || cap < n) return 0;
    wr32(out, count);
    for (i = 0; i < count; i++) {
        uint8_t *r = out + CAM_ENUM_FIXED + (size_t)i * CAM_DEV_REC_SIZE;
        wr32(r, devs[i].id); wr32(r + 4, devs[i].facing); wr32(r + 8, devs[i].max_w);
        wr32(r + 12, devs[i].max_h); wr32(r + 16, devs[i].fmt_mask); wr32(r + 20, devs[i].sensor_orientation);
    }
    return n;
}

static int cfg_ok(const cam_open_t *o) {
    return dims_ok(o->width, o->height) && !(o->width & 1u) && !(o->height & 1u) &&
           (o->fmt == CAM_FMT_NV12 || o->fmt == CAM_FMT_BGRA) && o->fps >= 1 && o->fps <= CAM_MAX_FPS;
}

int cam_open_parse(const uint8_t *p, size_t n, cam_open_t *o) {
    if (n != CAM_OPEN_SIZE) return CAM_E_PROTO;
    o->device_id = rd32(p); o->width = rd32(p + 4); o->height = rd32(p + 8);
    o->fmt = rd32(p + 12); o->fps = rd32(p + 16);
    return cfg_ok(o) ? CAM_OK : CAM_E_PROTO;
}

size_t cam_open_build(uint8_t out[CAM_OPEN_SIZE], const cam_open_t *o) {
    wr32(out, o->device_id); wr32(out + 4, o->width); wr32(out + 8, o->height);
    wr32(out + 12, o->fmt); wr32(out + 16, o->fps);
    return CAM_OPEN_SIZE;
}

int cam_open_ok_parse(const uint8_t *p, size_t n, cam_open_t *o) {
    if (n != CAM_OPEN_OK_SIZE) return CAM_E_PROTO;
    o->width = rd32(p); o->height = rd32(p + 4); o->fmt = rd32(p + 8); o->fps = rd32(p + 12);
    return cfg_ok(o) ? CAM_OK : CAM_E_PROTO;
}

size_t cam_open_ok_build(uint8_t out[CAM_OPEN_OK_SIZE], const cam_open_t *o) {
    wr32(out, o->width); wr32(out + 4, o->height); wr32(out + 8, o->fmt); wr32(out + 12, o->fps);
    return CAM_OPEN_OK_SIZE;
}

int cam_frame_parse(const uint8_t *p, size_t n, cam_frame_t *f) {
    size_t need;
    if (n < CAM_FRAME_FIXED) return CAM_E_PROTO;
    f->pts_ns = (int64_t)rd64(p); f->fmt = rd32(p + 8); f->width = rd32(p + 12); f->height = rd32(p + 16);
    f->facing = rd32(p + 20); f->orientation = rd32(p + 24); f->stride = rd32(p + 28);
    f->uv_stride = rd32(p + 32); f->data_len = rd32(p + 36);
    if (f->facing > CAM_FACING_EXTERNAL || !orient_ok(f->orientation) || f->pts_ns < 0) return CAM_E_PROTO;
    need = cam_frame_bytes(f->fmt, f->width, f->height, f->stride, f->uv_stride);
    if (need == 0 || (size_t)f->data_len != need || n - CAM_FRAME_FIXED != need) return CAM_E_PROTO;
    f->data = p + CAM_FRAME_FIXED;
    return CAM_OK;
}

size_t cam_frame_build_hdr(uint8_t out[CAM_FRAME_FIXED], const cam_frame_t *f) {
    wr64(out, (uint64_t)f->pts_ns); wr32(out + 8, f->fmt); wr32(out + 12, f->width);
    wr32(out + 16, f->height); wr32(out + 20, f->facing); wr32(out + 24, f->orientation);
    wr32(out + 28, f->stride); wr32(out + 32, f->uv_stride); wr32(out + 36, f->data_len);
    return CAM_FRAME_FIXED;
}

const char *cam_sock_from_env(const char *const *envp) {
    const char *key = "IOSWINE_CAMERA_SOCK=";
    size_t i, k;
    if (!envp) return (const char *)0;
    for (i = 0; envp[i]; i++) {
        const char *e = envp[i];
        for (k = 0; key[k] && e[k] == key[k]; k++) {}
        if (!key[k]) return e[k] ? e + k : (const char *)0;
    }
    return (const char *)0;
}

uint32_t cam_cv_format(uint32_t fmt) {
    if (fmt == CAM_FMT_NV12) return 0x34323066u; /* '420f' */
    if (fmt == CAM_FMT_BGRA) return 0x42475241u; /* 'BGRA' */
    return 0;
}

/* ------------------------------------------------------------------ */
/* OS layer                                                            */
/* ------------------------------------------------------------------ */

#if defined(__APPLE__) && defined(__aarch64__)
#include "linux.h"

#define CM_EINTR 4
#define CM_ECONNRESET 104
#define CM_EPIPE 32
#define CM_MSG_NOSIGNAL 0x4000
#define CM_SOCK_CLOEXEC 0x80000

typedef struct { uint16_t sun_family; char sun_path[108]; } cm_sockaddr_un_t;

static long cm_os_send(int fd, const void *b, size_t n) {
    long r;
    do { r = sys6(SYS_sendto, fd, (long)b, (long)n, CM_MSG_NOSIGNAL, 0, 0); } while (r == -CM_EINTR);
    if (r == -CM_ECONNRESET || r == -CM_EPIPE) return 0;
    return r < 0 ? -1 : r;
}
static long cm_os_recv(int fd, void *b, size_t n) {
    long r;
    do { r = sys6(SYS_recvfrom, fd, (long)b, (long)n, 0, 0, 0); } while (r == -CM_EINTR);
    if (r == -CM_ECONNRESET) return 0;
    return r < 0 ? -1 : r;
}
static int cm_os_connect(const char *path) {
    cm_sockaddr_un_t sa;
    size_t len = cm_strlen(path), alen;
    long fd, r;
    cm_memset(&sa, 0, sizeof(sa));
    sa.sun_family = 1;
    if (len == 0 || len >= sizeof(sa.sun_path)) return CAM_E_ARG;
    cm_memcpy(sa.sun_path, path, len);
    if (path[0] == '@') sa.sun_path[0] = '\0';
    alen = 2u + len + (path[0] == '@' ? 0u : 1u);
    fd = sys3(SYS_socket, 1, 1 | CM_SOCK_CLOEXEC, 0);
    if (fd < 0) return CAM_E_IO;
    do { r = sys3(SYS_connect, fd, &sa, alen); } while (r == -CM_EINTR);
    if (r < 0) { (void)sys1(SYS_close, fd); return CAM_E_UNAVAILABLE; }
    return (int)fd;
}
static void cm_os_close(int fd) { if (fd >= 0) (void)sys1(SYS_close, fd); }

#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static long cm_os_send(int fd, const void *b, size_t n) {
    ssize_t r;
    do { r = send(fd, b, n, MSG_NOSIGNAL); } while (r < 0 && errno == EINTR);
    if (r < 0 && (errno == ECONNRESET || errno == EPIPE)) return 0;
    return r < 0 ? -1 : (long)r;
}
static long cm_os_recv(int fd, void *b, size_t n) {
    ssize_t r;
    do { r = recv(fd, b, n, 0); } while (r < 0 && errno == EINTR);
    if (r < 0 && errno == ECONNRESET) return 0;
    return r < 0 ? -1 : (long)r;
}
static int cm_os_connect(const char *path) {
    struct sockaddr_un sa;
    size_t len = cm_strlen(path);
    socklen_t alen;
    int fd, r;
    cm_memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (len == 0 || len >= sizeof(sa.sun_path)) return CAM_E_ARG;
    cm_memcpy(sa.sun_path, path, len);
    if (path[0] == '@') sa.sun_path[0] = '\0';
    alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + (path[0] == '@' ? 0u : 1u));
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return CAM_E_IO;
    do { r = connect(fd, (struct sockaddr *)&sa, alen); } while (r < 0 && errno == EINTR);
    if (r < 0) { close(fd); return CAM_E_UNAVAILABLE; }
    return fd;
}
static void cm_os_close(int fd) { if (fd >= 0) close(fd); }
#endif

/* ------------------------------------------------------------------ */
/* Transport                                                           */
/* ------------------------------------------------------------------ */

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        long r = cm_os_send(fd, p, n);
        if (r == 0) return CAM_E_EOF;
        if (r < 0) return CAM_E_IO;
        p += r; n -= (size_t)r;
    }
    return CAM_OK;
}

static int read_all(int fd, uint8_t *p, size_t n, int first) {
    size_t got = 0;
    while (got < n) {
        long r = cm_os_recv(fd, p + got, n - got);
        if (r == 0) return (first && got == 0) ? CAM_E_EOF : CAM_E_PROTO;
        if (r < 0) return CAM_E_IO;
        got += (size_t)r;
    }
    return CAM_OK;
}

int cam_send_msg(int fd, uint32_t op, int32_t status, uint32_t seq,
                 const uint8_t *p1, size_t n1, const uint8_t *p2, size_t n2) {
    uint8_t h[CAM_HDR_SIZE];
    size_t total = n1 + n2;
    int r;
    if (fd < 0) return CAM_E_STATE;
    if (total < n1 || total > CAM_MAX_PAYLOAD) return CAM_E_ARG;
    cam_hdr_encode(h, op, status, seq, (uint32_t)total);
    if ((r = write_all(fd, h, sizeof(h)))) return r;
    if (n1 && (r = write_all(fd, p1, n1))) return r;
    if (n2 && (r = write_all(fd, p2, n2))) return r;
    return CAM_OK;
}

int cam_recv_msg(int fd, cam_hdr_t *h, uint8_t *buf, size_t cap) {
    uint8_t hb[CAM_HDR_SIZE];
    int r;
    if (fd < 0) return CAM_E_STATE;
    if ((r = read_all(fd, hb, sizeof(hb), 1))) return r;
    if ((r = cam_hdr_decode(hb, h))) return r;
    if (h->len > cap) return CAM_E_PROTO;
    if (h->len && (r = read_all(fd, buf, h->len, 0))) return r;
    return CAM_OK;
}

/* ------------------------------------------------------------------ */
/* Client                                                              */
/* ------------------------------------------------------------------ */

void cam_client_attach(cam_client_t *c, int fd) {
    cm_memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->state = CAM_ST_IDLE;
}

int cam_client_connect(cam_client_t *c, const char *path) {
    int fd;
    cam_client_attach(c, -1);
    if (!path || !path[0]) return CAM_E_UNAVAILABLE;
    fd = cm_os_connect(path);
    if (fd < 0) return fd;
    c->fd = fd;
    return CAM_OK;
}

void cam_client_shutdown(cam_client_t *c) {
    cm_os_close(c->fd);
    c->fd = -1;
    c->state = CAM_ST_IDLE;
}

static int fail(cam_client_t *c, int r) {
    if (r == CAM_E_IO || r == CAM_E_EOF || r == CAM_E_PROTO) cam_client_shutdown(c);
    return r;
}

/* Send a request and wait for `want` (frames are dropped and counted). */
static int transact(cam_client_t *c, uint32_t op, const uint8_t *p, size_t n,
                    uint32_t want, cam_hdr_t *h, uint8_t *buf, size_t cap) {
    int r;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if ((r = cam_send_msg(c->fd, op, 0, ++c->seq, p, n, (const uint8_t *)0, 0))) return fail(c, r);
    for (;;) {
        if ((r = cam_recv_msg(c->fd, h, buf, cap))) return fail(c, r);
        if (h->op == want) return CAM_OK;
        if (h->op == CAM_OP_ERROR) { c->last_status = h->status; return CAM_E_DEVICE; }
        if (h->op == CAM_OP_FRAME) { c->dropped++; continue; }
        return fail(c, CAM_E_PROTO);
    }
}

int cam_client_enumerate(cam_client_t *c, cam_device_t *devs, uint32_t cap, uint32_t *count,
                         uint8_t *scratch, size_t scap) {
    cam_hdr_t h;
    int r;
    if (count) *count = 0;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if (c->state != CAM_ST_IDLE) return CAM_E_STATE;
    if ((r = transact(c, CAM_OP_ENUMERATE, (const uint8_t *)0, 0, CAM_OP_ENUM_REPLY, &h, scratch, scap)))
        return r;
    if ((r = cam_enum_parse(scratch, h.len, devs, cap, count))) return fail(c, r);
    return CAM_OK;
}

int cam_client_open(cam_client_t *c, const cam_open_t *req, uint8_t *scratch, size_t scap) {
    uint8_t ob[CAM_OPEN_SIZE];
    cam_hdr_t h;
    cam_open_t got;
    int r;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if (c->state != CAM_ST_IDLE) return CAM_E_STATE;
    if (!req || !cfg_ok(req)) return CAM_E_ARG;
    (void)cam_open_build(ob, req);
    if ((r = transact(c, CAM_OP_OPEN, ob, sizeof(ob), CAM_OP_OPEN_OK, &h, scratch, scap))) return r;
    if ((r = cam_open_ok_parse(scratch, h.len, &got))) return fail(c, r);
    got.device_id = req->device_id;
    c->cfg = got;
    c->state = CAM_ST_OPEN;
    return CAM_OK;
}

int cam_client_start(cam_client_t *c, uint8_t *scratch, size_t scap) {
    cam_hdr_t h;
    int r;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if (c->state != CAM_ST_OPEN) return CAM_E_STATE;
    if ((r = transact(c, CAM_OP_START, (const uint8_t *)0, 0, CAM_OP_START_OK, &h, scratch, scap))) return r;
    c->state = CAM_ST_RUNNING;
    return CAM_OK;
}

int cam_client_next(cam_client_t *c, uint8_t *buf, size_t cap, cam_frame_t *f) {
    cam_hdr_t h;
    int r;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if (c->state != CAM_ST_RUNNING && c->state != CAM_ST_STOPPING) return CAM_E_STATE;
    if ((r = cam_recv_msg(c->fd, &h, buf, cap))) return fail(c, r);
    switch (h.op) {
    case CAM_OP_FRAME:
        if ((r = cam_frame_parse(buf, h.len, f))) return fail(c, r);
        if (f->fmt != c->cfg.fmt || f->width != c->cfg.width || f->height != c->cfg.height)
            return fail(c, CAM_E_PROTO);
        c->frames++;
        return (int)h.op;
    case CAM_OP_STOP_OK:
        if (c->state != CAM_ST_STOPPING) return fail(c, CAM_E_PROTO);
        c->state = CAM_ST_OPEN;
        return (int)h.op;
    case CAM_OP_ERROR:
        c->last_status = h.status;
        return (int)h.op;
    default:
        return fail(c, CAM_E_PROTO);
    }
}

int cam_client_stop(cam_client_t *c, uint8_t *buf, size_t cap,
                    void (*on_frame)(const cam_frame_t *f, void *ctx), void *ctx) {
    cam_frame_t f;
    int r;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if (c->state != CAM_ST_RUNNING) return CAM_E_STATE;
    if ((r = cam_send_msg(c->fd, CAM_OP_STOP, 0, ++c->seq, (const uint8_t *)0, 0, (const uint8_t *)0, 0)))
        return fail(c, r);
    c->state = CAM_ST_STOPPING;
    for (;;) {
        r = cam_client_next(c, buf, cap, &f);
        if (r < 0) return r;
        if (r == (int)CAM_OP_STOP_OK) return CAM_OK;
        if (r == (int)CAM_OP_ERROR) { c->state = CAM_ST_OPEN; return CAM_E_DEVICE; }
        if (on_frame) on_frame(&f, ctx);
    }
}

int cam_client_close(cam_client_t *c, uint8_t *scratch, size_t scap) {
    cam_hdr_t h;
    int r;
    if (c->fd < 0) return CAM_E_UNAVAILABLE;
    if (c->state != CAM_ST_OPEN) return CAM_E_STATE;
    r = transact(c, CAM_OP_CLOSE, (const uint8_t *)0, 0, CAM_OP_CLOSE_OK, &h, scratch, scap);
    if (c->fd >= 0) c->state = CAM_ST_IDLE;
    return r;
}

/* ------------------------------------------------------------------ */
/* Hook scaffold                                                       */
/* ------------------------------------------------------------------ */

const char *cam_hook_symbol(uint32_t idx) {
    /* One NUL-separated blob instead of a pointer table/jump table. */
    const char *s = "FigCaptureSessionRemoteCreate\0"
                    "FigCaptureSourceRemoteCopyCaptureSources\0"
                    "CMSampleBufferCreateReadyWithImageBuffer\0"
                    "CMVideoFormatDescriptionCreateForImageBuffer\0"
                    "CVPixelBufferCreateWithIOSurface\0";
    if (idx >= CAM_HOOK_COUNT) return (const char *)0;
    while (idx--) s += cm_strlen(s) + 1;
    return s;
}

int cam_bridge_install_hooks(cam_lookup_fn lookup, void *ctx, const char *sock_path,
                             cam_hook_state_t *st) {
    cam_client_t c;
    uint8_t scratch[CAM_ENUM_FIXED + CAM_MAX_DEVICES * CAM_DEV_REC_SIZE];
    uint32_t i, n = 0;
    int r;
    if (!st) return CAM_E_ARG;
    cm_memset(st, 0, sizeof(*st));
    if (lookup)
        for (i = 0; i < CAM_HOOK_COUNT; i++)
            if (lookup(cam_hook_symbol(i), ctx)) st->found |= 1u << i;
    if (!sock_path || !sock_path[0]) return CAM_E_UNAVAILABLE;
    if ((st->found & CAM_HOOK_REQUIRED) != CAM_HOOK_REQUIRED) return CAM_E_UNAVAILABLE;
    if ((r = cam_client_connect(&c, sock_path))) return r;
    r = cam_client_enumerate(&c, st->devices, CAM_MAX_DEVICES, &n, scratch, sizeof(scratch));
    cam_client_shutdown(&c);
    if (r) return r;
    st->device_count = n;
    st->enabled = 1;
    return CAM_OK;
}
