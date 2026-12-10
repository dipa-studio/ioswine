/* In-process DNSServiceGetAddrInfo for 23G90. No calls into the guest resolver,
 * bionic, libdispatch, or libc TLS from the guest-side worker threads. */
#include "dnssd.h"
#include "lsk_klock.h"
#include "iflist.h"
#include "launchd.h"
#include "net_trace.h"
#ifdef __linux__
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <pthread.h>
static long dns_raw(long r) {
    return r == -1 ? -errno : r;
}
#define io(n, a, b, c, d, e, f)                                                                            \
    dns_raw(syscall(SYS_##n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f)))
#else
#include "linux.h"
#define io(n, a, b, c, d, e, f)                                                                            \
    sys6(SYS_##n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#endif

#define memcopy __builtin_memcpy
extern void *memset(void *, int, size_t); /* hidden freestanding lsk_mem.c on Darwin */
#define memzero(p, n) memset(p, 0, n)
#define equal(p, q, n) (!__builtin_memcmp(p, q, n))
enum {
    L_INET = 2,
    L_INET6 = 10,
    L_STREAM = 1,
    L_DGRAM = 2,
    L_NONBLOCK = 0x800,
    L_CLOEXEC = 0x80000,
    DNS_PACKET = 65535,
    MAX_CNAME = 12,
    MAX_SERVERS = 3,
    WORKERS = 8,
    UDS_WORKERS = 8, /* legacy libinfo lookups resolved off the UDS pump */
    UDS_JOBS = 32,
    /* mDNSResponder DEFAULT_UDNS_TIMEOUT. On Android netd owns retries and
     * always answers (address, NODATA or EAI_AGAIN); its first retry comes
     * after a 5 s per-try timeout, so a 5 s deadline here discarded exactly
     * the answers that needed one retransmission. */
    PROXY_TIMEOUT_MS = 30000,
    DIRECT_TIMEOUT_MS = 5000,
    NEED_TCP = 1,
    FOLLOW = 2
};
struct address {
    uint8_t data[16];
    unsigned size;
};
struct unix_address {
    uint16_t family;
    char path[108];
};
struct deadline {
    int64_t end;
    const unsigned *cancelled;
    uint32_t ifindex, flags;
};
struct linux_time {
    long seconds, ns;
};
struct poll_item {
    int fd;
    short events, revents;
};

static size_t length(const char *p) {
    size_t n = 0;
    while (p[n])
        ++n;
    return n;
}
static int same(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
static int localhost_name(const char *name) {
    size_t len = length(name);
    return same(name, "localhost") || (len > 10 && same(name + len - 10, ".localhost"));
}

/* First four occurrences per rejection site, then powers of two. Keep hostnames,
 * identities, opaque values and control characters out of diagnostic lines. */
static int rejection(unsigned *count, int code, const char *reason, uint64_t value) {
    unsigned n = __atomic_add_fetch(count, 1, __ATOMIC_RELAXED);
    if (n > 4 && (n & (n - 1))) return code;
    char line[128] = "[dnssd] ";
    size_t pos = 8;
    const char *kind = code == DNS_BAD_PARAM ? "bad-param " : code == DNS_DENIED ? "denied "
                     : code == DNS_TRANSIENT ? "transient " : "unsupported ";
    while (*kind) line[pos++] = *kind++;
    while (*reason && pos < 92) {
        char ch = *reason++;
        line[pos++] = ch >= '!' && ch <= '~' ? ch : '_';
    }
    line[pos++] = '='; line[pos++] = '0'; line[pos++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4)
        if (shift == 0 || (value >> shift)) line[pos++] = "0123456789abcdef"[(value >> shift) & 15];
    line[pos++] = '\n';
    io(write, 2, line, pos, 0, 0, 0);
    return code;
}
#define REJECT(code, reason, value) ({ static unsigned hits; rejection(&hits, code, reason, value); })

/* 23G90 resolver policy/metadata. P2P, AWDL, multicast and DNSSEC are not supported. */
#define DNS_POLICY_FLAGS UINT32_C(0x38082000)
/* DenyCellular | DenyExpensive. DenyConstrained (0x2000) is accepted but
 * restricts nothing: no interface is reported constrained (see necp.c). */
#define DNS_COST_FLAGS UINT32_C(0x28000000)
static unsigned be16(const uint8_t *p) {
    return (unsigned)p[0] << 8 | p[1];
}
static uint32_t be32(const uint8_t *p) {
    return (uint32_t)be16(p) << 16 | be16(p + 2);
}
static void put16(uint8_t *p, unsigned v) {
    p[0] = v >> 8;
    p[1] = v;
}
static void wire32(uint8_t *p, uint32_t v) {
    put16(p, v >> 16);
    put16(p + 2, v);
}
static unsigned lower(unsigned c) {
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}
static int label_char(unsigned c) {
    return (lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}
static int normalize(const char *src, size_t n, char out[DNSSD_NAMELEN]) {
    if (n && src[n - 1] == '.')
        --n;
    if (!n || n >= DNSSD_NAMELEN)
        return 0;
    unsigned label = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned c = (uint8_t)src[i];
        if (c == '.') {
            if (!label)
                return 0;
            label = 0;
        } else if (!label_char(c) || ++label > 63)
            return 0;
        out[i] = lower(c);
    }
    out[n] = 0;
    return label != 0;
}
static int ipv4(const char *s, uint8_t *out) {
    for (unsigned i = 0; i < 4; i++) {
        unsigned v = 0, n = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s++ - '0');
            if (++n > 3 || v > 255)
                return 0;
        }
        if (!n || (i < 3 && *s++ != '.'))
            return 0;
        out[i] = v;
    }
    return !*s;
}
static int ip_address(const char *s, struct address *a) {
    if (ipv4(s, a->data)) {
        a->size = 4;
        return 1;
    }
    unsigned used = 0;
    int gap = -1;
    if (s[0] == ':' && s[1] == ':') {
        gap = 0;
        s += 2;
    }
    while (*s) {
        const char *start = s;
        unsigned v = 0, n = 0;
        while (1) {
            unsigned c = lower((uint8_t)*s), digit;
            if (c >= '0' && c <= '9')
                digit = c - '0';
            else if (c >= 'a' && c <= 'f')
                digit = c - 'a' + 10;
            else
                break;
            if (++n > 4)
                return 0;
            v = (v << 4) | digit;
            ++s;
        }
        if (!n || used > 14)
            return 0;
        if (*s == '.') {
            if (used > 12 || !ipv4(start, a->data + used))
                return 0;
            used += 4;
            break;
        }
        put16(a->data + used, v);
        used += 2;
        if (!*s)
            break;
        if (*s++ != ':')
            return 0;
        if (*s == ':') {
            if (gap >= 0)
                return 0;
            gap = (int)used;
            ++s;
        } else if (!*s)
            return 0;
    }
    if (gap >= 0) {
        if (used >= 16)
            return 0;
        for (unsigned i = used; i > (unsigned)gap; --i)
            a->data[i - 1 + 16 - used] = a->data[i - 1];
        memzero(a->data + gap, 16 - used);
    } else if (used != 16)
        return 0;
    a->size = 16;
    return 1;
}

static int64_t now_ms(void) {
    struct linux_time t;
    if (io(clock_gettime, 1, &t, 0, 0, 0, 0) < 0)
        return -1;
    return t.seconds * 1000 + t.ns / 1000000;
}

/* Opt-in network trace of one finished lookup (net_trace.h). */
static void trace_lookup(const char *via, const struct dnssd_request *q, const struct dnssd_answer *a, int error,
                         int64_t started) {
    uint8_t addrs[3][16], alen[3];
    unsigned n = 0;
    for (unsigned i = 0; a && !error && i < a->count && n < 3; i++) {
        const struct dnssd_record *r = &a->records[i];
        if (r->error || (r->type != 1 && r->type != 28)) continue;
        alen[n] = r->type == 1 ? 4 : 16;
        memcopy(addrs[n], r->data, alen[n]);
        n++;
    }
    int64_t ms = now_ms() - started;
    nt_dns(via, q->name, q->protocols == 1 ? 1 : q->protocols == 2 ? 28 : 0, n, (const uint8_t (*)[16])addrs, alen,
           error, ms < 0 ? 0 : (uint64_t)ms);
}
static int android_host(void) {
    long r = io(faccessat, -100, "/system/bin/linker64", 0, 0, 0, 0);
    /* If security policy denies the probe, do not switch to direct unicast. */
    return r != -2 /* ENOENT */ && r != -20 /* ENOTDIR */;
}
static int remaining(const struct deadline *d) {
    if (d->cancelled && __atomic_load_n(d->cancelled, __ATOMIC_ACQUIRE))
        return DNS_BAD_REF;
    int64_t now = now_ms();
    if (now < 0)
        return DNS_TRANSIENT;
    return now < d->end ? (int)(d->end - now) : DNS_TIMEOUT;
}
static int wait_io(int fd, short events, const struct deadline *d) {
    for (;;) {
        int ms = remaining(d);
        if (ms < 0)
            return ms;
        if (ms > 50)
            ms = 50; /* cancellation without closing a reused fd from another thread */
        struct linux_time timeout = {0, ms * 1000000L};
        struct poll_item p = {fd, events, 0};
        long r = io(ppoll, &p, 1, &timeout, 0, 8, 0);
        if (r > 0)
            return 0; /* the caller checks the actual socket operation */
        if (r < 0 && r != -4)
            return DNS_TRANSIENT;
    }
}
static int connect_to(int fd, const void *sa, unsigned n, const struct deadline *d) {
    long r = io(connect, fd, sa, n, 0, 0, 0);
    if (r == -115 || r == -4 || r == -11) {
        int e = wait_io(fd, 4, d);
        if (e)
            return e;
        int err;
        unsigned size = sizeof(err);
        r = io(getsockopt, fd, 1, 4, &err, &size, 0);
        if (!r)
            r = -err;
    }
    if (r == -13 || r == -1)
        return REJECT(DNS_DENIED, "connect-errno", -r);
    return r ? DNS_TRANSIENT : 0;
}
static int transfer(int fd, void *buf, size_t len, int writing, const struct deadline *d) {
    uint8_t *p = buf;
    while (len) {
        int e = wait_io(fd, writing ? 4 : 1, d);
        if (e)
            return e;
        long n = writing ? io(sendto, fd, p, len, 0x4000, 0, 0) : io(recvfrom, fd, p, len, 0, 0, 0);
        if (n == -4 || n == -11)
            continue;
        if (n <= 0)
            return DNS_TRANSIENT;
        p += n;
        len -= n;
    }
    return 0;
}
static int socket_fd(int family, int type) {
    return io(socket, family, type | L_CLOEXEC | L_NONBLOCK, 0, 0, 0, 0);
}
static void close_fd(int fd) {
    io(close, fd, 0, 0, 0, 0, 0);
}

static int ordinary_link(const char *name) {
    static const char *const prefixes[] = {"wlan", "wl", "wifi", "swlan", "eth", "enp", "eno",
                                          "ens", "enx", "usb", "rndis"};
    for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i)
        if (equal(name, prefixes[i], length(prefixes[i]))) return 1;
    return 0;
}
struct dns_ifreq { char name[16]; union { uint32_t index; uint16_t flags; char pad[24]; } u; };
static long scope_name(int fd, uint32_t index, struct dns_ifreq *req) {
    req->u.index = index;
    return io(ioctl, fd, 0x8910 /* SIOCGIFNAME */, req, 0, 0, 0);
}
static int check_scope(const struct dnssd_request *q) {
    if (!q->ifindex) return 0;
    /* kDNSServiceInterfaceIndexLocalOnly: answered from local records
     * (the hosts file) only, never the network; mDNSResponder reports a
     * name it has no local record for as NoSuchRecord, not Unsupported. */
    if (q->ifindex == UINT32_MAX) return 0;
    int fd = socket_fd(L_INET, L_DGRAM);
    if (fd < 0) return DNS_TRANSIENT;
    struct dns_ifreq req = {0};
    long r = scope_name(fd, q->ifindex, &req);
    if (!r) r = io(ioctl, fd, 0x8913 /* SIOCGIFFLAGS */, &req, 0, 0, 0);
    close_fd(fd);
    if (r || !(req.u.flags & 1)) return REJECT(DNS_UNSUPPORTED, "ifindex", q->ifindex);
    if ((q->flags & DNS_COST_FLAGS) && !(req.u.flags & 8) && !ordinary_link(req.name))
        return REJECT(DNS_DENIED, "interface-policy", q->flags);
    return 0;
}

static int record(struct dnssd_answer *a, const char *name, unsigned type, const uint8_t *ip,
                  uint32_t index, uint32_t protocol, uint32_t ttl, int error) {
    unsigned size = error ? 0 : type == 1 ? 4 : 16;
    for (unsigned i = 0; i < a->count; i++) {
        struct dnssd_record *r = &a->records[i];
        if (r->type == type && r->index == index && r->error == error && same(r->owner, name) &&
            (!size || equal(r->data, ip, size)))
            return 0;
    }
    if (a->count == DNSSD_RECORDS)
        return DNS_NO_MEMORY;
    struct dnssd_record *r = &a->records[a->count++];
    *r = (struct dnssd_record){
        .type = type, .index = index, .ttl = ttl, .protocol = protocol, .error = error};
    memcopy(r->owner, name, length(name) + 1);
    if (size)
        memcopy(r->data, ip, size);
    return 0;
}

/* Walk the actual NET_RT_IFLIST snapshot from iflist.c (same encoder as the
 * guest's getifaddrs). Never export a guessed loopback index or force a remote
 * unicast DNS address onto the DNS server's egress interface. */
static int interface_index(const struct address *ip, int loopback) {
    const int mib[] = {4, 17, 0, 0, 3, 0};
    uint8_t data[32768];
    size_t n = sizeof(data);
    if (lsk_net_sysctl(mib, 6, data, &n, 0, 0))
        return 0;
    unsigned flags = 0;
    for (size_t off = 0; off + 16 <= n;) {
        const uint8_t *p = data + off;
        uint16_t size, index;
        memcopy(&size, p, 2);
        memcopy(&index, p + 12, 2);
        if (size < 16 || size > n - off)
            return 0;
        if (p[3] == 14)
            memcopy(&flags, p + 8, 4);
        if (p[3] == 12 && size > 24 && (flags & 1) && (!loopback || (flags & 8))) {
            unsigned pos = 20 + (p[20] ? (p[20] + 3u) & ~3u : 4);
            unsigned addrlen = ip->size == 4 ? 16 : 28;
            if (pos + addrlen <= size && p[pos] == addrlen && p[pos + 1] == (ip->size == 4 ? 2 : 30) &&
                equal(p + pos + (ip->size == 4 ? 4 : 8), ip->data, ip->size))
                return index;
        }
        off += size;
    }
    return 0;
}

/* Ask the kernel for the source address selected for this destination. A
 * UDP connect does not transmit a packet. Used only for restricted queries. */
static unsigned route_index(const uint8_t *sa, unsigned len) {
    int fd = socket_fd(sa[0], L_DGRAM);
    if (fd < 0) return 0;
    uint8_t local[28]; unsigned size = sizeof(local), index = 0;
    if (!io(connect, fd, sa, len, 0, 0, 0) && !io(getsockname, fd, local, &size, 0, 0, 0) && size == len) {
        struct address ip = {.size = sa[0] == L_INET ? 4u : 16u};
        memcopy(ip.data, local + (ip.size == 4 ? 4 : 8), ip.size);
        index = interface_index(&ip, 0);
    }
    close_fd(fd);
    return index;
}

/* Read configuration a line at a time. Never parse a truncated line or send
 * the name to DNS just because an existing hosts file exceeded a buffer. */
struct lines {
    int fd;
    unsigned pos, end;
    uint8_t buf[1024];
};
static int next_line(struct lines *f, char *out, unsigned cap) {
    unsigned n = 0;
    for (;;) {
        if (f->pos == f->end) {
            long r = io(read, f->fd, f->buf, sizeof(f->buf), 0, 0, 0);
            if (r == -4)
                continue;
            if (r < 0)
                return -1;
            if (!r) {
                out[n] = 0;
                return n != 0;
            }
            f->end = r;
            f->pos = 0;
        }
        char c = f->buf[f->pos++];
        if (c == '\n') {
            out[n] = 0;
            return 1;
        }
        if (!c || n + 1 >= cap)
            return -1;
        out[n++] = c;
    }
}
static char *token(char **cursor) {
    char *p = *cursor;
    while (*p == ' ' || *p == '\t' || *p == '\r')
        ++p;
    if (!*p || *p == '#' || *p == ';')
        return 0;
    char *start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '#' && *p != ';')
        ++p;
    if (*p == '#' || *p == ';')
        *p = 0;
    else if (*p)
        *p++ = 0;
    *cursor = p;
    return start;
}
/* One hosts(5) line: record every address whose aliases name the query. */
static int hosts_line(char *line, const struct dnssd_request *q, struct dnssd_answer *a, int *found, int local) {
    char *p = line, *addr = token(&p), *s;
    char alias[DNSSD_NAMELEN];
    struct address ip;
    if (!addr || !ip_address(addr, &ip))
        return 0;
    while ((s = token(&p))) {
        if (!normalize(s, length(s), alias) || !same(alias, q->name))
            continue;
        *found = 1;
        if (!(q->protocols & (ip.size == 4 ? 1u : 2u)))
            break;
        unsigned index = interface_index(&ip, local);
        if ((local && !index) || (index && q->ifindex && q->ifindex != UINT32_MAX && index != q->ifindex))
            break;
        return record(a, q->name, ip.size == 4 ? 1 : 28, ip.data, index, 0, 0, 0);
    }
    return 0;
}
static int host_delim(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '#' || c == ';';
}
/* Android ad-block hosts files reach ~175k lines (6 MB). Scanning them line by
 * line with a clock read per line cost every lookup most of its 5 s deadline.
 * Map the file and only parse lines where the name occurs as a whole token. */
