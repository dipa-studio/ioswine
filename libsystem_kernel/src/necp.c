/* Network.framework's synchronous path evaluator. All kernel descriptors are real Linux fds. */
#include "necp.h"
#include "lsk_klock.h"
#include "bsd_io.h"
#include "errno.h"
#ifdef __linux__
/* The standalone host test exercises the same Linux ABI on the host arch. */
#include <errno.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
static long raw(long r) { return r == -1 ? -errno : r; }
#define sys1(...) raw(syscall(__VA_ARGS__))
#define sys0 sys1
#define sys2 sys1
#define sys3 sys1
#define sys4 sys1
#define sys5 sys1
#define sys6 sys1
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#else
#include "linux.h"
#endif

void *memset(void *, int, size_t); /* freestanding lsk_mem.c */

enum { ADD = 1, REMOVE = 2, COPY_PARAMETERS = 3, COPY_RESULT = 4, COPY_INTERFACE = 9, COPY_ROUTE_STATISTICS = 11,
       COPY_UPDATED = 16, ADD_FLOW = 17, REMOVE_FLOW = 18, COPY_FINAL = 26 };
enum { LOCAL = 1, DIRECT = 2, IPV4 = 4, IPV6 = 8, SATISFIED = 32 };
enum { MULTIPATH = 0x1, BROWSE = 0x2, PROHIBIT_EXPENSIVE = 0x4, LISTENER = 0x8,
       CUSTOM_ETHER = 0x200, CUSTOM_IP = 0x400, INTERPOSE = 0x800,
       PROHIBIT_CONSTRAINED = 0x1000, INBOUND = 0x4000, REQUIRE_COMPANION = 0x40000000 };
enum { MAX_PARAMS = 2048, MAX_SESSIONS = 16, MAX_CLIENTS = 512, MAX_FLOWS = 16 };
typedef uint8_t uuid[16];
static const uuid null_uuid;

/* Freestanding Linux socket UAPI. No libc socket functions or Darwin headers. */
enum { NETLINK = 16, INET = 2, INET6 = 10, SOCK_RAW_L = 3, CLOEXEC = 0x80000,
       NONBLOCK = 0x800, MSG_TRUNC_L = 0x20, MSG_DONTWAIT_L = 0x40,
       SIOCGIFNAME_L = 0x8910, SIOCGIFFLAGS_L = 0x8913, SIOCGIFMTU_L = 0x8921,
       SIOCGIFINDEX_L = 0x8933, SIOCGIFNETMASK_L = 0x891b, SIOCGIFBRDADDR_L = 0x8919,
       IF_UP = 1, IF_BROADCAST = 2, IF_LOOPBACK = 8, IF_RUNNING = 64, IF_MULTICAST = 0x1000,
       RTM_NEWROUTE_L = 24, RTM_GETROUTE_L = 26, RTN_UNICAST_L = 1, RTN_LOCAL_L = 2,
       RTA_DST_L = 1, RTA_OIF_L = 4, RTA_GATEWAY_L = 5, RTA_IP_PROTO_L = 27,
       RTA_SPORT_L = 28, RTA_DPORT_L = 29, RTM_F_FIB_MATCH_L = 0x2000 };
struct nl_addr { uint16_t family, pad; uint32_t port, groups; };
struct nl_header { uint32_t len; uint16_t type, flags; uint32_t seq, port; };
struct rt_msg { uint8_t family, dstlen, srclen, tos, table, protocol, scope, type; uint32_t flags; };
struct rt_attr { uint16_t len, type; };
struct if_req { char name[16]; union { uint8_t bytes[24]; int value; uint16_t flags; } u; };
_Static_assert(sizeof(struct if_req) == 40, "Linux LP64 ifreq");

struct interface_details {
    char name[24];
    uint32_t index, generation, functional_type, delegate, flags, mtu;
    uint8_t signatures[42], pad[2];
    uint32_t netmask, broadcast, tso4, tso6, hwcsum;
    uint8_t radio, channel, l4s, reserved;
};
_Static_assert(sizeof(struct interface_details) == 116, "23G90 COPY_INTERFACE");
_Static_assert(offsetof(struct interface_details, functional_type) == 32, "23G90 functional type");
_Static_assert(offsetof(struct interface_details, netmask) == 92, "23G90 netmask");

/* XNU ifru_functional_type, not nw_interface_type_t. */
enum { FUNCTIONAL_LOOPBACK = 1, FUNCTIONAL_WIRED = 2, FUNCTIONAL_WIFI_INFRA = 3,
       FUNCTIONAL_CELLULAR = 5 };

struct action_trace { const char *stage; int tlv; uint32_t len; uint32_t val; };

struct query {
    uint8_t family, ip[16], source_family, source[16], required_type, protocol, localhost;
    uint16_t sport, dport; /* network order */
    uint32_t scope, prohibited_types, flags;
    char bound[16];
};
struct path { uint32_t index, flags, mtu; };
struct client {
    uint64_t revision; /* invalidates route snapshots taken outside the lock */
    size_t size; /* zero means free */
    uint8_t id[16], params[MAX_PARAMS];
    struct query query;
    struct path last;
    int unread, dirty;
    unsigned flow_count;
    uuid flows[MAX_FLOWS]; /* Ordinary BSD registrations inherit the client's path. */
};
struct session {
    uint64_t cookie;
    uint32_t port;
    int fd, pid;
    int64_t loss_until; /* CLOCK_MONOTONIC ms: end of the current loss hold, 0 if none */
    struct client clients[MAX_CLIENTS];
};
static struct session sessions[MAX_SESSIONS];
static uint32_t registry_lock;

