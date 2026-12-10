/* 23G90 libsystem_info's _getifaddrs (0x19b2f70a4) reads the six ints at
 * 0x19b319320 and calls sysctl twice. XNU bsd/net/rtsock.c:sysctl_iflist
 * emits a v5 if_msghdr followed by ifa_msghdrs of the same index. */
#include "iflist.h"
#include "linux.h"
#include <linux/errno.h>
#include <linux/if_arp.h>
#include <linux/rtnetlink.h>
#include <sys/socket.h>

void *memset(void *, int, size_t); /* freestanding lsk_mem.c */

enum { D_IFINFO = 14, D_NEWADDR = 12, D_AF_LINK = 18, D_AF_INET6 = 30,
       RTA_MASK = 4, RTA_IFP = 16, RTA_IFA_ADDR = 32, RTA_BRD = 128 };

struct route_header {
    uint16_t len;
    uint8_t version, type;
    uint32_t addrs, flags;
    uint16_t index, pad;
};
struct link_msg {
    struct route_header h;
    struct { /* Darwin if_data, not the 64-bit counters of NET_RT_IFLIST2 */
        uint8_t type, typelen, physical, addrlen, hdrlen, quotas[3];
        uint32_t mtu, metric, baudrate, ipackets, ierrors, opackets, oerrors;
        uint32_t collisions, ibytes, obytes, imcasts, omcasts, iqdrops;
        uint32_t remainder[9];
    } stats;
    struct {
        uint8_t len, family;
        uint16_t index;
        uint8_t type, nlen, alen, slen;
        uint8_t data[];
    } dl;
};
struct addr_msg {
    struct route_header h;
    uint32_t metric;
    uint8_t addresses[];
};
_Static_assert(offsetof(struct link_msg, dl) == 112, "Darwin if_msghdr");
_Static_assert(offsetof(struct link_msg, dl.data) == 120, "Darwin sockaddr_dl");
_Static_assert(offsetof(struct addr_msg, addresses) == 20, "Darwin ifa_msghdr");

/* A private snapshot: never publish half a dump or depend on a previous
 * caller's size query. Small arena allocations are all freed together. */
struct page { struct page *next; size_t used; };
struct record { struct record *next; struct route_header h; };
struct interface {
    struct interface *next;
    struct record *first, *last;
    uint16_t index;
};
struct snapshot {
    struct page *pages;
    struct interface *buckets[64];
    size_t length;
};