static int hosts_mapped(int fd, long size, const struct dnssd_request *q, struct dnssd_answer *a, int *found,
                        int local, const struct deadline *d, int *err, int *truncated) {
    long m = io(mmap, 0, size, 1 /* PROT_READ */, 2 /* MAP_PRIVATE */, fd, 0);
    if (m < 0 && m > -4096)
        return 1; /* not handled */
    const uint8_t *b = (const uint8_t *)m;
    const char *name = q->name;
    size_t n = length(name), sz = (size_t)size;
    uint8_t c0 = (uint8_t)name[0];
    char line[4096];
    int e = 0;
    *err = *truncated = 0;
    for (size_t i = 0; n && i + n <= sz && !e; ++i) {
        if ((i & 0xfffff) == 0 && (e = remaining(d)) < 0)
            break;
        e = 0;
        if (lower(b[i]) != c0 || (i && !host_delim(b[i - 1])))
            continue;
        size_t k = 1;
        while (k < n && lower(b[i + k]) == (uint8_t)name[k])
            ++k;
        if (k < n)
            continue;
        size_t t = i + n;
        if (t < sz && b[t] == '.')
            ++t;
        if (t < sz && !host_delim(b[t]))
            continue;
        size_t ls = i, le = i;
        while (ls && b[ls - 1] != '\n')
            --ls;
        while (le < sz && b[le] != '\n')
            ++le;
        if (le - ls >= sizeof(line)) {
            *truncated = 1; /* never parse a truncated line */
            break;
        }
        memcopy(line, b + ls, le - ls);
        line[le - ls] = 0;
        e = hosts_line(line, q, a, found, local);
        i = le;
    }
    io(munmap, m, size, 0, 0, 0, 0);
    *err = e;
    return 0;
}
static int hosts(const char *path, const struct dnssd_request *q, struct dnssd_answer *a, int *found,
                 const struct deadline *d) {
    int local = localhost_name(q->name);
    struct lines f;
    f.pos = f.end = 0;
    f.fd = io(openat, -100, path, L_CLOEXEC | L_NONBLOCK, 0, 0, 0);
    if (f.fd < 0 && f.fd != -2)
        return DNS_TRANSIENT;
    int e = 0, status = 0;
    if (f.fd >= 0) {
        long size = io(lseek, f.fd, 0, 2 /* SEEK_END */, 0, 0, 0);
        int merr = 0, mtrunc = 0;
        if (size > 0 && size <= (64L << 20) && io(lseek, f.fd, 0, 0, 0, 0, 0) == 0 &&
            !hosts_mapped(f.fd, size, q, a, found, local, d, &merr, &mtrunc)) {
            close_fd(f.fd);
            f.fd = -1;
            e = merr;
            status = mtrunc ? -1 : 0;
        } else if (size == 0) {
            close_fd(f.fd);
            f.fd = -1;
        } else {
            io(lseek, f.fd, 0, 0, 0, 0, 0);
        }
    }
    char line[4096];
    while (f.fd >= 0 && (status = next_line(&f, line, sizeof(line))) > 0) {
        if ((e = remaining(d)) < 0)
            break;
        e = hosts_line(line, q, a, found, local);
        if (e)
            break;
    }
    if (f.fd >= 0)
        close_fd(f.fd);
    if (e || status < 0)
        return e ? e : DNS_TRANSIENT;
    if (local) {
        *found = 1; /* RFC 6761 localhost never goes upstream. Verify both addresses. */
        const struct address ips[] = {{{127, 0, 0, 1}, 4}, {{[15] = 1}, 16}};
        for (unsigned i = 0; i < 2; i++)
            if (q->protocols & (1u << i)) {
                unsigned index = interface_index(&ips[i], 1);
                if (index && (!q->ifindex || q->ifindex == UINT32_MAX || q->ifindex == index) &&
                    (e = record(a, q->name, i ? 28 : 1, ips[i].data, index, 0, 0, 0)))
                    return e;
            }
    }
    return 0;
}

static int servers(const char *path, struct address out[MAX_SERVERS], const struct deadline *d) {
    struct lines f;
    f.pos = f.end = 0;
    f.fd = io(openat, -100, path, L_CLOEXEC | L_NONBLOCK, 0, 0, 0);
    if (f.fd < 0)
        return DNS_TRANSIENT;
    unsigned n = 0;
    int status;
    char line[4096];
    while (n < MAX_SERVERS && (status = next_line(&f, line, sizeof(line))) > 0) {
        if ((status = remaining(d)) < 0)
            break;
        char *p = line, *key = token(&p), *v = token(&p);
        if (key && same(key, "nameserver") && v && ip_address(v, &out[n]))
            ++n;
    }
    close_fd(f.fd);
    if (status == DNS_BAD_REF || status == DNS_TIMEOUT) return status;
    return status < 0 || !n ? DNS_TRANSIENT : (int)n;
}

/* A compression pointer may only refer backwards. Bound both expanded name
 * length and pointer hops; advance the caller past the original encoding. */