static void lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&registry_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, &registry_lock, FUTEX_WAIT_PRIVATE, 1, 0);
}
static void unlock(void) {
    __atomic_store_n(&registry_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, &registry_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}
static int finish(int r) {
    if (r >= 0) return r;
    set_errno(linux_to_darwin_errno(r));
    return -1;
}
static uint32_t read32(const void *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}
int lsk_socket_cookie(int fd, uint64_t *cookie) {
    unsigned len = sizeof(*cookie);
    return sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 57 /* SO_COOKIE */, cookie, &len);
}
static int open_netlink(int flags) {
    int fd = sys3(SYS_socket, NETLINK, SOCK_RAW_L | CLOEXEC | flags, 0 /* NETLINK_ROUTE */);
    if (fd >= 0 && !(flags & NONBLOCK)) {
        const struct { long sec, usec; } timeout = {0, 500000};
        int r = sys5(SYS_setsockopt, fd, 1 /* SOL_SOCKET */, 20 /* SO_RCVTIMEO */, &timeout, sizeof(timeout));
        if (r < 0) { sys1(SYS_close, fd); return r; }
    }
    return fd;
}
static int bind_session(int fd, uint64_t cookie) {
    /* Rebinding an old netlink port succeeds only after its last fd (including
     * dup aliases and in-flight actions) is gone. No close hook, retained peer
     * fd or heap allocation. SO_COOKIE rejects unrelated recycled fds. */
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        struct session *s = &sessions[i];
        struct nl_addr a = { .family = NETLINK, .port = s->port,
            /* Link, IPv4/6 address, route and policy-rule changes. Android
             * switches the default network by replacing an fwmark rule;
             * its per-network tables are filled before that rule changes. */
            .groups = 0x551 | 0x80 /* RTNLGRP_IPV4_RULE */ | 0x40000 /* RTNLGRP_IPV6_RULE */ };
        int r = sys3(SYS_bind, fd, &a, sizeof(a));
        if (r == -1 || r == -13) { /* policy refusing the rule groups: keep route watching */
            a.groups = 0x551;
            r = sys3(SYS_bind, fd, &a, sizeof(a));
        }
        if (r == -98) continue; /* EADDRINUSE */
        if (r < 0) return r;
        unsigned n = sizeof(a);
        r = sys3(SYS_getsockname, fd, &a, &n);
        if (r < 0) return r;
        if (n != sizeof(a) || !a.port) return -5;
        if (s->cookie) memset(s->clients, 0, sizeof(s->clients));
        s->port = a.port;
        s->cookie = cookie;
        s->fd = fd;
        s->pid = sys0(SYS_getpid);
        s->loss_until = 0;
        return 0;
    }
    return -28; /* ENOSPC */
}
int lsk_necp_open(int flags) {
    if (flags) return finish(-95); /* observer, push, background policy */
    int fd = open_netlink(NONBLOCK);
    if (fd < 0) return finish(fd);
    uint64_t cookie;
    int r = lsk_socket_cookie(fd, &cookie);
    if (!r) {
        lock();
        r = bind_session(fd, cookie);
        unlock();
    }
    if (!r) return fd;
    sys1(SYS_close, fd);
    return finish(r);
}

static int send_kernel(int fd, const void *request, size_t n) {
    struct nl_addr kernel = { .family = NETLINK };
    long r;
    do { r = sys6(SYS_sendto, fd, (long)request, n, 0, (long)&kernel, sizeof(kernel)); } while (r == -4);
    if (r < 0) return r;
    return (size_t)r == n ? 0 : -5;
}
static int notify(int fd) {
    /* A single read-only lookup, with the same Android netlink permission as
     * evaluation. Its unicast reply (including a no-route error) wakes poll;
     * only multicast means the FIB changed. No dump, ACK or IP packet. */
    static const struct {
        struct nl_header h;
        struct rt_msg rt;
        struct rt_attr attr;
        uint8_t dst[4];
    } req = {
        .h = { .len = sizeof(req), .type = RTM_GETROUTE_L, .flags = 1, .seq = 1 },
        .rt = { .family = INET, .dstlen = 32, .flags = RTM_F_FIB_MATCH_L },
        .attr = { .len = sizeof(struct rt_attr) + 4, .type = RTA_DST_L },
        .dst = {127, 0, 0, 1}
    };
    return send_kernel(fd, &req, sizeof(req));
}
/* Linux applies a re-attach as separate netlink transactions: the old rule,
 * address and routes go before the replacement network is installed. The
 * first client that would lose a published path opens one bounded hold for
 * the session; losses seen within it wait for its end, later ones do not. */
enum { SETTLE_MS = 400, SETTLE_STEP_MS = 50 };
static int64_t now_ms(void) {
    struct { long sec, nsec; } t;
    if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &t) < 0) return -1;
    return (int64_t)t.sec * 1000 + t.nsec / 1000000;
}
static int drain_notifications(int fd, struct session *s) {
    int changed = 0;
    for (;;) {
        struct nl_header h;
        struct nl_addr sender = {0};
        unsigned len = sizeof(sender);
        long r = sys6(SYS_recvfrom, fd, (long)&h, sizeof(h), MSG_DONTWAIT_L, (long)&sender, (long)&len);
        if (r == -11) break;
        if (r == -4) continue;
        if (r == -105) { changed = 1; continue; } /* ENOBUFS: rescan */
        if (r < 0) return r;
        if (!sender.port && sender.groups) changed = 1;
    }
    if (changed) for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        s->clients[i].dirty = 1;
        s->clients[i].revision++;
    }
    return 0;
}

/* An AF_UNSPEC host endpoint carries its port, type=2, then a C string. Use
 * numeric loopback even on a machine with no default route. Other names have
 * only a pre-resolution default path; NECP does not provide DNS answers. */
