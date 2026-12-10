/* Decode the arm64 Darwin routing stream independently of its producer and
 * compare it with libc's getifaddrs in the same Linux network namespace. */
#include "iflist.h"
#include <assert.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static const int mib[] = {4,17,0,0,3,0};

static uint16_t u16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static const void *ip(const struct sockaddr *sa) {
    if (sa->sa_family == AF_INET) return &((const struct sockaddr_in *)sa)->sin_addr;
    assert(sa->sa_family == AF_INET6);
    return &((const struct sockaddr_in6 *)sa)->sin6_addr;
}

struct entry { const struct ifaddrs *ifa; int seen; };

static const struct ifaddrs *match(struct entry *entries, size_t count, const char *name,
                                   int af, const uint8_t *addr, size_t bytes) {
    for (size_t j = 0; j < count; j++) {
        const struct ifaddrs *ifa = entries[j].ifa;
        int family = ifa->ifa_addr ? ifa->ifa_addr->sa_family : AF_PACKET;
        if (entries[j].seen || family != af) continue;
        if (strcmp(name, ifa->ifa_name)) {
            /* glibc may use IFA_LABEL for an IPv4 alias; Darwin shares the
             * IFINFO name and index across that interface's addresses. */
            size_t n = strcspn(ifa->ifa_name, ":");
            if (af != AF_INET || strlen(name) != n || strncmp(name, ifa->ifa_name, n)) continue;
        }
        if (af != AF_PACKET && memcmp(ip(ifa->ifa_addr), addr, bytes)) continue;
        entries[j].seen = 1;
        return ifa;
    }
    assert(!"record has no matching Linux interface/address");
    return NULL;
}

static size_t compare(const uint8_t *p, size_t len, struct entry *entries, size_t count) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct ifreq ifr = {0};
    const struct ifaddrs *link = NULL;
    uint16_t index = 0;
    size_t records = 0;
    while (len) {
        assert(len >= 16 && p[2] == 5);
        size_t n = u16(p);
        assert(n >= 16 && n <= len && !(n % 4));
        uint32_t addrs = u32(p + 4);
        if (p[3] == 14) { /* if_msghdr and sockaddr_dl */
            assert(n >= 132 && addrs == 0x10);
            const uint8_t *dl = p + 112;
            assert(n == 112u + dl[0] && dl[1] == 18 && dl[5] > 0 && dl[5] < IFNAMSIZ);
            assert(8 + dl[5] + dl[6] <= dl[0]);
            memcpy(ifr.ifr_name, dl + 8, dl[5]);
            ifr.ifr_name[dl[5]] = '\0';
            link = match(entries, count, ifr.ifr_name, AF_PACKET, NULL, 0);
            const struct sockaddr_ll *ll = (const void *)link->ifa_addr;
            index = u16(p + 12);
            assert(index == if_nametoindex(ifr.ifr_name) && index == u16(dl + 2));
            assert(dl[6] == (ll ? ll->sll_halen : 0) && p[19] == dl[6]);
            if (ll) assert(!memcmp(dl + 8 + dl[5], ll->sll_addr, ll->sll_halen));
            assert(p[16] == dl[4]);
            if (link->ifa_flags & IFF_LOOPBACK) assert(dl[4] == 24);
            assert(u32(p + 8) == ((link->ifa_flags & 0x3ff) |
                   ((link->ifa_flags & IFF_MULTICAST) ? 0x8000u : 0)));
            assert(!ioctl(fd, SIOCGIFMTU, &ifr));
            assert(u32(p + 24) == (unsigned)ifr.ifr_mtu);
        } else { /* ifa_msghdr and its ordered RTAX_NETMASK, IFA, [BRD] */
            assert(p[3] == 12 && link && index == u16(p + 12));
            assert((addrs == 0x24 || addrs == 0xa4) && n >= 20 + 4 + 16);
            const uint8_t *mask = p + 20;
            size_t step = mask[0] ? (mask[0] + 3u) & ~3u : 4;
            assert(20 + step + 16 <= n);
            const uint8_t *sa = mask + step;
            int af = sa[1] == 2 ? AF_INET : AF_INET6;
            size_t bytes = af == AF_INET ? 4 : 16, off = af == AF_INET ? 4 : 8;
            assert((sa[1] == 2 || sa[1] == 30) && sa[0] == (bytes == 4 ? 16 : 28));
            assert(n == 20 + step + ((addrs & 0x80) ? 2 : 1) * sa[0]);
            const struct ifaddrs *ifa = match(entries, count, ifr.ifr_name, af, sa + off, bytes);
            if (af == AF_INET6)
                assert(u32(sa + 24) == ((const struct sockaddr_in6 *)ifa->ifa_addr)->sin6_scope_id);
            assert(ifa->ifa_netmask && (!mask[0] || mask[1] == sa[1]));
            assert(!mask[0] || (mask[0] >= off && mask[0] <= sa[0]));
            for (size_t k = 0; k < bytes; k++) {
                uint8_t m = off + k < mask[0] ? mask[off + k] : 0;
                assert(m == ((const uint8_t *)ip(ifa->ifa_netmask))[k]);
            }
            if (addrs & 0x80) {
                assert(ifa->ifa_dstaddr && ifa->ifa_dstaddr->sa_family == af);
                assert(!memcmp(sa + sa[0] + off, ip(ifa->ifa_dstaddr), bytes));
            } else if ((ifa->ifa_flags & IFF_BROADCAST) && ifa->ifa_broadaddr) {
                /* glibc may expose IFA_ADDRESS as dstaddr even when the
                 * kernel did not supply an IFA_BROADCAST attribute. */
                assert(!memcmp(ip(ifa->ifa_addr), ip(ifa->ifa_broadaddr), bytes));
            }
        }
        p += n;
        len -= n;
        records++;
    }
    close(fd);
    for (size_t j = 0; j < count; j++) assert(entries[j].seen);
    return records;
}

