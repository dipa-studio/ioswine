/*
 * vdec_bridge.c - IWVD v1 client + codec helpers (see vdec_bridge.h).
 *
 * Builds as:
 *   1. arm64e iOS libsystem_kernel.dylib (__APPLE__ && __aarch64__): freestanding,
 *      raw Linux arm64 syscalls via linux.h, no libc, no malloc.
 *   2. Linux host / Android NDK: POSIX sockets (shared by android/vdec/vdec_helper.c
 *      and tests/host/vdec_bridge_test.c).
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "vdec_bridge.h"

static void vd_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void vd_memset(void *dst, uint8_t v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

static size_t vd_strlen(const char *s) {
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

void vdec_hdr_encode(uint8_t out[VDEC_HDR_SIZE], uint32_t type, uint32_t len, uint32_t seq) {
    wr32(out, VDEC_MAGIC);
    out[4] = (uint8_t)VDEC_VERSION; out[5] = 0;
    out[6] = (uint8_t)type; out[7] = (uint8_t)(type >> 8);
    wr32(out + 8, len);
    wr32(out + 12, seq);
}

static uint32_t max_payload_for(uint32_t type) {
    switch (type) {
    case VDEC_MSG_OPEN:       return VDEC_OPEN_FIXED + VDEC_MAX_EXTRADATA;
    case VDEC_MSG_DECODE:     return VDEC_DECODE_FIXED + VDEC_MAX_AU;
    case VDEC_MSG_FLUSH:
    case VDEC_MSG_CLOSE:
    case VDEC_MSG_FLUSH_DONE:
    case VDEC_MSG_CLOSE_OK:   return 0;
    case VDEC_MSG_OPEN_OK:    return VDEC_OPEN_OK_SIZE;
    case VDEC_MSG_FRAME:      return VDEC_FRAME_FIXED + VDEC_MAX_FRAME_BYTES;
    case VDEC_MSG_ERROR:      return VDEC_ERROR_SIZE;
    default:                  return 0xFFFFFFFFu;
    }
}

int vdec_hdr_decode(const uint8_t in[VDEC_HDR_SIZE], vdec_hdr_t *h) {
    uint32_t type, maxp;
    if (rd32(in) != VDEC_MAGIC) return VDEC_E_PROTO;
    if (in[4] != VDEC_VERSION || in[5] != 0) return VDEC_E_PROTO;
    type = (uint32_t)in[6] | ((uint32_t)in[7] << 8);
    maxp = max_payload_for(type);
    if (maxp == 0xFFFFFFFFu) return VDEC_E_PROTO;
    h->type = type;
    h->len = rd32(in + 8);
    h->seq = rd32(in + 12);
    if (h->len > maxp) return VDEC_E_PROTO;
    if ((type == VDEC_MSG_OPEN_OK || type == VDEC_MSG_ERROR) && h->len != maxp) return VDEC_E_PROTO;
    return VDEC_OK;
}

size_t vdec_frame_bytes(uint32_t fmt, uint32_t width, uint32_t height, uint32_t stride) {
    if (width == 0 || height == 0 || width > VDEC_MAX_DIM || height > VDEC_MAX_DIM) return 0;
    if (stride > VDEC_MAX_DIM * 4u) return 0;
    if (fmt == VDEC_FMT_NV12) {
        if (stride < width || (width & 1u) || (height & 1u)) return 0;
        return (size_t)stride * height + (size_t)stride * (height / 2u);
    }
    if (fmt == VDEC_FMT_BGRA) {
        if (stride < width * 4u) return 0;
        return (size_t)stride * height;
    }
    return 0;
}

int vdec_open_parse(const uint8_t *p, size_t n, vdec_open_t *o) {
    if (n < VDEC_OPEN_FIXED) return VDEC_E_PROTO;
    o->codec = rd32(p); o->width = rd32(p + 4); o->height = rd32(p + 8);
    o->out_fmt = rd32(p + 12); o->nal_len_size = rd32(p + 16); o->extradata_len = rd32(p + 20);
    if (o->codec != VDEC_CODEC_H264 && o->codec != VDEC_CODEC_HEVC) return VDEC_E_CODEC;
    if (o->out_fmt != VDEC_FMT_NV12 && o->out_fmt != VDEC_FMT_BGRA) return VDEC_E_PROTO;
    if (o->nal_len_size != 0 && o->nal_len_size != 1 && o->nal_len_size != 2 && o->nal_len_size != 4)
        return VDEC_E_PROTO;
    if (o->width == 0 || o->height == 0 || o->width > VDEC_MAX_DIM || o->height > VDEC_MAX_DIM ||
        (o->width & 1u) || (o->height & 1u))
        return VDEC_E_PROTO;
    if (o->extradata_len > VDEC_MAX_EXTRADATA || (size_t)o->extradata_len != n - VDEC_OPEN_FIXED)
        return VDEC_E_PROTO;
    o->extradata = p + VDEC_OPEN_FIXED;
    return VDEC_OK;
}

int vdec_decode_parse(const uint8_t *p, size_t n, vdec_decode_t *d) {
    if (n < VDEC_DECODE_FIXED) return VDEC_E_PROTO;
    d->pts = (int64_t)rd64(p); d->flags = rd32(p + 8); d->au_len = rd32(p + 12);
    if (d->au_len == 0 || d->au_len > VDEC_MAX_AU || (size_t)d->au_len != n - VDEC_DECODE_FIXED)
        return VDEC_E_PROTO;
    if (d->flags & ~VDEC_FLAG_KEYFRAME) return VDEC_E_PROTO;
    d->au = p + VDEC_DECODE_FIXED;
    return VDEC_OK;
}

int vdec_frame_parse(const uint8_t *p, size_t n, vdec_frame_t *f) {
    size_t need;
    if (n < VDEC_FRAME_FIXED) return VDEC_E_PROTO;
    f->pts = (int64_t)rd64(p); f->fmt = rd32(p + 8); f->width = rd32(p + 12); f->height = rd32(p + 16);
    f->stride = rd32(p + 20); f->uv_offset = rd32(p + 24); f->data_len = rd32(p + 28);
    need = vdec_frame_bytes(f->fmt, f->width, f->height, f->stride);
    if (need == 0 || (size_t)f->data_len != need || n - VDEC_FRAME_FIXED != need) return VDEC_E_PROTO;
    if (f->fmt == VDEC_FMT_NV12 && f->uv_offset != f->stride * f->height) return VDEC_E_PROTO;
    if (f->fmt == VDEC_FMT_BGRA && f->uv_offset != 0) return VDEC_E_PROTO;
    f->data = p + VDEC_FRAME_FIXED;
    return VDEC_OK;
}

size_t vdec_open_build(uint8_t *out, size_t cap, const vdec_open_t *o) {
    size_t n = VDEC_OPEN_FIXED + (size_t)o->extradata_len;
    if (o->extradata_len > VDEC_MAX_EXTRADATA || cap < n) return 0;
    wr32(out, o->codec); wr32(out + 4, o->width); wr32(out + 8, o->height);
    wr32(out + 12, o->out_fmt); wr32(out + 16, o->nal_len_size); wr32(out + 20, o->extradata_len);
    if (o->extradata_len) vd_memcpy(out + VDEC_OPEN_FIXED, o->extradata, o->extradata_len);
    return n;
}

size_t vdec_decode_build(uint8_t *out, size_t cap, const vdec_decode_t *d) {
    if (cap < VDEC_DECODE_FIXED) return 0;
    wr64(out, (uint64_t)d->pts); wr32(out + 8, d->flags); wr32(out + 12, d->au_len);
    return VDEC_DECODE_FIXED;
}

size_t vdec_frame_build_hdr(uint8_t out[VDEC_FRAME_FIXED], const vdec_frame_t *f) {
    wr64(out, (uint64_t)f->pts); wr32(out + 8, f->fmt); wr32(out + 12, f->width);
    wr32(out + 16, f->height); wr32(out + 20, f->stride); wr32(out + 24, f->uv_offset);
    wr32(out + 28, f->data_len);
    return VDEC_FRAME_FIXED;
}

static int put_nal(uint8_t *out, size_t cap, size_t *pos, const uint8_t *nal, size_t n) {
    if (n == 0 || cap - *pos < n + 4u || *pos > cap) return VDEC_E_ARG;
    out[*pos] = 0; out[*pos + 1] = 0; out[*pos + 2] = 0; out[*pos + 3] = 1;
    vd_memcpy(out + *pos + 4, nal, n);
    *pos += n + 4u;
    return VDEC_OK;
}

int vdec_config_to_annexb(uint32_t codec, const uint8_t *cfg, size_t n,
                          uint8_t *out, size_t cap, uint32_t *nal_len_size) {
    size_t i, pos = 0;
    if (!cfg || !out) return VDEC_E_ARG;
    if (codec == VDEC_CODEC_H264) {
        uint32_t nsps, npps, k;
        if (n < 7 || cfg[0] != 1) return VDEC_E_PROTO;
        *nal_len_size = (uint32_t)(cfg[4] & 3u) + 1u;
        if (*nal_len_size == 3) return VDEC_E_PROTO;
        nsps = cfg[5] & 0x1Fu;
        i = 6;
        for (k = 0; k < nsps; k++) {
            size_t l;
            if (n - i < 2) return VDEC_E_PROTO;
            l = ((size_t)cfg[i] << 8) | cfg[i + 1]; i += 2;
            if (l == 0 || n - i < l) return VDEC_E_PROTO;
            if (put_nal(out, cap, &pos, cfg + i, l)) return VDEC_E_ARG;
            i += l;
        }
        if (n - i < 1) return VDEC_E_PROTO;
        npps = cfg[i++];
        for (k = 0; k < npps; k++) {
            size_t l;
            if (n - i < 2) return VDEC_E_PROTO;
            l = ((size_t)cfg[i] << 8) | cfg[i + 1]; i += 2;
            if (l == 0 || n - i < l) return VDEC_E_PROTO;
            if (put_nal(out, cap, &pos, cfg + i, l)) return VDEC_E_ARG;
            i += l;
        }
        if (nsps == 0 || npps == 0) return VDEC_E_PROTO;
        return (int)pos;
    }
    if (codec == VDEC_CODEC_HEVC) {
        uint32_t narr, a;
        if (n < 23 || cfg[0] != 1) return VDEC_E_PROTO;
        *nal_len_size = (uint32_t)(cfg[21] & 3u) + 1u;
        if (*nal_len_size == 3) return VDEC_E_PROTO;
        narr = cfg[22];
        i = 23;
        for (a = 0; a < narr; a++) {
            uint32_t cnt, k;
            if (n - i < 3) return VDEC_E_PROTO;
            cnt = ((uint32_t)cfg[i + 1] << 8) | cfg[i + 2];
            i += 3;
            for (k = 0; k < cnt; k++) {
                size_t l;
                if (n - i < 2) return VDEC_E_PROTO;
                l = ((size_t)cfg[i] << 8) | cfg[i + 1]; i += 2;
                if (l == 0 || n - i < l) return VDEC_E_PROTO;
                if (put_nal(out, cap, &pos, cfg + i, l)) return VDEC_E_ARG;
                i += l;
            }
        }
        if (pos == 0) return VDEC_E_PROTO;
        return (int)pos;
    }
    return VDEC_E_CODEC;
}

int vdec_au_to_annexb(const uint8_t *au, size_t n, uint32_t nls, uint8_t *out, size_t cap) {
    size_t i = 0, pos = 0;
    if (nls != 1 && nls != 2 && nls != 4) return VDEC_E_ARG;
    while (i < n) {
        size_t l = 0, k;
        if (n - i < nls) return VDEC_E_PROTO;
        for (k = 0; k < nls; k++) l = (l << 8) | au[i + k];
        i += nls;
        if (l == 0 || n - i < l) return VDEC_E_PROTO;
        if (put_nal(out, cap, &pos, au + i, l)) return VDEC_E_ARG;
        i += l;
    }
    if (pos == 0) return VDEC_E_PROTO;
    return (int)pos;
}

const char *vdec_sock_from_env(const char *const *envp) {
    static const char key[] = "IOSWINE_VDEC_SOCK=";
    if (!envp) return NULL;
    for (; *envp; envp++) {
        const char *e = *envp;
        size_t k = 0;
        while (key[k] && e[k] == key[k]) k++;
        if (!key[k]) return e[k] ? e + k : NULL;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* OS layer                                                            */
