/*
 * pasteboard_bridge.c - IWPB v1 clipboard wire codec, strict UTF-8 & URL
 * validation, peer UID policy, and freestanding Unix-socket client.
 *
 * Compiles from a single source in three environments:
 *   1. arm64e freestanding libsystem_kernel.dylib (default when __APPLE__ && __aarch64__):
 *      raw Linux arm64 syscalls via linux.h, zero libc, zero heap allocation.
 *   2. Standalone Mach-O guest fixtures (-DPASTEBOARD_BRIDGE_GUEST_DARWIN):
 *      Darwin BSD socket exports routed through libsystem_kernel.dylib (zero raw svc #0).
 *   3. Linux host / Android NDK (!__APPLE__):
 *      standard POSIX sockets + poll + clock_gettime.
 *
 * Privacy invariant: this module NEVER logs or formats clipboard text bytes.
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "pasteboard_bridge.h"

/* ------------------------------------------------------------------ */
/* Freestanding byte helpers                                          */
/* ------------------------------------------------------------------ */

static void pb_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0; i < n; i++) {
        d[i] = s[i];
    }
}

static void pb_memset(void *dst, uint8_t v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    size_t i;
    for (i = 0; i < n; i++) {
        d[i] = v;
    }
}

static size_t pb_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n] != '\0') n++;
    return n;
}

/* ------------------------------------------------------------------ */
/* Little-endian alignment-safe serialization                         */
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
/* Wire codec, validation, UTF-8, URL, and UID authorization          */
/* ------------------------------------------------------------------ */

size_t iwpb_encode_hdr(uint8_t out[IWPB_HDR_SIZE], const iwpb_hdr_t *hdr) {
    wr_u32le(out + 0, IWPB_MAGIC);
    wr_u16le(out + 4, hdr->version);
    wr_u16le(out + 6, hdr->op);
    wr_u16le(out + 8, hdr->status);
    wr_u16le(out + 10, hdr->flags);
    wr_u64le(out + 12, hdr->change_count);
    wr_u32le(out + 20, hdr->payload_len);
    return IWPB_HDR_SIZE;
}

int iwpb_decode_hdr(const uint8_t *buf, size_t len, iwpb_hdr_t *out) {
    uint32_t magic;
    iwpb_hdr_t h;
    if (!buf || !out || len < IWPB_HDR_SIZE) {
        return IWPB_ERR_PROTO;
    }
    magic = rd_u32le(buf + 0);
    if (magic != IWPB_MAGIC) {
        return IWPB_ERR_PROTO;
    }
    h.version = rd_u16le(buf + 4);
    if (h.version != IWPB_VERSION) {
        return IWPB_ERR_PROTO;
    }
    h.op = rd_u16le(buf + 6);
    h.status = rd_u16le(buf + 8);
    h.flags = rd_u16le(buf + 10);
    h.change_count = rd_u64le(buf + 12);
    h.payload_len = rd_u32le(buf + 20);
    if (h.payload_len > IWPB_MAX_TEXT_BYTES) {
        return IWPB_ERR_TOO_LARGE;
    }
    *out = h;
    return IWPB_OK;
}

int iwpb_validate_request_hdr(const iwpb_hdr_t *hdr) {
    if (!hdr) return IWPB_ERR_PROTO;
    if (hdr->version != IWPB_VERSION) return IWPB_ERR_PROTO;
    if (hdr->status != 0u || hdr->flags != 0u) return IWPB_ERR_PROTO;
    if (hdr->payload_len > IWPB_MAX_TEXT_BYTES) return IWPB_ERR_TOO_LARGE;
    switch (hdr->op) {
        case IWPB_OP_GET_TEXT:
        case IWPB_OP_GET_META:
            return hdr->payload_len == 0u ? IWPB_OK : IWPB_ERR_PROTO;
        case IWPB_OP_SET_TEXT:
            return IWPB_OK;
        default:
            return IWPB_ERR_PROTO;
    }
}

int iwpb_validate_reply_hdr(const iwpb_hdr_t *hdr, uint16_t expected_op) {
    if (!hdr) return IWPB_ERR_PROTO;
    if (hdr->version != IWPB_VERSION) return IWPB_ERR_PROTO;
    if (hdr->status > IWPB_STATUS_INTERNAL) return IWPB_ERR_PROTO;
    if ((hdr->flags & (uint16_t)~IWPB_FLAG_VALID_MASK) != 0u) return IWPB_ERR_PROTO;
    if (hdr->payload_len > IWPB_MAX_TEXT_BYTES) return IWPB_ERR_TOO_LARGE;
    if (hdr->op == IWPB_OP_ERROR) {
        return (hdr->payload_len == 0u && hdr->status != IWPB_STATUS_OK)
            ? IWPB_OK : IWPB_ERR_PROTO;
    }
    if (hdr->op != expected_op) return IWPB_ERR_PROTO;
    if (expected_op == IWPB_OP_GET_TEXT_REPLY && hdr->status == IWPB_STATUS_OK) {
        return hdr->payload_len > 0u ? IWPB_OK : IWPB_ERR_PROTO;
    }
    return hdr->payload_len == 0u ? IWPB_OK : IWPB_ERR_PROTO;
}