static int read_name(const uint8_t *p, size_t size, size_t *cursor, char *out) {
    size_t at = *cursor, end = 0, n = 0;
    unsigned hops = 0;
    while (at < size) {
        unsigned c = p[at++];
        if ((c & 0xc0) == 0xc0) {
            if (at == size || ++hops > 32)
                return 0;
            size_t target = ((c & 63) << 8) | p[at++];
            if (target < 12 || target >= at - 2)
                return 0;
            if (!end)
                end = at;
            at = target;
            continue;
        }
        if (!c) {
            out[n] = 0;
            *cursor = end ? end : at;
            return 1;
        }
        if (c > 63 || c > size - at || n + (n != 0) + c >= DNSSD_NAMELEN)
            return 0;
        if (n)
            out[n++] = '.';
        for (unsigned i = 0; i < c; i++) {
            if (!label_char(p[at]))
                return 0;
            out[n++] = lower(p[at++]);
        }
    }
    return 0;
}
static size_t question(uint8_t *p, unsigned id, const char *name, unsigned type) {
    memzero(p, 12);
    put16(p, id);
    p[2] = 1;
    p[5] = 1;
    size_t pos = 12;
    while (*name) {
        size_t start = pos++;
        while (*name && *name != '.')
            p[pos++] = *name++;
        p[start] = pos - start - 1;
        if (*name)
            ++name;
    }
    p[pos++] = 0;
    put16(p + pos, type);
    put16(p + pos + 2, 1);
    return pos + 4;
}
struct rr {
    char owner[DNSSD_NAMELEN], alias[DNSSD_NAMELEN];
    uint16_t type, offset;
    uint32_t ttl;
};
struct cname_chain {
    char names[MAX_CNAME + 1][DNSSD_NAMELEN];
    unsigned depth;
};
static int parse_dns(const uint8_t *p, size_t size, unsigned id, struct cname_chain *chain, unsigned type,
                     unsigned transport, struct dnssd_answer *a) {
    if (size < 12 || be16(p) != id || (p[2] & 0xf8) != 0x80 || (p[3] & 0x40) || be16(p + 4) != 1)
        return DNS_TRANSIENT;
    size_t at = 12;
    char owner[DNSSD_NAMELEN];
    unsigned initial_depth = chain->depth;
    if (!read_name(p, size, &at, owner) || !same(chain->names[initial_depth], owner) || at + 4 > size ||
        be16(p + at) != type || be16(p + at + 2) != 1)
        return DNS_TRANSIENT;
    at += 4;
    if (p[2] & 2)
        return NEED_TCP;
    unsigned answers = be16(p + 6), total = answers + be16(p + 8) + be16(p + 10);
    struct rr records[DNSSD_RECORDS];
    unsigned used = 0;
    for (unsigned i = 0; i < total; i++) {
        if (!read_name(p, size, &at, owner) || at + 10 > size)
            return DNS_TRANSIENT;
        unsigned rt = be16(p + at), cls = be16(p + at + 2), len = be16(p + at + 8);
        uint32_t ttl = be32(p + at + 4);
        at += 10;
        if (len > size - at)
            return DNS_TRANSIENT;
        if (i < answers && cls == 1 && (rt == type || rt == 5)) {
            if (used == DNSSD_RECORDS)
                return DNS_NO_MEMORY;
            struct rr *r = &records[used++];
            r->type = rt;
            r->offset = at;
            r->ttl = ttl;
            memcopy(r->owner, owner, length(owner) + 1);
            if (rt == 5) {
                size_t next = at;
                if (!read_name(p, size, &next, r->alias) || !r->alias[0] || next != at + len)
                    return DNS_TRANSIENT;
            } else if (len != (type == 1 ? 4u : 16u))
                return DNS_TRANSIENT;
        }
        at += len;
    }
    if (at != size)
        return DNS_TRANSIENT;
    switch (p[3] & 15) {
    case 3:
        return DNS_NO_RECORD;
    case 5:
        return REJECT(DNS_DENIED, "rcode", 5);
    case 0:
        break;
    default:
        return DNS_TRANSIENT;
    }
    /* Only follow the answer section's chain rooted at this question. Never
     * accept additional-section glue or unrelated address records. */
    for (;;) {
        const char *name = chain->names[chain->depth];
        const char *alias = 0;
        int matched = 0;
        for (unsigned i = 0; i < used; i++) {
            struct rr *r = &records[i];
            if (!same(r->owner, name))
                continue;
            if (r->type == 5) {
                if (matched || (alias && !same(alias, r->alias)))
                    return DNS_TRANSIENT;
                alias = r->alias;
            } else {
                if (alias)
                    return DNS_TRANSIENT;
                int e = record(a, name, type, p + r->offset, 0, transport, r->ttl, 0);
                if (e)
                    return e;
                matched = 1;
            }
        }
        if (matched)
            return 0;
        if (!alias)
            return chain->depth != initial_depth ? FOLLOW : DNS_NO_RECORD;
        if (chain->depth == MAX_CNAME) return DNS_TRANSIENT;
        for (unsigned i = 0; i <= chain->depth; i++)
            if (same(chain->names[i], alias)) return DNS_TRANSIENT;
        memcopy(chain->names[++chain->depth], alias, length(alias) + 1);
    }
}
static int exchange(const struct address *server, unsigned port, const char *name, unsigned type,
                    unsigned id, int tcp, uint8_t *reply, const struct deadline *d) {
    uint8_t sa[28] = {0};
    sa[0] = server->size == 4 ? L_INET : L_INET6;
    put16(sa + 2, port);
    memcopy(sa + (server->size == 4 ? 4 : 8), server->data, server->size);
    int fd = socket_fd(sa[0], tcp ? L_STREAM : L_DGRAM);
    if (fd < 0)
        return DNS_TRANSIENT;
    int e = 0;
    uint32_t index = d->ifindex;
    if (!index && (d->flags & DNS_COST_FLAGS)) {
        index = route_index(sa, server->size == 4 ? 16 : 28);
        struct dnssd_request scope = {.ifindex = index, .flags = d->flags};
        e = index ? check_scope(&scope) : REJECT(DNS_DENIED, "resolver-route", d->flags);
    }
    if (!e && index) {
        struct dns_ifreq req = {0};
        uint32_t bound = 0, len = sizeof(bound);
        if (scope_name(fd, index, &req) ||
            io(setsockopt, fd, 1, 25 /* SO_BINDTODEVICE */, req.name, sizeof(req.name), 0) ||
            io(getsockopt, fd, 1, 62 /* SO_BINDTOIFINDEX */, &bound, &len, 0) || bound != index)
            e = REJECT(DNS_DENIED, "bind-ifindex", index);
    }
    if (!e) e = connect_to(fd, sa, server->size == 4 ? 16 : 28, d);
    uint8_t wire[274];
    size_t n = question(wire + 2, id, name, type);
    if (!e && tcp) {
        put16(wire, n);
        e = transfer(fd, wire, n + 2, 1, d);
        if (!e)
            e = transfer(fd, wire, 2, 0, d);
        if (!e)
            n = be16(wire);
        if (!e && (n < 12 || n > DNS_PACKET))
            e = DNS_TRANSIENT;
        if (!e)
            e = transfer(fd, reply, n, 0, d);
    } else if (!e) {
        long sent = io(sendto, fd, wire + 2, n, 0, 0, 0);
        if (sent != (long)n)
            e = DNS_TRANSIENT;
        while (!e) {
            e = wait_io(fd, 1, d);
            if (e)
                break;
            long got = io(recvfrom, fd, reply, DNS_PACKET, 0x20 /* MSG_TRUNC */, 0, 0);
            if (got == -4 || got == -11)
                continue;
            if (got < 0 || got > DNS_PACKET) {
                e = DNS_TRANSIENT;
                break;
            }
            if (got < 2 || be16(reply) != id)
                continue;
            n = got;
            break;
        }
    }
    close_fd(fd);
    return e ? e : (int)n;
}
static int resolve_type(const struct address *ns, unsigned count, unsigned port, const char *host,
                        unsigned type, struct dnssd_answer *a, const struct deadline *d) {
    struct cname_chain chain;
    chain.depth = 0;
    memcopy(chain.names[0], host, length(host) + 1);
    uint8_t packet[DNS_PACKET];
    for (;;) {
        int status = DNS_TRANSIENT;
        for (unsigned i = 0; i < count; i++) {
            int left = remaining(d);
            if (left < 0)
                return left;
            struct deadline attempt = *d;
            attempt.end -= left - left / (count - i);
            uint16_t id;
            if (io(getrandom, &id, sizeof(id), 0, 0, 0, 0) != sizeof(id))
                return DNS_TRANSIENT;
            unsigned depth = chain.depth;
            unsigned before = a->count;
            for (unsigned tcp = 0; tcp < 2; tcp++) {
                int n = exchange(ns + i, port, chain.names[depth], type, id, tcp, packet, &attempt);
                if (n < 0) {
                    status = n;
                    break;
                }
                status = parse_dns(packet, n, id, &chain, type, tcp ? 2 : 1, a);
                if (status != NEED_TCP)
                    break;
            }
            if (!status || status == DNS_NO_RECORD || status == DNS_BAD_REF || status == DNS_DENIED)
                return status;
            a->count = before;
            if (status == FOLLOW) break;
            chain.depth = depth; /* Retry the same question at the next server. */
        }
        if (status != FOLLOW)
            return status > 0 ? DNS_TRANSIENT : status;
    }
}

static int read_word(int fd, uint32_t *word, const struct deadline *d) {
    uint8_t b[4];
    int e = transfer(fd, b, sizeof(b), 0, d);
    if (!e)
        *word = be32(b);
    return e;
}
/* AOSP RouteController installs an explicitly-selected fwmark rule for
 * each network, targeting the interface's global table (1000 + ifindex).
 * dnsproxyd expects the low 16-bit netId, never a Linux interface index. */
struct rule_header { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };
static int rule_netid(const uint8_t *msg, size_t size, uint32_t table, unsigned *out) {
    if (size < 28) return 0;
    if (msg[23] != 1 /* FR_ACT_TO_TBL */) return 1;
    uint32_t target = msg[20], mark = 0, mask = 0;
    for (size_t pos = 28; pos < size;) {
        uint16_t len, type;
        if (size - pos < 4) return 0;
        memcopy(&len, msg + pos, 2);
        memcopy(&type, msg + pos + 2, 2);
        if (len < 4 || len > size - pos) return 0;
        if (len == 8) {
            if (type == 15) memcopy(&target, msg + pos + 4, 4); /* FRA_TABLE */
            if (type == 10) memcopy(&mark, msg + pos + 4, 4);   /* FRA_FWMARK */
            if (type == 16) memcopy(&mask, msg + pos + 4, 4);   /* FRA_FWMASK */
        }
        pos += (len + 3u) & ~3u;
    }
    if (target == table && (mask & 0x1ffff) == 0x1ffff && (mark & 0x10000)) {
        unsigned netid = mark & 0xffff;
        if (!netid || (*out && *out != netid)) return 0;
        *out = netid;
    }
    return 1;
}
static int scoped_netid(uint32_t index, unsigned *netid, const struct deadline *d) {
    struct { struct rule_header h; uint8_t rule[12]; } request = {
        .h = {sizeof(request), 34 /* RTM_GETRULE */, 0x301 /* REQUEST|DUMP */, 1, 0}, .rule = {L_INET}};
    struct { uint16_t family, pad; uint32_t pid, groups; } kernel = {.family = 16};
    int fd = socket_fd(16 /* AF_NETLINK */, L_DGRAM);
    if (fd < 0) return REJECT(DNS_UNSUPPORTED, "netId-ifindex", index);
    long r = io(sendto, fd, &request, sizeof(request), 0, &kernel, sizeof(kernel));
    int error = DNS_TRANSIENT;
    while (r == sizeof(request)) {
        uint8_t bytes[8192];
        int ready = wait_io(fd, 1, d);
        if (ready) { error = ready; break; }
        uint32_t alen = sizeof(kernel);
        long got = io(recvfrom, fd, bytes, sizeof(bytes), 0x20, &kernel, &alen);
        if (got == -4 || got == -11) continue;
        if (got <= 0 || got > (long)sizeof(bytes) || alen != sizeof(kernel) || kernel.pid) break;
        for (size_t p = 0; p < (size_t)got;) {
            struct rule_header h;
            if ((size_t)got - p < sizeof(h)) goto done;
            memcopy(&h, bytes + p, sizeof(h));
            if (h.seq != 1 || h.len < sizeof(h) || h.len > (size_t)got - p || (h.flags & 16)) goto done;
            if (h.type == 3 /* DONE */) {
                if (h.len >= sizeof(h) + 4) {
                    int32_t status;
                    memcopy(&status, bytes + p + sizeof(h), 4);
                    if (status) goto done;
                }
                error = *netid ? 0 : REJECT(DNS_UNSUPPORTED, "netId-ifindex", index);
                goto done;
            }
            if (h.type != 32 || !rule_netid(bytes + p, h.len, index + 1000, netid)) goto done;
            p += (h.len + 3u) & ~3u;
        }
    }
done:
    close_fd(fd);
    return error;
}
/* AOSP DnsProxyListener::GetAddrInfoHandler / SocketClient::sendBinaryMsg.
 * netId=0 asks for this process UID's selected network, including private DNS. */
