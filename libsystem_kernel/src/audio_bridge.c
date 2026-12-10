/*
 * audio_bridge.c - Freestanding iOS guest <-> Android AAudio PCM bridge.
 *
 * Compiles in three environments from a single source:
 *   1. arm64e iOS libsystem_kernel.dylib (default when __APPLE__ && __aarch64__):
 *      freestanding C11, raw Linux arm64 syscalls via linux.h, zero libc/malloc.
 *   2. Standalone Mach-O guest fixtures (-DAUDIO_BRIDGE_GUEST_DARWIN):
 *      uses Darwin BSD socket exports routed through libsystem_kernel.dylib
 *      so app-range text stays inside the loader's seccomp filter.
 *   3. Linux host / Android NDK (!__APPLE__):
 *      standard POSIX sockets + poll + clock_gettime, shared by audio_helper
 *      and tests/host/audio_bridge_test.c (plain and ASan/UBSan).
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "audio_bridge.h"

/* ------------------------------------------------------------------ */
/* Freestanding byte helpers (no libc memcpy/memset/strlen dependency)*/
/* ------------------------------------------------------------------ */

static void ab_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0; i < n; i++) {
        d[i] = s[i];
    }
}

static void ab_memset(void *dst, uint8_t v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    size_t i;
    for (i = 0; i < n; i++) {
        d[i] = v;
    }
}

static size_t ab_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n] != '\0') n++;
    return n;
}

/* ------------------------------------------------------------------ */
/* Little-endian serialization helpers (alignment-safe)               */
/* ------------------------------------------------------------------ */

static void wr_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr_u64le(uint8_t *p, uint64_t v) {
    wr_u32le(p, (uint32_t)(v & 0xffffffffu));
    wr_u32le(p + 4, (uint32_t)(v >> 32));
}