int iwpb_utf8_valid(const uint8_t *data, size_t len) {
    size_t i = 0;
    if (len == 0u) return 1;
    if (!data) return 0;
    while (i < len) {
        uint8_t b0 = data[i];
        if (b0 <= 0x7fu) {
            i += 1u;
        } else if (b0 >= 0xc2u && b0 <= 0xdfu) {
            if (i + 1u >= len) return 0;
            if ((data[i + 1u] & 0xc0u) != 0x80u) return 0;
            i += 2u;
        } else if (b0 == 0xe0u) {
            if (i + 2u >= len) return 0;
            if (data[i + 1u] < 0xa0u || data[i + 1u] > 0xbfu) return 0;
            if ((data[i + 2u] & 0xc0u) != 0x80u) return 0;
            i += 3u;
        } else if ((b0 >= 0xe1u && b0 <= 0xecu) || (b0 >= 0xeeu && b0 <= 0xefu)) {
            if (i + 2u >= len) return 0;
            if ((data[i + 1u] & 0xc0u) != 0x80u) return 0;
            if ((data[i + 2u] & 0xc0u) != 0x80u) return 0;
            i += 3u;
        } else if (b0 == 0xedu) {
            /* Reject UTF-16 surrogates U+D800..U+DFFF (0xED 0xA0..0xBF). */
            if (i + 2u >= len) return 0;
            if (data[i + 1u] < 0x80u || data[i + 1u] > 0x9fu) return 0;
            if ((data[i + 2u] & 0xc0u) != 0x80u) return 0;
            i += 3u;
        } else if (b0 == 0xf0u) {
            if (i + 3u >= len) return 0;
            if (data[i + 1u] < 0x90u || data[i + 1u] > 0xbfu) return 0;
            if ((data[i + 2u] & 0xc0u) != 0x80u) return 0;
            if ((data[i + 3u] & 0xc0u) != 0x80u) return 0;
            i += 4u;
        } else if (b0 >= 0xf1u && b0 <= 0xf3u) {
            if (i + 3u >= len) return 0;
            if ((data[i + 1u] & 0xc0u) != 0x80u) return 0;
            if ((data[i + 2u] & 0xc0u) != 0x80u) return 0;
            if ((data[i + 3u] & 0xc0u) != 0x80u) return 0;
            i += 4u;
        } else if (b0 == 0xf4u) {
            /* Cap at U+10FFFF (0xF4 0x8F 0xBF 0xBF). */
            if (i + 3u >= len) return 0;
            if (data[i + 1u] < 0x80u || data[i + 1u] > 0x8fu) return 0;
            if ((data[i + 2u] & 0xc0u) != 0x80u) return 0;
            if ((data[i + 3u] & 0xc0u) != 0x80u) return 0;
            i += 4u;
        } else {
            return 0;
        }
    }
    return 1;
}

static uint8_t pb_ascii_lower(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return (uint8_t)(c + ('a' - 'A'));
    return c;
}

int iwpb_is_http_url(const uint8_t *data, size_t len) {
    size_t host_start;
    size_t i;
    if (!data || len < 8u || len > 8192u) return 0;
    if (pb_ascii_lower(data[0]) != 'h' || pb_ascii_lower(data[1]) != 't' ||
        pb_ascii_lower(data[2]) != 't' || pb_ascii_lower(data[3]) != 'p') {
        return 0;
    }
    if (data[4] == ':' && data[5] == '/' && data[6] == '/') {
        host_start = 7u;
    } else if (pb_ascii_lower(data[4]) == 's' && len >= 9u &&
               data[5] == ':' && data[6] == '/' && data[7] == '/') {
        host_start = 8u;
    } else {
        return 0;
    }
    if (host_start >= len) return 0;
    /* Must start with a valid host character (not slash/query/fragment/colon). */
    {
        uint8_t h0 = data[host_start];
        if (h0 <= 0x20u || h0 == '/' || h0 == '?' || h0 == '#' || h0 == ':' || h0 == 0x7fu) {
            return 0;
        }
    }
    for (i = host_start; i < len; i++) {
        uint8_t c = data[i];
        if (c <= 0x20u || c == 0x7fu ||
            c == '<' || c == '>' || c == '"' || c == '\\' ||
            c == '^' || c == '`' || c == '{' || c == '|' || c == '}') {
            return 0;
        }
    }
    return iwpb_utf8_valid(data, len);
}