static int proxy_lookup(const char *path, const struct dnssd_request *q, struct dnssd_answer *a,
                        const struct deadline *d) {
    struct unix_address sa = {.family = 1};
    size_t plen = length(path);
    if (plen >= sizeof(sa.path))
        return REJECT(DNS_BAD_PARAM, "proxy-path-length", plen);
    unsigned netid = 0;
    if (q->ifindex) {
        int e = scoped_netid(q->ifindex, &netid, d);
        if (e) return e; /* Never fall back to netId 0 for an explicitly scoped query. */
    }
    memcopy(sa.path, path, plen + 1);
    int fd = socket_fd(1, L_STREAM);
    if (fd < 0)
        return DNS_TRANSIENT;
    int e = connect_to(fd, &sa, 3 + plen, d);
    if (e) e = REJECT(e, "proxy-connect", (uint32_t)-e);
    char command[320] = "getaddrinfo ";
    size_t used = length(command);
    memcopy(command + used, q->name, length(q->name));
    used += length(q->name);
    const char *args = q->protocols == 1   ? " ^ 0 2 1 6 "
                       : q->protocols == 2 ? " ^ 0 10 1 6 "
                                           : " ^ 0 0 1 6 ";
    memcopy(command + used, args, length(args));
    used += length(args);
    char digits[5]; unsigned count = 0;
    do { digits[count++] = '0' + netid % 10; netid /= 10; } while (netid);
    while (count) command[used++] = digits[--count];
    command[used++] = 0;
    if (!e)
        e = transfer(fd, command, used, 1, d);
    char code[4];
    if (!e)
        e = transfer(fd, code, 4, 0, d);
    if (!e && equal(code, "401", 4)) {
        uint32_t len = 0;
        int32_t gai = 0;
        e = read_word(fd, &len, d);
        if (!e && len != 4)
            e = DNS_TRANSIENT;
        if (!e)
            e = transfer(fd, &gai, 4, 0, d); /* native endian inside the counted binary error */
        /* bionic EAI_ADDRFAMILY 1, EAI_FAIL 4, EAI_NODATA 7, EAI_NONAME 8: a
         * negative answer (mDNSResponder NoSuchRecord), not a retryable failure.
         * zeus netd answers EAI_FAIL for an AAAA query of a name that only has
         * A records (www.reddit.com, www.speedtest.net); EAI_AGAIN stays transient. */
        if (!e)
            e = gai == 1 || gai == 4 || gai == 7 || gai == 8 ? DNS_NO_RECORD
                                                              : REJECT(DNS_TRANSIENT, "proxy-gai", (uint32_t)gai);
    } else if (!e && !equal(code, "222", 4))
        e = REJECT(DNS_TRANSIENT, "proxy-code", (uint64_t)code[0] << 16 | (uint64_t)code[1] << 8 | (uint8_t)code[2]);
    while (!e) {
        uint32_t more = 0, fields[5];
        e = read_word(fd, &more, d);
        if (e || !more)
            break;
        if (more != 1) {
            e = DNS_TRANSIENT;
            break;
        }
        for (unsigned i = 0; i < 5 && !e; i++)
            e = read_word(fd, fields + i, d);
        if (e)
            break;
        unsigned family = fields[1], len = fields[4];
        if (!((family == L_INET && len == 16 && (q->protocols & 1)) ||
              (family == L_INET6 && len == 28 && (q->protocols & 2)))) {
            e = REJECT(DNS_TRANSIENT, "proxy-record-family", (uint64_t)family << 32 | len);
            break;
        }
        uint8_t addr[28];
        e = transfer(fd, addr, len, 0, d);
        if (e)
            break;
        if (addr[0] != family || addr[1] != 0 || fields[2] != L_STREAM || fields[3] != 6) {
            e = DNS_TRANSIENT;
            break;
        }
        uint32_t canon = 0;
        e = read_word(fd, &canon, d);
        if (e)
            break;
        char owner[DNSSD_NAMELEN];
        memcopy(owner, q->name, length(q->name) + 1);
        if (canon) {
            char text[DNSSD_NAMELEN + 1];
            if (canon > sizeof(text)) {
                e = DNS_TRANSIENT;
                break;
            }
            e = transfer(fd, text, canon, 0, d);
            if (e)
                break;
            if (text[canon - 1] || !normalize(text, canon - 1, owner)) {
                e = DNS_TRANSIENT;
                break;
            }
        }
        uint32_t scope = 0;
        if (family == L_INET6)
            memcopy(&scope, addr + 24, 4);
        e = record(a, owner, family == L_INET ? 1 : 28, addr + (family == L_INET ? 4 : 8), scope, 0, 0, 0);
    }
    close_fd(fd);
    return e;
}

int dnssd_resolve(const struct dnssd_request *q, const struct dnssd_config *cfg, const unsigned *cancelled,
                  struct dnssd_answer *a) {
    a->count = 0;
    size_t len = 0;
    char name[DNSSD_NAMELEN];
    while (len < sizeof(q->name) && q->name[len])
        ++len;
    if (len == sizeof(q->name) || !normalize(q->name, len, name) || !same(q->name, name) ||
        q->protocols > 3)
        return REJECT(DNS_BAD_PARAM, "name-or-protocols", q->protocols);
    struct dnssd_request req = *q;
    if (!req.protocols)
        req.protocols = 3;
    int android = cfg ? cfg->proxy != 0 : android_host();
    const char *hostfile = cfg && cfg->hosts ? cfg->hosts : android ? "/system/etc/hosts" : "/etc/hosts";
    unsigned timeout = cfg && cfg->timeout_ms ? cfg->timeout_ms : android ? PROXY_TIMEOUT_MS : DIRECT_TIMEOUT_MS;
    if (timeout > 60000 || (cfg && cfg->dns_port > 65535))
        return REJECT(DNS_BAD_PARAM, "timeout-or-port", timeout);
    int scope_error = check_scope(q);
    if (scope_error) return scope_error;
    struct deadline d = {now_ms() + timeout, cancelled, q->ifindex, q->flags};
    int time_left = remaining(&d);
    if (time_left < 0)
        return time_left;
    int found = 0, e = hosts(hostfile, &req, a, &found, &d);
    unsigned incomplete = 0;
    if (!e && !found && !q->cache_only && q->ifindex != UINT32_MAX) {
        if (android) {
            if (q->prohibit_encrypted) return REJECT(DNS_UNSUPPORTED, "prohibit_encrypted_dns", 1);
            if (!req.ifindex && (req.flags & DNS_COST_FLAGS)) {
                const uint8_t v4[16] = {L_INET, 0, 0, 53, 192, 0, 2, 1};
                const uint8_t v6[28] = {L_INET6, 0, 0, 53, [8] = 0x20, 1, 0x0d, 0xb8, [23] = 1};
                req.ifindex = route_index(v4, sizeof(v4));
                if (!req.ifindex) req.ifindex = route_index(v6, sizeof(v6));
                if (!req.ifindex) return REJECT(DNS_DENIED, "default-route", req.flags);
                int restriction = check_scope(&req);
                if (restriction) return restriction;
            }
            e = proxy_lookup(cfg ? cfg->proxy : "/dev/socket/dnsproxyd", &req, a, &d);
            if (e == DNS_NO_RECORD)
                e = 0; /* emit typed negatives below */
        } else {
            /* .local is multicast, not the default unicast resolver's namespace. */
            if (same(name, "local") || (len >= 6 && same(name + len - 6, ".local")))
                return REJECT(DNS_UNSUPPORTED, "multicast-local", 0);
            struct address ns[MAX_SERVERS];
            int n = servers(cfg && cfg->resolv ? cfg->resolv : "/etc/resolv.conf", ns, &d);
            if (n < 0)
                return n;
            int failure = 0;
            for (unsigned i = 0; i < 2; i++)
                if (req.protocols & (1u << i)) {
                    struct deadline family = d;
                    int left = remaining(&d);
                    if (i == 0 && req.protocols == 3 && left > 1)
                        family.end -= left / 2;
                    int r = resolve_type(ns, n, cfg && cfg->dns_port ? cfg->dns_port : 53, name, i ? 28 : 1,
                                         a, &family);
                    if (r == DNS_BAD_REF) {
                        a->count = 0;
                        return r;
                    }
                    if (r && r != DNS_NO_RECORD) {
                        incomplete |= 1u << i;
                        failure = r;
                    }
                }
            if (!a->count)
                e = failure;
        }
    }
    if (e) {
        a->count = 0;
        return e;
    }
    for (unsigned i = 0; i < 2; i++)
        if ((req.protocols & ~incomplete) & (1u << i)) {
            unsigned type = i ? 28 : 1, j = 0;
            while (j < a->count && a->records[j].type != type)
                ++j;
            if (j == a->count && (e = record(a, name, type, 0, 0, 0, 0, DNS_NO_RECORD))) {
                a->count = 0;
                return e;
            }
        }
    return 0;
}

enum phase { FREE, QUEUED, RUNNING, COMPLETE, SENT };
struct peer {
    mach_port_name_t receive, send;
    uint64_t generation;
};
struct lookup {
    enum phase phase;
    unsigned protocols;
    int error;
    struct dnssd_answer answer;
};
struct job {
    unsigned cancelled, peer_slot;
    uint64_t peer_generation, id;
    int64_t submitted;
    struct dnssd_request request;
    struct lookup lookups[2]; /* separate direct DNS families, or one platform lookup */
};
static struct service {
    struct peer peers[DNSSD_PEERS];
    struct job jobs[DNSSD_JOBS];
    unsigned lock, work_seq, pump_seq, halt, started;
    unsigned tids[WORKERS + 2 + UDS_WORKERS];
    mach_port_name_t listener;
    const struct dnssd_config *config;
    dnssd_send_fn send;
} service;

/* 23G90 libinfo's _mdns_query_start sets base flags 0x15000 (0x19b303090)
 * for DNSServiceQueryRecordWithAttribute. DNSServiceQueryRecordInternal
 * passes op 8 to create_hdr (0x2a4e6a968), once per type on a shared fd.
 * The last body byte carries its synchronous status socket via SCM_RIGHTS. */