static int host_endpoint(struct query *q, const uint8_t *p, size_t n) {
    if (n < 9 || read32(p + 4) != 2) return -95;
    size_t len = 0;
    while (len < n - 8 && p[8 + len]) len++;
    if (len == n - 8) return -22;
    const uint8_t *name = p + 8;
    /* RFC 6761: .localhost itself and its subdomains resolve on loopback
     * even if neither address family has a default route. */
    size_t end = len - (len && name[len - 1] == '.');
    static const char localhost[] = "localhost";
    size_t suffix = sizeof(localhost) - 1;
    if (end >= suffix && (end == suffix || name[end - suffix - 1] == '.')) {
        size_t i = 0;
        while (i < suffix && (name[end - suffix + i] | 32) == localhost[i]) i++;
        if (i == suffix) { q->localhost = 1; return 0; }
    }
    if (len == 3 && !__builtin_memcmp(name, "::1", 3)) {
        q->family = INET6;
        q->ip[15] = 1;
        return 0;
    }
    for (size_t j = 0; j < len; j++)
        if (name[j] == ':') return -95; /* use a sockaddr for other IPv6 literals */
    uint8_t ip[4];
    size_t pos = 0;
    for (int i = 0; i < 4; i++) {
        unsigned value = 0;
        size_t start = pos;
        while (pos < len && name[pos] >= '0' && name[pos] <= '9') {
            value = 10 * value + name[pos++] - '0';
            if (value > 255 || pos - start > 3) return 0;
        }
        if (pos == start || (i < 3 && (pos == len || name[pos++] != '.'))) return 0;
        ip[i] = value;
    }
    if (pos == len) { q->family = INET; __builtin_memcpy(q->ip, ip, 4); }
    return 0;
}
static int endpoint(struct query *q, const uint8_t *p, size_t n) {
    if (n < 4 || p[0] < 4 || p[0] > n) return -22;
    __builtin_memcpy(&q->dport, p + 2, 2);
    if (p[1] == 0) return host_endpoint(q, p, n);
    if (p[1] == INET && p[0] == 16) {
        q->family = INET;
        __builtin_memcpy(q->ip, p + 4, 4);
    } else if (p[1] == 30 && p[0] == 28) {
        q->family = INET6;
        __builtin_memcpy(q->ip, p + 8, 16);
        q->scope = read32(p + 24);
    } else return p[1] == INET || p[1] == 30 ? -22 : -95;
    return 0;
}
static int parse_query(struct query *q, const uint8_t *p, size_t n, uint64_t owner_cookie,
                       struct action_trace *trace) {
    while (n) {
        trace->tlv = -1;
        if (n < 5) return -22;
        unsigned type = *p, len = read32(p + 1);
        trace->tlv = type;
        trace->len = len;
        p += 5; n -= 5;
        if (len > n) return -22;
        int r = 0;
        switch (type) {
        case 12: case 13: case 200: case 201: {
            unsigned off = type < 200; /* prefix byte then packed sockaddr union */
            if (off && len < 29) return -22;
            struct query ep = {0};
            r = endpoint(&ep, p + off, len - off);
            if (ep.scope && q->scope && ep.scope != q->scope) return -22;
            if (ep.scope) q->scope = ep.scope;
            if (type == 12 || type == 200) {
                if (!ep.family && !r) return -95;
                q->source_family = ep.family;
                __builtin_memcpy(q->source, ep.ip, 16);
                q->sport = ep.dport;
            } else {
                if (ep.localhost) q->localhost = 1;
                if (ep.family) {
                    q->family = ep.family;
                    __builtin_memcpy(q->ip, ep.ip, 16);
                }
                if (ep.dport) q->dport = ep.dport;
            }
            break;
        }
        case 9:
            if (len < 2 || len > sizeof(q->bound) || p[len - 1]) return -22;
            __builtin_memcpy(q->bound, p, len);
            break;
        case 101: case 111: /* prohibit / require functional type */
            if (len != 1 || *p >= 32) return -22;
            if (type == 101) q->prohibited_types |= 1u << *p;
            else q->required_type = *p;
            break;
        case 151: /* nw_parameters_get_data_mode: unspecified, datagram, stream.
                   * Framing is independent of the IP protocol used for the FIB query. */
            if (len != 1) return -22;
            if (*p > 2) return -95;
            break;
        case 152: /* path options: dry-run, include/prohibit peer media, UDP metadata */
            if (len != 4) return -22;
            if (read32(p) & ~0x7fu) return -95;
            break;
        case 235: { /* 23G90 appends nw_path_shared_necp_fd() to the parameter blob */
            if (len != 4) return -22;
            uint64_t cookie;
            if (lsk_socket_cookie((int32_t)read32(p), &cookie) || cookie != owner_cookie) return -9;
            break;
        }
        case 250:
            if (len != 4) return -22;
            q->flags = read32(p);
            trace->val = q->flags;
            /* MULTIPATH (0x1) and BROWSE (0x2) are set by NWPathMonitor
             * (nw_path_monitor_create) to observe default-route/interface
             * satisfaction without a specific remote peer. */
            if (q->flags & (LISTENER | CUSTOM_ETHER | CUSTOM_IP |
                            INTERPOSE | INBOUND | REQUIRE_COMPANION)) return -95;
            break;
        case 11: case 221: /* IP / upper transport protocol; 23G90 writes a byte */
            if (len != 1 && !(type == 11 && len == 2 && !p[1])) return -22;
            if (*p && (type == 11 || !q->protocol)) q->protocol = *p;
            break;
        /* Routing-independent attribution and ordinary socket options.
         * No agents are installed, so prohibiting or preferring one is inert. */
        case 1: case 2: case 3: case 4: case 6: case 7: case 10:
        case 33: case 34: case 35: case 36: case 37: case 41: case 42: case 102: case 103:
        case 122: case 123: case 124: case 125: case 150: case 230: case 231: break;
        /* Delegation attribution: WebKit's Networking process loads on behalf
         * of the app (NSURLSession _sourceApplicationAuditTokenData), so
         * libnetwork adds the app's unique pid (210, u64) and, in 23G90, its
         * pid (211, u32; Network.framework "delegated_pid"). Routing does not
         * depend on them. Rejecting 211 failed every Networking-helper load
         * with NSURLErrorTimedOut. */
        case 210:
            if (len != 8) return -22;
            break;
        case 211:
            if (len != 4) return -22;
            break;
        case 252:
            if (len != 8) return -22;
            if (read32(p) || read32(p + 4)) return -95;
            break;
        default: return -95; /* Never ignore a binding or a required policy. */
        }
        if (r) return r;
        p += len; n -= len;
    }
    return 0;
}