int iwpb_uid_allowed(uint32_t peer_uid, uint32_t presenter_uid) {
    return (peer_uid == presenter_uid ||
            peer_uid == IWPB_UID_SHELL ||
            peer_uid == IWPB_UID_GUEST ||
            peer_uid == IWPB_UID_ROOT) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* OS transport abstraction (Darwin guest / raw Linux LSK / POSIX)    */
/* ------------------------------------------------------------------ */

#define PB_EINTR       4
#define PB_EAGAIN      11
#define PB_EPIPE       32
#define PB_ECONNRESET  104
#define PB_ECONNREFUSED 111
#define PB_EINPROGRESS 115
#define PB_ENOENT      2
#define PB_EOTHER      1

#define PB_POLLIN      0x0001
#define PB_POLLOUT     0x0004
#define PB_POLLERR     0x0008
#define PB_POLLHUP     0x0010

#if defined(__APPLE__) && defined(__aarch64__) && defined(PASTEBOARD_BRIDGE_GUEST_DARWIN)

/* Standalone Mach-O guest fixtures: verified libSystem.tbd exports only (zero raw svc #0). */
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

typedef struct {
    uint8_t sun_len;
    uint8_t sun_family;
    char    sun_path[104];
} pb_sockaddr_un_t;

typedef struct {
    int   fd;
    short events;
    short revents;
} pb_pollfd_t;

typedef struct {
    uint32_t numer;
    uint32_t denom;
} pb_timebase_t;

static int pb_map_darwin_errno(int e) {
    if (e == 2)  return -PB_ENOENT;
    if (e == 4)  return -PB_EINTR;
    if (e == 32) return -PB_EPIPE;
    if (e == 35) return -PB_EAGAIN;
    if (e == 36) return -PB_EINPROGRESS;
    if (e == 54) return -PB_ECONNRESET;
    if (e == 61) return -PB_ECONNREFUSED;
    return -PB_EOTHER;
}

static int64_t pb_now_ms(void) {
    pb_timebase_t tb;
    if (mach_timebase_info(&tb) != 0 || !tb.denom) tb = (pb_timebase_t){1u, 1u};
    uint64_t ticks = mach_absolute_time();
    {
        uint64_t q = ticks / 1000000ULL;
        uint64_t r = ticks % 1000000ULL;
        uint64_t d = tb.denom;
        uint64_t n = tb.numer;
        return (int64_t)((q / d) * n + ((q % d) * n) / d + (r * n) / (d * 1000000ULL));
    }
}

static int pb_os_socket_unix(void) {
    int fd = socket(1 /* AF_UNIX */, 1 /* SOCK_STREAM */, 0);
    if (fd < 0) return pb_map_darwin_errno(*__error());
    int flags = fcntl(fd, 3 /* F_GETFL */, 0);
    if (flags >= 0) (void)fcntl(fd, 4 /* F_SETFL */, flags | 0x4 /* Darwin O_NONBLOCK */);
    (void)fcntl(fd, 2 /* F_SETFD */, 1 /* FD_CLOEXEC */);
    return fd;
}

static int pb_os_connect_unix(int fd, const char *path) {
    pb_sockaddr_un_t sa;
    size_t len = pb_strlen(path);
    unsigned int alen;
    if (len == 0u) return -PB_EOTHER;
    pb_memset(&sa, 0, sizeof(sa));
    sa.sun_family = 1;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        if (nlen == 0u || nlen >= sizeof(sa.sun_path)) return -PB_EOTHER;
        sa.sun_path[0] = '\0';
        pb_memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = (unsigned int)(2u + 1u + nlen);
    } else {
        if (len >= sizeof(sa.sun_path)) return -PB_EOTHER;
        pb_memcpy(sa.sun_path, path, len + 1u);
        alen = (unsigned int)(2u + len + 1u);
    }
    sa.sun_len = (uint8_t)alen;
    if (connect(fd, &sa, alen) == 0) return 0;
    return pb_map_darwin_errno(*__error());
}

static int pb_os_get_so_error(int fd) {
    int err = 0;
    unsigned int elen = (unsigned int)sizeof(err);
    if (getsockopt(fd, 0xffff, 0x1007 /* Darwin SO_ERROR */, &err, &elen) != 0) {
        return -PB_EOTHER;
    }
    if (err == 0) return 0;
    return pb_map_darwin_errno(err);
}