enum { UDS_HEADER = 28, UDS_CONNECTION = 1, UDS_QUERY = 8, UDS_CANCEL = 63, UDS_REPLY = 68 };
static int uds_listener = -1;
static int uds_wakeup = -1;
static void lock_jobs(void);
static void unlock_jobs(void);

#ifndef SYS_epoll_ctl
#define SYS_epoll_ctl 21
#define SYS_epoll_pwait 22
#define SYS_eventfd2 19
#endif
struct uds_epoll_event { uint32_t mask; uint64_t ident; }
#ifdef __x86_64__
__attribute__((packed))
#endif
;

int dnssd_uds_active(void) { return __atomic_load_n(&uds_listener, __ATOMIC_ACQUIRE) >= 0; }

long dnssd_uds_redirect(uint8_t addr[128], unsigned len) {
    static const char path[] = "/var/run/mDNSResponder";
    const unsigned end = 2 + sizeof(path) - 1;
    if (len < end || len > sizeof(struct unix_address) || addr[0] != 1 || addr[1] ||
        !equal(addr + 2, path, sizeof(path) - 1) || (len > end && addr[end]) || !dnssd_uds_active()) return len;
    lock_jobs();
    long result = len;
    if (uds_listener >= 0) {
        unsigned size = 128;
        result = io(getsockname, uds_listener, addr, &size, 0, 0, 0);
        if (!result) result = size;
    }
    unlock_jobs();
    return result;
}

/* libinfo registers EVFILT_READ on its shared connection and triggers a
 * per-query EV_CLEAR user event when another thread consumes its answer.
 * Store both watches in the actual kqueue (epoll fd), so dup and close do
 * not leave process-global state keyed by a recycled guest fd. A zero-mask
 * registration of the listener identifies ONLY these private DNS queues. */
static int uds_register_watch(int kq, const struct dnssd_kevent *ch) {
    int listener = uds_listener;
    if (listener < 0) return 0;
    struct uds_epoll_event marker = {0};
    if (ch && ch->filter == -1 && ch->flags == 1 && !ch->udata && ch->ident <= INT32_MAX) {
        struct unix_address peer = {0}, local = {0};
        unsigned p = sizeof(peer), l = sizeof(local);
        if (io(getpeername, ch->ident, &peer, &p, 0, 0, 0) ||
            io(getsockname, listener, &local, &l, 0, 0, 0) || p != l || p > sizeof(peer) || !equal(&peer, &local, p))
            return 0;
        struct uds_epoll_event read = {1, ch->ident};
        long r = io(epoll_ctl, kq, 1, ch->ident, &read, 0, 0);
        if (r < 0 && r != -17) return (int)r;
        r = io(epoll_ctl, kq, 1, listener, &marker, 0, 0);
        if (r < 0 && r != -17) return (int)r;
    } else {
        if (io(epoll_ctl, kq, 3, listener, &marker, 0, 0) < 0) return 0;
        if (ch && ch->filter == -10 && (ch->fflags & 0x01000000) && !ch->udata) {
            /* An always-readable eventfd plus ONESHOT coalesces triggers;
             * rearming it on this epoll queue never wakes a different one. */
            struct uds_epoll_event wake = {0x40000001, (UINT64_C(1) << 63) | ch->ident};
            long r = io(epoll_ctl, kq, 3, uds_wakeup, &wake, 0, 0);
            if (r == -2) r = io(epoll_ctl, kq, 1, uds_wakeup, &wake, 0, 0);
            if (r < 0 && r != -17) return (int)r;
        }
    }
    return 1;
}

int dnssd_uds_kevent_ex(int kq, const struct dnssd_kevent *ch, struct dnssd_kevent *ev,
                        const int64_t ts[2], int *claimed) {
    if (claimed) *claimed = 0;
    if (!dnssd_uds_active()) return 0;
    lock_jobs(); /* Keep the listener and wakeup fds alive through epoll_ctl. */
    int registered = uds_register_watch(kq, ch);
    unlock_jobs();
    if (registered == 0) return 0;
    if (claimed) *claimed = 1;
    if (registered < 0) return registered;
    if (!ev) return 0;
    if (ts && (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000)) return -22;
    struct poll_item queue = {kq, 1, 0};
    long r = io(ppoll, &queue, 1, ts, 0, 8, 0);
    if (r <= 0) return (int)r;
    struct uds_epoll_event ready;
    r = io(epoll_pwait, kq, &ready, 1, 0, 0, 8);
    if (r == 1) {
        *ev = (struct dnssd_kevent){.ident = ready.ident & INT64_MAX, .filter = ready.ident >> 63 ? -10 : -1};
        if (ev->filter == -1) {
            int bytes = 0;
            io(ioctl, ev->ident, 0x541b /* FIONREAD */, &bytes, 0, 0, 0);
            ev->data = bytes;
            if (ready.mask & 16) ev->flags = 0x8000; /* EV_EOF */
        }
    }
    return (int)r;
}

int dnssd_uds_kevent(int kq, const struct dnssd_kevent *ch, struct dnssd_kevent *ev, const int64_t ts[2]) {
    return dnssd_uds_kevent_ex(kq, ch, ev, ts, NULL);
}

static int uds_status_fd(int fd, uint8_t *last, const struct deadline *d) {
    struct { void *base; size_t len; } vec = {last, 1};
    struct { size_t len; int level, type, fds[2]; } rights = {0};
    struct { void *name; uint32_t namelen, pad; void *iov; size_t iovlen;
             void *control; size_t controllen; unsigned flags; } msg = {
        .iov = &vec, .iovlen = 1, .control = &rights, .controllen = sizeof(rights)};
    long n;
    do {
        if (wait_io(fd, 1, d)) return -1;
        n = io(recvmsg, fd, &msg, 0x40000040 /* CMSG_CLOEXEC | DONTWAIT */, 0, 0, 0);
    } while (n == -4 || n == -11);
    if (n != 1 || rights.level != 1 || rights.type != 1 || rights.len < 20) return -1;
    if (rights.len != 20 || (msg.flags & 8 /* MSG_CTRUNC */)) {
        close_fd(rights.fds[0]);
        if (rights.len >= 24) close_fd(rights.fds[1]);
        return -1;
    }
    return rights.fds[0];
}

static int uds_query(const uint8_t *body, size_t size, struct dnssd_request *q) {
    /* Empty control pathname, flags, interface index, name, type, class. */
    if (size < 15) return REJECT(DNS_BAD_PARAM, "uds-size", size);
    if (body[0]) return REJECT(DNS_UNSUPPORTED, "uds-control-path", 1);
    q->flags = be32(body + 1);
    q->ifindex = be32(body + 5);
    if (q->flags & ~(0x1d000u | DNS_POLICY_FLAGS)) return REJECT(DNS_UNSUPPORTED, "flags", q->flags);
    size_t end = 9;
    while (end < size && body[end]) end++;
    if (size - end < 5 || !normalize((const char *)body + 9, end - 9, q->name))
        return REJECT(DNS_BAD_PARAM, "uds-name-length", end - 9);
    unsigned type = be16(body + end + 1);
    if (type != 1 && type != 28) return REJECT(DNS_UNSUPPORTED, "rrtype", type);
    if (be16(body + end + 3) != 1) return REJECT(DNS_UNSUPPORTED, "rrclass", be16(body + end + 3));
    /* libinfo passes kDNSServiceAttrAllowFailover. The system resolver
     * selects its servers. Do not silently drop privacy/scoped overrides. */
    for (size_t i = end + 5; i < size;) {
        if (size - i < 4) return REJECT(DNS_BAD_PARAM, "tlv-header", size - i);
        unsigned tag = be16(body + i), len = be16(body + i + 2);
        i += 4;
        if (len > size - i) return REJECT(DNS_BAD_PARAM, "tlv-length", len);
        if (len != 4) return REJECT(DNS_UNSUPPORTED, "tlv-length", len);
        uint32_t value = be32(body + i);
        if (!((tag == 4 && value <= 1) || ((tag == 3 || tag == 6) && !value)))
            return REJECT(DNS_UNSUPPORTED, "tlv-tag", tag);
        i += len;
    }
    q->protocols = type == 1 ? 1 : 2;
    return check_scope(q);
}

static int uds_record(int fd, const uint8_t *context, const struct dnssd_record *r, int more,
                      const struct deadline *d) {
    uint8_t b[UDS_HEADER + 12 + DNSSD_NAMELEN + 1 + 6 + 16 + 4] = {0};
    uint8_t *p = b + UDS_HEADER;
    wire32(p, 2u | (unsigned)more); /* Add, MoreComing */
    wire32(p + 4, r->index);
    wire32(p + 8, r->error);
    p += 12;
    size_t n = length(r->owner);
    memcopy(p, r->owner, n);
    p[n] = '.';
    p += n + 2;
    unsigned bytes = r->error ? 0 : r->type == 1 ? 4 : 16;
    put16(p, r->type);
    put16(p + 2, 1); /* IN */
    put16(p + 4, bytes);
    memcopy(p + 6, r->data, bytes);
    wire32(p + 6 + bytes, r->ttl);
    size_t total = p + 10 + bytes - b;
    wire32(b, 1);
    wire32(b + 4, total - UDS_HEADER);
    wire32(b + 12, UDS_REPLY);
    memcopy(b + 16, context, 8);
    return transfer(fd, b, total, 1, d);
}

/* The pump only parses a command and ACKs it on the status socket; the
 * lookup and its records run on a small pool. One slow upstream family
 * (a silent AAAA server) must not hold another client's command, even a
 * hosts-file hit, behind its 5 s deadline. Records for one connection are
 * written whole under that connection's lock; each job owns a dup of the
 * peer fd, so a disconnect cannot redirect its writes to a reused number. */
struct uds_job {
    unsigned state; /* 0 free, 1 queued, 2 running */
    int fd;
    unsigned slot;
    uint8_t context[8];
    struct dnssd_request q;
};
static struct uds_job uds_jobs[UDS_JOBS];
static unsigned uds_jobs_lock, uds_seq, uds_live, uds_write_locks[DNSSD_PEERS + 1];

static void uds_lock(unsigned *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) io(futex, l, 128, 1, 0, 0, 0);
}
static void uds_unlock(unsigned *l) {
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
    io(futex, l, 129, 1, 0, 0, 0);
}

static int uds_answer(int fd, const uint8_t context[8], const struct dnssd_request *q,
                      const struct dnssd_config *cfg, unsigned *write_lock) {
    struct dnssd_answer answer;
    int64_t started = nt_on() ? now_ms() : 0;
    int error = dnssd_resolve(q, cfg, NULL, &answer);
    if (nt_on()) trace_lookup("uds", q, &answer, error, started);
    if (error) {
        answer.count = 0;
        record(&answer, q->name, q->protocols == 1 ? 1 : 28, NULL, 0, 0, 0, error);
    }
    struct deadline d = {.end = now_ms() + 5000};
    int rc = 0;
    if (write_lock) uds_lock(write_lock);
    for (unsigned i = 0; i < answer.count && !rc; i++)
        rc = uds_record(fd, context, &answer.records[i], i + 1 < answer.count, &d);
    if (write_lock) uds_unlock(write_lock);
    return rc;
}

static int uds_enqueue(int fd, unsigned slot, const uint8_t context[8], const struct dnssd_request *q) {
    int dup_fd = (int)io(fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0, 0, 0, 0);
    if (dup_fd < 0) return 0;
    uds_lock(&uds_jobs_lock);
    /* Under the queue lock: a worker leaves only with this lock held and
     * the queue empty, so a queued job always has a live worker. */
    for (unsigned i = 0; uds_live && i < UDS_JOBS; i++) {
        struct uds_job *j = &uds_jobs[i];
        if (j->state) continue;
        j->fd = dup_fd;
        j->slot = slot;
        memcopy(j->context, context, 8);
        j->q = *q;
        j->state = 1;
        uds_unlock(&uds_jobs_lock);
        __atomic_add_fetch(&uds_seq, 1, __ATOMIC_RELEASE);
        io(futex, &uds_seq, 129, 1, 0, 0, 0);
        return 1;
    }
    uds_unlock(&uds_jobs_lock);
    close_fd(dup_fd);
    return 0;
}

