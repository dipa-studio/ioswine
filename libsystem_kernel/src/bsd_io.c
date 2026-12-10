#include "bsd_io.h"
#include "dnssd.h"
#include "errno.h"
#include "linux.h"
#include "gap_log.h"
#include "necp.h"
#include "net_trace.h"
#include <stdarg.h>

static int bsd_result(long ret) {
    if (ret >= 0) return (int)ret;
    set_errno(linux_to_darwin_errno(ret));
    return -1;
}

#if defined(__aarch64__) && !defined(__linux__)
/* Hardware MMU fault-safe copy (zero syscalls on valid guest memory).
 * Enabled by init.c once crash_handler is armed for SIGSEGV/SIGBUS; falls back
 * to kernel memfd uaccess before initialization completes. Any fault inside
 * [Llsk_uaccess_start, Llsk_uaccess_end) redirects pc to Llsk_uaccess_fault
 * returning -EFAULT (-14), with no logging, locking, or fd allocation. */
static int g_lsk_uaccess_ready;

extern long lsk_uaccess_copy(void *dst, const void *src, size_t size);

__asm__(
".text\n"
".p2align 2\n"
"_lsk_uaccess_copy:\n"
"    cbz x2, 3f\n"
"    sub x3, x0, x1\n"
"    cmp x3, x2\n"
"    b.lo 4f\n"
"Llsk_uaccess_start:\n"
"1:\n"
"    cmp x2, #8\n"
"    b.lo 2f\n"
"    ldr x4, [x1], #8\n"
"    str x4, [x0], #8\n"
"    sub x2, x2, #8\n"
"    b 1b\n"
"2:\n"
"    cbz x2, 3f\n"
"6:\n"
"    ldrb w4, [x1], #1\n"
"    strb w4, [x0], #1\n"
"    subs x2, x2, #1\n"
"    b.ne 6b\n"
"    b 3f\n"
"4:\n"
"    add x0, x0, x2\n"
"    add x1, x1, x2\n"
"5:\n"
"    ldrb w4, [x1, #-1]!\n"
"    strb w4, [x0, #-1]!\n"
"    subs x2, x2, #1\n"
"    b.ne 5b\n"
"Llsk_uaccess_end:\n"
"3:\n"
"    mov x0, #0\n"
"    ret\n"
"Llsk_uaccess_fault:\n"
"    mov x0, #-14\n"
"    ret\n"
);

void lsk_uaccess_enable(void) {
    __atomic_store_n(&g_lsk_uaccess_ready, 1, __ATOMIC_RELEASE);
}

int lsk_uaccess_fixup(uintptr_t pc, uint64_t *mc_pc) {
    uintptr_t start, end, fault;
    __asm__(
        "adrp %0, Llsk_uaccess_start@PAGE\n"
        "add  %0, %0, Llsk_uaccess_start@PAGEOFF\n"
        "adrp %1, Llsk_uaccess_end@PAGE\n"
        "add  %1, %1, Llsk_uaccess_end@PAGEOFF\n"
        "adrp %2, Llsk_uaccess_fault@PAGE\n"
        "add  %2, %2, Llsk_uaccess_fault@PAGEOFF\n"
        : "=r"(start), "=r"(end), "=r"(fault)
    );
    if (pc >= start && pc < end) {
        *mc_pc = (uint64_t)fault;
        return 1;
    }
    return 0;
}
#endif

/* Fault-safe copy for Darwin EFAULT semantics, including copyout to a buffer
 * that may be read-only or concurrently unmapped. Uses zero-syscall hardware
 * uaccess on arm64e LSK, process_vm_readv on Linux host tests (zero fds,
 * sanitizer-safe), and memfd fallback if neither is available. */