static uint16_t rd_u16le(const uint8_t *p) {
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t rd_u32le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64le(const uint8_t *p) {
    return (uint64_t)rd_u32le(p) | ((uint64_t)rd_u32le(p + 4) << 32);
}

/* ------------------------------------------------------------------ */
/* Format & wire validation                                           */
/* ------------------------------------------------------------------ */

uint32_t audio_bridge_bytes_per_sample(uint32_t format) {
    switch (format) {
        case AUDIO_FMT_PCM_S16LE: return 2u;
        case AUDIO_FMT_PCM_F32LE: return 4u;
        default: return 0u;
    }
}

uint32_t audio_bridge_frame_bytes(uint32_t format, uint32_t channels) {
    uint32_t bps = audio_bridge_bytes_per_sample(format);
    if (bps == 0u || channels < AUDIO_MIN_CHANNELS || channels > AUDIO_MAX_CHANNELS) {
        return 0u;
    }
    return bps * channels;
}

uint32_t audio_bridge_validate_open(const audio_open_params_t *p) {
    if (!p) return AUDIO_ERR_BAD_FORMAT;
    if (p->sample_rate < AUDIO_MIN_SAMPLE_RATE || p->sample_rate > AUDIO_MAX_SAMPLE_RATE) {
        return AUDIO_ERR_BAD_FORMAT;
    }
    if (audio_bridge_frame_bytes(p->format, p->channels) == 0u) {
        return AUDIO_ERR_BAD_FORMAT;
    }
    if (p->usage > AUDIO_USAGE_SONIFICATION || p->content_type > AUDIO_CONTENT_SONIFICATION) {
        return AUDIO_ERR_BAD_FORMAT;
    }
    if ((p->open_flags & ~AUDIO_OPEN_FLAG_VALID_MASK) != 0u) {
        return AUDIO_ERR_BAD_FORMAT;
    }
    return AUDIO_ERR_NONE;
}

int audio_bridge_valid_msg_type(uint16_t type) {
    switch (type) {
        case AUDIO_MSG_OPEN:
        case AUDIO_MSG_PCM:
        case AUDIO_MSG_DRAIN:
        case AUDIO_MSG_FLUSH:
        case AUDIO_MSG_PAUSE:
        case AUDIO_MSG_RESUME:
        case AUDIO_MSG_STATUS:
        case AUDIO_MSG_CLOSE:
        case AUDIO_MSG_READY:
        case AUDIO_MSG_ACK:
        case AUDIO_MSG_EVENT:
        case AUDIO_MSG_ERROR:
            return 1;
        default:
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Wire codec                                                         */
/* ------------------------------------------------------------------ */

size_t audio_wire_encode_hdr(uint8_t *out, uint16_t type, uint32_t flags,
                             uint32_t seq, uint32_t payload_bytes) {
    wr_u32le(out + 0, AUDIO_WIRE_MAGIC);
    wr_u16le(out + 4, AUDIO_WIRE_VERSION);
    wr_u16le(out + 6, type);
    wr_u32le(out + 8, flags);
    wr_u32le(out + 12, seq);
    wr_u32le(out + 16, payload_bytes);
    return AUDIO_WIRE_HDR_SIZE;
}

uint32_t audio_wire_decode_hdr(const uint8_t *buf, size_t len,
                               audio_wire_hdr_t *out) {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t flags;
    uint32_t seq;
    uint32_t payload_bytes;

    if (!buf || !out || len < AUDIO_WIRE_HDR_SIZE) {
        return AUDIO_ERR_TRUNCATED;
    }
    magic = rd_u32le(buf + 0);
    if (magic != AUDIO_WIRE_MAGIC) {
        return AUDIO_ERR_BAD_MAGIC;
    }
    version = rd_u16le(buf + 4);
    if (version != AUDIO_WIRE_VERSION) {
        return AUDIO_ERR_BAD_VERSION;
    }
    type = rd_u16le(buf + 6);
    if (!audio_bridge_valid_msg_type(type)) {
        return AUDIO_ERR_BAD_HEADER;
    }
    flags = rd_u32le(buf + 8);
    if (type == AUDIO_MSG_PCM) {
        if ((flags & ~AUDIO_FLAG_WANT_ACK) != 0u) return AUDIO_ERR_BAD_HEADER;
    } else if (flags != 0u) {
        return AUDIO_ERR_BAD_HEADER;
    }
    seq = rd_u32le(buf + 12);
    payload_bytes = rd_u32le(buf + 16);
    if (payload_bytes > AUDIO_MAX_PAYLOAD_BYTES) {
        return AUDIO_ERR_BAD_HEADER;
    }
    out->version = version;
    out->type = type;
    out->flags = flags;
    out->seq = seq;
    out->payload_bytes = payload_bytes;
    return AUDIO_ERR_NONE;
}

size_t audio_wire_encode_open(uint8_t *out, const audio_open_params_t *p) {
    wr_u32le(out + 0, p->sample_rate);
    wr_u32le(out + 4, p->channels);
    wr_u32le(out + 8, p->format);
    wr_u32le(out + 12, p->buffer_frames);
    wr_u32le(out + 16, p->usage);
    wr_u32le(out + 20, p->content_type);
    wr_u32le(out + 24, p->open_flags);
    return AUDIO_WIRE_OPEN_SIZE;
}

uint32_t audio_wire_decode_open(const uint8_t *buf, size_t len,
                                audio_open_params_t *out) {
    audio_open_params_t p;
    uint32_t err;
    if (!buf || !out || len != AUDIO_WIRE_OPEN_SIZE) {
        return AUDIO_ERR_BAD_HEADER;
    }
    p.sample_rate = rd_u32le(buf + 0);
    p.channels = rd_u32le(buf + 4);
    p.format = rd_u32le(buf + 8);
    p.buffer_frames = rd_u32le(buf + 12);
    p.usage = rd_u32le(buf + 16);
    p.content_type = rd_u32le(buf + 20);
    p.open_flags = rd_u32le(buf + 24);
    err = audio_bridge_validate_open(&p);
    if (err != AUDIO_ERR_NONE) return err;
    *out = p;
    return AUDIO_ERR_NONE;
}

size_t audio_wire_encode_ready(uint8_t *out, const audio_ready_info_t *r) {
    wr_u32le(out + 0, r->status);
    wr_u32le(out + 4, r->sample_rate);
    wr_u32le(out + 8, r->channels);
    wr_u32le(out + 12, r->format);
    wr_u32le(out + 16, r->frames_per_burst);
    wr_u32le(out + 20, r->buffer_size_frames);
    wr_u32le(out + 24, r->buffer_capacity_frames);
    wr_u32le(out + 28, (uint32_t)r->device_id);
    wr_u32le(out + 32, r->sharing_mode);
    wr_u32le(out + 36, r->perf_mode);
    return AUDIO_WIRE_READY_SIZE;
}

uint32_t audio_wire_decode_ready(const uint8_t *buf, size_t len,
                                 audio_ready_info_t *out) {
    audio_ready_info_t r;
    if (!buf || !out || len != AUDIO_WIRE_READY_SIZE) {
        return AUDIO_ERR_BAD_HEADER;
    }
    r.status = rd_u32le(buf + 0);
    r.sample_rate = rd_u32le(buf + 4);
    r.channels = rd_u32le(buf + 8);
    r.format = rd_u32le(buf + 12);
    r.frames_per_burst = rd_u32le(buf + 16);
    r.buffer_size_frames = rd_u32le(buf + 20);
    r.buffer_capacity_frames = rd_u32le(buf + 24);
    r.device_id = (int32_t)rd_u32le(buf + 28);
    r.sharing_mode = rd_u32le(buf + 32);
    r.perf_mode = rd_u32le(buf + 36);
    if (r.sample_rate < AUDIO_MIN_SAMPLE_RATE || r.sample_rate > AUDIO_MAX_SAMPLE_RATE ||
        audio_bridge_frame_bytes(r.format, r.channels) == 0u) {
        return AUDIO_ERR_BAD_FORMAT;
    }
    *out = r;
    return AUDIO_ERR_NONE;
}

size_t audio_wire_encode_pcm_hdr(uint8_t *out, const audio_pcm_hdr_t *p) {
    wr_u32le(out + 0, p->frames);
    wr_u32le(out + 4, p->pcm_flags);
    wr_u64le(out + 8, p->pts_frames);
    return AUDIO_WIRE_PCM_HDR_SIZE;
}

uint32_t audio_wire_decode_pcm_hdr(const uint8_t *buf, size_t len,
                                   uint32_t frame_bytes, audio_pcm_hdr_t *out) {
    audio_pcm_hdr_t p;
    uint64_t expected;
    if (!buf || !out || frame_bytes == 0u || len < AUDIO_WIRE_PCM_HDR_SIZE) {
        return AUDIO_ERR_TRUNCATED;
    }
    p.frames = rd_u32le(buf + 0);
    p.pcm_flags = rd_u32le(buf + 4);
    p.pts_frames = rd_u64le(buf + 8);
    if (p.frames == 0u || (p.pcm_flags & ~AUDIO_PCM_FLAG_VALID_MASK) != 0u) {
        return AUDIO_ERR_BAD_HEADER;
    }
    expected = (uint64_t)p.frames * (uint64_t)frame_bytes;
    if (expected != (uint64_t)(len - AUDIO_WIRE_PCM_HDR_SIZE)) {
        return AUDIO_ERR_TRUNCATED;
    }
    *out = p;
    return AUDIO_ERR_NONE;
}

size_t audio_wire_encode_ack(uint8_t *out, const audio_ack_info_t *a) {
    wr_u32le(out + 0, a->status);
    wr_u32le(out + 4, a->stream_state);
    wr_u32le(out + 8, a->xrun_count);
    wr_u32le(out + 12, a->focus_state);
    wr_u32le(out + 16, (uint32_t)a->device_id);
    wr_u64le(out + 20, a->frames_written);
    wr_u64le(out + 28, a->frames_read);
    return AUDIO_WIRE_ACK_SIZE;
}

uint32_t audio_wire_decode_ack(const uint8_t *buf, size_t len,
                               audio_ack_info_t *out) {
    if (!buf || !out || len != AUDIO_WIRE_ACK_SIZE) {
        return AUDIO_ERR_BAD_HEADER;
    }
    out->status = rd_u32le(buf + 0);
    out->stream_state = rd_u32le(buf + 4);
    out->xrun_count = rd_u32le(buf + 8);
    out->focus_state = rd_u32le(buf + 12);
    out->device_id = (int32_t)rd_u32le(buf + 16);
    out->frames_written = rd_u64le(buf + 20);
    out->frames_read = rd_u64le(buf + 28);
    return AUDIO_ERR_NONE;
}

size_t audio_wire_encode_event(uint8_t *out, const audio_event_info_t *ev) {
    wr_u32le(out + 0, ev->event_kind);
    wr_u32le(out + 4, ev->xrun_count);
    wr_u32le(out + 8, (uint32_t)ev->device_id);
    wr_u32le(out + 12, ev->focus_state);
    wr_u64le(out + 16, ev->frames_read);
    return AUDIO_WIRE_EVENT_SIZE;
}

uint32_t audio_wire_decode_event(const uint8_t *buf, size_t len,
                                 audio_event_info_t *out) {
    uint32_t kind;
    if (!buf || !out || len != AUDIO_WIRE_EVENT_SIZE) {
        return AUDIO_ERR_BAD_HEADER;
    }
    kind = rd_u32le(buf + 0);
    if (kind < AUDIO_EV_UNDERRUN || kind > AUDIO_EV_FOCUS_DUCK) {
        return AUDIO_ERR_BAD_HEADER;
    }
    out->event_kind = kind;
    out->xrun_count = rd_u32le(buf + 4);
    out->device_id = (int32_t)rd_u32le(buf + 8);
    out->focus_state = rd_u32le(buf + 12);
    out->frames_read = rd_u64le(buf + 16);
    return AUDIO_ERR_NONE;
}

size_t audio_wire_encode_error(uint8_t *out, size_t cap,
                               uint32_t error_code, int32_t detail,
                               const char *text) {
    size_t tlen = ab_strlen(text);
    if (!out || cap < AUDIO_WIRE_ERROR_MIN_SIZE) return 0;
    if (tlen > AUDIO_WIRE_ERROR_MAX_TEXT) tlen = AUDIO_WIRE_ERROR_MAX_TEXT;
    if (AUDIO_WIRE_ERROR_MIN_SIZE + tlen > cap) {
        tlen = cap - AUDIO_WIRE_ERROR_MIN_SIZE;
    }
    wr_u32le(out + 0, error_code);
    wr_u32le(out + 4, (uint32_t)detail);
    if (tlen > 0) ab_memcpy(out + 8, text, tlen);
    return AUDIO_WIRE_ERROR_MIN_SIZE + tlen;
}

uint32_t audio_wire_decode_error(const uint8_t *buf, size_t len,
                                 audio_error_info_t *out) {
    size_t tlen;
    if (!buf || !out || len < AUDIO_WIRE_ERROR_MIN_SIZE ||
        len > AUDIO_WIRE_ERROR_MIN_SIZE + AUDIO_WIRE_ERROR_MAX_TEXT) {
        return AUDIO_ERR_BAD_HEADER;
    }
    out->error_code = rd_u32le(buf + 0);
    out->detail = (int32_t)rd_u32le(buf + 4);
    tlen = len - AUDIO_WIRE_ERROR_MIN_SIZE;
    if (tlen > AUDIO_WIRE_ERROR_MAX_TEXT) tlen = AUDIO_WIRE_ERROR_MAX_TEXT;
    if (tlen > 0) ab_memcpy(out->text, buf + 8, tlen);
    out->text[tlen] = '\0';
    return AUDIO_ERR_NONE;
}

/* ------------------------------------------------------------------ */
/* OS transport abstraction (arm64e raw Linux / Darwin / POSIX host)  */
/* ------------------------------------------------------------------ */

/* Portable internal negative error codes returned by ab_os_* helpers */
#define AB_EAGAIN       11
#define AB_EINTR        4
#define AB_EPROTOTYPE   91
#define AB_EINPROGRESS  115
#define AB_EOTHER       1

#define AB_POLLIN       0x0001
#define AB_POLLOUT      0x0004
#define AB_POLLERR      0x0008
#define AB_POLLHUP      0x0010

typedef struct {
    void  *iov_base;
    size_t iov_len;
} ab_iovec_t;

#if defined(__APPLE__) && defined(__aarch64__) && defined(AUDIO_BRIDGE_GUEST_DARWIN)

/* Standalone Mach-O guest fixtures call Darwin BSD exports routed through
 * libsystem_kernel.dylib (staying inside the loader's seccomp allow range).
 * Every symbol declared here is exported by tests/libsys/libSystem.tbd and
 * implemented by libsystem_kernel/src/{bsd.c,bsd_io.c,time.c,errno.c}.
 *
 * Note: lsk_sendto / lsk_recvfrom forward `flags` directly to Linux
 * SYS_sendto / SYS_recvfrom, so Linux MSG_* bits are passed directly:
 *   MSG_TRUNC = 0x20, MSG_DONTWAIT = 0x40, MSG_NOSIGNAL = 0x4000.
 */
extern int socket(int, int, int);
extern int connect(int, const void *, unsigned int);
extern int getsockopt(int, int, int, void *, unsigned int *);
extern long sendto(int, const void *, size_t, int, const void *, unsigned int);
extern long recvfrom(int, void *, size_t, int, void *, unsigned int *);
extern int poll(void *, unsigned int, int);
extern int close(int);
extern int fcntl(int, int, ...);
extern uint64_t mach_absolute_time(void);
extern int mach_timebase_info(void *);
extern int *__error(void);

#define AB_DARWIN_MAX_PKT        8192u
#define AB_MAX_CHUNK_PCM_BYTES   (AB_DARWIN_MAX_PKT - AUDIO_WIRE_HDR_SIZE - AUDIO_WIRE_PCM_HDR_SIZE)

typedef struct {
    uint8_t sun_len;
    uint8_t sun_family;
    char    sun_path[104];
} ab_sockaddr_un_t;

typedef struct {
    int   fd;
    short events;
    short revents;
} ab_pollfd_t;

typedef struct {
    uint32_t numer;
    uint32_t denom;
} ab_timebase_t;

static int ab_map_darwin_errno(int e) {
    if (e == 4)  return -AB_EINTR;
    if (e == 35) return -AB_EAGAIN;
    if (e == 36) return -AB_EINPROGRESS;
    if (e == 41) return -AB_EPROTOTYPE;
    return -AB_EOTHER;
}

static int64_t ab_now_ms(void) {
    static uint32_t s_numer = 0;
    static uint32_t s_denom = 0;
    uint64_t ticks;
    if (s_denom == 0u) {
        ab_timebase_t tb = { 1u, 1u };
        if (mach_timebase_info(&tb) == 0 && tb.denom != 0u) {
            s_numer = tb.numer;
            s_denom = tb.denom;
        } else {
            s_numer = 1u;
            s_denom = 1u;
        }
    }
    ticks = mach_absolute_time();
    {
        uint64_t q = ticks / 1000000ULL;
        uint64_t r = ticks % 1000000ULL;
        uint64_t d = (uint64_t)s_denom;
        uint64_t n = (uint64_t)s_numer;
        uint64_t ms_hi = (q / d) * n;
        uint64_t ms_mid = ((q % d) * n) / d;
        uint64_t ms_lo = (r * n) / (d * 1000000ULL);
        return (int64_t)(ms_hi + ms_mid + ms_lo);
    }
}

static int ab_os_socket_unix(int is_stream) {
    int fd = socket(1 /* AF_UNIX */, is_stream ? 1 : 5, 0);
    if (fd < 0) return ab_map_darwin_errno(*__error());
    /* Darwin O_NONBLOCK (0x4) is translated to Linux O_NONBLOCK (04000) by lsk_fcntl. */
    int flags = fcntl(fd, 3 /* F_GETFL */, 0);
    if (flags >= 0) (void)fcntl(fd, 4 /* F_SETFL */, flags | 0x4);
    (void)fcntl(fd, 2 /* F_SETFD */, 1);
    return fd;
}

static int ab_os_connect_unix(int fd, const char *path) {
    ab_sockaddr_un_t sa;
    size_t len = ab_strlen(path);
    unsigned int alen;
    if (len == 0) return -AB_EOTHER;
    ab_memset(&sa, 0, sizeof(sa));
    sa.sun_family = 1;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        if (nlen == 0 || nlen >= sizeof(sa.sun_path)) return -AB_EOTHER;
        sa.sun_path[0] = '\0';
        ab_memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = (unsigned int)(2u + 1u + nlen);
    } else {
        if (len >= sizeof(sa.sun_path)) return -AB_EOTHER;
        ab_memcpy(sa.sun_path, path, len + 1u);
        alen = (unsigned int)(2u + len + 1u);
    }
    sa.sun_len = (uint8_t)alen;
    if (connect(fd, &sa, alen) == 0) return 0;
    return ab_map_darwin_errno(*__error());
}

static int ab_os_get_so_error(int fd) {
    int err = 0;
    unsigned int elen = (unsigned int)sizeof(err);
    if (getsockopt(fd, 0xffff, 0x1007 /* SO_ERROR */, &err, &elen) != 0) {
        return -AB_EOTHER;
    }
    if (err == 0) return 0;
    return ab_map_darwin_errno(err);
}

static int ab_os_poll(int fd, int events, int timeout_ms, int *revents_out) {
    ab_pollfd_t pfd;
    pfd.fd = fd;
    pfd.events = (short)events;
    pfd.revents = 0;
    int r = poll(&pfd, 1u, timeout_ms);
    if (revents_out) *revents_out = (int)pfd.revents;
    if (r < 0) return ab_map_darwin_errno(*__error());
    return r;
}

static long ab_os_sendmsg(int fd, ab_iovec_t *iov, size_t iovlen) {
    uint8_t pkt[AB_DARWIN_MAX_PKT];
    size_t total = 0;
    size_t i;
    long n;
    for (i = 0; i < iovlen; i++) {
        if (iov[i].iov_len > sizeof(pkt) - total) return -AB_EOTHER;
        if (iov[i].iov_len > 0u) {
            ab_memcpy(pkt + total, iov[i].iov_base, iov[i].iov_len);
            total += iov[i].iov_len;
        }
    }
    n = sendto(fd, pkt, total, 0x80080 /* Darwin MSG_NOSIGNAL | MSG_DONTWAIT */,
               NULL, 0u);
    if (n < 0) return ab_map_darwin_errno(*__error());
    return n;
}

static long ab_os_recvmsg(int fd, void *buf, size_t cap, int *trunc_out) {
    long n = recvfrom(fd, buf, cap, 0x90 /* Darwin MSG_DONTWAIT | MSG_TRUNC */,
                      NULL, NULL);
    if (trunc_out) *trunc_out = (n > (long)cap) ? 1 : 0;
    if (n < 0) return ab_map_darwin_errno(*__error());
    return n;
}

static void ab_os_close(int fd) {
    if (fd >= 0) {
        (void)close(fd);
    }
}

#elif defined(__APPLE__) && defined(__aarch64__)

/* Default arm64e libsystem_kernel.dylib: raw Linux arm64 syscalls via linux.h */
#include "linux.h"

#define AB_AF_UNIX          1
#define AB_SOCK_STREAM      1
#define AB_SOCK_SEQPACKET   5
#define AB_SOCK_NONBLOCK    0x800
#define AB_SOCK_CLOEXEC     0x80000
#define AB_SOL_SOCKET       1
#define AB_SO_ERROR         4
#define AB_SO_SNDBUF        7
#define AB_SO_RCVBUF        8
#define AB_MSG_TRUNC        0x20
#define AB_MSG_DONTWAIT     0x40
#define AB_MSG_NOSIGNAL     0x4000
#define AB_SHUT_RDWR        2
#define AB_CLOCK_MONOTONIC  1

typedef struct {
    uint16_t sun_family;
    char     sun_path[108];
} ab_sockaddr_un_t;

typedef struct {
    void       *msg_name;
    uint32_t    msg_namelen;
    ab_iovec_t *msg_iov;
    size_t      msg_iovlen;
    void       *msg_control;
    size_t      msg_controllen;
    int32_t     msg_flags;
} ab_msghdr_t;

typedef struct {
    int32_t fd;
    int16_t events;
    int16_t revents;
} ab_pollfd_t;

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} ab_timespec_t;

static int ab_map_linux_err(long r) {
    long e = -r;
    if (e == 4)   return -AB_EINTR;
    if (e == 11)  return -AB_EAGAIN;
    if (e == 91)  return -AB_EPROTOTYPE;
    if (e == 115) return -AB_EINPROGRESS;
    return -AB_EOTHER;
}

static int64_t ab_now_ms(void) {
    ab_timespec_t ts;
    if (sys2(SYS_clock_gettime, AB_CLOCK_MONOTONIC, &ts) != 0) return 0;
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int ab_os_socket_unix(int is_stream) {
    int type = (is_stream ? AB_SOCK_STREAM : AB_SOCK_SEQPACKET) |
               AB_SOCK_NONBLOCK | AB_SOCK_CLOEXEC;
    long fd = sys3(SYS_socket, AB_AF_UNIX, type, 0);
    if (fd < 0) return ab_map_linux_err(fd);
    int buf_sz = 262144;
    (void)sys5(SYS_setsockopt, fd, AB_SOL_SOCKET, AB_SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)sys5(SYS_setsockopt, fd, AB_SOL_SOCKET, AB_SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    return (int)fd;
}

static int ab_os_connect_unix(int fd, const char *path) {
    ab_sockaddr_un_t sa;
    size_t len = ab_strlen(path);
    size_t alen;
    long r;
    if (len == 0) return -AB_EOTHER;
    ab_memset(&sa, 0, sizeof(sa));
    sa.sun_family = AB_AF_UNIX;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        if (nlen == 0 || nlen >= sizeof(sa.sun_path)) return -AB_EOTHER;
        sa.sun_path[0] = '\0';
        ab_memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = offsetof(ab_sockaddr_un_t, sun_path) + 1u + nlen;
    } else {
        if (len >= sizeof(sa.sun_path)) return -AB_EOTHER;
        ab_memcpy(sa.sun_path, path, len + 1u);
        alen = offsetof(ab_sockaddr_un_t, sun_path) + len + 1u;
    }
    r = sys3(SYS_connect, fd, &sa, alen);
    if (r == 0) return 0;
    return ab_map_linux_err(r);
}

static int ab_os_get_so_error(int fd) {
    int err = 0;
    uint32_t elen = (uint32_t)sizeof(err);
    long r = sys5(SYS_getsockopt, fd, AB_SOL_SOCKET, AB_SO_ERROR, &err, &elen);
    if (r < 0) return -AB_EOTHER;
    if (err == 0) return 0;
    return ab_map_linux_err(-(long)err);
}

static int ab_os_poll(int fd, int events, int timeout_ms, int *revents_out) {
    ab_pollfd_t pfd;
    ab_timespec_t ts;
    ab_timespec_t *tsp = NULL;
    long r;
    pfd.fd = fd;
    pfd.events = (int16_t)events;
    pfd.revents = 0;
    if (timeout_ms >= 0) {
        ts.tv_sec = (int64_t)(timeout_ms / 1000);
        ts.tv_nsec = (int64_t)(timeout_ms % 1000) * 1000000LL;
        tsp = &ts;
    }
    r = sys5(SYS_ppoll, &pfd, 1, tsp, 0, 8);
    if (revents_out) *revents_out = (int)pfd.revents;
    if (r < 0) return ab_map_linux_err(r);
    return (int)r;
}

static long ab_os_sendmsg(int fd, ab_iovec_t *iov, size_t iovlen) {
    ab_msghdr_t mh;
    long n;
    ab_memset(&mh, 0, sizeof(mh));
    mh.msg_iov = iov;
    mh.msg_iovlen = iovlen;
    n = sys3(SYS_sendmsg, fd, &mh, AB_MSG_NOSIGNAL | AB_MSG_DONTWAIT);
    if (n < 0) return ab_map_linux_err(n);
    return n;
}

static long ab_os_recvmsg(int fd, void *buf, size_t cap, int *trunc_out) {
    ab_iovec_t iov = { buf, cap };
    ab_msghdr_t mh;
    long n;
    ab_memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    n = sys3(SYS_recvmsg, fd, &mh, AB_MSG_DONTWAIT | AB_MSG_TRUNC);
    if (trunc_out) *trunc_out = (mh.msg_flags & AB_MSG_TRUNC) ? 1 : 0;
    if (n < 0) return ab_map_linux_err(n);
    return n;
}

static void ab_os_close(int fd) {
    if (fd >= 0) {
        (void)sys2(SYS_shutdown, fd, AB_SHUT_RDWR);
        (void)sys1(SYS_close, fd);
    }
}

#else

/* Linux host / Android NDK POSIX transport */
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>

/* Guard in case a host caller passes -Ilibsystem_kernel/src (whose Darwin
 * errno.h shadows libc's errno.h) instead of -iquote libsystem_kernel/src. */
#if defined(__linux__) && !defined(__ANDROID__) && !defined(EINTR)
#include <asm/errno.h>
extern int *__errno_location(void);
#define errno (*__errno_location())
#endif

static int ab_map_posix_errno(int e) {
    if (e == EINTR) return -AB_EINTR;
    if (e == EAGAIN
#ifdef EWOULDBLOCK
        || e == EWOULDBLOCK
#endif
        ) return -AB_EAGAIN;
    if (e == EPROTOTYPE) return -AB_EPROTOTYPE;
    if (e == EINPROGRESS) return -AB_EINPROGRESS;
    return -AB_EOTHER;
}

static int64_t ab_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static int ab_os_socket_unix(int is_stream) {
    int type = (is_stream ? SOCK_STREAM : SOCK_SEQPACKET) |
               SOCK_NONBLOCK | SOCK_CLOEXEC;
    int fd = socket(AF_UNIX, type, 0);
    if (fd < 0) return ab_map_posix_errno(errno);
    int buf_sz = 262144;
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    return fd;
}

static int ab_os_connect_unix(int fd, const char *path) {
    struct sockaddr_un sa;
    size_t len = ab_strlen(path);
    socklen_t alen;
    if (len == 0) return -AB_EOTHER;
    ab_memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        if (nlen == 0 || nlen >= sizeof(sa.sun_path)) return -AB_EOTHER;
        sa.sun_path[0] = '\0';
        ab_memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + nlen);
    } else {
        if (len >= sizeof(sa.sun_path)) return -AB_EOTHER;
        ab_memcpy(sa.sun_path, path, len + 1u);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1u);
    }
    if (connect(fd, (const struct sockaddr *)&sa, alen) == 0) return 0;
    return ab_map_posix_errno(errno);
}