enum { PAGE_BYTES = 16384 };
static void *map_buffer(size_t len) {
    return sys_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static void *alloc_record(struct snapshot *s, size_t size) {
    size = (size + 7) & ~(size_t)7;
    if (size > PAGE_BYTES - sizeof(struct page)) return NULL;
    struct page *p = s->pages;
    if (!p || size > PAGE_BYTES - p->used) {
        p = map_buffer(PAGE_BYTES);
        if ((intptr_t)p < 0) return NULL;
        p->used = sizeof(*p);
        p->next = s->pages;
        s->pages = p;
    }
    void *result = (char *)p + p->used;
    p->used += size;
    return result;
}

static void *append(struct snapshot *s, struct interface *i, uint16_t size, int type, int addrs) {
    struct record *r = alloc_record(s, offsetof(struct record, h) + size);
    if (!r) return NULL;
    if (i->last) i->last->next = r;
    else i->first = r;
    i->last = r;
    r->h = (struct route_header){ .len = size, .version = 5, .type = type,
        .addrs = addrs, .index = i->index };
    s->length += size;
    return &r->h;
}

static int attributes(struct rtattr *a, int len, struct rtattr **table, unsigned count) {
    for (; RTA_OK(a, len); a = RTA_NEXT(a, len)) {
        if (a->rta_type < count) table[a->rta_type] = a;
    }
    return len == 0 ? 0 : -EIO;
}

static int read_link(struct snapshot *s, struct nlmsghdr *n) {
    if (n->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifinfomsg))) return -EIO;
    struct ifinfomsg *l = NLMSG_DATA(n);
    if (l->ifi_index <= 0 || l->ifi_index > UINT16_MAX) return -EOVERFLOW;
    struct rtattr *a[IFLA_STATS + 1] = {0};
    if (attributes(IFLA_RTA(l), IFLA_PAYLOAD(n), a, IFLA_STATS + 1) < 0) return -EIO;
    if (!a[IFLA_IFNAME]) return -EIO;
    const char *name = RTA_DATA(a[IFLA_IFNAME]);
    size_t nlen = RTA_PAYLOAD(a[IFLA_IFNAME]);
    if (nlen < 2 || nlen > IFNAMSIZ || name[nlen - 1] != '\0') return -EIO;
    nlen--;
    size_t alen = a[IFLA_ADDRESS] ? RTA_PAYLOAD(a[IFLA_ADDRESS]) : 0;
    size_t slen = 8 + nlen + alen;
    slen = RTA_ALIGN(slen < 20 ? 20 : slen); /* XNU dlil_alloc_lladdr */
    if (slen > UINT8_MAX) return -EOVERFLOW;

    struct interface *i = alloc_record(s, sizeof(*i));
    if (!i) return -ENOMEM;
    i->index = l->ifi_index;
    struct interface **bucket = &s->buckets[i->index % 64];
    i->next = *bucket;
    *bucket = i;
    struct link_msg *m = append(s, i, offsetof(struct link_msg, dl) + slen, D_IFINFO, RTA_IFP);
    if (!m) return -ENOMEM;
    /* UP through ALLMULTI (low 10 bits) agree. Linux MASTER/SLAVE,
     * LOWER_UP, etc. must not turn into unrelated Darwin flags. */
    m->h.flags = (l->ifi_flags & 0x3ff) | ((l->ifi_flags & IFF_MULTICAST) ? 0x8000 : 0);
    uint8_t type = 1; /* IFT_OTHER for unclassified media */
    if (l->ifi_type == ARPHRD_ETHER) type = 6;
    if (l->ifi_type == ARPHRD_PPP) type = 23;
    if (l->ifi_type == ARPHRD_LOOPBACK) type = 24;
    m->stats.type = m->dl.type = type;
    m->dl.len = slen;
    m->dl.family = D_AF_LINK;
    m->dl.index = i->index;
    m->dl.nlen = nlen;
    m->stats.addrlen = m->dl.alen = alen;
    __builtin_memcpy(m->dl.data, name, nlen);
    if (alen) __builtin_memcpy(m->dl.data + nlen, RTA_DATA(a[IFLA_ADDRESS]), alen);
    if (a[IFLA_MTU] && RTA_PAYLOAD(a[IFLA_MTU]) == 4)
        __builtin_memcpy(&m->stats.mtu, RTA_DATA(a[IFLA_MTU]), 4);
    if (a[IFLA_STATS] && RTA_PAYLOAD(a[IFLA_STATS]) >= offsetof(struct rtnl_link_stats, rx_length_errors)) {
        const struct rtnl_link_stats *st = RTA_DATA(a[IFLA_STATS]);
        m->stats.ipackets = st->rx_packets;
        m->stats.opackets = st->tx_packets;
        m->stats.ierrors = st->rx_errors;
        m->stats.oerrors = st->tx_errors;
        m->stats.collisions = st->collisions;
        m->stats.ibytes = st->rx_bytes;
        m->stats.obytes = st->tx_bytes;
        m->stats.imcasts = st->multicast;
        m->stats.iqdrops = st->rx_dropped;
    }
    return 0;
}

static void put_address(uint8_t *sa, size_t bytes, const uint8_t *ip, uint32_t index) {
    sa[0] = bytes == 4 ? 16 : 28;
    sa[1] = bytes == 4 ? AF_INET : D_AF_INET6;
    __builtin_memcpy(sa + (bytes == 4 ? 4 : 8), ip, bytes);
    if (bytes == 16 && ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80)
        __builtin_memcpy(sa + 24, &index, 4); /* sin6_scope_id for link-local addresses */
}