long lsk_copy_bytes(void *dst, const void *src, size_t size) {
    if (!size) return 0;
    if (!dst || !src) return -14 /* EFAULT */;
    if ((uintptr_t)dst > UINTPTR_MAX - size || (uintptr_t)src > UINTPTR_MAX - size)
        return -14 /* EFAULT */;
#if defined(__aarch64__) && !defined(__linux__)
    if (__atomic_load_n(&g_lsk_uaccess_ready, __ATOMIC_ACQUIRE))
        return lsk_uaccess_copy(dst, src, size);
#elif defined(__linux__) && defined(SYS_process_vm_readv)
    struct { void *base; size_t len; } local = { dst, size }, remote = { (void *)src, size };
    long r = sys6(SYS_process_vm_readv, sys0(SYS_getpid), &local, 1, &remote, 1, 0);
    if (r == (long)size) return 0;
    if (r >= 0) return -14 /* EFAULT */;
    if (r != -1 /* EPERM */ && r != -38 /* ENOSYS */) return r;
#endif
    long fd = sys2(SYS_memfd_create, "bsd-io", 1 /* MFD_CLOEXEC */);
    if (fd < 0) return fd;
    long n = sys4(SYS_pwrite64, fd, src, size, 0);
    if (n == (long)size) n = sys4(SYS_pread64, fd, dst, size, 0);
    sys1(SYS_close, fd);
    if (n < 0) return n;
    return n == (long)size ? 0 : -14 /* EFAULT */;
}

/* Path mapping inspects the string in userspace. Stage it first so a bad
 * guest pointer produces EFAULT rather than faulting the presenter. */
__attribute__((visibility("hidden"))) long lsk_copy_path(char *dst, const char *path, size_t cap) {
    for (size_t i = 0; i < cap; i++) {
        if (lsk_copy_bytes(dst + i, (const void *)((uintptr_t)path + i), 1) < 0) return -14;
        if (!dst[i]) return 0;
    }
    return -36; /* Linux ENAMETOOLONG */
}