/* ------------------------------------------------------------------ */

#if defined(__APPLE__) && defined(__aarch64__)
#include "linux.h"

#define VD_EINTR 4
#define VD_MSG_NOSIGNAL 0x4000
#define VD_SOCK_CLOEXEC 0x80000

typedef struct { uint16_t sun_family; char sun_path[108]; } vd_sockaddr_un_t;

static long vd_os_send(int fd, const void *b, size_t n) {
    long r;
    do { r = sys6(SYS_sendto, fd, (long)b, (long)n, VD_MSG_NOSIGNAL, 0, 0); } while (r == -VD_EINTR);
    return r < 0 ? -1 : r;
}
static long vd_os_recv(int fd, void *b, size_t n) {
    long r;
    do { r = sys6(SYS_recvfrom, fd, (long)b, (long)n, 0, 0, 0); } while (r == -VD_EINTR);
    if (r == -104 /* ECONNRESET */) return 0;
    return r < 0 ? -1 : r;
}
static int vd_os_connect(const char *path) {
    vd_sockaddr_un_t sa;
    size_t len = vd_strlen(path), alen;
    long fd, r;
    vd_memset(&sa, 0, sizeof(sa));
    sa.sun_family = 1;
    if (len == 0 || len >= sizeof(sa.sun_path)) return VDEC_E_ARG;
    vd_memcpy(sa.sun_path, path, len);
    if (path[0] == '@') sa.sun_path[0] = '\0';
    alen = 2u + len + (path[0] == '@' ? 0u : 1u);
    fd = sys3(SYS_socket, 1, 1 | VD_SOCK_CLOEXEC, 0);
    if (fd < 0) return VDEC_E_IO;
    do { r = sys3(SYS_connect, fd, &sa, alen); } while (r == -VD_EINTR);
    if (r < 0) { (void)sys1(SYS_close, fd); return VDEC_E_UNAVAILABLE; }
    return (int)fd;
}
static void vd_os_close(int fd) { if (fd >= 0) (void)sys1(SYS_close, fd); }