static int pb_os_poll(int fd, int events, int timeout_ms, int *revents_out) {
    pb_pollfd_t pfd;
    int r;
    pfd.fd = fd;
    pfd.events = (short)events;
    pfd.revents = 0;
    r = poll(&pfd, 1u, timeout_ms);
    if (revents_out) *revents_out = (int)pfd.revents;
    if (r < 0) return pb_map_darwin_errno(*__error());
    return r;
}

static long pb_os_send(int fd, const void *buf, size_t n) {
    /* lsk_sendto forwards Linux MSG_* flags directly: MSG_NOSIGNAL|MSG_DONTWAIT = 0x4040. */
    long r = sendto(fd, buf, n, 0x4040, NULL, 0u);
    if (r < 0) return pb_map_darwin_errno(*__error());
    return r;
}

static long pb_os_recv(int fd, void *buf, size_t n) {
    /* Linux MSG_DONTWAIT = 0x40 (never MSG_TRUNC on SOCK_STREAM!). */
    long r = recvfrom(fd, buf, n, 0x40, NULL, NULL);
    if (r < 0) return pb_map_darwin_errno(*__error());
    return r;
}

static void pb_os_close(int fd) {
    if (fd >= 0) (void)close(fd);
}

#elif defined(__APPLE__) && defined(__aarch64__)

/* Default arm64e freestanding libsystem_kernel.dylib: raw Linux arm64 syscalls. */
#include "linux.h"

#define PB_AF_UNIX          1
#define PB_SOCK_STREAM      1
#define PB_SOCK_NONBLOCK    0x800
#define PB_SOCK_CLOEXEC     0x80000
#define PB_SOL_SOCKET       1
#define PB_SO_ERROR         4
#define PB_MSG_DONTWAIT     0x40
#define PB_MSG_NOSIGNAL     0x4000
#define PB_SHUT_RDWR        2
#define PB_CLOCK_MONOTONIC  1

typedef struct {
    uint16_t sun_family;
    char     sun_path[108];
} pb_sockaddr_un_t;

typedef struct {
    int32_t fd;
    int16_t events;
    int16_t revents;
} pb_pollfd_t;

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} pb_timespec_t;

static int pb_map_linux_err(long r) {
    long e = -r;
    if (e == 2)   return -PB_ENOENT;
    if (e == 4)   return -PB_EINTR;
    if (e == 11)  return -PB_EAGAIN;
    if (e == 32)  return -PB_EPIPE;
    if (e == 104) return -PB_ECONNRESET;
    if (e == 111) return -PB_ECONNREFUSED;
    if (e == 115) return -PB_EINPROGRESS;
    return -PB_EOTHER;
}

static int64_t pb_now_ms(void) {
    pb_timespec_t ts;
    if (sys2(SYS_clock_gettime, PB_CLOCK_MONOTONIC, &ts) != 0) return 0;
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int pb_os_socket_unix(void) {
    long fd = sys3(SYS_socket, PB_AF_UNIX,
                   PB_SOCK_STREAM | PB_SOCK_NONBLOCK | PB_SOCK_CLOEXEC, 0);
    if (fd < 0) return pb_map_linux_err(fd);
    return (int)fd;
}

static int pb_os_connect_unix(int fd, const char *path) {
    pb_sockaddr_un_t sa;
    size_t len = pb_strlen(path);
    size_t alen;
    long r;
    if (len == 0u) return -PB_EOTHER;
    pb_memset(&sa, 0, sizeof(sa));
    sa.sun_family = PB_AF_UNIX;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        if (nlen == 0u || nlen >= sizeof(sa.sun_path)) return -PB_EOTHER;
        sa.sun_path[0] = '\0';
        pb_memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = offsetof(pb_sockaddr_un_t, sun_path) + 1u + nlen;
    } else {
        if (len >= sizeof(sa.sun_path)) return -PB_EOTHER;
        pb_memcpy(sa.sun_path, path, len + 1u);
        alen = offsetof(pb_sockaddr_un_t, sun_path) + len + 1u;
    }
    r = sys3(SYS_connect, fd, &sa, alen);
    if (r == 0) return 0;
    return pb_map_linux_err(r);
}

static int pb_os_get_so_error(int fd) {
    int err = 0;
    uint32_t elen = (uint32_t)sizeof(err);
    long r = sys5(SYS_getsockopt, fd, PB_SOL_SOCKET, PB_SO_ERROR, &err, &elen);
    if (r < 0) return -PB_EOTHER;
    if (err == 0) return 0;
    return pb_map_linux_err(-(long)err);
}

static int pb_os_poll(int fd, int events, int timeout_ms, int *revents_out) {
    pb_pollfd_t pfd;
    pb_timespec_t ts;
    pb_timespec_t *tsp = NULL;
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
    if (r < 0) return pb_map_linux_err(r);
    return (int)r;
}