#ifdef __linux__
#pragma weak lsk_necp_functional_type
#endif
int lsk_ioctl_m(int fd, unsigned long req, void *arg) __asm__("___ioctl");
int lsk_ioctl_m(int fd, unsigned long req, void *arg) {
    if (req == 0xc0206921 /* Darwin SIOCGIFADDR */ || req == 0xc0206922 /* Darwin SIOCGIFDSTADDR */ ||
        req == 0xc0206923 /* Darwin SIOCGIFBRDADDR */ || req == 0xc0206925 /* Darwin SIOCGIFNETMASK */) {
        if (!arg) return bsd_result(-14 /* EFAULT */);
        struct { char name[16]; uint8_t addr[24]; } lifr = {0};
        long r = lsk_copy_bytes(lifr.name, arg, sizeof(lifr.name));
        if (r < 0) return bsd_result(r);
        unsigned long lreq = req == 0xc0206921 ? 0x8915 /* SIOCGIFADDR */
                           : req == 0xc0206922 ? 0x8917 /* SIOCGIFDSTADDR */
                           : req == 0xc0206923 ? 0x8919 /* SIOCGIFBRDADDR */
                           :                     0x891b /* SIOCGIFNETMASK */;
        r = sys3(SYS_ioctl, fd, lreq, &lifr);
        /* XNU in6_control explicitly rejects AF_INET address ioctls with
         * EINVAL. Linux returns ENOTTY for these on an IPv6 socket. */
        if (r == -25) {
            int domain = 0;
            unsigned len = sizeof(domain);
            if (!sys5(SYS_getsockopt, fd, 1, 39 /* SO_DOMAIN */, &domain, &len) && domain == 10)
                r = -22;
        }
        if (r < 0) return bsd_result(r);
        /* Convert the header in place, preserving the kernel's address bytes. */
        linux_to_darwin_sockaddr(lifr.addr, 16, lifr.addr);
        r = lsk_copy_bytes((uint8_t *)arg + 16, lifr.addr, 16);
        return bsd_result(r);
    }
    if (req == 0xc0206933 /* Darwin SIOCGIFMTU */ || req == 0xc0206911 /* Darwin SIOCGIFFLAGS */) {
        if (!arg) return bsd_result(-14 /* EFAULT */);
        struct { char name[16]; union { int mtu; uint16_t flags; uint8_t pad[24]; } u; } lifr = {0};
        long r = lsk_copy_bytes(lifr.name, arg, sizeof(lifr.name));
        if (r < 0) return bsd_result(r);
        unsigned long lreq = (req == 0xc0206933) ? 0x8921 /* SIOCGIFMTU */ : 0x8913 /* SIOCGIFFLAGS */;
        r = sys3(SYS_ioctl, fd, lreq, &lifr);
        if (r < 0) return bsd_result(r);
        if (req == 0xc0206933) {
            r = lsk_copy_bytes((uint8_t *)arg + 16, &lifr.u.mtu, sizeof(lifr.u.mtu));
        } else {
            uint16_t dflags = (uint16_t)((lifr.u.flags & 0x3ff) | ((lifr.u.flags & 0x1000) ? 0x8000 : 0));
            r = lsk_copy_bytes((uint8_t *)arg + 16, &dflags, sizeof(dflags));
        }
        return bsd_result(r);
    }
    if (req == 0xc02069a0 /* SIOCGIFEXPENSIVE */ || req == 0xc02069cc /* SIOCGIFCONSTRAINED */ ||
        req == 0xc02069da /* SIOCGIFULTRACONSTRAINED */ || req == 0xc02069ad /* SIOCGIFFUNCTIONALTYPE */ ||
        req == 0xc020699d /* SIOCGIFDELEGATE */) {
        /* Path cost/type queries. Answers agree with NECP interface details:
         * cellular is expensive, nothing is (ultra)constrained, no link has
         * a delegate. Unknown interfaces fail like XNU (ENXIO). */
        if (!arg) return bsd_result(-14 /* EFAULT */);
        struct { char name[16]; union { uint16_t flags; uint8_t pad[24]; } u; } lifr = {0};
        long r = lsk_copy_bytes(lifr.name, arg, sizeof(lifr.name));
        if (r < 0) return bsd_result(r);
        lifr.name[15] = 0;
        r = sys3(SYS_ioctl, fd, 0x8913 /* SIOCGIFFLAGS */, &lifr);
        if (r == -19 /* ENODEV */) r = -6 /* ENXIO */;
        if (r < 0) return bsd_result(r);
        uint32_t type = 0;
#ifdef __linux__
        if (lsk_necp_functional_type)
#endif
            type = lsk_necp_functional_type(lifr.name, lifr.u.flags);
        uint32_t value = req == 0xc02069ad ? type : req == 0xc02069a0 ? type == 5 /* CELLULAR */ : 0;
        return bsd_result(lsk_copy_bytes((uint8_t *)arg + 16, &value, sizeof(value)));
    }
    if (req == 0x8004667e) req = 0x5421;      /* FIONBIO */
    else if (req == 0x4004667f) req = 0x541b; /* FIONREAD */
    else if (req == 0x20006601) req = 0x5451; /* FIOCLEX */
    else if (req == 0x20006602) req = 0x5450; /* FIONCLEX */
    else if (req == 0x40047307) req = 0x8905; /* SIOCATMARK */
    else {
        /* Darwin and Linux ioctl numbers differ: an untranslated request
         * reaches Linux verbatim and at best fails. */
        char name[32];
        iosw_gap("syscall", iosw_gap_num(name, sizeof(name), "ioctl.", req, 1), NULL, 0);
    }
    return bsd_result(sys3(SYS_ioctl, fd, req, arg));
}

/* Darwin arm64 puts ioctl's variadic argument on the stack; the private
 * fixed-arity __ioctl syscall entry receives it in x2. */
int lsk_ioctl(int fd, unsigned long req, ...) __asm__("_ioctl");
int lsk_ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    return lsk_ioctl_m(fd, req, arg);
}

long lsk_copy_sockaddr(uint8_t out[128], const void *addr, unsigned len) {
    if (len < 2 || len > 128) return -22;
    long r = lsk_copy_bytes(out, addr, len);
    if (r < 0) return r;
    return darwin_to_linux_sockaddr(out, len, out, 128);
}