#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static long vd_os_send(int fd, const void *b, size_t n) {
    ssize_t r;
    do { r = send(fd, b, n, MSG_NOSIGNAL); } while (r < 0 && errno == EINTR);
    return r < 0 ? -1 : (long)r;
}
static long vd_os_recv(int fd, void *b, size_t n) {
    ssize_t r;
    do { r = recv(fd, b, n, 0); } while (r < 0 && errno == EINTR);
    if (r < 0 && errno == ECONNRESET) return 0;
    return r < 0 ? -1 : (long)r;
}
static int vd_os_connect(const char *path) {
    struct sockaddr_un sa;
    size_t len = vd_strlen(path);
    socklen_t alen;
    int fd, r;
    vd_memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (len == 0 || len >= sizeof(sa.sun_path)) return VDEC_E_ARG;
    vd_memcpy(sa.sun_path, path, len);
    if (path[0] == '@') sa.sun_path[0] = '\0';
    alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + (path[0] == '@' ? 0u : 1u));
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return VDEC_E_IO;
    do { r = connect(fd, (struct sockaddr *)&sa, alen); } while (r < 0 && errno == EINTR);
    if (r < 0) { close(fd); return VDEC_E_UNAVAILABLE; }
    return fd;
}
static void vd_os_close(int fd) { if (fd >= 0) close(fd); }
#endif

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        long r = vd_os_send(fd, p, n);
        if (r <= 0) return VDEC_E_IO;
        p += r; n -= (size_t)r;
    }
    return VDEC_OK;
}