static int ab_os_get_so_error(int fd) {
    int err = 0;
    socklen_t elen = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0) {
        return -AB_EOTHER;
    }
    if (err == 0) return 0;
    return ab_map_posix_errno(err);
}

static int ab_os_poll(int fd, int events, int timeout_ms, int *revents_out) {
    struct pollfd pfd;
    int r;
    pfd.fd = fd;
    pfd.events = (short)events;
    pfd.revents = 0;
    r = poll(&pfd, 1, timeout_ms);
    if (revents_out) *revents_out = (int)pfd.revents;
    if (r < 0) return ab_map_posix_errno(errno);
    return r;
}

static long ab_os_sendmsg(int fd, ab_iovec_t *iov, size_t iovlen) {
    struct iovec sys_iov[3];
    struct msghdr mh;
    ssize_t n;
    size_t i;
    if (iovlen > 3u) return -AB_EOTHER;
    for (i = 0; i < iovlen; i++) {
        sys_iov[i].iov_base = iov[i].iov_base;
        sys_iov[i].iov_len = iov[i].iov_len;
    }
    ab_memset(&mh, 0, sizeof(mh));
    mh.msg_iov = sys_iov;
    mh.msg_iovlen = iovlen;
    n = sendmsg(fd, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0) return ab_map_posix_errno(errno);
    return (long)n;
}