/* libinfo can enter through either the public symbol or a syscall alias. */
#ifdef __linux__
#pragma weak dnssd_uds_redirect
#endif
static uint64_t nt_now_us(void) {
    long ts[2] = {0, 0};
    sys3(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, ts, 0);
    return (uint64_t)ts[0] * 1000000ull + (uint64_t)ts[1] / 1000ull;
}

/* trace_fd: the application's descriptor when io_fd is a private pin. */
static int connect_traced(int io_fd, int trace_fd, const void *addr, unsigned int len) {
    if (!addr) return bsd_result(sys3(SYS_connect, io_fd, 0, len));
    uint8_t laddr[128];
    long llen = lsk_copy_sockaddr(laddr, addr, len);
    if (llen >= 2 && laddr[0] == 1
#ifdef __linux__
        && dnssd_uds_redirect
#endif
    ) llen = dnssd_uds_redirect(laddr, (unsigned)llen);
    if (llen < 0) return bsd_result(llen);
    uint64_t t0 = nt_on() ? nt_now_us() : 0;
    long r = sys3(SYS_connect, io_fd, laddr, llen);
    if (nt_on()) nt_connect(trace_fd, laddr, (unsigned)llen, r, nt_now_us() - t0);
    return bsd_result(r);
}

int lsk_connect(int fd, const void *addr, unsigned int len) {
    return connect_traced(fd, fd, addr, len);
}

struct darwin_sa_endpoints {
    uint32_t srcif;
    const void *src;
    uint32_t srclen;
    const void *dst;
    uint32_t dstlen;
};

static long socket_bound_index(int fd) {
    int index = 0;
    unsigned len = sizeof(index);
    long r = sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 62 /* SO_BINDTOIFINDEX */, &index, &len);
    if (r < 0) return r;
    return len == sizeof(index) ? index : -5 /* EIO */;
}

/* 23G90 nw_socket_connect (0x181e02b74) sets sae_srcif on a scoped endpoint.
 * XNU's TCP connectx binds the PCB before connecting. Use the socket's own
 * namespace to look up the index: Linux SO_BINDTOIFINDEX alone accepts
 * nonexistent positive indices, and the 11.1.3 qemu-user setter doesn't
 * forward it. SO_BINDTODEVICE is forwarded and enforces the route. */
long lsk_bind_socket_interface(int fd, uint32_t index) {
    if (!index) return sys5(SYS_setsockopt, fd, 1, 25, "", 1);
    struct { char name[16]; int32_t index; uint8_t pad[20]; } ifreq = {.index = (int32_t)index};
    long r = sys3(SYS_ioctl, fd, 0x8910 /* SIOCGIFNAME */, &ifreq);
    if (r < 0) return r == -19 /* ENODEV */ ? -6 /* ENXIO */ : r;

    /* Linux can require CAP_NET_RAW to change an existing binding, even
     * when the requested device is the same. A matching bind is sufficient. */
    r = socket_bound_index(fd);
    if (r < 0) return r;
    if ((uint32_t)r == index) return 0;
    r = sys5(SYS_setsockopt, fd, 1 /* SOL_SOCKET */, 25 /* SO_BINDTODEVICE */, ifreq.name, sizeof(ifreq.name));
    if (r < 0) return r == -19 ? -6 : r;

    /* A rename/replacement between name lookup and bind must not connect on
     * the wrong interface. Read the index actually retained by the socket. */
    r = socket_bound_index(fd);
    if (r < 0) return r;
    return (uint32_t)r == index ? 0 : -6;
}

int lsk_connectx(int fd, const struct darwin_sa_endpoints *endpoints, uint32_t assoc,
                 unsigned int flags, const void *iov, unsigned int iovcnt,
                 size_t *written, uint32_t *connid) __asm__("_connectx");