static long pb_os_send(int fd, const void *buf, size_t n) {
    long r = sys6(SYS_sendto, fd, (long)buf, (long)n,
                  PB_MSG_NOSIGNAL | PB_MSG_DONTWAIT, 0, 0);
    if (r < 0) return pb_map_linux_err(r);
    return r;
}

static long pb_os_recv(int fd, void *buf, size_t n) {
    long r = sys6(SYS_recvfrom, fd, (long)buf, (long)n, PB_MSG_DONTWAIT, 0, 0);
    if (r < 0) return pb_map_linux_err(r);
    return r;
}

static void pb_os_close(int fd) {
    if (fd >= 0) {
        (void)sys2(SYS_shutdown, fd, PB_SHUT_RDWR);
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

#if defined(__linux__) && !defined(__ANDROID__) && !defined(EINTR)
#include <asm/errno.h>
extern int *__errno_location(void);
#define errno (*__errno_location())
#endif

static int pb_map_posix_errno(int e) {
    if (e == ENOENT) return -PB_ENOENT;
    if (e == EINTR)  return -PB_EINTR;
    if (e == EPIPE)  return -PB_EPIPE;
    if (e == EAGAIN
#ifdef EWOULDBLOCK
        || e == EWOULDBLOCK
#endif
        ) return -PB_EAGAIN;
    if (e == ECONNRESET) return -PB_ECONNRESET;
    if (e == ECONNREFUSED) return -PB_ECONNREFUSED;
    if (e == EINPROGRESS) return -PB_EINPROGRESS;
    return -PB_EOTHER;
}

static int64_t pb_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static int pb_os_socket_unix(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return pb_map_posix_errno(errno);
    return fd;
}

static int pb_os_connect_unix(int fd, const char *path) {
    struct sockaddr_un sa;
    size_t len = pb_strlen(path);
    socklen_t alen;
    if (len == 0u) return -PB_EOTHER;
    pb_memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        if (nlen == 0u || nlen >= sizeof(sa.sun_path)) return -PB_EOTHER;
        sa.sun_path[0] = '\0';
        pb_memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + nlen);
    } else {
        if (len >= sizeof(sa.sun_path)) return -PB_EOTHER;
        pb_memcpy(sa.sun_path, path, len + 1u);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1u);
    }
    if (connect(fd, (const struct sockaddr *)&sa, alen) == 0) return 0;
    return pb_map_posix_errno(errno);
}

static int pb_os_get_so_error(int fd) {
    int err = 0;
    socklen_t elen = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0) return -PB_EOTHER;
    if (err == 0) return 0;
    return pb_map_posix_errno(err);
}

static int pb_os_poll(int fd, int events, int timeout_ms, int *revents_out) {
    struct pollfd pfd;
    int r;
    pfd.fd = fd;
    pfd.events = (short)events;
    pfd.revents = 0;
    r = poll(&pfd, 1, timeout_ms);
    if (revents_out) *revents_out = (int)pfd.revents;
    if (r < 0) return pb_map_posix_errno(errno);
    return r;
}

static long pb_os_send(int fd, const void *buf, size_t n) {
    ssize_t r = send(fd, buf, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (r < 0) return pb_map_posix_errno(errno);
    return (long)r;
}

static long pb_os_recv(int fd, void *buf, size_t n) {
    ssize_t r = recv(fd, buf, n, MSG_DONTWAIT);
    if (r < 0) return pb_map_posix_errno(errno);
    return (long)r;
}

static void pb_os_close(int fd) {
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
        (void)close(fd);
    }
}

#endif

/* ------------------------------------------------------------------ */
/* Framed stream helpers & client RPC implementation                  */
/* ------------------------------------------------------------------ */

static int pb_remaining_ms(int64_t deadline) {
    int64_t now = pb_now_ms();
    int64_t rem = deadline - now;
    if (rem <= 0) return 0;
    if (rem > 600000) return 600000;
    return (int)rem;
}

static int pb_send_all(int fd, const uint8_t *buf, size_t len, int64_t deadline) {
    size_t sent = 0;
    while (sent < len) {
        long n = pb_os_send(fd, buf + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n == -PB_EINTR) continue;
        if (n == -PB_EAGAIN) {
            int rem = pb_remaining_ms(deadline);
            int rev = 0;
            int pr;
            if (rem <= 0) return IWPB_ERR_TIMEOUT;
            pr = pb_os_poll(fd, PB_POLLOUT, rem, &rev);
            if (pr == -PB_EINTR) continue;
            if (pr == 0) return IWPB_ERR_TIMEOUT;
            if (pr < 0) return IWPB_ERR_IO;
            if (rev & (PB_POLLERR | PB_POLLHUP)) return IWPB_ERR_DISCONN;
            continue;
        }
        if (n == -PB_EPIPE || n == -PB_ECONNRESET) return IWPB_ERR_DISCONN;
        return IWPB_ERR_IO;
    }
    return IWPB_OK;
}