static int read_all(int fd, uint8_t *p, size_t n, int first) {
    size_t got = 0;
    while (got < n) {
        long r = vd_os_recv(fd, p + got, n - got);
        if (r == 0) return (first && got == 0) ? VDEC_E_EOF : VDEC_E_PROTO;
        if (r < 0) return VDEC_E_IO;
        got += (size_t)r;
    }
    return VDEC_OK;
}

int vdec_send_msg(int fd, uint32_t type, uint32_t seq, const uint8_t *p1, size_t n1,
                  const uint8_t *p2, size_t n2) {
    uint8_t h[VDEC_HDR_SIZE];
    size_t total = n1 + n2;
    int r;
    if (fd < 0) return VDEC_E_STATE;
    if (total > VDEC_MAX_PAYLOAD || total < n1) return VDEC_E_ARG;
    vdec_hdr_encode(h, type, (uint32_t)total, seq);
    if ((r = write_all(fd, h, sizeof(h)))) return r;
    if (n1 && (r = write_all(fd, p1, n1))) return r;
    if (n2 && (r = write_all(fd, p2, n2))) return r;
    return VDEC_OK;
}

int vdec_recv_msg(int fd, vdec_hdr_t *h, uint8_t *buf, size_t cap) {
    uint8_t hb[VDEC_HDR_SIZE];
    int r;
    if (fd < 0) return VDEC_E_STATE;
    if ((r = read_all(fd, hb, sizeof(hb), 1))) return r;
    if ((r = vdec_hdr_decode(hb, h))) return r;
    if (h->len > cap) return VDEC_E_PROTO;
    if (h->len && (r = read_all(fd, buf, h->len, 0))) return r == VDEC_E_EOF ? VDEC_E_PROTO : r;
    return VDEC_OK;
}