/* Workers serve until the UDS listener of their generation is gone and the
 * queue has drained, then exit (a restarted service spawns new ones). */
static void uds_worker(void) {
    for (;;) {
        unsigned seq = __atomic_load_n(&uds_seq, __ATOMIC_ACQUIRE);
        struct uds_job *j = 0;
        uds_lock(&uds_jobs_lock);
        for (unsigned i = 0; i < UDS_JOBS && !j; i++)
            if (uds_jobs[i].state == 1) j = &uds_jobs[i];
        if (j) j->state = 2;
        if (!j && __atomic_load_n(&uds_listener, __ATOMIC_ACQUIRE) < 0) {
            uds_live--;
            uds_unlock(&uds_jobs_lock);
            return;
        }
        uds_unlock(&uds_jobs_lock);
        if (!j) {
            io(futex, &uds_seq, 128, seq, 0, 0, 0);
            continue;
        }
        uds_answer(j->fd, j->context, &j->q, service.config, &uds_write_locks[j->slot]);
        close_fd(j->fd);
        uds_lock(&uds_jobs_lock);
        j->state = 0;
        uds_unlock(&uds_jobs_lock);
    }
}

static int uds_request(int fd, unsigned slot, int *shared, const struct dnssd_config *cfg) {
    uint8_t h[UDS_HEADER], status[4] = {0}, body[2048];
    struct deadline d = {.end = now_ms() + 5000};
    if (transfer(fd, h, sizeof(h), 0, &d) || be32(h) != 1) return -1;
    unsigned size = be32(h + 4), op = be32(h + 12);
    if (!*shared && op == UDS_CONNECTION && !size) {
        *shared = 1;
        return transfer(fd, status, 4, 1, &d);
    }
    if (*shared && op == UDS_CANCEL && !size) return 0; /* no ongoing subscription */
    if (!*shared || !size || size > sizeof(body) || transfer(fd, body, size - 1, 0, &d)) return -1;
    int reply = uds_status_fd(fd, body + size - 1, &d);
    if (reply < 0) return -1;
    struct dnssd_request q = {0};
    int error = op == UDS_QUERY ? uds_query(body, size, &q) : REJECT(DNS_UNSUPPORTED, "uds-op", op);
    wire32(status, error);
    int rc = transfer(reply, status, 4, 1, &d);
    close_fd(reply);
    if (rc || error) return rc;
    if (uds_enqueue(fd, slot, h + 16, &q)) return 0;
    return uds_answer(fd, h + 16, &q, cfg, &uds_write_locks[slot]);
}

static void uds_pump(void) {
    struct poll_item peers[DNSSD_PEERS + 1];
    int shared[DNSSD_PEERS + 1] = {0};
    for (unsigned i = 0; i <= DNSSD_PEERS; i++) peers[i] = (struct poll_item){-1, 1, 0};
    peers[0].fd = uds_listener;
    for (;;) {
        long n = io(ppoll, peers, DNSSD_PEERS + 1, 0, 0, 8, 0);
        if (n == -4) continue;
        if (n < 0) break;
        if (peers[0].revents & (8 | 16 | 32)) break; /* shutdown, error or invalid fd */
        for (unsigned i = 1; i <= DNSSD_PEERS; i++) {
            if (peers[i].revents && uds_request(peers[i].fd, i, &shared[i], service.config)) {
                close_fd(peers[i].fd);
                peers[i].fd = -1;
                shared[i] = 0;
            }
        }
        if (peers[0].revents) {
            int fd = io(accept, uds_listener, 0, 0, 0, 0, 0);
            if (fd < 0) continue;
            /* Abstract sockets have no filesystem ACL. Serve this process only. */
            struct { int pid; unsigned uid, gid; } cred;
            unsigned len = sizeof(cred);
            if (io(getsockopt, fd, 1, 17 /* SO_PEERCRED */, &cred, &len, 0) || len != sizeof(cred) ||
                cred.pid != io(getpid, 0, 0, 0, 0, 0, 0)) {
                close_fd(fd);
                continue;
            }
            io(fcntl, fd, 2, 1, 0, 0, 0); /* FD_CLOEXEC */
            io(fcntl, fd, 4, L_NONBLOCK, 0, 0, 0);
            unsigned i = 1;
            while (i <= DNSSD_PEERS && peers[i].fd >= 0) i++;
            if (i <= DNSSD_PEERS) peers[i].fd = fd;
            else close_fd(fd);
        }
    }
    for (unsigned i = 1; i <= DNSSD_PEERS; i++) if (peers[i].fd >= 0) close_fd(peers[i].fd);
    lock_jobs();
    int listener = uds_listener;
    __atomic_store_n(&uds_listener, -1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&uds_seq, 1, __ATOMIC_RELEASE);
    io(futex, &uds_seq, 129, UDS_WORKERS, 0, 0, 0); /* idle workers exit */
    close_fd(listener);
    close_fd(uds_wakeup);
    uds_wakeup = -1;
    unlock_jobs();
}

static void wake_pump(void) {
    __atomic_add_fetch(&service.pump_seq, 1, __ATOMIC_RELEASE);
    io(futex, &service.pump_seq, 129, 1, 0, 0, 0);
}

/* Called by the deferred Mach enqueue hook. Do not take the jobs lock:
 * a service send may itself be draining that hook. */
void dnssd_machport_notify(mach_port_name_t port) {
    mach_port_name_t listener = __atomic_load_n(&service.listener, __ATOMIC_ACQUIRE);
    if (!listener) return;
    if (port == listener) { wake_pump(); return; }
    for (unsigned i = 0; i < DNSSD_PEERS; ++i) {
        if (port == __atomic_load_n(&service.peers[i].receive, __ATOMIC_ACQUIRE)) {
            wake_pump();
            return;
        }
    }
}

static void lock_jobs(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&service.lock, 1, __ATOMIC_ACQUIRE))
        io(futex, &service.lock, 128, 1, 0, 0, 0);
}
static void unlock_jobs(void) {
    __atomic_store_n(&service.lock, 0, __ATOMIC_RELEASE);
    io(futex, &service.lock, 129, 1, 0, 0, 0);
    lsk_kexit();
}
static void wake_workers(void) {
    ++service.work_seq;
    io(futex, &service.work_seq, 129, WORKERS, 0, 0, 0);
}
static int job_free(const struct job *j) {
    return j->lookups[0].phase == FREE && j->lookups[1].phase == FREE;
}
static void cancel_job(struct job *j) {
    __atomic_store_n(&j->cancelled, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 2; i++)
        if (j->lookups[i].phase != RUNNING) j->lookups[i].phase = FREE;
}
static void disconnect_peer(unsigned slot) {
    struct peer *p = &service.peers[slot];
    lock_jobs();
    for (unsigned i = 0; i < DNSSD_JOBS; i++) {
        struct job *j = &service.jobs[i];
        if (!job_free(j) && j->peer_slot == slot && j->peer_generation == p->generation)
            cancel_job(j);
    }
    unlock_jobs();
    ipc_port_destroy(ipc_task_self(), p->receive);
    ipc_port_deallocate(ipc_task_self(), p->send);
    __atomic_store_n(&p->receive, 0, __ATOMIC_RELEASE);
    p->send = 0;
}
static void accept_peer(mach_msg_header_t *h) {
    struct {
        mach_msg_base_t base;
        mach_msg_port_descriptor_t ports[2];
    } w;
    if (h->msgh_size != sizeof(w) || h->msgh_id != DNSSD_WOOT || h->msgh_remote_port ||
        !(h->msgh_bits & MACH_MSGH_BITS_COMPLEX)) {
        ipc_msg_destroy(h);
        return;
    }
    memcopy(&w, h, sizeof(w));
    uint64_t policy;
    if (w.base.body.msgh_descriptor_count != 2 || w.ports[0].type || w.ports[1].type ||
        w.ports[0].disposition != MACH_MSG_TYPE_PORT_RECEIVE ||
        w.ports[1].disposition != MACH_MSG_TYPE_PORT_SEND || !w.ports[0].name || !w.ports[1].name ||
        w.ports[0].name == w.ports[1].name ||
        ipc_port_is_connection_for_service(ipc_task_self(), w.ports[0].name, service.listener, &policy)) {
        ipc_msg_destroy(h);
        return;
    }
    for (unsigned i = 0; i < DNSSD_PEERS; i++) {
        struct peer *p = &service.peers[i];
        if (p->receive)
            continue;
        ++p->generation;
        __atomic_store_n(&p->receive, w.ports[0].name, __ATOMIC_RELEASE);
        p->send = w.ports[1].name;
        return; /* owns both rights from the received descriptors */
    }
    ipc_msg_destroy(h);
}

static int request_fields(const xw_value *dict, struct dnssd_request *q) {
    xw_dict_iter it;
    xw_value v;
    const char *key;
    if (xw_dict_iter_init_v(dict, &it) || it.remaining > 16)
        return REJECT(DNS_BAD_PARAM, "params", dict->type);
    unsigned seen = 0;
    int r;
    while ((r = xw_dict_next(&it, &key, &v)) == 1) {
        unsigned bit;
        if (same(key, "hostname")) {
            bit = 1;
            if (v.type != XW_TYPE_STRING || v.len < 2 ||
                !normalize((const char *)v.ptr, v.len - 1, q->name))
                return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "flags")) {
            bit = 2;
            if (v.type != XW_TYPE_UINT64)
                return REJECT(DNS_BAD_PARAM, key, v.type);
            /* Captured default options + bounded timeout. No multicast,
             * DNSSEC proofs, encrypted-DNS mandates or delegated lookups. */
            if (v.u64 & ~(UINT64_C(0xc001d000) | DNS_POLICY_FLAGS))
                return REJECT(DNS_UNSUPPORTED, key, v.u64);
            q->flags = (uint32_t)v.u64;
        } else if (same(key, "protocols")) {
            bit = 4;
            if (v.type != XW_TYPE_UINT64 || v.u64 > 3)
                return REJECT(DNS_BAD_PARAM, key, v.type == XW_TYPE_UINT64 ? v.u64 : v.type);
            q->protocols = v.u64;
        } else if (same(key, "interface_index")) {
            bit = 8;
            if (v.type != XW_TYPE_UINT64 || v.u64 > UINT32_MAX)
                return REJECT(DNS_BAD_PARAM, key, v.type == XW_TYPE_UINT64 ? v.u64 : v.type);
            q->ifindex = (uint32_t)v.u64;
        } else if (same(key, "log_privacy_level")) {
            bit = 16;
            if (v.type != XW_TYPE_INT64)
                return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "use_failover")) {
            bit = 32;
            if (v.type != XW_TYPE_BOOL)
                return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "service_scheme")) {
            bit = 64;
            if (v.type != XW_TYPE_STRING)
                return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "account_id")) {
            bit = 128;
            if (v.type != XW_TYPE_STRING) return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "delegate_id")) {
            bit = 256; /* Attribution only; never use caller-supplied identity for authorization. */
            if (v.type != XW_TYPE_INT64 && v.type != XW_TYPE_UUID &&
                !(v.type == XW_TYPE_DATA && v.len == 32)) return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "prohibit_encrypted_dns")) {
            bit = 512;
            if (v.type != XW_TYPE_BOOL) return REJECT(DNS_BAD_PARAM, key, v.type);
            q->prohibit_encrypted = v.boolean;
        } else if (same(key, "validation_data")) {
            bit = 1024;
            if (v.type != XW_TYPE_DATA) return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "resolver_uuids")) {
            bit = 2048;
            uint32_t count;
            if (xw_array_len_v(&v, &count) || count > 16) return REJECT(DNS_BAD_PARAM, key, v.type);
            for (unsigned i = 0; i < count; ++i) {
                xw_value item;
                if (xw_array_at_v(&v, i, &item) || item.type != XW_TYPE_UUID)
                    return REJECT(DNS_BAD_PARAM, "resolver_uuids-item", i);
            }
        } else if (same(key, "use_cache_only")) {
            bit = 4096;
            if (v.type != XW_TYPE_BOOL) return REJECT(DNS_BAD_PARAM, key, v.type);
            q->cache_only = v.boolean;
        } else if (same(key, "fallback_config")) {
            bit = 8192;
            if (v.type != XW_TYPE_DICTIONARY) return REJECT(DNS_BAD_PARAM, key, v.type);
        } else if (same(key, "need_encryption")) {
            bit = 16384;
            if (v.type != XW_TYPE_BOOL) return REJECT(DNS_BAD_PARAM, key, v.type);
            if (v.boolean) return REJECT(DNS_UNSUPPORTED, key, 1);
        } else
            return REJECT(DNS_UNSUPPORTED, key, v.type);
        if (seen & bit)
            return REJECT(DNS_BAD_PARAM, "duplicate-param-bit", bit);
        seen |= bit;
    }
    if (r || !(seen & 1)) return REJECT(DNS_BAD_PARAM, "missing-or-invalid-hostname", seen);
    return check_scope(q);
}