static size_t put_attr(uint8_t *p, uint16_t type, const void *v, uint16_t len) {
    struct rt_attr a = { .type = type, .len = sizeof(a) + len };
    __builtin_memcpy(p, &a, sizeof(a));
    __builtin_memcpy(p + sizeof(a), v, len);
    return (a.len + 3u) & ~3u;
}
static int no_route(int err) {
    return err == -101 || err == -113 || err == -100 || err == -19 || err == -13 ||
           err == -99 || err == -22; /* Linux blackhole routes give EINVAL. */
}
static int route_lookup(int fd, unsigned family, const struct query *q, uint32_t scope,
                        struct path *path) {
    /* RTM_GETROUTE is a FIB query: no packet or connection to the destination.
     * 0/:: are special local lookups on Linux. For unresolved endpoints require
     * a real /0 FIB match, never a host/connected route to the lookup address. */
    static const uint8_t probe4[4] = {192, 0, 2, 1};
    static const uint8_t probe6[16] = {0x20, 1, 0x0d, 0xb8, [15] = 1};
    static const uint8_t loopback4[4] = {127, 0, 0, 1};
    static const uint8_t loopback6[16] = {[15] = 1};
    static const uint8_t zero[16];
    const uint8_t *dst = q && __builtin_memcmp(q->ip, zero, 16) ? q->ip : NULL;
    if (q && q->localhost && !q->family) dst = family == INET ? loopback4 : loopback6;
    const uint8_t *src = q && __builtin_memcmp(q->source, zero, 16) ? q->source : NULL;
    unsigned bytes = family == INET ? 4 : 16;
    struct { struct nl_header h; struct rt_msg rt; uint8_t attrs[72]; } req = {
        .h = { .type = RTM_GETROUTE_L, .flags = 1, .seq = 1 },
        .rt = { .family = family, .dstlen = bytes * 8, .srclen = src ? bytes * 8 : 0,
                /* An OIF alone can synthesize a cache route on Linux even
                 * with no FIB entry. Require a real match for scoped queries. */
                .flags = dst && !scope ? 0 : RTM_F_FIB_MATCH_L }
    };
    const uint8_t *ip = dst ? dst : family == INET ? probe4 : probe6;
    size_t used = put_attr(req.attrs, RTA_DST_L, ip, bytes);
    if (src) used += put_attr(req.attrs + used, 2 /* RTA_SRC */, src, bytes);
    if (scope) used += put_attr(req.attrs + used, RTA_OIF_L, &scope, 4);
    if (q && q->protocol) {
        used += put_attr(req.attrs + used, RTA_IP_PROTO_L, &q->protocol, 1);
        if (q->sport) used += put_attr(req.attrs + used, RTA_SPORT_L, &q->sport, 2);
        if (q->dport) used += put_attr(req.attrs + used, RTA_DPORT_L, &q->dport, 2);
    }
    req.h.len = offsetof(typeof(req), attrs) + used;
    int r = send_kernel(fd, &req, req.h.len);
    if (r < 0) return r;
    struct { struct nl_header h; struct rt_msg rt; uint8_t attrs[4096]; } reply;
    struct nl_addr sender;
    unsigned salen = sizeof(sender);
    do {
        r = sys6(SYS_recvfrom, fd, (long)&reply, sizeof(reply), MSG_TRUNC_L, (long)&sender, (long)&salen);
    } while (r == -4);
    if (r < 0) return r;
    if (salen != sizeof(sender) || sender.port || sender.family != NETLINK ||
        (size_t)r > sizeof(reply) || r < 20 || reply.h.len != (unsigned)r || reply.h.seq != 1) return -5;
    if (reply.h.type == 2 /* NLMSG_ERROR */) {
        int err = (int32_t)read32(&reply.rt);
        if (no_route(err)) return 0;
        return err < 0 ? err : -5;
    }
    if (reply.h.type != RTM_NEWROUTE_L || r < 28 || reply.rt.family != family) return -5;
    if ((!dst && reply.rt.dstlen != 0) ||
        (reply.rt.type != RTN_LOCAL_L && reply.rt.type != RTN_UNICAST_L)) return 0;
    uint32_t index = 0;
    int direct = 1;
    for (size_t off = 28; off < (size_t)r;) {
        struct rt_attr a;
        if ((size_t)r - off < sizeof(a)) return -5;
        const uint8_t *p = (const uint8_t *)&reply + off;
        __builtin_memcpy(&a, p, sizeof(a));
        unsigned step = (a.len + 3u) & ~3u;
        if (a.len < 4 || step > (size_t)r - off) return -5;
        if (a.type == RTA_OIF_L && a.len == 8) index = read32(p + 4);
        if (a.type == RTA_GATEWAY_L || a.type == 18 /* RTA_VIA */) direct = 0;
        off += step;
    }
    if (!index || (scope && scope != index)) return 0;
    path->index = index;
    path->flags = SATISFIED | (family == INET ? IPV4 : IPV6) | (direct ? DIRECT : 0);
    if (reply.rt.type == RTN_LOCAL_L) path->flags |= LOCAL;
    return 0;
}

static int has_prefix(const char *s, const char *p) {
    while (*p) {
        if (*s++ != *p++) return 0;
    }
    return 1;
}

static uint32_t linux_if_functional_type(const char *name, unsigned flags) {
    if (flags & IF_LOOPBACK) return FUNCTIONAL_LOOPBACK;
    if (has_prefix(name, "v4-")) name += 3; /* Android 464XLAT CLAT shares its uplink's medium */
    if (has_prefix(name, "wlan") || has_prefix(name, "wlp") || has_prefix(name, "wlx") ||
        has_prefix(name, "wlo") || has_prefix(name, "wifi") || has_prefix(name, "swlan"))
        return FUNCTIONAL_WIFI_INFRA;
    if (has_prefix(name, "eth") || has_prefix(name, "enp") || has_prefix(name, "eno") ||
        has_prefix(name, "ens") || has_prefix(name, "enx") || has_prefix(name, "usb") ||
        has_prefix(name, "rndis"))
        return FUNCTIONAL_WIRED;
    if (has_prefix(name, "rmnet") || has_prefix(name, "ccmni") || has_prefix(name, "wwan") ||
        has_prefix(name, "wwp") || has_prefix(name, "pdp") || has_prefix(name, "ril"))
        return FUNCTIONAL_CELLULAR;
    return 0;
}

/* Shared with the socket interface ioctls (bsd_io.c), so SIOCGIF* cost and
 * type answers match NECP's interface details for the same link. */
uint32_t lsk_necp_functional_type(const char *name, unsigned linux_flags) {
    return linux_if_functional_type(name, linux_flags);
}

static int link_running(const char *name, unsigned flags) {
    /* A routed virtual interface can have unknown carrier state. Keep its
     * functional type unknown: the tunnel does not identify its underlay. */
    return (flags & (IF_LOOPBACK | IF_RUNNING)) || has_prefix(name, "tun") ||
           has_prefix(name, "wg") || has_prefix(name, "ppp");
}