static long ab_os_recvmsg(int fd, void *buf, size_t cap, int *trunc_out) {
    struct iovec sys_iov = { buf, cap };
    struct msghdr mh;
    ssize_t n;
    ab_memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &sys_iov;
    mh.msg_iovlen = 1;
    n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_TRUNC);
    if (trunc_out) *trunc_out = (mh.msg_flags & MSG_TRUNC) ? 1 : 0;
    if (n < 0) return ab_map_posix_errno(errno);
    return (long)n;
}

static void ab_os_close(int fd) {
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
        (void)close(fd);
    }
}

#endif

/* ------------------------------------------------------------------ */
/* Internal framing, state & event helpers                            */
/* ------------------------------------------------------------------ */

#define AB_RX_BUF_SIZE (AUDIO_WIRE_HDR_SIZE + AUDIO_WIRE_ERROR_MIN_SIZE + AUDIO_WIRE_ERROR_MAX_TEXT)

static void ab_mark_disconnected(audio_bridge_t *ctx) {
    if (ctx->fd >= 0) {
        ab_os_close(ctx->fd);
        ctx->fd = -1;
    }
    ctx->connected = 0;
    ctx->opened = 0;
    ctx->stream_state = AUDIO_STATE_DISCONNECTED;
}

static uint32_t ab_next_seq(audio_bridge_t *ctx) {
    uint32_t s = ctx->next_seq++;
    if (ctx->next_seq == 0u) ctx->next_seq = 1u;
    if (s == 0u) {
        s = 1u;
        ctx->next_seq = 2u;
    }
    return s;
}

static void ab_push_event(audio_bridge_t *ctx, const audio_event_info_t *ev) {
    uint32_t idx;
    if (ctx->ev_len >= AUDIO_BRIDGE_EVENT_QUEUE_LEN) {
        ctx->ev_head = (ctx->ev_head + 1u) % AUDIO_BRIDGE_EVENT_QUEUE_LEN;
        ctx->ev_len--;
        ctx->events_dropped++;
    }
    idx = (ctx->ev_head + ctx->ev_len) % AUDIO_BRIDGE_EVENT_QUEUE_LEN;
    ctx->events[idx] = *ev;
    ctx->ev_len++;

    /* Mirror latest telemetry on context */
    ctx->xrun_count = ev->xrun_count;
    ctx->device_id = ev->device_id;
    ctx->focus_state = ev->focus_state;
    ctx->frames_read_hw = ev->frames_read;
    if (ev->event_kind == AUDIO_EV_DISCONNECTED) {
        ctx->stream_state = AUDIO_STATE_DISCONNECTED;
    } else if (ev->event_kind == AUDIO_EV_ROUTE_CHANGED &&
               ctx->stream_state == AUDIO_STATE_DISCONNECTED) {
        ctx->stream_state = (ev->focus_state == AUDIO_FOCUS_GAIN)
                                ? AUDIO_STATE_STARTED
                                : AUDIO_STATE_INTERRUPTED;
    } else if (ev->event_kind == AUDIO_EV_FOCUS_LOST) {
        ctx->stream_state = AUDIO_STATE_INTERRUPTED;
    } else if (ev->event_kind == AUDIO_EV_FOCUS_GAINED &&
               ctx->stream_state == AUDIO_STATE_INTERRUPTED) {
        ctx->stream_state = AUDIO_STATE_STARTED;
    }
}