/* ------------------------------------------------------------------ */
/* Client                                                              */
/* ------------------------------------------------------------------ */

void vdec_client_attach(vdec_client_t *c, int fd) {
    c->fd = fd; c->seq = 0; c->open = 0;
}

int vdec_client_connect(vdec_client_t *c, const char *path) {
    int fd;
    vdec_client_attach(c, -1);
    if (!path || !path[0]) return VDEC_E_UNAVAILABLE;
    fd = vd_os_connect(path);
    if (fd < 0) return fd;
    c->fd = fd;
    return VDEC_OK;
}

void vdec_client_shutdown(vdec_client_t *c) {
    vd_os_close(c->fd);
    c->fd = -1; c->open = 0;
}

static int fail(vdec_client_t *c, int r) {
    if (r == VDEC_E_IO || r == VDEC_E_EOF || r == VDEC_E_PROTO) vdec_client_shutdown(c);
    return r;
}

int vdec_client_open(vdec_client_t *c, const vdec_open_t *o, uint8_t *scratch, size_t cap) {
    size_t n;
    vdec_hdr_t h;
    int r;
    if (c->fd < 0) return VDEC_E_UNAVAILABLE;
    if (c->open) return VDEC_E_STATE;
    n = vdec_open_build(scratch, cap, o);
    if (n == 0) return VDEC_E_ARG;
    if ((r = vdec_send_msg(c->fd, VDEC_MSG_OPEN, ++c->seq, scratch, n, NULL, 0))) return fail(c, r);
    if ((r = vdec_recv_msg(c->fd, &h, scratch, cap))) return fail(c, r);
    if (h.type == VDEC_MSG_ERROR) return (int32_t)rd32(scratch) < 0 ? (int)(int32_t)rd32(scratch) : VDEC_E_CODEC;
    if (h.type != VDEC_MSG_OPEN_OK) return fail(c, VDEC_E_PROTO);
    if ((int32_t)rd32(scratch) != 0) return VDEC_E_CODEC;
    c->open = 1;
    return VDEC_OK;
}

int vdec_client_decode(vdec_client_t *c, const vdec_decode_t *d) {
    uint8_t fx[VDEC_DECODE_FIXED];
    int r;
    if (c->fd < 0) return VDEC_E_UNAVAILABLE;
    if (!c->open) return VDEC_E_STATE;
    if (!d->au || d->au_len == 0 || d->au_len > VDEC_MAX_AU) return VDEC_E_ARG;
    (void)vdec_decode_build(fx, sizeof(fx), d);
    r = vdec_send_msg(c->fd, VDEC_MSG_DECODE, ++c->seq, fx, sizeof(fx), d->au, d->au_len);
    return r ? fail(c, r) : VDEC_OK;
}

int vdec_client_flush(vdec_client_t *c) {
    int r;
    if (c->fd < 0) return VDEC_E_UNAVAILABLE;
    if (!c->open) return VDEC_E_STATE;
    r = vdec_send_msg(c->fd, VDEC_MSG_FLUSH, ++c->seq, NULL, 0, NULL, 0);
    return r ? fail(c, r) : VDEC_OK;
}