static int link_details(int fd, uint32_t index, struct interface_details *d, unsigned *flags) {
    struct if_req req = { .u.value = index };
    int r = sys3(SYS_ioctl, fd, SIOCGIFNAME_L, &req);
    if (r < 0) return r == -19 ? -2 : r;
    __builtin_memcpy(d->name, req.name, sizeof(req.name));
    d->index = index;
    r = sys3(SYS_ioctl, fd, SIOCGIFFLAGS_L, &req);
    if (r < 0) return r;
    *flags = req.u.flags;
    d->functional_type = linux_if_functional_type(d->name, *flags);
    if (*flags & IF_MULTICAST) d->flags |= 0x200;
    r = sys3(SYS_ioctl, fd, SIOCGIFMTU_L, &req);
    if (!r) d->mtu = req.u.value;
    return r;
}
static int evaluate(int fd, const struct query *q, struct path *path) {
    uint32_t scope = q->scope;
    if (*q->bound) {
        struct if_req req = {0};
        __builtin_memcpy(req.name, q->bound, 16);
        int r = sys3(SYS_ioctl, fd, SIOCGIFINDEX_L, &req);
        if (r < 0) return r == -19 ? 0 : r;
        if (scope && scope != (unsigned)req.u.value) return 0;
        scope = req.u.value;
    }
    for (int i = 0; i < 2; i++) {
        unsigned family = i ? INET6 : INET;
        if ((q->family && q->family != family) || (q->source_family && q->source_family != family)) continue;
        struct path p = {0};
        static const uint8_t lo6[16] = { [15] = 1 };
        int r = route_lookup(fd, family, q, scope, &p);
        if (r < 0) return r;
        if (!p.index) continue;
        struct interface_details iface = {0};
        unsigned flags;
        r = link_details(fd, p.index, &iface, &flags);
        if (r == -2 || r == -19) continue;
        if (r < 0) return r;
        if (!(flags & IF_UP) || !link_running(iface.name, flags)) continue;
        /* A forced OIF can make Linux invent a loopback egress for a remote
         * peer. A loopback route must actually be classified RTN_LOCAL. */
        if ((flags & IF_LOOPBACK) && !(p.flags & LOCAL)) continue;
        if (((q->localhost && !q->family) || (family == INET ? q->ip[0] == 127 : !__builtin_memcmp(q->ip, lo6, 16))) &&
            !(flags & IF_LOOPBACK)) continue;
        if (q->required_type && q->required_type != iface.functional_type) continue;
        if (q->prohibited_types & (1u << iface.functional_type)) continue;
        /* This shim exposes no Apple peer/companion subtype. For unknown
         * Linux media, restrictions on wired/Wi-Fi/cellular are ambiguous. */
        if (!iface.functional_type && (q->prohibited_types & ((1u << FUNCTIONAL_WIRED) |
            (1u << FUNCTIONAL_WIFI_INFRA) | (1u << FUNCTIONAL_CELLULAR)))) continue;
        /* Cellular is reported expensive (copy_interface) and media of
         * unknown cost are excluded conservatively. No interface is reported
         * constrained: Android's Data Saver is not exposed as Low Data Mode,
         * so PROHIBIT_CONSTRAINED alone keeps a metered cellular path. */
        if ((q->flags & PROHIBIT_EXPENSIVE) &&
            !(flags & IF_LOOPBACK) &&
            iface.functional_type != FUNCTIONAL_WIFI_INFRA &&
            iface.functional_type != FUNCTIONAL_WIRED) continue;
        p.mtu = iface.mtu;
        if (!path->index) *path = p;
        else if (path->index == p.index) path->flags |= p.flags & (IPV4 | IPV6);
    }
    return 0;
}
static int copy_interface(int fd, const void *id, size_t idlen, void *buf, size_t size) {
    if (!id || idlen != 4 || !buf || size < sizeof(struct interface_details)) return -22;
    struct interface_details d = {0};
    unsigned flags;
    int r = link_details(fd, read32(id), &d, &flags);
    if (r < 0) return r;
    if (d.functional_type == FUNCTIONAL_CELLULAR) d.flags |= 0x1; /* XNU IFNET_IS_EXPENSIVE */
    struct if_req req = {0};
    __builtin_memcpy(req.name, d.name, sizeof(req.name));
    if (!sys3(SYS_ioctl, fd, SIOCGIFNETMASK_L, &req)) {
        d.netmask = read32(req.u.bytes + 4);
        d.flags |= 0x80;
    }
    if ((flags & IF_BROADCAST) && !sys3(SYS_ioctl, fd, SIOCGIFBRDADDR_L, &req)) {
        d.broadcast = read32(req.u.bytes + 4);
        d.flags |= 0x100;
    }
    if ((flags & IF_UP) && link_running(d.name, flags) && !(flags & IF_LOOPBACK)) {
        int lookup = open_netlink(0);
        if (lookup < 0) return lookup;
        for (int i = 0; i < 2; i++) {
            struct path path = {0};
            r = route_lookup(lookup, i ? INET6 : INET, NULL, d.index, &path);
            if (r < 0) break;
            if (path.index) d.flags |= i ? 0x2000 : 0x1000;
        }
        sys1(SYS_close, lookup);
        if (r < 0) return r;
    }
    __builtin_memcpy(buf, &d, sizeof(d));
    return 0;
}

static int new_uuid(uuid id, int flow) {
    int r;
    do { r = sys3(SYS_getrandom, id, 16, 0); } while (r == -4);
    if (r != 16) return r < 0 ? r : -5;
    id[6] = (id[6] & 0xf) | 0x40;
    id[8] = (id[8] & 0x3f) | 0x80;
    id[9] = (id[9] & ~1u) | flow;
    return 0;
}

static int add_client(int fd, struct session *s, void *id, size_t idlen, const void *buf, size_t n,
                      struct action_trace *trace) {
    if (!id || idlen != 16 || !buf || !n || n > MAX_PARAMS) return -22;
    struct query q = {0};
    trace->stage = "parse";
    int r = parse_query(&q, buf, n, s->cookie, trace);
    if (r < 0) return r;
    trace->tlv = -1;
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &s->clients[i];
        if (c->size) continue;
        trace->stage = "getrandom";
        r = new_uuid(c->id, 0);
        if (r < 0) return r;
        trace->stage = "notify";
        r = notify(fd);
        if (r < 0) return r;
        c->size = n;
        c->unread = 1;
        c->query = q;
        __builtin_memcpy(c->params, buf, n);
        __builtin_memcpy(id, c->id, 16);
        return 0;
    }
    trace->stage = "client-limit";
    return -28;
}