static void ab_apply_ack(audio_bridge_t *ctx, const audio_ack_info_t *ack) {
    ctx->stream_state = ack->stream_state;
    ctx->xrun_count = ack->xrun_count;
    ctx->focus_state = ack->focus_state;
    ctx->device_id = ack->device_id;
    ctx->frames_written_hw = ack->frames_written;
    ctx->frames_read_hw = ack->frames_read;
}

static void ab_record_error(audio_bridge_t *ctx, const audio_error_info_t *err) {
    ctx->last_wire_error = err->error_code;
    ctx->last_wire_detail = err->detail;
    ab_memcpy(ctx->last_error_text, err->text, sizeof(ctx->last_error_text));
}

static int ab_remaining_ms(int64_t deadline_ms) {
    int64_t now = ab_now_ms();
    int64_t rem = deadline_ms - now;
    if (rem <= 0) return 0;
    if (rem > 600000LL) return 600000;
    return (int)rem;
}

static int ab_poll_retry(int fd, int events, int timeout_ms, int *revents_out) {
    int64_t deadline = (timeout_ms > 0) ? (ab_now_ms() + (int64_t)timeout_ms) : 0;
    for (;;) {
        int wait_ms = (timeout_ms <= 0) ? timeout_ms : ab_remaining_ms(deadline);
        int r = ab_os_poll(fd, events, wait_ms, revents_out);
        if (r == -AB_EINTR) {
            if (timeout_ms == 0) return 0;
            if (timeout_ms > 0 && ab_remaining_ms(deadline) == 0) return 0;
            continue;
        }
        return r;
    }
}

/* Send one complete framed message described by up to 3 iovecs.
 * On SOCK_SEQPACKET: atomic single packet (EAGAIN leaves 0 bytes written).
 * On SOCK_STREAM: if 0 bytes written and EAGAIN with timeout_ms==0, returns
 * AUDIO_BRIDGE_EAGAIN with framing intact; if partial bytes were already
 * written and stream stalls/fails, disconnects cleanly to prevent desync. */
static int ab_send_iov(audio_bridge_t *ctx, const ab_iovec_t *in_iov,
                       size_t iov_cnt, int timeout_ms) {
    size_t total = 0;
    size_t sent = 0;
    size_t i;
    int64_t deadline;

    if (!ctx->connected || ctx->fd < 0) return AUDIO_BRIDGE_EDISCONN;
    for (i = 0; i < iov_cnt; i++) total += in_iov[i].iov_len;
    deadline = (timeout_ms > 0) ? (ab_now_ms() + (int64_t)timeout_ms) : 0;

    while (sent < total) {
        ab_iovec_t cur[3];
        size_t cur_cnt = 0;
        size_t skip = sent;
        long n;

        for (i = 0; i < iov_cnt; i++) {
            if (skip >= in_iov[i].iov_len) {
                skip -= in_iov[i].iov_len;
                continue;
            }
            cur[cur_cnt].iov_base = (uint8_t *)in_iov[i].iov_base + skip;
            cur[cur_cnt].iov_len = in_iov[i].iov_len - skip;
            cur_cnt++;
            skip = 0;
        }

        n = ab_os_sendmsg(ctx->fd, cur, cur_cnt);
        if (n > 0) {
            sent += (size_t)n;
            if (ctx->transport == AUDIO_TRANSPORT_SEQPACKET && sent != total) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EDISCONN;
            }
            continue;
        }
        if (n == -AB_EINTR) {
            continue;
        }
        if (n == -AB_EAGAIN) {
            int wait_ms;
            int revents = 0;
            int pr;
            if (timeout_ms == 0) {
                if (sent == 0) return AUDIO_BRIDGE_EAGAIN;
                /* Partial SOCK_STREAM write under non-blocking call: cannot leave
                 * a half-frame on the wire without breaking framing. */
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EDISCONN;
            }
            wait_ms = ab_remaining_ms(deadline);
            if (wait_ms == 0) {
                if (sent == 0) return AUDIO_BRIDGE_ETIMEDOUT;
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_ETIMEDOUT;
            }
            pr = ab_poll_retry(ctx->fd, AB_POLLOUT, wait_ms, &revents);
            if (pr < 0 || (revents & (AB_POLLERR | AB_POLLHUP))) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EDISCONN;
            }
            if (pr == 0) {
                if (sent == 0) return AUDIO_BRIDGE_ETIMEDOUT;
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_ETIMEDOUT;
            }
            continue;
        }
        ab_mark_disconnected(ctx);
        return AUDIO_BRIDGE_EDISCONN;
    }
    return AUDIO_BRIDGE_OK;
}

static int ab_send_simple(audio_bridge_t *ctx, uint16_t type, uint32_t flags,
                          uint32_t seq, const uint8_t *payload,
                          uint32_t payload_bytes, int timeout_ms) {
    uint8_t hdr[AUDIO_WIRE_HDR_SIZE];
    ab_iovec_t iov[2];
    size_t cnt = 1u;
    audio_wire_encode_hdr(hdr, type, flags, seq, payload_bytes);
    iov[0].iov_base = hdr;
    iov[0].iov_len = AUDIO_WIRE_HDR_SIZE;
    if (payload && payload_bytes > 0u) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = payload_bytes;
        cnt = 2u;
    }
    return ab_send_iov(ctx, iov, cnt, timeout_ms);
}

/* Read exact `want` bytes from a SOCK_STREAM fd before `deadline_ms`.
 * Returns:
 *   AUDIO_BRIDGE_OK       : all `want` bytes read
 *   AUDIO_BRIDGE_EAGAIN   : 0 bytes available when timeout_ms == 0
 *   AUDIO_BRIDGE_ETIMEDOUT: deadline expired (disconnects if mid-read)
 *   AUDIO_BRIDGE_EDISCONN : clean EOF at byte 0 (or socket error)
 *   AUDIO_BRIDGE_EPROTO   : EOF mid-read (truncated stream message) */
static int ab_stream_recv_exact(audio_bridge_t *ctx, uint8_t *buf, size_t want,
                                int allow_empty_nonblock, int timeout_ms,
                                int64_t deadline_ms) {
    size_t got = 0;
    while (got < want) {
        int trunc = 0;
        long n = ab_os_recvmsg(ctx->fd, buf + got, want - got, &trunc);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n == 0) {
            ab_mark_disconnected(ctx);
            return (got == 0 && allow_empty_nonblock) ? AUDIO_BRIDGE_EDISCONN : AUDIO_BRIDGE_EPROTO;
        }
        if (n == -AB_EINTR) {
            continue;
        }
        if (n == -AB_EAGAIN) {
            int wait_ms;
            int revents = 0;
            int pr;
            if (timeout_ms == 0 && got == 0 && allow_empty_nonblock) {
                return AUDIO_BRIDGE_EAGAIN;
            }
            wait_ms = (timeout_ms == 0) ? 0 : ab_remaining_ms(deadline_ms);
            if (wait_ms == 0) {
                if (got == 0 && allow_empty_nonblock) return AUDIO_BRIDGE_ETIMEDOUT;
                ab_mark_disconnected(ctx);
                return (got > 0) ? AUDIO_BRIDGE_EPROTO : AUDIO_BRIDGE_ETIMEDOUT;
            }
            pr = ab_poll_retry(ctx->fd, AB_POLLIN, wait_ms, &revents);
            if (pr < 0) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EDISCONN;
            }
            if (pr == 0) {
                if (got == 0 && allow_empty_nonblock) return AUDIO_BRIDGE_ETIMEDOUT;
                ab_mark_disconnected(ctx);
                return (got > 0) ? AUDIO_BRIDGE_EPROTO : AUDIO_BRIDGE_ETIMEDOUT;
            }
            continue;
        }
        ab_mark_disconnected(ctx);
        return AUDIO_BRIDGE_EDISCONN;
    }
    return AUDIO_BRIDGE_OK;
}