static int read_address(struct snapshot *s, struct nlmsghdr *n) {
    if (n->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifaddrmsg))) return -EIO;
    struct ifaddrmsg *ifa = NLMSG_DATA(n);
    if (ifa->ifa_family != AF_INET && ifa->ifa_family != AF_INET6) return 0;
    struct interface *i = s->buckets[ifa->ifa_index % 64];
    while (i && i->index != ifa->ifa_index) i = i->next;
    if (!i) return -EAGAIN; /* Interface added between dumps: retry a fresh snapshot. */
    struct rtattr *a[IFA_BROADCAST + 1] = {0};
    if (attributes(IFA_RTA(ifa), IFA_PAYLOAD(n), a, IFA_BROADCAST + 1) < 0) return -EIO;
    struct rtattr *local = a[IFA_LOCAL] ? a[IFA_LOCAL] : a[IFA_ADDRESS];
    struct rtattr *dest = a[IFA_BROADCAST];
    if ((i->first->h.flags & IFF_POINTOPOINT) && a[IFA_LOCAL]) dest = a[IFA_ADDRESS];
    size_t bytes = ifa->ifa_family == AF_INET ? 4 : 16;
    size_t sa_len = bytes == 4 ? 16 : 28;
    if (!local || RTA_PAYLOAD(local) != bytes || ifa->ifa_prefixlen > bytes * 8 ||
        (dest && RTA_PAYLOAD(dest) != bytes)) return -EIO;

    /* XNU trims IPv4 masks (a zero-length /0 occupies four bytes in the
     * stream); RTM_NEWADDR keeps the full sockaddr_in6 for IPv6 masks. */
    unsigned bits = ifa->ifa_prefixlen;
    size_t mask_len = bytes == 16 ? 28 : (bits ? 4 + (bits + 7) / 8 : 0);
    size_t mask_space = mask_len ? RTA_ALIGN(mask_len) : 4;
    size_t length = sizeof(struct addr_msg) + mask_space + sa_len + (dest ? sa_len : 0);
    int addrs = RTA_MASK | RTA_IFA_ADDR | (dest ? RTA_BRD : 0);
    struct addr_msg *m = append(s, i, length, D_NEWADDR, addrs);
    if (!m) return -ENOMEM;
    uint8_t *mask = m->addresses;
    mask[0] = mask_len;
    if (mask_len) mask[1] = bytes == 4 ? AF_INET : D_AF_INET6;
    uint8_t *prefix = mask + (bytes == 4 ? 4 : 8);
    __builtin_memset(prefix, 0xff, bits / 8);
    if (bits % 8) prefix[bits / 8] = (uint8_t)(0xff << (8 - bits % 8));
    put_address(mask + mask_space, bytes, RTA_DATA(local), i->index);
    if (dest) put_address(mask + mask_space + sa_len, bytes, RTA_DATA(dest), i->index);
    return 0;
}

static int parse_packet(struct snapshot *s, struct nlmsghdr *n, unsigned len, int request) {
    for (; NLMSG_OK(n, len); n = NLMSG_NEXT(n, len)) {
        if (NLMSG_ALIGN(n->nlmsg_len) > len) return -EIO;
        if (n->nlmsg_seq != (uint32_t)request) return -EIO;
        if (n->nlmsg_flags & NLM_F_DUMP_INTR) return -EAGAIN;
        if (n->nlmsg_type == NLMSG_ERROR || n->nlmsg_type == NLMSG_DONE) {
            int status = 0;
            if (n->nlmsg_len >= NLMSG_LENGTH(sizeof(status))) {
                __builtin_memcpy(&status, NLMSG_DATA(n), sizeof(status));
            } else if (n->nlmsg_len != NLMSG_HDRLEN || n->nlmsg_type != NLMSG_DONE) {
                return -EIO;
            }
            if (status < 0) return status;
            return n->nlmsg_type == NLMSG_DONE && !status && NLMSG_ALIGN(n->nlmsg_len) == len ? 1 : -EIO;
        }
        int err;
        if (request == RTM_GETLINK && n->nlmsg_type == RTM_NEWLINK) err = read_link(s, n);
        else if (request == RTM_GETADDR && n->nlmsg_type == RTM_NEWADDR) err = read_address(s, n);
        else return -EIO;
        if (err) return err;
    }
    return len ? -EIO : 0;
}