/* Return the registration index, or flow_count if absent. */
static unsigned flow_index(const struct client *c, const uuid id) {
    for (unsigned i = 0; i < c->flow_count; i++)
        if (!__builtin_memcmp(id, c->flows[i], 16)) return i;
    return c->flow_count;
}
static int owns_uuid(const struct client *c, const uuid id) {
    return (id[9] & 1) ? flow_index(c, id) < c->flow_count : !__builtin_memcmp(id, c->id, 16);
}
static struct client *find_client(struct session *s, const uuid id) {
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &s->clients[i];
        if (c->size && owns_uuid(c, id)) return c;
    }
    return NULL;
}

/* XNU necp_stat_counts. 23G90 nw_path_fillout_route_stats passes 72 bytes
 * at 0x181c46c34 and consumes the traffic counts, RTTs and route flags. */
struct route_stat_counts {
    uint64_t rx_packets, rx_bytes, tx_packets, tx_bytes;
    uint32_t rx_duplicate_bytes, rx_out_of_order_bytes, tx_retransmit;
    uint32_t connect_attempts, connect_successes;
    uint32_t min_rtt, avg_rtt, var_rtt, route_flags, padding;
};
_Static_assert(sizeof(struct route_stat_counts) == 72, "23G90 route statistics");
_Static_assert(offsetof(struct route_stat_counts, min_rtt) == 52, "23G90 RTT offsets");
_Static_assert(offsetof(struct route_stat_counts, route_flags) == 64, "23G90 route flags");

static int copy_route_statistics(struct session *s, const void *id, size_t idlen, void *buf, size_t size) {
    /* No per-route nstat object in the FIB shim. XNU copies a zero snapshot
     * in that case; Linux interface-wide counters are not route counters. */
    static const struct route_stat_counts no_stats;
    uuid key;
    if (!id || idlen != sizeof(key) || !buf || size < sizeof(no_stats)) return -22;
    int r = lsk_copy_bytes(key, id, sizeof(key));
    if (r < 0) return r;
    if (!find_client(s, key)) return -2;
    return lsk_copy_bytes(buf, &no_stats, sizeof(no_stats));
}

struct add_flow_request { uuid agent, registration; uint16_t flags, stats_count; };
_Static_assert(sizeof(struct add_flow_request) == 36, "23G90 socket flow request");

static int flow_action(struct session *s, unsigned action, const void *id, size_t idlen,
                       uint8_t *buf, size_t n) {
    uuid key;
    if (!id || idlen != sizeof(key)) return -22;
    int r = lsk_copy_bytes(key, id, sizeof(key));
    if (r < 0) return r;
    struct client *c = find_client(s, key);
    if (action == REMOVE_FLOW) {
        if ((!buf) != (!n)) return -22; /* optional final statistics, not consumed */
        if (c && (key[9] & 1)) {
            unsigned i = flow_index(c, key);
            c->flow_count--;
            if (i != c->flow_count) __builtin_memcpy(c->flows[i], c->flows[c->flow_count], 16);
        }
        return 0; /* XNU REMOVE_FLOW is idempotent. */
    }

    /* A BSD registration alone neither opens a connection nor assigns a nexus. */
    struct add_flow_request request;
    if (!buf || n < sizeof(request)) return -22;
    if (n != sizeof(request) && n != 60) return -95;
    r = lsk_copy_bytes(&request, buf, sizeof(request));
    if (r < 0) return r;
    if (request.flags || request.stats_count != (n == 60) || __builtin_memcmp(request.agent, null_uuid, 16)) return -95;
    if (request.stats_count) {
        /* Stats allocation is best effort in XNU. No mapping is available:
         * only accept the request form with an empty output address. */
        uint8_t stats[24];
        r = lsk_copy_bytes(stats, buf + sizeof(request), sizeof(stats));
        if (r < 0) return r;
        if (__builtin_memcmp(stats + 16, null_uuid, 8)) return -95;
    }
    if (!c) return -2;
    if (c->flow_count == MAX_FLOWS) return -28;
    r = new_uuid(request.registration, 1);
    if (r < 0) return r;
    r = lsk_copy_bytes(buf + offsetof(struct add_flow_request, registration), request.registration, 16);
    if (r < 0) return r;
    __builtin_memcpy(c->flows[c->flow_count], request.registration, 16);
    c->flow_count++;
    return 0;
}