int vdec_client_close(vdec_client_t *c) {
    int r;
    if (c->fd < 0) return VDEC_E_UNAVAILABLE;
    if (!c->open) return VDEC_E_STATE;
    c->open = 0;
    r = vdec_send_msg(c->fd, VDEC_MSG_CLOSE, ++c->seq, NULL, 0, NULL, 0);
    return r ? fail(c, r) : VDEC_OK;
}

int vdec_client_next(vdec_client_t *c, uint8_t *buf, size_t cap, vdec_frame_t *f, int32_t *status) {
    vdec_hdr_t h;
    int r;
    if (c->fd < 0) return VDEC_E_UNAVAILABLE;
    if ((r = vdec_recv_msg(c->fd, &h, buf, cap))) return fail(c, r);
    switch (h.type) {
    case VDEC_MSG_FRAME:
        if ((r = vdec_frame_parse(buf, h.len, f))) return fail(c, r);
        return (int)h.type;
    case VDEC_MSG_ERROR:
        if (status) *status = (int32_t)rd32(buf);
        return (int)h.type;
    case VDEC_MSG_FLUSH_DONE:
    case VDEC_MSG_CLOSE_OK:
        return (int)h.type;
    default:
        return fail(c, VDEC_E_PROTO);
    }
}

/* ------------------------------------------------------------------ */
/* VideoToolbox hook scaffold + CVPixelBuffer layout                   */
/* ------------------------------------------------------------------ */

int vdec_bridge_install_hooks(vdec_lookup_fn lookup, void *ctx, const char *sock_path,
                              vdec_hook_state_t *st) {
    static const char *const syms[] = {
        "VTDecompressionSessionCreate",
        "VTDecompressionSessionDecodeFrame",
        "VTDecompressionSessionWaitForAsynchronousFrames",
        "VTDecompressionSessionInvalidate",
        "FigServer_IsRunningInMediaPlaybackd",
    };
    uint32_t i;
    if (!st) return VDEC_E_ARG;
    st->found = 0; st->enabled = 0;
    st->fallback_status = VDEC_kVTCouldNotFindVideoDecoderErr;
    if (lookup) {
        for (i = 0; i < 5u; i++)
            if (lookup(syms[i], ctx)) st->found |= 1u << i;
    }
    if (!sock_path || !sock_path[0]) return VDEC_E_UNAVAILABLE;
    if ((st->found & VDEC_HOOK_VT_ALL) != VDEC_HOOK_VT_ALL) return VDEC_E_UNAVAILABLE;
    st->enabled = 1;
    st->fallback_status = 0;
    return VDEC_OK;
}

static uint32_t align64(uint32_t v) { return (v + 63u) & ~63u; }

int vdec_surface_layout(uint32_t fmt, uint32_t width, uint32_t height, vdec_surface_layout_t *l) {
    if (!l || width == 0 || height == 0 || width > VDEC_MAX_DIM || height > VDEC_MAX_DIM) return VDEC_E_ARG;
    vd_memset(l, 0, sizeof(*l));
    if (fmt == VDEC_FMT_BGRA) {
        l->planes = 1;
        l->bytes_per_row[0] = align64(width * 4u);
        l->plane_height[0] = height;
        l->alloc_size = l->bytes_per_row[0] * height;
        l->cv_format = 0x42475241u; /* 'BGRA' */
        return VDEC_OK;
    }
    if (fmt == VDEC_FMT_NV12) {
        if ((width & 1u) || (height & 1u)) return VDEC_E_ARG;
        l->planes = 2;
        l->bytes_per_row[0] = l->bytes_per_row[1] = align64(width);
        l->plane_height[0] = height;
        l->plane_height[1] = height / 2u;
        l->plane_offset[1] = l->bytes_per_row[0] * height;
        l->alloc_size = l->plane_offset[1] + l->bytes_per_row[1] * (height / 2u);
        l->cv_format = 0x34323076u; /* '420v' */
        return VDEC_OK;
    }
    return VDEC_E_ARG;
}