/*
 * Reads exactly `len` bytes before `deadline`.
 * Sets *got_bytes to total bytes read before any error/EOF so caller can
 * distinguish clean 0-byte EOF (stale connection) from mid-frame truncation.
 */
static int pb_recv_exact(int fd, uint8_t *buf, size_t len, int64_t deadline, size_t *got_bytes) {
    size_t got = 0;
    if (got_bytes) *got_bytes = 0;
    while (got < len) {
        long n = pb_os_recv(fd, buf + got, len - got);
        if (n > 0) {
            got += (size_t)n;
            if (got_bytes) *got_bytes = got;
            continue;
        }
        if (n == 0) {
            return (got == 0u) ? IWPB_ERR_DISCONN : IWPB_ERR_PROTO;
        }
        if (n == -PB_EINTR) continue;
        if (n == -PB_EAGAIN) {
            int rem = pb_remaining_ms(deadline);
            int rev = 0;
            int pr;
            if (rem <= 0) return IWPB_ERR_TIMEOUT;
            pr = pb_os_poll(fd, PB_POLLIN, rem, &rev);
            if (pr == -PB_EINTR) continue;
            if (pr == 0) return IWPB_ERR_TIMEOUT;
            if (pr < 0) return IWPB_ERR_IO;
            continue;
        }
        if (n == -PB_ECONNRESET || n == -PB_EPIPE) {
            return (got == 0u) ? IWPB_ERR_DISCONN : IWPB_ERR_PROTO;
        }
        return IWPB_ERR_IO;
    }
    return IWPB_OK;
}

int iwpb_client_init(iwpb_client_t *c, const char *socket_path, int timeout_ms) {
    const char *path;
    size_t len;
    if (!c) return IWPB_ERR_INVAL;
    pb_memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->timeout_ms = (timeout_ms > 0) ? timeout_ms : IWPB_DEFAULT_TIMEOUT_MS;
    path = (socket_path && socket_path[0] != '\0') ? socket_path : IWPB_DEFAULT_SOCKET;
    len = pb_strlen(path);
    if (len == 0u || len >= sizeof(c->socket_path)) return IWPB_ERR_INVAL;
    if (path[0] == '@' && len < 2u) return IWPB_ERR_INVAL;
    pb_memcpy(c->socket_path, path, len + 1u);
    return IWPB_OK;
}

void iwpb_client_close(iwpb_client_t *c) {
    if (!c) return;
    if (c->fd >= 0) {
        pb_os_close(c->fd);
        c->fd = -1;
    }
}

int iwpb_client_is_connected(const iwpb_client_t *c) {
    return (c && c->fd >= 0) ? 1 : 0;
}

int iwpb_client_connect(iwpb_client_t *c) {
    int fd;
    int r;
    int64_t deadline;
    if (!c || c->socket_path[0] == '\0') return IWPB_ERR_INVAL;
    if (c->fd >= 0) return IWPB_OK;
    fd = pb_os_socket_unix();
    if (fd < 0) return IWPB_ERR_IO;
    deadline = pb_now_ms() + (int64_t)c->timeout_ms;
    for (;;) {
        r = pb_os_connect_unix(fd, c->socket_path);
        if (r == 0) {
            break;
        }
        if (r == -PB_EINTR) continue;
        if (r == -PB_EINPROGRESS) {
            int rem = pb_remaining_ms(deadline);
            int rev = 0;
            int pr;
            if (rem <= 0) {
                pb_os_close(fd);
                return IWPB_ERR_TIMEOUT;
            }
            pr = pb_os_poll(fd, PB_POLLOUT, rem, &rev);
            if (pr == -PB_EINTR) continue;
            if (pr == 0) {
                pb_os_close(fd);
                return IWPB_ERR_TIMEOUT;
            }
            if (pr < 0) {
                pb_os_close(fd);
                return IWPB_ERR_IO;
            }
            r = pb_os_get_so_error(fd);
            if (r == 0) {
                break;
            }
        }
        pb_os_close(fd);
        if (r == -PB_ENOENT || r == -PB_ECONNREFUSED) {
            return IWPB_ERR_NOHELPER;
        }
        return IWPB_ERR_IO;
    }
    if (c->accept_peer && !c->accept_peer(fd)) {
        pb_os_close(fd);
        return IWPB_ERR_UNAUTHORIZED;
    }
    c->fd = fd;
    ++c->connection_generation;
    return IWPB_OK;
}