static size_t put_tlv(uint8_t *p, uint8_t type, const void *v, uint32_t len) {
    *p = type;
    __builtin_memcpy(p + 1, &len, 4);
    __builtin_memcpy(p + 5, v, len);
    return 5 + len;
}
static int write_result(struct client *c, const struct path *p, void *buf, size_t size) {
    uint8_t result[80];
    uint32_t policy = p->index ? 1 : 0; /* PASS or NONE; no invented deny policy */
    size_t n = put_tlv(result, 7, &p->flags, 4);
    n += put_tlv(result + n, 1, c->id, 16);
    n += put_tlv(result + n, 2, &policy, 4);
    if (p->index) {
        uint32_t iface[2] = { 0, p->index }; /* generation, index */
        n += put_tlv(result + n, 5, &p->index, 4);
        n += put_tlv(result + n, 8, iface, sizeof(iface));
        n += put_tlv(result + n, 10, &p->mtu, 4);
    }
    if (n > size) return -22;
    __builtin_memcpy(buf, result, n);
    return (int)n;
}
static void necp_trace_path(unsigned action, const struct path *prev, const struct path *next, int debounced);
static int client_action(int fd, struct session *s, unsigned action, void *id, size_t idlen,
                         void *buf, size_t size, struct action_trace *trace) {
    trace->stage = "arguments";
    if (action == 14 /* UPDATE_CACHE */) return 0;
    if (action == ADD) return add_client(fd, s, id, idlen, buf, size, trace);
    if (action == COPY_INTERFACE) {
        trace->stage = "interface";
        unlock(); /* only the caller's pinned socket is needed */
        int r = copy_interface(fd, id, idlen, buf, size);
        lock();
        return r;
    }
    if (action == COPY_ROUTE_STATISTICS) {
        trace->stage = "route-statistics";
        return copy_route_statistics(s, id, idlen, buf, size);
    }
    if (action == ADD_FLOW || action == REMOVE_FLOW) {
        trace->stage = "flow";
        return flow_action(s, action, id, idlen, buf, size);
    }
    if (action != REMOVE && action != COPY_PARAMETERS && action != COPY_RESULT &&
        action != COPY_UPDATED && action != COPY_FINAL) return -95;
    if (id && idlen != 16) return -34;
    if (action != REMOVE && (!buf || !size)) return -22;
    static const uint8_t zero[16];
    int wildcard = !id || !__builtin_memcmp(id, zero, 16);
    if (wildcard && (action == REMOVE || action == COPY_PARAMETERS)) return -2;
    if (action == REMOVE && (buf || size)) return -95; /* no flow statistics */
    trace->stage = "drain";
    int r = drain_notifications(fd, s);
    if (r < 0) return r;
    int query_fd = -1, debounced = 0;
    trace->stage = "client-lookup";
    r = -2;
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &s->clients[i];
retry_client:
        if (!c->size || (!wildcard && !owns_uuid(c, id))) continue;
        if (action == REMOVE) {
            memset(c, 0, sizeof(*c));
            r = 0;
            break;
        }
        if (action == COPY_PARAMETERS) {
            trace->stage = "parameters";
            r = -22;
            if (size >= c->size) { __builtin_memcpy(buf, c->params, c->size); r = c->size; }
            break;
        }
        if (wildcard && !(c->unread || c->dirty)) continue;
        trace->stage = "route";
        if (query_fd < 0) query_fd = open_netlink(0); /* exclude watch events from lookup replies */
        if (query_fd < 0) { r = query_fd; break; }
        struct path p = {0};
        /* fd pins this session, but another action may remove or reuse its
         * client slot, consume an update, or observe a new route meanwhile. */
        struct query q = c->query;
        uuid client_id;
        __builtin_memcpy(client_id, c->id, sizeof(client_id));
        uint64_t revision = c->revision;
        unlock();
        r = evaluate(query_fd, &q, &p);
        lock();
        if (r < 0) break;
        if (!c->size || __builtin_memcmp(client_id, c->id, sizeof(client_id)) ||
            (!wildcard && !owns_uuid(c, id)) || revision != c->revision) {
            r = -2;
            goto retry_client;
        }
        if (p.index && debounced) s->loss_until = 0; /* recovered within the hold */
        if (!p.index && c->last.index && !c->unread) {
            int64_t now = now_ms();
            if (now >= 0 && (!s->loss_until || now >= s->loss_until + SETTLE_MS)) s->loss_until = now + SETTLE_MS;
            if (now >= 0 && now < s->loss_until) {
                int64_t wait = s->loss_until - now;
                struct { long sec, nsec; } step = { 0, (wait < SETTLE_STEP_MS ? wait : SETTLE_STEP_MS) * 1000000L };
                unlock();
                sys2(SYS_nanosleep, &step, 0);
                lock();
                debounced = 1;
                r = -2;
                goto retry_client;
            }
        }
        if (c->dirty) { c->revision++; c->dirty = 0; }
        int changed = __builtin_memcmp(&p, &c->last, sizeof(p)) != 0;
        if (!c->unread && !changed &&
            (wildcard || action != COPY_RESULT)) {
            if (wildcard) { trace->stage = "client-lookup"; r = -2; continue; }
            r = 0;
            break;
        }
        trace->stage = "result";
        r = write_result(c, &p, buf, size);
        int unread = r < 0 && action != COPY_FINAL;
        if (r >= 0 && changed) necp_trace_path(action, &c->last, &p, debounced);
        if (unread != c->unread || (!unread && changed)) c->revision++;
        c->unread = unread;
        if (!c->unread) c->last = p;
        break;
    }
    if (query_fd >= 0) sys1(SYS_close, query_fd);
    for (unsigned i = 0; i < MAX_CLIENTS; i++) {
        if (s->clients[i].size && (s->clients[i].unread || s->clients[i].dirty)) {
            notify(fd); /* retain level readiness for remaining clients */
            break;
        }
    }
    return r;
}

/* A socket's UUID belongs to the open file description. Do not pin either
 * socket between calls: that would extend the lifetime of the TCP connection
 * or NECP session. The fd number is only a fast path for liveness checks. */
struct socket_binding { uint64_t cookie; int fd; uuid id; };
static struct socket_binding bindings[1024];

int lsk_socket_cookie_is_open(int hint, uint64_t cookie) {
    uint64_t found;
    if (!lsk_socket_cookie(hint, &found) && found == cookie) return 1;
    /* The original fd may have been closed while a dup still owns the socket. */
    int dir = sys4(SYS_openat, -100, "/proc/self/fd", CLOEXEC | 0x10000 /* O_DIRECTORY */, 0);
    if (dir < 0) return dir;
    uint8_t entries[1024];
    int r;
    while ((r = sys3(SYS_getdents64, dir, entries, sizeof(entries))) != 0) {
        if (r == -4) continue;
        if (r < 0) break;
        for (int off = 0; off < r;) {
            const uint8_t *entry = entries + off;
            uint16_t reclen;
            __builtin_memcpy(&reclen, entry + 16, 2); /* Linux dirent64 */
            off += reclen;
            const uint8_t *name = entry + 19;
            if (*name == '.') continue;
            int fd = 0;
            while (*name >= '0' && *name <= '9') fd = fd * 10 + (*name++ - '0');
            if (!*name && !lsk_socket_cookie(fd, &found) && found == cookie) {
                sys1(SYS_close, dir);
                return 1;
            }
        }
    }
    sys1(SYS_close, dir);
    return r;
}

static int check_owner(const uuid id) {
    if (!__builtin_memcmp(id, null_uuid, 16)) return -22;
    int pid = sys0(SYS_getpid);
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        struct session *s = &sessions[i];
        if (s->pid != pid || !find_client(s, id)) continue;
        int live = lsk_socket_cookie_is_open(s->fd, s->cookie);
        if (live < 0) return live;
        return live ? 0 : -2;
    }
    return -2;
}