static int read_dump(int fd, int request, struct snapshot *s) {
    struct { struct nlmsghdr h; struct ifinfomsg body; } req = {
        .h.nlmsg_len = NLMSG_LENGTH(request == RTM_GETLINK ? sizeof(struct ifinfomsg) : sizeof(struct ifaddrmsg)),
        .h.nlmsg_type = request, .h.nlmsg_seq = request, .h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP
    };
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    long r = sys6(SYS_sendto, fd, (long)&req, req.h.nlmsg_len, 0, (long)&kernel, sizeof(kernel));
    if (r < 0) return r;
    if (r != req.h.nlmsg_len) return -EIO;
    /* Keep one receive buffer for the dump. Peek without MSG_TRUNC so even a
     * receiver that translates netlink headers sees at most the buffer size. */
    size_t capacity = 32768;
    void *packet = map_buffer(capacity);
    for (;;) {
        if ((intptr_t)packet < 0) return (intptr_t)packet;
        r = sys6(SYS_recvfrom, fd, (long)packet, capacity, MSG_PEEK, 0, 0);
        if (r < 0) break;
        if (r >= (long)capacity) {
            if (capacity > INT32_MAX / 2) { r = -EOVERFLOW; break; }
            sys_munmap(packet, capacity);
            capacity *= 2;
            packet = map_buffer(capacity);
            continue;
        }
        struct sockaddr_nl peer = {0};
        unsigned peerlen = sizeof(peer);
        r = sys6(SYS_recvfrom, fd, (long)packet, capacity, 0, (long)&peer, (long)&peerlen);
        if (r < 0) break;
        if (r < (long)sizeof(struct nlmsghdr) || (size_t)r >= capacity || peerlen != sizeof(peer) ||
            peer.nl_family != AF_NETLINK || peer.nl_pid != 0) {
            r = -EIO;
            break;
        }
        r = parse_packet(s, packet, r, request);
        if (r) break;
    }
    sys_munmap(packet, capacity);
    return r == 1 ? 0 : r;
}

int lsk_net_sysctl(const int *name, uint32_t namelen, void *oldp, size_t *oldlenp,
                   const void *newp, size_t newlen) {
    /* CTL_NET, PF_ROUTE, 0, AF_UNSPEC, NET_RT_IFLIST, all interfaces. */
    if (namelen != 6 || name[1] != 17 || name[2] != 0 || name[3] != 0 ||
        name[4] != 3 || name[5] != 0) return -ENOENT;
    if (newp && newlen) return -EPERM;
    struct snapshot s;
    memset(&s, 0, sizeof(s));
    int fd = sys3(SYS_socket, AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return fd;
    int err = read_dump(fd, RTM_GETLINK, &s);
    if (!err) err = read_dump(fd, RTM_GETADDR, &s);
    sys1(SYS_close, fd);
    if (!err) {
        /* No partial records on ENOMEM. Return the current size even if
         * the interfaces grew between calls: 23G90 getifaddrs doubles the
         * returned oldlen (0x19b2f7180), so returning zero cannot progress. */
        if (oldp && (!oldlenp || *oldlenp < s.length)) err = -ENOMEM;
        else if (oldp) {
            uint8_t *p = oldp;
            for (size_t b = 0; b < 64; b++) {
                for (struct interface *i = s.buckets[b]; i; i = i->next) {
                    for (struct record *r = i->first; r; r = r->next) {
                        __builtin_memcpy(p, &r->h, r->h.len);
                        p += r->h.len;
                    }
                }
            }
        }
        if (oldlenp) *oldlenp = s.length;
    }
    while (s.pages) {
        struct page *p = s.pages;
        s.pages = p->next;
        sys_munmap(p, PAGE_BYTES);
    }
    return err;
}