static int pb_exchange_once(iwpb_client_t *c,
                            const iwpb_hdr_t *req_hdr,
                            const uint8_t *req_payload,
                            uint16_t expected_reply_op,
                            iwpb_hdr_t *reply_hdr,
                            uint8_t *reply_buf,
                            size_t reply_cap,
                            int *can_retry_out) {
    uint8_t hbuf[IWPB_HDR_SIZE];
    int64_t deadline = pb_now_ms() + (int64_t)c->timeout_ms;
    size_t got = 0;
    int rc;

    if (can_retry_out) *can_retry_out = 0;
    iwpb_encode_hdr(hbuf, req_hdr);
    rc = pb_send_all(c->fd, hbuf, IWPB_HDR_SIZE, deadline);
    if (rc != IWPB_OK) {
        if (rc == IWPB_ERR_DISCONN && can_retry_out) *can_retry_out = 1;
        iwpb_client_close(c);
        return rc;
    }
    if (req_hdr->payload_len > 0u) {
        rc = pb_send_all(c->fd, req_payload, req_hdr->payload_len, deadline);
        if (rc != IWPB_OK) {
            if (rc == IWPB_ERR_DISCONN && can_retry_out) *can_retry_out = 1;
            iwpb_client_close(c);
            return rc;
        }
    }

    rc = pb_recv_exact(c->fd, hbuf, IWPB_HDR_SIZE, deadline, &got);
    if (rc != IWPB_OK) {
        if (rc == IWPB_ERR_DISCONN && got == 0u && can_retry_out) {
            *can_retry_out = 1;
        }
        iwpb_client_close(c);
        return rc;
    }

    rc = iwpb_decode_hdr(hbuf, IWPB_HDR_SIZE, reply_hdr);
    if (rc != IWPB_OK) {
        iwpb_client_close(c);
        return rc;
    }
    rc = iwpb_validate_reply_hdr(reply_hdr, expected_reply_op);
    if (rc != IWPB_OK) {
        iwpb_client_close(c);
        return rc;
    }
    if (reply_hdr->op == IWPB_OP_ERROR && reply_hdr->status == IWPB_STATUS_UNAUTHORIZED) {
        iwpb_client_close(c);
        return IWPB_ERR_UNAUTHORIZED;
    }
    if (reply_hdr->payload_len > 0u) {
        if (!reply_buf || reply_hdr->payload_len > reply_cap) {
            iwpb_client_close(c);
            return IWPB_ERR_TOO_LARGE;
        }
        rc = pb_recv_exact(c->fd, reply_buf, reply_hdr->payload_len, deadline, &got);
        if (rc != IWPB_OK) {
            if (got > 0u) {
                pb_memset(reply_buf, 0, got);
            }
            iwpb_client_close(c);
            return (rc == IWPB_ERR_DISCONN) ? IWPB_ERR_PROTO : rc;
        }
        if (!iwpb_utf8_valid(reply_buf, reply_hdr->payload_len)) {
            pb_memset(reply_buf, 0, reply_hdr->payload_len);
            iwpb_client_close(c);
            return IWPB_ERR_BAD_UTF8;
        }
    }
    return IWPB_OK;
}

static int pb_exchange(iwpb_client_t *c,
                       const iwpb_hdr_t *req_hdr,
                       const uint8_t *req_payload,
                       uint16_t expected_reply_op,
                       iwpb_hdr_t *reply_hdr,
                       uint8_t *reply_buf,
                       size_t reply_cap) {
    int reused;
    int can_retry = 0;
    int rc;

    if (!c) return IWPB_ERR_INVAL;
    reused = (c->fd >= 0);
    if (!reused) {
        rc = iwpb_client_connect(c);
        if (rc != IWPB_OK) return rc;
    }
    rc = pb_exchange_once(c, req_hdr, req_payload, expected_reply_op,
                          reply_hdr, reply_buf, reply_cap, &can_retry);
    if (rc != IWPB_OK && reused && can_retry) {
        /* Stale pooled connection (e.g. presenter restarted): reconnect once cleanly. */
        rc = iwpb_client_connect(c);
        if (rc != IWPB_OK) return rc;
        rc = pb_exchange_once(c, req_hdr, req_payload, expected_reply_op,
                              reply_hdr, reply_buf, reply_cap, NULL);
    }
    return rc;
}