static int socket_uuid_locked(int fd, uint64_t cookie, uuid id, int set) {
    struct socket_binding *binding = NULL, *slot = NULL;
    const unsigned count = sizeof(bindings) / sizeof(bindings[0]);
    for (unsigned i = 0; i < count; i++) {
        if (bindings[i].cookie == cookie) { binding = &bindings[i]; break; }
        if (!bindings[i].cookie && !slot) slot = &bindings[i];
    }
    if (!set) {
        __builtin_memcpy(id, binding ? binding->id : null_uuid, 16);
        return 0;
    }
    int r = check_owner(id);
    if (r < 0) {
        if (binding) binding->cookie = 0; /* XNU clears an invalid replacement. */
        return r;
    }
    if (binding) slot = binding;
    if (!slot) {
        for (unsigned i = 0; i < count; i++) {
            r = lsk_socket_cookie_is_open(bindings[i].fd, bindings[i].cookie);
            if (r < 0) return r;
            if (!r) { slot = &bindings[i]; break; }
        }
        if (!slot) return -28;
    }
    slot->cookie = cookie;
    slot->fd = fd;
    __builtin_memcpy(slot->id, id, 16);
    return 0;
}

int lsk_necp_socket_uuid(int fd, uint8_t id[16], int set) {
    int pin = sys3(SYS_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
    if (pin < 0) return pin;
    int domain;
    unsigned len = sizeof(domain);
    int r = sys5(SYS_getsockopt, pin, 1, 39 /* SO_DOMAIN */, &domain, &len);
    if (!r && domain != INET && domain != INET6) r = -22;
    uint64_t cookie;
    if (!r) r = lsk_socket_cookie(pin, &cookie);
    if (!r) {
        lock();
        r = socket_uuid_locked(fd, cookie, id, set);
        unlock();
    }
    sys1(SYS_close, pin);
    return r;
}
#ifdef __linux__
#define lsk_getenv getenv
#else
extern const char *lsk_getenv(const char *name);
#endif
static void necp_trace_u64(char *b, size_t *n, uint64_t v) {
    char t[24]; size_t k = 0;
    do { t[k++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    while (k) b[(*n)++] = t[--k];
}
static void necp_trace_str(char *b, size_t *n, const char *s) {
    while (*s) b[(*n)++] = *s++;
}
static void necp_trace_action(int fd, uint32_t action, size_t idlen, size_t size, int r,
                              const struct action_trace *trace) {
    const char *e = lsk_getenv("IOSWINE_NECP_TRACE");
    if (!e || e[0] != '1') return;
    char out[256]; size_t n = 0;
    necp_trace_str(out, &n, "[necp] fd=");
    if (fd < 0) out[n++] = '-';
    necp_trace_u64(out, &n, fd < 0 ? -(int64_t)fd : fd);
    necp_trace_str(out, &n, " action="); necp_trace_u64(out, &n, action);
    necp_trace_str(out, &n, " idlen="); necp_trace_u64(out, &n, idlen);
    necp_trace_str(out, &n, " size="); necp_trace_u64(out, &n, size);
    necp_trace_str(out, &n, " r=");
    if (r < 0) { out[n++] = '-'; necp_trace_u64(out, &n, (uint64_t)(-r)); }
    else necp_trace_u64(out, &n, (uint64_t)r);
    if (r < 0) {
        necp_trace_str(out, &n, " stage="); necp_trace_str(out, &n, trace->stage);
        if (trace->tlv >= 0) {
            necp_trace_str(out, &n, " tlv="); necp_trace_u64(out, &n, trace->tlv);
            out[n++] = ':'; necp_trace_u64(out, &n, trace->len);
            if (trace->val) { necp_trace_str(out, &n, " val="); necp_trace_u64(out, &n, trace->val); }
        }
    }
    out[n++] = '\n';
    sys3(SYS_write, 2, (long)out, (long)n);
}
static void necp_trace_hex(char *b, size_t *n, uint32_t v) {
    b[(*n)++] = '0'; b[(*n)++] = 'x';
    int shift = 28;
    while (shift > 0 && !(v >> shift)) shift -= 4;
    for (; shift >= 0; shift -= 4) b[(*n)++] = "0123456789abcdef"[(v >> shift) & 15];
}
/* One line per published path change: the live check for re-attach handling. */
static void necp_trace_path(unsigned action, const struct path *prev, const struct path *next, int debounced) {
    const char *e = lsk_getenv("IOSWINE_NECP_TRACE");
    if (!e || e[0] != '1') return;
    char out[160]; size_t n = 0;
    necp_trace_str(out, &n, "[necp] path action="); necp_trace_u64(out, &n, action);
    necp_trace_str(out, &n, " index="); necp_trace_u64(out, &n, prev->index);
    necp_trace_str(out, &n, "->"); necp_trace_u64(out, &n, next->index);
    necp_trace_str(out, &n, " flags="); necp_trace_hex(out, &n, prev->flags);
    necp_trace_str(out, &n, "->"); necp_trace_hex(out, &n, next->flags);
    necp_trace_str(out, &n, " debounced="); necp_trace_u64(out, &n, (unsigned)debounced);
    out[n++] = '\n';
    sys3(SYS_write, 2, (long)out, (long)n);
}

int lsk_necp_client_action(int fd, uint32_t action, void *id, size_t idlen, void *buf, size_t size) {
    struct action_trace trace = { .stage = "dup", .tlv = -1 };
    int pin = sys3(SYS_fcntl, fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
    if (pin < 0) {
        necp_trace_action(fd, action, idlen, size, pin, &trace);
        return finish(pin);
    }
    uint64_t cookie;
    trace.stage = "cookie";
    int r = lsk_socket_cookie(pin, &cookie);
    if (!r) {
        r = -9;
        trace.stage = "session-lookup";
        lock();
        for (unsigned i = 0; i < MAX_SESSIONS; i++) {
            if (sessions[i].cookie != cookie) continue;
            r = client_action(pin, &sessions[i], action, id, idlen, buf, size, &trace);
            break;
        }
        unlock();
    }
    sys1(SYS_close, pin);
    necp_trace_action(fd, action, idlen, size, r, &trace);
    return finish(r == -88 ? -9 : r);
}

int lsk_necp_match_policy(const void *params, size_t size, void *result) {
    (void)params; (void)size; (void)result;
    return finish(-95);
}
int lsk_necp_session_open(uint32_t flags) {
    (void)flags;
    return finish(-95);
}
int lsk_necp_session_action(int fd, uint32_t action, void *in, size_t insize, void *out, size_t outsize) {
    (void)fd; (void)action; (void)in; (void)insize; (void)out; (void)outsize;
    return finish(-95);
}