int main(void) {
    size_t len = 0;
    assert(lsk_net_sysctl(mib, 6, NULL, &len, NULL, 0) == 0 && len > 0);
    int unknown[6];
    for (size_t i = 1; i < 6; i++) {
        memcpy(unknown, mib, sizeof(unknown));
        unknown[i]++;
        assert(lsk_net_sysctl(unknown, 6, NULL, &len, NULL, 0) == -ENOENT);
    }
    for (int op = 1; op <= 6; op++) { /* In particular, neither route dump nor IFLIST2 is an IFLIST. */
        if (op == 3) continue;
        memcpy(unknown, mib, sizeof(unknown));
        unknown[4] = op;
        assert(lsk_net_sysctl(unknown, 6, NULL, &len, NULL, 0) == -ENOENT);
    }
    assert(lsk_net_sysctl(mib, 5, NULL, &len, NULL, 0) == -ENOENT);
    assert(lsk_net_sysctl(mib, 6, NULL, &len, "x", 1) == -EPERM);
    size_t short_len = 1;
    uint8_t guard = 0xab;
    assert(lsk_net_sysctl(mib, 6, &guard, &short_len, NULL, 0) == -ENOMEM);
    assert(guard == 0xab && short_len == len); /* getifaddrs can retry using the returned size */

    struct ifaddrs *list;
    assert(!getifaddrs(&list));
    size_t count = 0;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) count++;
    struct entry *entries = calloc(count, sizeof(*entries));
    assert(entries);
    count = 0;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        /* glibc returns a NULL ifa_addr for links without a hardware address. */
        int af = i->ifa_addr ? i->ifa_addr->sa_family : AF_PACKET;
        if (af == AF_PACKET || af == AF_INET || af == AF_INET6) entries[count++].ifa = i;
    }
    uint8_t *buf = malloc(len + 2);
    assert(buf);
    memset(buf, 0xab, len + 2);
    size_t actual = len;
    assert(lsk_net_sysctl(mib, 6, buf + 1, &actual, NULL, 0) == 0);
    assert(actual == len && buf[0] == 0xab && buf[len + 1] == 0xab);
    size_t records = compare(buf + 1, len, entries, count);
    assert(records == count);
    free(buf);
    free(entries);
    freeifaddrs(list);
    printf("iflist_test: %zu Darwin records matched Linux getifaddrs\n", records);
    return 0;
}