int iwpb_client_get_text(iwpb_client_t *c,
                         uint8_t *out_buf, size_t out_cap,
                         size_t *out_len,
                         uint64_t *out_change_count,
                         uint16_t *out_flags,
                         uint16_t *out_status) {
    iwpb_hdr_t req;
    iwpb_hdr_t rep;
    int rc;
    if (!c || (out_cap > 0u && !out_buf)) return IWPB_ERR_INVAL;
    if (out_len) *out_len = 0u;
    if (out_change_count) *out_change_count = 0u;
    if (out_flags) *out_flags = 0u;
    if (out_status) *out_status = IWPB_STATUS_INTERNAL;

    pb_memset(&req, 0, sizeof(req));
    req.version = IWPB_VERSION;
    req.op = IWPB_OP_GET_TEXT;
    pb_memset(&rep, 0, sizeof(rep));

    rc = pb_exchange(c, &req, NULL, IWPB_OP_GET_TEXT_REPLY, &rep, out_buf, out_cap);
    if (rc == IWPB_ERR_TOO_LARGE && out_len) {
        *out_len = rep.payload_len;
    }
    if (rc != IWPB_OK) {
        if (out_status) {
            if (rc == IWPB_ERR_UNAUTHORIZED) {
                *out_status = IWPB_STATUS_UNAUTHORIZED;
            } else if (rc == IWPB_ERR_TOO_LARGE) {
                *out_status = IWPB_STATUS_TOO_LARGE;
            } else if (rc == IWPB_ERR_BAD_UTF8) {
                *out_status = IWPB_STATUS_BAD_UTF8;
            }
        }
        return rc;
    }
    if (out_len) *out_len = rep.payload_len;
    if (out_change_count) *out_change_count = rep.change_count;
    if (out_flags) *out_flags = rep.flags;
    if (out_status) *out_status = rep.status;
    return IWPB_OK;
}

int iwpb_client_set_text(iwpb_client_t *c,
                         const uint8_t *utf8, size_t len,
                         uint64_t *out_change_count,
                         uint16_t *out_flags,
                         uint16_t *out_status) {
    iwpb_hdr_t req;
    iwpb_hdr_t rep;
    int rc;
    if (!c || (len > 0u && !utf8)) return IWPB_ERR_INVAL;
    if (out_change_count) *out_change_count = 0u;
    if (out_flags) *out_flags = 0u;
    if (out_status) *out_status = IWPB_STATUS_INTERNAL;
    if (len > IWPB_MAX_TEXT_BYTES) {
        if (out_status) *out_status = IWPB_STATUS_TOO_LARGE;
        return IWPB_ERR_TOO_LARGE;
    }
    if (!iwpb_utf8_valid(utf8, len)) {
        if (out_status) *out_status = IWPB_STATUS_BAD_UTF8;
        return IWPB_ERR_BAD_UTF8;
    }

    pb_memset(&req, 0, sizeof(req));
    req.version = IWPB_VERSION;
    req.op = IWPB_OP_SET_TEXT;
    req.payload_len = (uint32_t)len;
    pb_memset(&rep, 0, sizeof(rep));

    rc = pb_exchange(c, &req, utf8, IWPB_OP_SET_TEXT_REPLY, &rep, NULL, 0u);
    if (rc != IWPB_OK) {
        if (out_status) {
            if (rc == IWPB_ERR_UNAUTHORIZED) *out_status = IWPB_STATUS_UNAUTHORIZED;
            else if (rc == IWPB_ERR_TOO_LARGE) *out_status = IWPB_STATUS_TOO_LARGE;
            else if (rc == IWPB_ERR_BAD_UTF8) *out_status = IWPB_STATUS_BAD_UTF8;
        }
        return rc;
    }
    if (out_change_count) *out_change_count = rep.change_count;
    if (out_flags) *out_flags = rep.flags;
    if (out_status) *out_status = rep.status;
    return IWPB_OK;
}

int iwpb_client_get_meta(iwpb_client_t *c,
                         uint64_t *out_change_count,
                         uint16_t *out_flags,
                         uint16_t *out_status) {
    iwpb_hdr_t req;
    iwpb_hdr_t rep;
    int rc;
    if (!c) return IWPB_ERR_INVAL;
    if (out_change_count) *out_change_count = 0u;
    if (out_flags) *out_flags = 0u;
    if (out_status) *out_status = IWPB_STATUS_INTERNAL;

    pb_memset(&req, 0, sizeof(req));
    req.version = IWPB_VERSION;
    req.op = IWPB_OP_GET_META;
    pb_memset(&rep, 0, sizeof(rep));

    rc = pb_exchange(c, &req, NULL, IWPB_OP_GET_META_REPLY, &rep, NULL, 0u);
    if (rc != IWPB_OK) {
        if (rc == IWPB_ERR_UNAUTHORIZED && out_status) {
            *out_status = IWPB_STATUS_UNAUTHORIZED;
        }
        return rc;
    }
    if (out_change_count) *out_change_count = rep.change_count;
    if (out_flags) *out_flags = rep.flags;
    if (out_status) *out_status = rep.status;
    return IWPB_OK;
}