static int parse_command(mach_msg_header_t *h, uint64_t *id, int *stop, struct dnssd_request *q) {
    if (h->msgh_id != XW_MSGH_ID_XPC && h->msgh_id != 0x40000000)
        return REJECT(DNS_UNSUPPORTED, "envelope-id", h->msgh_id);
    xw_envelope env;
    if (xw_envelope_parse(h, h->msgh_size, &env)) return REJECT(DNS_BAD_PARAM, "envelope-size", h->msgh_size);
    /* Inline dictionary plus optional data memory entries. We only need
     * their validated type and length; never map or trust attribution bytes. */
    if (env.body_is_ool) return REJECT(DNS_UNSUPPORTED, "ool-command-body", env.payload_len);
    for (unsigned i = 0; i < env.ndescs; ++i)
        if (env.descs[i].disposition != MACH_MSG_TYPE_PORT_SEND)
            return REJECT(DNS_BAD_PARAM, "descriptor-disposition", env.descs[i].disposition);
    xw_reader rd;
    xw_dict_iter it;
    const char *key;
    xw_value v, params = {0};
    if (xw_reader_init(&rd, env.payload, env.payload_len, env.descs, env.ndescs) ||
        xw_dict_iter_init(&rd, &it) || it.remaining > 3)
        return REJECT(DNS_BAD_PARAM, "command-envelope-size", h->msgh_size);
    unsigned seen = 0;
    int r;
    while ((r = xw_dict_next(&it, &key, &v)) == 1) {
        unsigned bit;
        if (same(key, "id") && v.type == XW_TYPE_UINT64) {
            bit = 1;
            *id = v.u64;
        } else if (same(key, "command") && v.type == XW_TYPE_STRING) {
            bit = 2;
            if (v.len == 5 && equal(v.ptr, "stop", 5))
                *stop = 1;
            else if (v.len != 12 || !equal(v.ptr, "getaddrinfo", 12))
                return REJECT(DNS_UNSUPPORTED, (const char *)v.ptr, v.type);
        } else if (same(key, "params") && v.type == XW_TYPE_DICTIONARY) {
            bit = 4;
            params = v;
        } else
            return REJECT(DNS_BAD_PARAM, key, v.type);
        if (seen & bit)
            return REJECT(DNS_BAD_PARAM, "duplicate-command-field", bit);
        seen |= bit;
    }
    if (r || seen != (*stop ? 3u : 7u))
        return REJECT(DNS_BAD_PARAM, "command-fields", seen);
    return *stop ? 0 : request_fields(&params, q);
}