static int ab_expected_server_payload_valid(uint16_t type, uint32_t payload_bytes) {
    switch (type) {
        case AUDIO_MSG_READY:
            return payload_bytes == AUDIO_WIRE_READY_SIZE;
        case AUDIO_MSG_ACK:
            return payload_bytes == AUDIO_WIRE_ACK_SIZE;
        case AUDIO_MSG_EVENT:
            return payload_bytes == AUDIO_WIRE_EVENT_SIZE;
        case AUDIO_MSG_ERROR:
            return payload_bytes >= AUDIO_WIRE_ERROR_MIN_SIZE &&
                   payload_bytes <= AUDIO_WIRE_ERROR_MIN_SIZE + AUDIO_WIRE_ERROR_MAX_TEXT;
        default:
            return 0;
    }
}

/* Receive one complete helper -> client message into `hdr_out` + `payload_out`.
 * `payload_out` must hold at least AB_RX_BUF_SIZE - AUDIO_WIRE_HDR_SIZE bytes. */
static int ab_recv_server_msg(audio_bridge_t *ctx, audio_wire_hdr_t *hdr_out,
                              uint8_t *payload_out, int timeout_ms,
                              int64_t deadline_ms) {
    uint8_t raw[AB_RX_BUF_SIZE];
    uint32_t err;

    if (!ctx->connected || ctx->fd < 0) return AUDIO_BRIDGE_EDISCONN;

    if (ctx->transport == AUDIO_TRANSPORT_SEQPACKET) {
        for (;;) {
            int trunc = 0;
            long n = ab_os_recvmsg(ctx->fd, raw, sizeof(raw), &trunc);
            if (n == 0) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EDISCONN;
            }
            if (n > 0) {
                if (trunc || (size_t)n > sizeof(raw) || (size_t)n < AUDIO_WIRE_HDR_SIZE) {
                    ab_mark_disconnected(ctx);
                    return AUDIO_BRIDGE_EPROTO;
                }
                err = audio_wire_decode_hdr(raw, (size_t)n, hdr_out);
                if (err != AUDIO_ERR_NONE ||
                    !ab_expected_server_payload_valid(hdr_out->type, hdr_out->payload_bytes) ||
                    (size_t)n != AUDIO_WIRE_HDR_SIZE + hdr_out->payload_bytes) {
                    ab_mark_disconnected(ctx);
                    return AUDIO_BRIDGE_EPROTO;
                }
                if (hdr_out->payload_bytes > 0u) {
                    ab_memcpy(payload_out, raw + AUDIO_WIRE_HDR_SIZE, hdr_out->payload_bytes);
                }
                return AUDIO_BRIDGE_OK;
            }
            if (n == -AB_EINTR) continue;
            if (n == -AB_EAGAIN) {
                int wait_ms;
                int revents = 0;
                int pr;
                if (timeout_ms == 0) return AUDIO_BRIDGE_EAGAIN;
                wait_ms = ab_remaining_ms(deadline_ms);
                if (wait_ms == 0) return AUDIO_BRIDGE_ETIMEDOUT;
                pr = ab_poll_retry(ctx->fd, AB_POLLIN, wait_ms, &revents);
                if (pr < 0) {
                    ab_mark_disconnected(ctx);
                    return AUDIO_BRIDGE_EDISCONN;
                }
                if (pr == 0) return AUDIO_BRIDGE_ETIMEDOUT;
                continue;
            }
            ab_mark_disconnected(ctx);
            return AUDIO_BRIDGE_EDISCONN;
        }
    } else {
        int rc = ab_stream_recv_exact(ctx, raw, AUDIO_WIRE_HDR_SIZE, 1,
                                      timeout_ms, deadline_ms);
        if (rc != AUDIO_BRIDGE_OK) return rc;
        err = audio_wire_decode_hdr(raw, AUDIO_WIRE_HDR_SIZE, hdr_out);
        if (err != AUDIO_ERR_NONE ||
            !ab_expected_server_payload_valid(hdr_out->type, hdr_out->payload_bytes)) {
            ab_mark_disconnected(ctx);
            return AUDIO_BRIDGE_EPROTO;
        }
        if (hdr_out->payload_bytes > 0u) {
            /* Once header is consumed, payload MUST complete or frame is truncated. */
            int body_timeout = (timeout_ms == 0) ? ctx->io_timeout_ms : timeout_ms;
            int64_t body_deadline = (timeout_ms == 0)
                                        ? (ab_now_ms() + (int64_t)body_timeout)
                                        : deadline_ms;
            rc = ab_stream_recv_exact(ctx, payload_out, hdr_out->payload_bytes, 0,
                                      body_timeout, body_deadline);
            if (rc != AUDIO_BRIDGE_OK) return rc;
        }
        return AUDIO_BRIDGE_OK;
    }
}

/* Wait for a specific server reply (`want_type` with `want_seq`), queuing any
 * interleaved AUDIO_MSG_EVENT messages without losing them. */
static int ab_wait_reply(audio_bridge_t *ctx, uint16_t want_type,
                         uint32_t want_seq, uint8_t *payload_out,
                         uint32_t *payload_len_out, int timeout_ms) {
    int eff_timeout = (timeout_ms < 0) ? ctx->io_timeout_ms : timeout_ms;
    int64_t deadline = ab_now_ms() + (int64_t)eff_timeout;

    for (;;) {
        audio_wire_hdr_t hdr;
        int rc = ab_recv_server_msg(ctx, &hdr, payload_out,
                                    eff_timeout > 0 ? eff_timeout : 1, deadline);
        if (rc != AUDIO_BRIDGE_OK) return rc;

        if (hdr.type == AUDIO_MSG_EVENT) {
            audio_event_info_t ev;
            if (audio_wire_decode_event(payload_out, hdr.payload_bytes, &ev) != AUDIO_ERR_NONE) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EPROTO;
            }
            ab_push_event(ctx, &ev);
            continue;
        }
        if (hdr.type == AUDIO_MSG_ERROR) {
            audio_error_info_t err;
            if (audio_wire_decode_error(payload_out, hdr.payload_bytes, &err) != AUDIO_ERR_NONE) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EPROTO;
            }
            ab_record_error(ctx, &err);
            if (err.error_code == AUDIO_ERR_FOCUS_LOST) {
                ctx->stream_state = AUDIO_STATE_INTERRUPTED;
                ctx->focus_state = AUDIO_FOCUS_LOSS_TRANSIENT;
                return AUDIO_BRIDGE_EFOCUS;
            }
            if (err.error_code == AUDIO_ERR_DISCONNECTED) {
                ctx->stream_state = AUDIO_STATE_DISCONNECTED;
                return AUDIO_BRIDGE_EDISCONN;
            }
            return AUDIO_BRIDGE_EHELPER;
        }
        if (hdr.type != want_type || hdr.seq != want_seq) {
            ab_mark_disconnected(ctx);
            return AUDIO_BRIDGE_EPROTO;
        }
        if (payload_len_out) *payload_len_out = hdr.payload_bytes;
        return AUDIO_BRIDGE_OK;
    }
}

/* ------------------------------------------------------------------ */
/* Public client API                                                  */
/* ------------------------------------------------------------------ */

void audio_bridge_init(audio_bridge_t *ctx) {
    if (!ctx) return;
    ab_memset(ctx, 0, sizeof(*ctx));
    ctx->fd = -1;
    ctx->transport = AUDIO_TRANSPORT_SEQPACKET;
    ctx->io_timeout_ms = AUDIO_BRIDGE_DEFAULT_IO_TIMEOUT_MS;
    ctx->next_seq = 1u;
    ctx->stream_state = AUDIO_STATE_CLOSED;
    ctx->focus_state = AUDIO_FOCUS_GAIN;
}

static int ab_try_connect_once(const char *path, int is_stream,
                               int connect_timeout_ms, int *fd_out) {
    int fd = ab_os_socket_unix(is_stream);
    int rc;
    if (fd < 0) return fd;

    rc = ab_os_connect_unix(fd, path);
    if (rc == 0) {
        *fd_out = fd;
        return AUDIO_BRIDGE_OK;
    }
    if (rc == -AB_EPROTOTYPE) {
        ab_os_close(fd);
        return -AB_EPROTOTYPE;
    }
    if (rc == -AB_EINPROGRESS) {
        int revents = 0;
        int pr = ab_poll_retry(fd, AB_POLLOUT, connect_timeout_ms, &revents);
        if (pr == 0) {
            ab_os_close(fd);
            return AUDIO_BRIDGE_ETIMEDOUT;
        }
        if (pr < 0) {
            ab_os_close(fd);
            return AUDIO_BRIDGE_ENOHELPER;
        }
        rc = ab_os_get_so_error(fd);
        if (rc == 0) {
            *fd_out = fd;
            return AUDIO_BRIDGE_OK;
        }
        ab_os_close(fd);
        if (rc == -AB_EPROTOTYPE) return -AB_EPROTOTYPE;
        return AUDIO_BRIDGE_ENOHELPER;
    }
    ab_os_close(fd);
    return AUDIO_BRIDGE_ENOHELPER;
}