int lsk_connectx(int fd, const struct darwin_sa_endpoints *endpoints, uint32_t assoc,
                 unsigned int flags, const void *iov, unsigned int iovcnt,
                 size_t *written, uint32_t *connid) {
    struct darwin_sa_endpoints ep;
    long ret = lsk_copy_bytes(&ep, endpoints, sizeof(ep));
    if (ret < 0) return bsd_result(ret);
    if (assoc || (flags & ~7u) || iov || iovcnt || written || connid) {
        if (nt_on()) nt_note(fd, "connectx-rejected", (long)flags, (long)iovcnt | (written ? 0x10000 : 0) | (connid ? 0x20000 : 0));
        return bsd_result(-95 /* EOPNOTSUPP */);
    }
    uint8_t dst[28];
    if (ep.dstlen < 2 || ep.dstlen > sizeof(dst)) return bsd_result(-22 /* EINVAL */);
    ret = lsk_copy_bytes(dst, ep.dst, ep.dstlen);
    if (ret < 0) return bsd_result(ret);
    if (dst[1] != 2 && dst[1] != 30) return bsd_result(-97 /* EAFNOSUPPORT */);
    if (ep.dstlen != (dst[1] == 2 ? 16u : 28u)) return bsd_result(-22);
    if (!ep.src && ep.srclen) return bsd_result(-22);
    uint8_t src[128];
    if (ep.src) {
        if (ep.srclen != ep.dstlen) return bsd_result(-22);
        ret = lsk_copy_sockaddr(src, ep.src, ep.srclen);
        if (ret < 0) return bsd_result(ret);
        if (src[0] != darwin_to_linux_af(dst[1])) return bsd_result(-97);
    }
    if (!ep.srcif && !ep.src) return lsk_connect(fd, dst, ep.dstlen);

    /* Bind and connect the same open file even if the caller closes/reuses fd. */
    int pin = (int)sys3(SYS_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
    if (pin < 0) return bsd_result(pin);
    ret = ep.srcif ? lsk_bind_socket_interface(pin, ep.srcif) : 0;
    if (!ret && ep.src) ret = sys3(SYS_bind, pin, src, ep.srclen);
    int result = ret < 0 ? bsd_result(ret) : connect_traced(pin, fd, dst, ep.dstlen);
    sys1(SYS_close, pin);
    return result;
}

#ifndef SYS_sendfile
#define SYS_sendfile 71
#endif

struct darwin_sf_iovec {
    void  *iov_base;
    size_t iov_len;
};

struct darwin_sf_hdtr {
    struct darwin_sf_iovec *headers;  /* offset  0, size 8 */
    int32_t                 hdr_cnt;  /* offset  8, size 4 (+4 pad) */
    struct darwin_sf_iovec *trailers; /* offset 16, size 8 */
    int32_t                 trl_cnt;  /* offset 24, size 4 (+4 pad) */
};
_Static_assert(sizeof(struct darwin_sf_hdtr) == 32u, "Darwin LP64 struct sf_hdtr");

static long sendfile_send_buf(int s, const uint8_t *buf, size_t n, int64_t *total_sent) {
    size_t off = 0;
    while (off < n) {
        long r = sys6(SYS_sendto, s, (long)(buf + off), n - off, 0x4000 /* MSG_NOSIGNAL */, 0, 0);
        if (r < 0) return r;
        if (r == 0) break;
        off += (size_t)r;
        *total_sent += r;
    }
    return 0;
}

static long sendfile_send_iovs(int s, const struct darwin_sf_iovec *iovs, int32_t cnt,
                               int64_t max_total, int64_t *total_sent) {
    for (int32_t i = 0; i < cnt; i++) {
        struct darwin_sf_iovec iov;
        long r = lsk_copy_bytes(&iov, iovs + i, sizeof(iov));
        if (r < 0) return r;
        if (iov.iov_len == 0) continue;
        size_t want = iov.iov_len;
        if (max_total > 0) {
            if (*total_sent >= max_total) break;
            size_t rem = (size_t)(max_total - *total_sent);
            if (want > rem) want = rem;
        }
        size_t off = 0;
        while (off < want) {
            uint8_t chunk[8192];
            size_t step = want - off;
            if (step > sizeof(chunk)) step = sizeof(chunk);
            r = lsk_copy_bytes(chunk, (const uint8_t *)iov.iov_base + off, step);
            if (r < 0) return r;
            r = sendfile_send_buf(s, chunk, step, total_sent);
            if (r < 0) return r;
            off += step;
        }
    }
    return 0;
}

/* Darwin 6-arg sendfile(2): returns 0 on success (NOT byte count), -1 + errno on error;
 * always writes total bytes sent into *len (including headers/trailers). */
int lsk_sendfile(int fd, int s, int64_t offset, int64_t *len,
                 struct darwin_sf_hdtr *hdtr, int flags) __asm__("_sendfile");
int lsk_sendfile(int fd, int s, int64_t offset, int64_t *len,
                 struct darwin_sf_hdtr *hdtr, int flags) {
    if (offset < 0 || !len || (flags & ~(0x10 | 0x20))) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    int64_t req_len = 0;
    long ret = lsk_copy_bytes(&req_len, len, sizeof(req_len));
    if (ret < 0) return bsd_result(ret);
    if (req_len < 0) {
        set_errno(22 /* EINVAL */);
        return -1;
    }

    int sock_type = 0;
    uint32_t optlen = sizeof(sock_type);
    ret = sys5(SYS_getsockopt, s, 1 /* SOL_SOCKET */, 3 /* SO_TYPE */,
               (long)&sock_type, (long)&optlen);
    if (ret < 0) return bsd_result(ret);

    struct darwin_sf_hdtr h = {0};
    if (hdtr) {
        ret = lsk_copy_bytes(&h, hdtr, sizeof(h));
        if (ret < 0) return bsd_result(ret);
        if (h.hdr_cnt < 0 || h.trl_cnt < 0 ||
            (h.hdr_cnt > 0 && !h.headers) ||
            (h.trl_cnt > 0 && !h.trailers)) {
            set_errno(22 /* EINVAL */);
            return -1;
        }
    }

    int64_t total_sent = 0;
    long err = 0;

    /* Phase 1: headers (counted against req_len when req_len > 0). */
    if (hdtr && h.hdr_cnt > 0) {
        err = sendfile_send_iovs(s, h.headers, h.hdr_cnt, req_len, &total_sent);
        if (err < 0) goto done;
    }

    /* Phase 2: file body via Linux SYS_sendfile with pread64+sendto fallback. */
    if (req_len == 0 || total_sent < req_len) {
        int64_t cur_off = offset;
        int use_fallback = 0;
        for (;;) {
            size_t chunk = (req_len > 0) ? (size_t)(req_len - total_sent) : (64u * 1024u);
            if (chunk == 0) break;
            if (!use_fallback) {
                long r = sys4(SYS_sendfile, s, fd, (long)&cur_off, chunk);
                if (r > 0) {
                    total_sent += r;
                    continue;
                }
                if (r == 0) break;
                if (r == -22 /* EINVAL */ || r == -38 /* ENOSYS */) {
                    use_fallback = 1;
                } else {
                    err = r;
                    goto done;
                }
            }
            uint8_t buf[16384];
            size_t want = chunk < sizeof(buf) ? chunk : sizeof(buf);
            long nr = sys4(SYS_pread64, fd, (long)buf, want, cur_off);
            if (nr < 0) { err = nr; goto done; }
            if (nr == 0) break;
            long sr = sendfile_send_buf(s, buf, (size_t)nr, &total_sent);
            if (sr < 0) { err = sr; goto done; }
            cur_off += nr;
        }
    }

    /* Phase 3: trailers. */
    if (hdtr && h.trl_cnt > 0) {
        err = sendfile_send_iovs(s, h.trailers, h.trl_cnt, 0, &total_sent);
        if (err < 0) goto done;
    }

done:
    ret = lsk_copy_bytes(len, &total_sent, sizeof(total_sent));
    if (err < 0) return bsd_result(err);
    if (ret < 0) return bsd_result(ret);
    return 0;
}