enum { MESSAGE_BYTES = 24576 };
union message {
    mach_msg_header_t h;
    uint8_t bytes[MESSAGE_BYTES];
};
static int send_body(union message *m, xw_builder *b, mach_port_name_t dest, int is_reply) {
    if (xw_builder_error(b))
        return MACH_SEND_INVALID_TYPE;
    m->h =
        (mach_msg_header_t){.msgh_bits = is_reply ? MACH_MSG_TYPE_MOVE_SEND_ONCE : MACH_MSG_TYPE_COPY_SEND,
                            .msgh_remote_port = dest,
                            .msgh_size = sizeof(m->h) + xw_builder_len(b),
                            .msgh_id = is_reply ? XW_MSGH_ID_XPC_REPLY : XW_MSGH_ID_XPC};
    return service.send(&m->h, m->h.msgh_size);
}
static int reply_error(mach_port_name_t dest, int error) {
    union message m;
    xw_builder b;
    xw_builder_init(&b, (uint8_t *)(&m.h + 1), sizeof(m) - sizeof(m.h));
    xw_dict_begin(&b);
    xw_dict_add_int64(&b, "error", error);
    xw_dict_end(&b);
    return send_body(&m, &b, dest, 1);
}
static void command(unsigned slot, mach_msg_header_t *h) {
    struct dnssd_request q = {0};
    uint64_t id = 0;
    int stop = 0;
    int e = parse_command(h, &id, &stop, &q);
    int reply = h->msgh_remote_port && MACH_MSGH_BITS_REMOTE(h->msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE;
    if (!reply && !stop) {
        ipc_msg_destroy(h);
        return;
    }
    struct job *free_job = 0, *existing = 0;
    struct peer *p = service.peers + slot;
    /* Only the Mach pump creates jobs. Workers cannot see a start until its
     * command reply has actually been enqueued. Never take ipc_lock under jobs.lock. */
    if (!e) {
        lock_jobs();
        for (unsigned i = 0; i < DNSSD_JOBS; i++) {
            struct job *j = service.jobs + i;
            if (job_free(j)) {
                if (!free_job)
                    free_job = j;
            } else if (j->peer_slot == slot && j->peer_generation == p->generation && j->id == id &&
                       !j->cancelled)
                existing = j;
        }
        if (stop) {
            if (existing)
                cancel_job(existing);
            else
                e = DNS_BAD_REF;
        } else if (existing)
            e = DNS_DUPLICATE;
        else if (!free_job)
            e = DNS_NO_MEMORY;
        unlock_jobs();
    }
    if (reply && reply_error(h->msgh_remote_port, e) == MACH_MSG_SUCCESS) {
        h->msgh_remote_port = 0;
        if (!e && !stop) {
            lock_jobs();
            free_job->request = q;
            free_job->id = id;
            free_job->peer_slot = slot;
            free_job->peer_generation = p->generation;
            free_job->cancelled = 0;
            free_job->submitted = now_ms();
            struct lookup *lookups = free_job->lookups;
            lookups[0].protocols = q.protocols ? q.protocols : 3;
            lookups[0].phase = QUEUED;
            /* Let a viable family reach Network.framework while the other is
             * still querying or retrying TCP. Android's AF_UNSPEC request is
             * kept whole for dnsproxyd's DNS64 synthesis and address order. */
            if ((q.protocols == 0 || q.protocols == 3) && !localhost_name(q.name) &&
                !(service.config && service.config->proxy)) {
                lookups[0].protocols = 2;
                lookups[1].protocols = 1;
                lookups[1].phase = QUEUED;
            }
            wake_workers();
            unlock_jobs();
        }
    }
    ipc_msg_destroy(h);
}
static int send_event(uint64_t id, mach_port_name_t dest, int error,
                      const struct dnssd_answer *answers[2], unsigned count) {
    union message m;
    xw_builder b;
    xw_builder_init(&b, (uint8_t *)(&m.h + 1), sizeof(m) - sizeof(m.h));
    xw_dict_begin(&b);
    xw_dict_add_uint64(&b, "id", id);
    if (error)
        xw_dict_add_int64(&b, "error", error);
    else {
        xw_dict_add_array_begin(&b, "results");
        for (unsigned batch = 0; batch < 2; batch++) {
            if (!answers[batch]) continue;
            for (unsigned i = 0; i < answers[batch]->count; i++) {
                const struct dnssd_record *r = answers[batch]->records + i;
                char fqdn[DNSSD_NAMELEN + 1];
                size_t len = length(r->owner);
                memcopy(fqdn, r->owner, len);
                fqdn[len] = '.';
                fqdn[len + 1] = 0;
                xw_dict_begin(&b);
                xw_dict_add_string(&b, "rname", fqdn);
                xw_dict_add_uint64(&b, "rtype", r->type);
                xw_dict_add_uint64(&b, "flags", --count ? 3 : 2); /* Add | MoreComing until last */
                xw_dict_add_uint64(&b, "interface_index", r->index);
                xw_dict_add_uint64(&b, "rprotocol", r->protocol);
                xw_dict_add_data(&b, "rdata", r->data, r->error ? 0 : r->type == 1 ? 4 : 16);
                if (r->error)
                    xw_dict_add_int64(&b, "error", r->error);
                xw_dict_end(&b);
            }
        }
        xw_array_end(&b);
    }
    xw_dict_end(&b);
    return send_body(&m, &b, dest, 0);
}

static int receive_one(mach_port_name_t name, union message *m) {
    return ipc_msg(m, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(*m), name, 0, 0, 0, 0);
}
static int publish(struct job *j) {
    const struct dnssd_answer *answers[2] = {0};
    unsigned count = 0, batch = 0;
    int pending = 0, positive = 0, error = 0;
    lock_jobs();
    if (job_free(j) || j->cancelled) {
        unlock_jobs();
        return 0;
    }
    for (unsigned i = 0; i < 2; i++) {
        struct lookup *l = &j->lookups[i];
        if (l->phase == RUNNING || l->phase == QUEUED) pending = 1;
        if (l->phase != COMPLETE && l->phase != SENT) continue;
        if (l->error) error = l->error;
        else if (l->answer.count && !l->answer.records[0].error) positive = 1;
    }
    /* A negative family is not evidence that the whole host is absent.
     * Deliver positive addresses immediately; only report a lookup failure
     * when all requested families have finished without a usable address. */
    if (pending && !positive) {
        unlock_jobs();
        return 0;
    }
    if (positive) error = 0;
    for (unsigned i = 0; i < 2; i++) {
        struct lookup *l = &j->lookups[i];
        if (l->phase != COMPLETE) continue;
        if (!l->error && !error) {
            if (count + l->answer.count > DNSSD_RECORDS) continue; /* next batch */
            answers[i] = &l->answer;
            count += l->answer.count;
        }
        batch |= 1u << i;
    }
    /* A completed subscription stays valid until stop or peer death. Only a
     * caller requesting kDNSServiceFlagsTimeout wants a timed termination. */
    if (!pending && !count && (j->request.flags & 0x10000u) && now_ms() - j->submitted >= 60000)
        error = DNS_TIMEOUT;
    unlock_jobs();
    if (!batch && !error) return 0;
    /* Only the pump issues commands, publishes and disconnects. A worker
     * may complete the other family while sending; only commit this batch. */
    if (count || error) {
        struct peer *p = service.peers + j->peer_slot;
        if (!p->receive || p->generation != j->peer_generation) return 0;
        int rc = send_event(j->id, p->send, error, answers, count);
        if (rc == MACH_SEND_TIMED_OUT || rc == MACH_SEND_NO_BUFFER) return 0;
        if (rc != MACH_MSG_SUCCESS) { disconnect_peer(j->peer_slot); return 1; }
    }
    lock_jobs();
    if (error) cancel_job(j);
    else for (unsigned i = 0; i < 2; i++) {
        if (batch & (1u << i)) j->lookups[i].phase = SENT;
    }
    unlock_jobs();
    return count || error;
}
static void pump(void) {
    union message m;
    for (;;) {
        unsigned seq = __atomic_load_n(&service.pump_seq, __ATOMIC_ACQUIRE);
        int backlog = 0;
        unsigned active = 0;
        for (unsigned n = 0; n < DNSSD_PEERS; n++) {
            int rc = receive_one(service.listener, &m);
            if (rc == MACH_RCV_INVALID_NAME || rc == MACH_RCV_PORT_DIED) goto listener_gone;
            if (rc) break;
            accept_peer(&m.h);
        }
        for (unsigned i = 0; i < DNSSD_PEERS; i++) {
            struct peer *p = service.peers + i;
            if (!p->receive)
                continue;
            unsigned n = 0;
            for (; n < 8 && !receive_one(p->receive, &m); n++)
                command(i, &m.h);
            if (n == 8) backlog = 1;
            mach_port_status_t status;
            uint32_t words = sizeof(status) / 4;
            if (ipc_port_get_attributes(ipc_task_self(), p->receive, MACH_PORT_RECEIVE_STATUS, &status,
                                        &words) ||
                !status.mps_srights)
                disconnect_peer(i);
            if (p->receive)
                ++active;
        }
        if (!active) {
            /* No query can need delivery without a peer. Sleep on the Mach
             * listener itself until the first new handshake. */
            if (!ipc_msg(&m, MACH_RCV_MSG, 0, sizeof(m), service.listener, 0, 0, 0, 0))
                accept_peer(&m.h);
            continue;
        }
        for (unsigned i = 0; i < DNSSD_JOBS; i++)
            if (publish(service.jobs + i)) backlog = 1;
        if (!backlog) {
            /* Backstop for peer death and dropped Mach hook notifications. */
            struct linux_time timeout = {0, 5000000};
            io(futex, &service.pump_seq, 128, seq, &timeout, 0, 0);
        }
    }
listener_gone:
    for (unsigned i = 0; i < DNSSD_PEERS; i++) {
        if (service.peers[i].receive) disconnect_peer(i);
    }
    lock_jobs();
    service.halt = KERN_FAILURE;
    if (uds_listener >= 0) io(shutdown, uds_listener, 2, 0, 0, 0, 0);
    wake_workers();
    unlock_jobs();
}
static void worker(unsigned role) {
    for (;;) {
        lock_jobs();
        if (service.halt) {
            unlock_jobs();
            return;
        }
        struct job *j = 0;
        struct lookup *lookup = 0;
        for (unsigned i = 0; i < DNSSD_JOBS; i++) {
            /* A backlog of silent AAAA servers must not occupy every A
             * worker (or vice versa). Platform and single-family jobs can
             * use the entire pool. */
            unsigned k = service.jobs[i].lookups[1].phase == FREE ? 0 : role % 2;
            if (service.jobs[i].lookups[k].phase == QUEUED) {
                j = service.jobs + i;
                lookup = j->lookups + k;
                break;
            }
        }
        unsigned seq = service.work_seq;
        if (j)
            lookup->phase = RUNNING;
        unlock_jobs();
        if (!j) {
            io(futex, &service.work_seq, 128, seq, 0, 0, 0);
            continue;
        }
        struct dnssd_config cfg = service.config ? *service.config : (struct dnssd_config){0};
        unsigned timeout = cfg.timeout_ms ? cfg.timeout_ms
                         : (service.config ? service.config->proxy != 0 : android_host()) ? PROXY_TIMEOUT_MS
                                                                                            : DIRECT_TIMEOUT_MS;
        int64_t age = now_ms() - j->submitted;
        if (age < 0 || age >= timeout)
            lookup->error = DNS_TIMEOUT;
        else {
            cfg.timeout_ms = timeout - age;
            struct dnssd_request q = j->request;
            q.protocols = lookup->protocols;
            int64_t started = nt_on() ? now_ms() : 0;
            lookup->error = dnssd_resolve(&q, &cfg, &j->cancelled, &lookup->answer);
            if (nt_on()) trace_lookup("mach", &q, &lookup->answer, lookup->error, started);
        }
        lock_jobs();
        lookup->phase = j->cancelled ? FREE : COMPLETE;
        unlock_jobs();
        wake_pump();
    }
}
#ifdef __linux__
static void *thread_entry(void *role) {
    if ((uintptr_t)role >= WORKERS + 2)
        uds_worker();
    else if ((uintptr_t)role == WORKERS + 1)
        uds_pump();
    else if ((uintptr_t)role == WORKERS)
        pump();
    else
        worker((unsigned)(uintptr_t)role);
    __atomic_store_n(&service.tids[(uintptr_t)role], 0, __ATOMIC_RELEASE);
    return 0;
}
static int spawn(unsigned role) {
    pthread_t t;
    __atomic_store_n(&service.tids[role], 1, __ATOMIC_RELEASE);
    if (pthread_create(&t, 0, thread_entry, (void *)(uintptr_t)role)) {
        __atomic_store_n(&service.tids[role], 0, __ATOMIC_RELEASE);
        return 0;
    }
    pthread_detach(t);
    return 1;
}
#else
/* Fixed process-lifetime stacks: one dispatcher and a bounded pool, no
 * per-query thread. Branch directly after clone switches SP; never return
 * through the parent's C frame in a child. */
static uint8_t stacks[WORKERS + 2 + UDS_WORKERS][262144] __attribute__((aligned(16)));
__attribute__((used, visibility("hidden"))) void dnssd_thread_entry(unsigned n) {
    if (n >= WORKERS + 2)
        uds_worker();
    else if (n == WORKERS + 1)
        uds_pump();
    else if (n == WORKERS)
        pump();
    else
        worker(n);
}
__asm__(".text\n.p2align 2\n_dnssd_clone:\nmov x9,x3\nmov x4,x2\nmov x3,#0\n"
        "mov x8,#220\nsvc #0\ncbnz x0,1f\nmov x19,x9\nbl _lsk_thread_private_tsd\nmov x0,x19\nbl _dnssd_thread_entry\nmov x0,#0\nmov x8,#93\nsvc "
        "#0\n1: ret\n");
extern long dnssd_clone(long, void *, unsigned *, unsigned);
static int spawn(unsigned n) {
    /* PARENT_SETTID + CHILD_CLEARTID: reclaim the role's stack only after
     * the previous generation has exited, including partial spawn failure. */
    return dnssd_clone(0x350f00, stacks[n] + sizeof(stacks[n]), &service.tids[n], n) > 0;
}
#endif
static int started_locked(void) {
    if (service.started && service.halt) {
        for (unsigned i = 0; i <= WORKERS + 1; i++)
            if (__atomic_load_n(&service.tids[i], __ATOMIC_ACQUIRE)) return 1;
        service.started = service.halt = 0;
    }
    return service.started;
}
static int start_locked(mach_port_name_t listener, dnssd_send_fn send) {
    static const struct dnssd_config android = {.proxy = "/dev/socket/dnsproxyd"};
    if (!service.config && android_host()) service.config = &android;
#ifndef __linux__
    /* DNS can be used before libdispatch initializes its first kqueue. The
     * shared deferred hook handles both services, even with no knotes yet. */
    extern void kevent_machport_notify(uint32_t, uint32_t);
    ipc_set_enqueue_hook(kevent_machport_notify);
#endif
    service.started = 1;
    __atomic_store_n(&service.listener, listener, __ATOMIC_RELEASE);
    service.send = send;
    for (unsigned i = 0; i <= WORKERS; i++) {
        if (!spawn(i)) {
            service.halt = KERN_RESOURCE_SHORTAGE;
            wake_workers();
            return KERN_RESOURCE_SHORTAGE;
        }
    }
    return KERN_SUCCESS;
}

static int uds_start(void) {
    if (__atomic_load_n(&service.tids[WORKERS + 1], __ATOMIC_ACQUIRE)) return KERN_RESOURCE_SHORTAGE;
    /* A family-only bind asks Linux to allocate a unique abstract name. No
     * filesystem permissions, stale path or predictable name to pre-bind. */
    uint16_t family = 1;
    int fd = socket_fd(1, L_STREAM);
    if (fd < 0) return KERN_RESOURCE_SHORTAGE;
    if (io(bind, fd, &family, sizeof(family), 0, 0, 0) < 0) {
        close_fd(fd);
        return KERN_FAILURE;
    }
    uds_wakeup = io(eventfd2, 1, L_NONBLOCK | L_CLOEXEC, 0, 0, 0, 0);
    if (uds_wakeup >= 0 && io(listen, fd, DNSSD_PEERS, 0, 0, 0, 0) == 0) {
        __atomic_store_n(&uds_listener, fd, __ATOMIC_RELEASE);
        /* Lookup workers are optional: without them the pump answers inline. */
        for (unsigned i = 0; i < UDS_WORKERS; i++) {
            /* A worker of the previous generation may still be draining. */
            if (__atomic_load_n(&service.tids[WORKERS + 2 + i], __ATOMIC_ACQUIRE)) continue;
            uds_lock(&uds_jobs_lock);
            uds_live++;
            uds_unlock(&uds_jobs_lock);
            if (spawn(WORKERS + 2 + i)) continue;
            uds_lock(&uds_jobs_lock);
            uds_live--;
            uds_unlock(&uds_jobs_lock);
            break;
        }
        if (spawn(WORKERS + 1)) return KERN_SUCCESS;
        __atomic_store_n(&uds_listener, -1, __ATOMIC_RELEASE);
    }
    if (uds_wakeup >= 0) close_fd(uds_wakeup);
    uds_wakeup = -1;
    close_fd(fd);
    return KERN_RESOURCE_SHORTAGE;
}

int dnssd_start(mach_port_name_t listener, dnssd_send_fn send) {
    if (!listener || !send) return KERN_FAILURE;
    lock_jobs();
    int rc = started_locked() ? KERN_FAILURE : start_locked(listener, send);
    unlock_jobs();
    return rc;
}

static int env_is(const char *name, const char *value) {
    const char *setting = lsk_getenv(name);
    return setting && same(setting, value);
}

int dnssd_init(void) {
    if (env_is("IOSWINE_NO_DNSSD", "1") || env_is("IOSWINE_DNSSD_CAPTURE", "1") ||
        lsk_getenv("IOSWINE_DNSSD_RESULT") || env_is("IOSWINE_TRUST_LAUNCH", "declare"))
        return KERN_SUCCESS;

    lock_jobs();
    int rc = KERN_SUCCESS;
    if (!started_locked()) {
        mach_port_name_t listener;
        rc = launchd_checkin_service(DNSSD_SERVICE_NAME, &listener);
        if (!rc) {
            rc = start_locked(listener, ipc_service_send);
            if (rc) ipc_port_destroy(ipc_task_self(), listener);
        }
    } else {
        rc = service.halt;
        if (!rc && !ipc_port_has_receive_right(service.listener)) rc = KERN_FAILURE;
    }
    if (!rc && !env_is("IOSWINE_DNSSD_UDS", "0") && !dnssd_uds_active()) rc = uds_start();
    unlock_jobs();
    return rc;
}