int audio_bridge_connect(audio_bridge_t *ctx, const char *socket_path,
                         int transport, int connect_timeout_ms) {
    const char *path = socket_path ? socket_path : AUDIO_BRIDGE_DEFAULT_SOCKET;
    int tmo = (connect_timeout_ms < 0) ? AUDIO_BRIDGE_DEFAULT_CONNECT_TIMEOUT_MS
                                       : connect_timeout_ms;
    int fd = -1;
    int rc;
    int chosen = AUDIO_TRANSPORT_SEQPACKET;

    if (!ctx || path[0] == '\0') return AUDIO_BRIDGE_EINVAL;
    if (transport != AUDIO_TRANSPORT_AUTO &&
        transport != AUDIO_TRANSPORT_SEQPACKET &&
        transport != AUDIO_TRANSPORT_STREAM) {
        return AUDIO_BRIDGE_EINVAL;
    }

    int saved_timeout_ms = ctx->io_timeout_ms;
    if (ctx->fd >= 0) audio_bridge_close(ctx);
    audio_bridge_init(ctx);
    if (saved_timeout_ms > 0) ctx->io_timeout_ms = saved_timeout_ms;

    if (transport == AUDIO_TRANSPORT_STREAM) {
        chosen = AUDIO_TRANSPORT_STREAM;
        rc = ab_try_connect_once(path, 1, tmo, &fd);
    } else {
        chosen = AUDIO_TRANSPORT_SEQPACKET;
        rc = ab_try_connect_once(path, 0, tmo, &fd);
        /* Linux returns EPROTOTYPE on filesystem Unix sockets and ECONNREFUSED
         * on abstract Unix sockets when SOCK_SEQPACKET connects to SOCK_STREAM. */
        if (transport == AUDIO_TRANSPORT_AUTO &&
            (rc == -AB_EPROTOTYPE || rc == AUDIO_BRIDGE_ENOHELPER)) {
            chosen = AUDIO_TRANSPORT_STREAM;
            rc = ab_try_connect_once(path, 1, tmo, &fd);
        }
    }

    if (rc != AUDIO_BRIDGE_OK) {
        return (rc == AUDIO_BRIDGE_ETIMEDOUT) ? AUDIO_BRIDGE_ETIMEDOUT
                                              : AUDIO_BRIDGE_ENOHELPER;
    }
    ctx->fd = fd;
    ctx->transport = chosen;
    ctx->connected = 1;
    ctx->stream_state = AUDIO_STATE_CLOSED;
    return AUDIO_BRIDGE_OK;
}

int audio_bridge_attach_fd(audio_bridge_t *ctx, int fd, int transport) {
    if (!ctx || fd < 0) return AUDIO_BRIDGE_EINVAL;
    if (transport != AUDIO_TRANSPORT_SEQPACKET &&
        transport != AUDIO_TRANSPORT_STREAM) {
        return AUDIO_BRIDGE_EINVAL;
    }
    int saved_timeout_ms = ctx->io_timeout_ms;
    if (ctx->fd >= 0) audio_bridge_close(ctx);
    audio_bridge_init(ctx);
    if (saved_timeout_ms > 0) ctx->io_timeout_ms = saved_timeout_ms;
    ctx->fd = fd;
    ctx->transport = transport;
    ctx->connected = 1;
    ctx->stream_state = AUDIO_STATE_CLOSED;
    return AUDIO_BRIDGE_OK;
}

void audio_bridge_set_io_timeout(audio_bridge_t *ctx, int io_timeout_ms) {
    if (!ctx) return;
    ctx->io_timeout_ms = (io_timeout_ms <= 0) ? AUDIO_BRIDGE_DEFAULT_IO_TIMEOUT_MS
                                              : io_timeout_ms;
}

int audio_bridge_open(audio_bridge_t *ctx, const audio_open_params_t *params,
                      audio_ready_info_t *ready_out) {
    uint8_t req_payload[AUDIO_WIRE_OPEN_SIZE];
    uint8_t rep_payload[AB_RX_BUF_SIZE];
    uint32_t rep_len = 0;
    audio_ready_info_t ready;
    uint32_t seq;
    int rc;

    if (!ctx || !params) return AUDIO_BRIDGE_EINVAL;
    if (!ctx->connected || ctx->fd < 0) return AUDIO_BRIDGE_EDISCONN;
    if (ctx->opened) return AUDIO_BRIDGE_ESTATE;
    if (audio_bridge_validate_open(params) != AUDIO_ERR_NONE) {
        return AUDIO_BRIDGE_EINVAL;
    }

    audio_wire_encode_open(req_payload, params);
    seq = ab_next_seq(ctx);
    rc = ab_send_simple(ctx, AUDIO_MSG_OPEN, AUDIO_FLAG_NONE, seq,
                        req_payload, AUDIO_WIRE_OPEN_SIZE, ctx->io_timeout_ms);
    if (rc != AUDIO_BRIDGE_OK) return rc;

    rc = ab_wait_reply(ctx, AUDIO_MSG_READY, seq, rep_payload, &rep_len,
                       ctx->io_timeout_ms);
    if (rc != AUDIO_BRIDGE_OK) return rc;

    if (audio_wire_decode_ready(rep_payload, rep_len, &ready) != AUDIO_ERR_NONE) {
        ab_mark_disconnected(ctx);
        return AUDIO_BRIDGE_EPROTO;
    }
    if (ready.status != AUDIO_ERR_NONE) {
        ctx->last_wire_error = ready.status;
        return AUDIO_BRIDGE_EHELPER;
    }

    ctx->sample_rate = ready.sample_rate;
    ctx->channels = ready.channels;
    ctx->format = ready.format;
    ctx->frame_bytes = audio_bridge_frame_bytes(ready.format, ready.channels);
    ctx->frames_per_burst = ready.frames_per_burst;
    ctx->buffer_size_frames = ready.buffer_size_frames;
    ctx->buffer_capacity_frames = ready.buffer_capacity_frames;
    ctx->device_id = ready.device_id;
    ctx->sharing_mode = ready.sharing_mode;
    ctx->perf_mode = ready.perf_mode;
    ctx->opened = 1;
    ctx->stream_state = AUDIO_STATE_STARTED;
    ctx->frames_submitted = 0;

    if (ready_out) *ready_out = ready;
    return AUDIO_BRIDGE_OK;
}

int audio_bridge_poll_events(audio_bridge_t *ctx, int timeout_ms) {
    uint8_t payload[AB_RX_BUF_SIZE];
    int64_t deadline;
    int first = 1;

    if (!ctx) return AUDIO_BRIDGE_EINVAL;
    if (!ctx->connected || ctx->fd < 0) return AUDIO_BRIDGE_EDISCONN;

    deadline = (timeout_ms > 0) ? (ab_now_ms() + (int64_t)timeout_ms) : 0;

    for (;;) {
        audio_wire_hdr_t hdr;
        int wait = first ? (timeout_ms < 0 ? 0 : timeout_ms) : 0;
        int rc = ab_recv_server_msg(ctx, &hdr, payload, wait, deadline);
        first = 0;

        if (rc == AUDIO_BRIDGE_EAGAIN || rc == AUDIO_BRIDGE_ETIMEDOUT) {
            return AUDIO_BRIDGE_OK;
        }
        if (rc != AUDIO_BRIDGE_OK) return rc;

        if (hdr.type == AUDIO_MSG_EVENT) {
            audio_event_info_t ev;
            if (audio_wire_decode_event(payload, hdr.payload_bytes, &ev) != AUDIO_ERR_NONE) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EPROTO;
            }
            ab_push_event(ctx, &ev);
            continue;
        }
        if (hdr.type == AUDIO_MSG_ACK) {
            audio_ack_info_t ack;
            if (audio_wire_decode_ack(payload, hdr.payload_bytes, &ack) != AUDIO_ERR_NONE) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EPROTO;
            }
            ab_apply_ack(ctx, &ack);
            continue;
        }
        if (hdr.type == AUDIO_MSG_ERROR) {
            audio_error_info_t err;
            if (audio_wire_decode_error(payload, hdr.payload_bytes, &err) != AUDIO_ERR_NONE) {
                ab_mark_disconnected(ctx);
                return AUDIO_BRIDGE_EPROTO;
            }
            ab_record_error(ctx, &err);
            if (err.error_code == AUDIO_ERR_FOCUS_LOST) {
                ctx->stream_state = AUDIO_STATE_INTERRUPTED;
                ctx->focus_state = AUDIO_FOCUS_LOSS_TRANSIENT;
                return AUDIO_BRIDGE_EFOCUS;
            }
            if (err.error_code == AUDIO_ERR_DISCONNECTED) {
                ctx->stream_state = AUDIO_STATE_DISCONNECTED;
                return AUDIO_BRIDGE_EDISCONN;
            }
            return AUDIO_BRIDGE_EHELPER;
        }
        ab_mark_disconnected(ctx);
        return AUDIO_BRIDGE_EPROTO;
    }
}

int audio_bridge_write_pcm(audio_bridge_t *ctx, const void *pcm,
                           uint32_t frames, uint32_t pcm_flags,
                           uint32_t want_ack, int timeout_ms,
                           uint32_t *frames_sent_out) {
    uint32_t max_chunk_frames;
    uint32_t sent_frames = 0;
    int eff_timeout;
    const uint8_t *src = (const uint8_t *)pcm;

    if (frames_sent_out) *frames_sent_out = 0;
    if (!ctx || !pcm || frames == 0u ||
        (pcm_flags & ~AUDIO_PCM_FLAG_VALID_MASK) != 0u) {
        return AUDIO_BRIDGE_EINVAL;
    }
    if (!ctx->connected || ctx->fd < 0) return AUDIO_BRIDGE_EDISCONN;
    if (!ctx->opened || ctx->frame_bytes == 0u) return AUDIO_BRIDGE_ESTATE;

#ifndef AB_MAX_CHUNK_PCM_BYTES
#define AB_MAX_CHUNK_PCM_BYTES   AUDIO_MAX_PCM_BYTES
#endif

    max_chunk_frames = AB_MAX_CHUNK_PCM_BYTES / ctx->frame_bytes;
    if (max_chunk_frames == 0u) return AUDIO_BRIDGE_ESTATE;

    eff_timeout = (timeout_ms < 0) ? ctx->io_timeout_ms : timeout_ms;

    while (sent_frames < frames) {
        uint32_t chunk_frames = frames - sent_frames;
        uint32_t chunk_bytes;
        uint32_t seq;
        uint32_t hdr_flags = want_ack ? AUDIO_FLAG_WANT_ACK : AUDIO_FLAG_NONE;
        uint8_t wire_hdr[AUDIO_WIRE_HDR_SIZE];
        uint8_t pcm_hdr_buf[AUDIO_WIRE_PCM_HDR_SIZE];
        audio_pcm_hdr_t ph;
        ab_iovec_t iov[3];
        int rc;

        if (chunk_frames > max_chunk_frames) chunk_frames = max_chunk_frames;
        chunk_bytes = chunk_frames * ctx->frame_bytes;

        seq = ab_next_seq(ctx);
        audio_wire_encode_hdr(wire_hdr, AUDIO_MSG_PCM, hdr_flags, seq,
                              AUDIO_WIRE_PCM_HDR_SIZE + chunk_bytes);
        ph.frames = chunk_frames;
        ph.pcm_flags = (sent_frames == 0u) ? pcm_flags : (pcm_flags & ~AUDIO_PCM_FLAG_DISCONTINUITY);
        ph.pts_frames = ctx->frames_submitted;
        audio_wire_encode_pcm_hdr(pcm_hdr_buf, &ph);

        iov[0].iov_base = wire_hdr;
        iov[0].iov_len = AUDIO_WIRE_HDR_SIZE;
        iov[1].iov_base = pcm_hdr_buf;
        iov[1].iov_len = AUDIO_WIRE_PCM_HDR_SIZE;
        iov[2].iov_base = (void *)(src + (size_t)sent_frames * (size_t)ctx->frame_bytes);
        iov[2].iov_len = chunk_bytes;

        rc = ab_send_iov(ctx, iov, 3u, eff_timeout);
        if (rc != AUDIO_BRIDGE_OK) {
            if (frames_sent_out) *frames_sent_out = sent_frames;
            return rc;
        }

        sent_frames += chunk_frames;
        ctx->frames_submitted += chunk_frames;

        if (want_ack) {
            uint8_t rep[AB_RX_BUF_SIZE];
            uint32_t rep_len = 0;
            audio_ack_info_t ack;
            int ack_tmo = (eff_timeout == 0) ? ctx->io_timeout_ms : eff_timeout;
            rc = ab_wait_reply(ctx, AUDIO_MSG_ACK, seq, rep, &rep_len, ack_tmo);
            if (rc != AUDIO_BRIDGE_OK) {
                if (frames_sent_out) *frames_sent_out = sent_frames;
                return rc;
            }
            if (audio_wire_decode_ack(rep, rep_len, &ack) != AUDIO_ERR_NONE) {
                ab_mark_disconnected(ctx);
                if (frames_sent_out) *frames_sent_out = sent_frames;
                return AUDIO_BRIDGE_EPROTO;
            }
            ab_apply_ack(ctx, &ack);
        }
    }

    if (frames_sent_out) *frames_sent_out = sent_frames;

    /* Opportunistically drain any pending unsolicited helper events without blocking. */
    if (!want_ack) {
        int ev_rc = audio_bridge_poll_events(ctx, 0);
        if (ev_rc != AUDIO_BRIDGE_OK) return ev_rc;
    }
    return AUDIO_BRIDGE_OK;
}

static int ab_control_cmd(audio_bridge_t *ctx, uint16_t type, int timeout_ms,
                          audio_ack_info_t *ack_out) {
    uint8_t rep[AB_RX_BUF_SIZE];
    uint32_t rep_len = 0;
    audio_ack_info_t ack;
    uint32_t seq;
    int tmo;
    int rc;

    if (!ctx) return AUDIO_BRIDGE_EINVAL;
    if (!ctx->connected || ctx->fd < 0) return AUDIO_BRIDGE_EDISCONN;
    if (!ctx->opened) return AUDIO_BRIDGE_ESTATE;

    tmo = (timeout_ms < 0) ? ctx->io_timeout_ms : timeout_ms;
    seq = ab_next_seq(ctx);
    rc = ab_send_simple(ctx, type, AUDIO_FLAG_NONE, seq, NULL, 0u, ctx->io_timeout_ms);
    if (rc != AUDIO_BRIDGE_OK) return rc;

    rc = ab_wait_reply(ctx, AUDIO_MSG_ACK, seq, rep, &rep_len, tmo);
    if (rc != AUDIO_BRIDGE_OK) return rc;

    if (audio_wire_decode_ack(rep, rep_len, &ack) != AUDIO_ERR_NONE) {
        ab_mark_disconnected(ctx);
        return AUDIO_BRIDGE_EPROTO;
    }
    ab_apply_ack(ctx, &ack);
    if (ack_out) *ack_out = ack;
    return AUDIO_BRIDGE_OK;
}

int audio_bridge_drain(audio_bridge_t *ctx, int timeout_ms) {
    return ab_control_cmd(ctx, AUDIO_MSG_DRAIN, timeout_ms, NULL);
}

int audio_bridge_flush(audio_bridge_t *ctx) {
    return ab_control_cmd(ctx, AUDIO_MSG_FLUSH, -1, NULL);
}

int audio_bridge_pause(audio_bridge_t *ctx) {
    return ab_control_cmd(ctx, AUDIO_MSG_PAUSE, -1, NULL);
}

int audio_bridge_resume(audio_bridge_t *ctx) {
    return ab_control_cmd(ctx, AUDIO_MSG_RESUME, -1, NULL);
}

int audio_bridge_status(audio_bridge_t *ctx, audio_ack_info_t *ack_out) {
    return ab_control_cmd(ctx, AUDIO_MSG_STATUS, -1, ack_out);
}

int audio_bridge_pop_event(audio_bridge_t *ctx, audio_event_info_t *ev_out) {
    if (!ctx || !ev_out || ctx->ev_len == 0u) return 0;
    *ev_out = ctx->events[ctx->ev_head];
    ctx->ev_head = (ctx->ev_head + 1u) % AUDIO_BRIDGE_EVENT_QUEUE_LEN;
    ctx->ev_len--;
    return 1;
}

void audio_bridge_close(audio_bridge_t *ctx) {
    if (!ctx) return;
    if (ctx->connected && ctx->fd >= 0 && ctx->opened) {
        uint8_t rep[AB_RX_BUF_SIZE];
        uint32_t rep_len = 0;
        uint32_t seq = ab_next_seq(ctx);
        if (ab_send_simple(ctx, AUDIO_MSG_CLOSE, AUDIO_FLAG_NONE, seq,
                           NULL, 0u, 100) == AUDIO_BRIDGE_OK) {
            (void)ab_wait_reply(ctx, AUDIO_MSG_ACK, seq, rep, &rep_len, 100);
        }
    }
    if (ctx->fd >= 0) {
        ab_os_close(ctx->fd);
        ctx->fd = -1;
    }
    ctx->connected = 0;
    ctx->opened = 0;
    ctx->stream_state = AUDIO_STATE_CLOSED;
}

int audio_bridge_is_connected(const audio_bridge_t *ctx) {
    return (ctx && ctx->connected && ctx->fd >= 0) ? 1 : 0;
}
