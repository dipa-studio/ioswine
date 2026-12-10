#define _GNU_SOURCE
#include "necp.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int checks;
static _Thread_local int darwin_errno;
#define CHECK(x) do { checks++; if (!(x)) { \
    fprintf(stderr, "necp_test:%d: %s (Darwin errno %d, Linux errno %d)\n", \
            __LINE__, #x, darwin_errno, errno); exit(1); } } while (0)
#define ERROR(x, err) do { darwin_errno = 0; CHECK((x) == -1); CHECK(darwin_errno == (err)); } while (0)
void set_errno(int e) { darwin_errno = e; }
int linux_to_darwin_errno(long r) {
    if (r == -EINPROGRESS) return 36;
    return r == -EOPNOTSUPP ? 45 : (int)-r;
}

#ifndef NECP_BSD_SOCKOPT_TEST
/* The standalone host runner links necp.c alone. Use kernel uaccess just as
 * the production bsd_io.c helper does, including faults on a read-only dst. */
long lsk_copy_bytes(void *dst, const void *src, size_t size) {
    struct iovec local = {dst, size}, remote = {(void *)src, size};
    ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (n < 0) return -errno;
    return (size_t)n == size ? 0 : -EFAULT;
}
#endif

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static unsigned tlv(uint8_t *out, int type, const void *value, uint32_t n) {
    out[0] = type;
    memcpy(out + 1, &n, 4);
    memcpy(out + 5, value, n);
    return 5 + n;
}
static int address(uint8_t *out, int family, const char *ip) {
    uint8_t sa[28] = { family == AF_INET ? 16 : 28, family == AF_INET ? 2 : 30 };
    sa[2] = 0x12; sa[3] = 0x34;
    CHECK(inet_pton(family, ip, sa + (family == AF_INET ? 4 : 8)) == 1);
    return tlv(out, 201, sa, sizeof(sa)); /* Network uses the padded sockaddr union */
}
static int hostname(uint8_t *out, const char *name) {
    uint8_t ep[64] = {0};
    ep[0] = 9 + strlen(name); ep[4] = 2;
    memcpy(ep + 8, name, strlen(name) + 1);
    return tlv(out, 201, ep, ep[0] < 28 ? 28 : ep[0]);
}
static int act(int fd, int action, uint8_t *id, void *buf, size_t n) {
    return lsk_necp_client_action(fd, action, id, 16, buf, n);
}
struct decoded { uint32_t flags, index, mtu, policy; uint8_t id[16]; };
static struct decoded decode(const uint8_t *buf, int n) {
    struct decoded d = {0};
    unsigned seen = 0;
    CHECK(n > 0);
    while (n) {
        CHECK(n >= 5);
        unsigned t = *buf, len = u32(buf + 1);
        CHECK(len <= (unsigned)n - 5 && t < 31 && !(seen & (1u << t)));
        seen |= 1u << t;
        const uint8_t *v = buf + 5;
        switch (t) {
        case 1: CHECK(len == 16); memcpy(d.id, v, 16); break;
        case 2: CHECK(len == 4); d.policy = u32(v); break;
        case 5: CHECK(len == 4); d.index = u32(v); break;
        case 7: CHECK(len == 4); d.flags = u32(v); break;
        case 8: CHECK(len == 8 && u32(v + 4) == d.index); break;
        case 10: CHECK(len == 4); d.mtu = u32(v); break;
        default: CHECK(0);
        }
        buf += 5 + len; n -= 5 + (int)len;
    }
    CHECK((seen & 0x86) == 0x86); /* FLAGS, ID, POLICY */
    if (d.flags & 32) CHECK(d.index && d.mtu && d.policy == 1);
    else CHECK(seen == 0x86 && !d.flags && !d.policy);
    return d;
}
static struct decoded result(int fd, uint8_t *id, unsigned action) {
    uint8_t buf[1536];
    int n = act(fd, action, id, buf, sizeof(buf));
    struct decoded d = decode(buf, n);
    if (id) CHECK(!memcmp(id, d.id, 16));
    return d;
}
static int ready(int fd, int ms) {
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int r = poll(&p, 1, ms);
    CHECK(r >= 0 && (!r || p.revents == POLLIN));
    return r;
}
static int fd_count(void) {
    DIR *dir = opendir("/proc/self/fd"); CHECK(dir);
    int n = 0;
    while (readdir(dir)) n++;
    closedir(dir);
    return n;
}

/* Reproduce the NECP open failure without loading Apple frameworks. Linux
 * returns a u64 for SO_COOKIE and rejects the four-byte int option ABI. */
static void socket_cookie_abi(void) {
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    CHECK(fd >= 0);
    uint64_t value[2] = {UINT64_MAX, UINT64_MAX};
    socklen_t len = sizeof(value);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_COOKIE, value, &len) == 0);
    CHECK(len == sizeof(value[0]) && value[0] && value[1] == UINT64_MAX);

    int alias = fcntl(fd, F_DUPFD_CLOEXEC, 0); CHECK(alias >= 0);
    CHECK(close(fd) == 0);
    int fresh = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0); CHECK(fresh == fd);
    uint64_t cookie = 0;
    CHECK(getsockopt(alias, SOL_SOCKET, SO_COOKIE, &cookie, &len) == 0 && cookie == value[0]);
    CHECK(getsockopt(fresh, SOL_SOCKET, SO_COOKIE, &cookie, &len) == 0 && cookie != value[0]);
    len = sizeof(uint32_t);
    value[0] = UINT64_MAX;
    CHECK(getsockopt(alias, SOL_SOCKET, SO_COOKIE, value, &len) == -1 && errno == EINVAL);
    CHECK(len == sizeof(uint32_t) && value[0] == UINT64_MAX);
    len = sizeof(value);
    CHECK(getsockopt(alias, SOL_SOCKET, SO_COOKIE, NULL, &len) == -1 && errno == EFAULT);
    CHECK(len == sizeof(value));
    close(alias); close(fresh);
}

static void check_iface(int fd, uint32_t index) {
    char name[IF_NAMESIZE]; CHECK(if_indextoname(index, name));
    uint8_t storage[118]; memset(storage, 0xa5, sizeof(storage));
    uint8_t *details = storage + 1; /* unaligned caller buffers */
    CHECK(lsk_necp_client_action(fd, 9, &index, 4, details, 116) == 0);
    CHECK(storage[0] == 0xa5 && storage[117] == 0xa5);
    CHECK(!strcmp((char *)details, name) && u32(details + 24) == index);
    if (!strcmp(name, "lo")) CHECK(u32(details + 32) == 1);
    struct ifreq req = {0}; strcpy(req.ifr_name, name);
    int s = socket(AF_INET, SOCK_DGRAM, 0); CHECK(s >= 0);
    CHECK(ioctl(s, SIOCGIFMTU, &req) == 0 && u32(details + 44) == (unsigned)req.ifr_mtu);
    close(s);
    ERROR(lsk_necp_client_action(fd, 9, &index, 16, details, 116), 22);
    ERROR(lsk_necp_client_action(fd, 9, &index, 4, details, 115), 22);
}
static void round_trip(int fd, uint8_t *params, size_t n, unsigned wantindex, unsigned wantflags) {
    uint8_t id[16] = {0}, out[256];
    CHECK(act(fd, 1, id, params, n) == 0);
    CHECK((id[6] >> 4) == 4 && !(id[9] & 1));
    CHECK(ready(fd, 500));
    CHECK(act(fd, 3, id, out, sizeof(out)) == (int)n && !memcmp(out, params, n));
    memset(out, 0xa5, sizeof(out));
    ERROR(act(fd, 4, id, out, 1), 22); CHECK(out[0] == 0xa5);
    struct decoded d = result(fd, id, 4);
    CHECK(d.index == wantindex && (d.flags & wantflags) == wantflags);
    if (d.index) check_iface(fd, d.index);
    CHECK(act(fd, 16, id, out, sizeof(out)) == 0);
    CHECK(!ready(fd, 0));
    CHECK(act(fd, 2, id, NULL, 0) == 0);
    ERROR(act(fd, 4, id, out, sizeof(out)), 2);
}

/* UDP connect is an independent route oracle and emits no datagram. Match its
 * selected source to getifaddrs. Endpoint-specific routing, no public DNS. */
static void host_route(int fd, int family) {
    const char *dst = family == AF_INET ? "192.0.2.77" : "2001:db8::77";
    uint8_t params[64]; int n = address(params, family, dst);
    union { struct sockaddr sa; struct sockaddr_in in; struct sockaddr_in6 in6; } addr = {0};
    addr.sa.sa_family = family;
    socklen_t len = family == AF_INET ? sizeof(addr.in) : sizeof(addr.in6);
    void *ip = family == AF_INET ? (void *)&addr.in.sin_addr : (void *)&addr.in6.sin6_addr;
    if (family == AF_INET) addr.in.sin_port = htons(443);
    else addr.in6.sin6_port = htons(443);
    CHECK(inet_pton(family, dst, ip) == 1);
    int s = socket(family, SOCK_DGRAM, 0); CHECK(s >= 0);
    if (connect(s, &addr.sa, len) < 0) {
        CHECK(errno == ENETUNREACH || errno == EHOSTUNREACH || errno == EACCES);
        round_trip(fd, params, n, 0, 0);
    } else {
        CHECK(getsockname(s, &addr.sa, &len) == 0);
        struct ifaddrs *head; CHECK(getifaddrs(&head) == 0);
        unsigned index = 0;
        for (struct ifaddrs *i = head; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != family) continue;
            if (family == AF_INET ? !memcmp(ip, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, 4) :
                                    !memcmp(ip, &((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr, 16))
                index = if_nametoindex(i->ifa_name);
        }
        freeifaddrs(head); CHECK(index);
        round_trip(fd, params, n, index, 32 | (family == AF_INET ? 4 : 8));
    }
    close(s);
}
#ifdef NECP_BSD_SOCKOPT_TEST
int darwin_setsockopt(int, int, int, const void *, unsigned) __asm__("_setsockopt");
int darwin_getsockopt(int, int, int, void *, unsigned *) __asm__("_getsockopt");
struct guest_endpoints { uint32_t srcif; const void *src; uint32_t srclen; const void *dst; uint32_t dstlen; };
int darwin_connectx(int, const struct guest_endpoints *, uint32_t, unsigned,
                    const void *, unsigned, size_t *, uint32_t *) __asm__("_connectx");
int darwin_ioctl(int, unsigned long, void *) __asm__("___ioctl");
ssize_t darwin_sendmsg(int, const void *, int) __asm__("_sendmsg");
ssize_t darwin_recvmsg(int, void *, int) __asm__("_recvmsg");
struct guest_msghdr {
    void *name; uint32_t namelen, pad1;
    struct iovec *iov; int iovlen; uint32_t pad2;
    void *control; uint32_t controllen; int flags;
};
_Static_assert(sizeof(struct guest_msghdr) == 48, "arm64 Darwin msghdr");

static ssize_t fixture_send(int fd, const char *get, size_t len) {
    struct iovec iov[] = {{(void *)get, 4}, {(void *)(get + 4), len - 4}};
    uint32_t hint[4] = {16, 0xffff, 0x1116, 1};
    struct guest_msghdr msg = {.iov = iov, .iovlen = 2, .pad2 = 0xa5a5a5a5,
                               .control = hint, .controllen = sizeof(hint), .flags = 0x80};
    hint[2] = 0x1234;
    ERROR(darwin_sendmsg(fd, &msg, 0), 45); /* Don't drop arbitrary controls. */
    hint[2] = 0x1116;
    return darwin_sendmsg(fd, &msg, 0);
}

static ssize_t fixture_recv(int fd, void *out, size_t len) {
    size_t page = sysconf(_SC_PAGESIZE);
    char *mem = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED && mprotect(mem + page, page, PROT_NONE) == 0);
    struct guest_msghdr *msg = (void *)(mem + page - sizeof(*msg));
    struct iovec iov = {out, len};
    uint8_t control[256];
    *msg = (struct guest_msghdr){.iov = &iov, .iovlen = 1, .control = control,
                                 .controllen = sizeof(control), .flags = 0x80};
    ssize_t n = darwin_recvmsg(fd, msg, 0x40 /* Darwin MSG_WAITALL */);
    CHECK(msg->iov == &iov && msg->iovlen == 1 && msg->control == control &&
          !msg->controllen && msg->flags == 0x40);
    CHECK(munmap(mem, 2 * page) == 0);
    return n;
}

static void connect_fixture(int s, const struct sockaddr_in *dst) {
    uint8_t sa[16]; memcpy(sa, dst, sizeof(sa));
    sa[0] = sizeof(sa); sa[1] = 2;
    struct guest_endpoints ep = { .dst = sa, .dstlen = sizeof(sa) };
    int on = 1, off = 0;
    CHECK(darwin_ioctl(s, 0x8004667e, &on) == 0);
    int r = darwin_connectx(s, &ep, 0, 0, NULL, 0, NULL, NULL);
    CHECK(!r || (r == -1 && darwin_errno == 36));
    struct pollfd p = { .fd = s, .events = POLLOUT };
    CHECK(poll(&p, 1, 1000) == 1 && p.revents == POLLOUT);
    int err = -1;
    unsigned len = sizeof(err);
    CHECK(darwin_getsockopt(s, 0xffff, 0x1007, &err, &len) == 0 && err == 0);
    CHECK(darwin_ioctl(s, 0x8004667e, &off) == 0);
}
static void sockopt_abi(int s, uint8_t flow[16]) {
    enum { SOL = 0xffff, CLIENTUUID = 0x1111 };
    uint8_t bytes[18]; memset(bytes, 0xa5, sizeof(bytes));
    unsigned len = sizeof(bytes);
    ERROR(darwin_setsockopt(s, SOL, CLIENTUUID, flow, 15), 22);
    ERROR(darwin_setsockopt(s, SOL, CLIENTUUID, (void *)(uintptr_t)1, 16), 14);
    CHECK(darwin_setsockopt(s, SOL, CLIENTUUID, flow, UINT32_MAX) == 0);
    CHECK(darwin_getsockopt(s, SOL, CLIENTUUID, bytes + 1, &len) == 0 && len == 16);
    CHECK(!memcmp(bytes + 1, flow, 16) && bytes[0] == 0xa5 && bytes[17] == 0xa5);
    len = 7; memset(bytes, 0xa5, sizeof(bytes));
    CHECK(darwin_getsockopt(s, SOL, CLIENTUUID, bytes, &len) == 0 && len == 7);
    CHECK(!memcmp(bytes, flow, 7) && bytes[7] == 0xa5);
    CHECK(darwin_getsockopt(s, SOL, CLIENTUUID, NULL, &len) == 0 && !len);
    int on = 1, value = 0;
    CHECK(darwin_setsockopt(s, SOL, 0x200, &on, sizeof(on)) == 0);
    len = sizeof(value);
    CHECK(getsockopt(s, SOL_SOCKET, SO_REUSEPORT, &value, &len) == 0 && value);
    CHECK(darwin_getsockopt(s, SOL, 0x200, &value, &len) == 0 && value == 0x200);
    /* Darwin SIOCGIFADDR (0xc0206921) & SIOCGIFNETMASK (0xc0206925) on lo */
    struct { char name[16]; uint8_t sa[16]; } ifr;
    memset(&ifr, 0, sizeof(ifr));
    memcpy(ifr.name, "lo", 3);
    int domain;
    socklen_t domain_len = sizeof(domain);
    CHECK(!getsockopt(s, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len));
    if (domain == AF_INET6) {
        /* XNU in6_control rejects these IPv4 requests; IPv6 has its own ABI. */
        ERROR(darwin_ioctl(s, 0xc0206921, &ifr), 22);
        ERROR(darwin_ioctl(s, 0xc0206925, &ifr), 22);
        return;
    }
    CHECK(darwin_ioctl(s, 0xc0206921, &ifr) == 0);
    CHECK(ifr.sa[0] == 16 && ifr.sa[1] == 2 && ifr.sa[4] == 127 && ifr.sa[5] == 0 && ifr.sa[6] == 0 && ifr.sa[7] == 1);
    memset(ifr.sa, 0, sizeof(ifr.sa));
    CHECK(darwin_ioctl(s, 0xc0206925, &ifr) == 0);
    CHECK(ifr.sa[0] == 16 && ifr.sa[1] == 2 && ifr.sa[4] == 255 && ifr.sa[5] == 0 && ifr.sa[6] == 0 && ifr.sa[7] == 0);
    ERROR(darwin_ioctl(s, 0xc0206921, NULL), 14);
}
#else
static ssize_t fixture_send(int fd, const char *get, size_t len) { return send(fd, get, len, 0); }
static ssize_t fixture_recv(int fd, void *out, size_t len) { return recv(fd, out, len, MSG_WAITALL); }
static void connect_fixture(int s, const struct sockaddr_in *dst) {
    CHECK(connect(s, (const struct sockaddr *)dst, sizeof(*dst)) == 0);
}
#endif

static void register_flow(int fd, uint8_t client[16], uint8_t flow[16]) {
    uint8_t bytes[38] = {0};
    bytes[0] = bytes[37] = 0xa5;
    CHECK(act(fd, 17, client, bytes + 1, 36) == 0);
    CHECK(bytes[0] == 0xa5 && bytes[37] == 0xa5);
    CHECK(!memcmp(bytes + 1, (uint8_t[16]){0}, 16) && !u32(bytes + 33));
    memcpy(flow, bytes + 17, 16);
    CHECK((flow[6] >> 4) == 4 && (flow[9] & 1) && memcmp(flow, client, 16));
}

static void route_statistics(int fd, int family) {
    uint8_t params[64], client[16], flow[16], storage[74];
    unsigned n = address(params, family, family == AF_INET ? "127.0.0.1" : "::1");
    n += tlv(params + n, 9, "lo", 3);
    CHECK(act(fd, 1, client, params, n) == 0);
    memset(storage, 0xa5, sizeof(storage));
    ERROR(lsk_necp_client_action(fd, 11, client, 15, storage, 72), 22);
    ERROR(act(fd, 11, NULL, storage, 72), 22);
    ERROR(act(fd, 11, client, storage, 71), 22);
    ERROR(act(fd, 11, client, NULL, 72), 22);
    ERROR(act(fd, 11, (void *)(uintptr_t)1, storage, 72), 14);
    ERROR(act(fd, 11, client, (void *)(uintptr_t)1, 72), 14);
    int foreign = lsk_necp_open(0); CHECK(foreign >= 0);
    ERROR(act(foreign, 11, client, storage, 72), 2);
    close(foreign);
    CHECK(storage[0] == 0xa5);
    CHECK(act(fd, 11, client, storage + 1, 73) == 0);
    CHECK(!memcmp(storage + 1, (uint8_t[72]){0}, 72) && storage[0] == 0xa5 && storage[73] == 0xa5);
    CHECK(ready(fd, 0)); /* statistics do not consume the pending path result */
    struct decoded path = result(fd, client, 4);
    CHECK(path.index == if_nametoindex("lo") && (path.flags & (family == AF_INET ? 4 : 8)));
    register_flow(fd, client, flow);
    int sock = socket(family, SOCK_STREAM, 0); CHECK(sock >= 0);
    uint8_t attached[16];
    CHECK(!lsk_necp_socket_uuid(sock, flow, 1) && !lsk_necp_socket_uuid(sock, attached, 0));
    CHECK(!memcmp(attached, flow, 16));
#ifdef NECP_BSD_SOCKOPT_TEST
    sockopt_abi(sock, flow);
#endif
    close(sock);
    CHECK(act(fd, 11, flow, storage, 72) == 0);
    CHECK(act(fd, 18, flow, NULL, 0) == 0);
    ERROR(act(fd, 11, flow, storage, 72), 2);
    CHECK(act(fd, 11, client, storage, 72) == 0); /* 23G90 cleanup order */
    CHECK(act(fd, 2, client, NULL, 0) == 0);
    ERROR(act(fd, 11, client, storage, 72), 2);
}

static void flow_registration(int fd, uint8_t *params, size_t n, unsigned index,
                              int listener, const struct sockaddr_in *dst) {
    uint8_t client[16], flow[16], other[16], out[256];
    uint8_t empty[16] = {0}, request[60] = {0};
    CHECK(act(fd, 1, client, params, n) == 0);
    CHECK(result(fd, client, 4).index == index);
    ERROR(act(fd, 17, client, request, 35), 22);
    request[32] = 1; /* ALLOW_NEXUS */
    ERROR(act(fd, 17, client, request, 36), 45);
    request[32] = 0; request[34] = 1; /* shared statistics mapping */
    request[52] = 1;
    ERROR(act(fd, 17, client, request, sizeof(request)), 45);
    request[52] = 0;
    CHECK(act(fd, 17, client, request, sizeof(request)) == 0);
    CHECK(memcmp(request + 16, empty, 16));
    CHECK(act(fd, 14, client, request, sizeof(request)) == 0);
    CHECK(act(fd, 18, request + 16, request, sizeof(request)) == 0);
    memset(request + 16, 0, 16);
    request[34] = 0;
    CHECK(!memcmp(request + 16, empty, 16));
    register_flow(fd, client, flow);
    register_flow(fd, client, other); CHECK(memcmp(flow, other, 16));
    struct decoded d = decode(out, act(fd, 4, flow, out, sizeof(out)));
    CHECK(d.index == index && !memcmp(d.id, client, 16));
    CHECK(act(fd, 3, flow, out, sizeof(out)) == (int)n && !memcmp(out, params, n));

    int s = socket(AF_INET, SOCK_STREAM, 0); CHECK(s >= 0);
    CHECK(!lsk_necp_socket_uuid(s, out, 0) && !memcmp(out, empty, 16));
    CHECK(lsk_necp_socket_uuid(s, empty, 1) == -EINVAL);
    CHECK(!lsk_necp_socket_uuid(s, client, 1));
    CHECK(!lsk_necp_socket_uuid(s, flow, 1));
#ifdef NECP_BSD_SOCKOPT_TEST
    sockopt_abi(s, flow);
#endif
    int alias = dup(s); CHECK(alias >= 0); close(s);
    CHECK(!lsk_necp_socket_uuid(alias, out, 0) && !memcmp(out, flow, 16));
    int fresh = socket(AF_INET6, SOCK_DGRAM, 0); CHECK(fresh == s);
    CHECK(!lsk_necp_socket_uuid(fresh, out, 0) && !memcmp(out, empty, 16));
    connect_fixture(alias, dst);
    int peer = accept(listener, NULL, NULL); CHECK(peer >= 0);
    static const char get[] = "GET /fixture.json HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
    CHECK(fixture_send(alias, get, sizeof(get) - 1) == sizeof(get) - 1);
    CHECK(recv(peer, out, sizeof(get) - 1, MSG_WAITALL) == sizeof(get) - 1);
    CHECK(!memcmp(out, get, sizeof(get) - 1));
    static const char response[] = "HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n"
                                   "Content-Length: 34\r\n\r\n{\"fixture\":\"ioswine-loopback-v1\"}\n";
    CHECK(send(peer, response, sizeof(response) - 1, 0) == sizeof(response) - 1);
    close(peer);
    CHECK(fixture_recv(alias, out, sizeof(out)) == sizeof(response) - 1);
    CHECK(!memcmp(out, response, sizeof(response) - 1));
    CHECK(lsk_necp_socket_uuid(fd, client, 1) == -EINVAL); /* not an IP socket */
    CHECK(lsk_necp_socket_uuid(-1, client, 1) == -EBADF);

    int foreign = lsk_necp_open(0); CHECK(foreign >= 0);
    ERROR(act(foreign, 17, client, request, 36), 2);
    CHECK(act(foreign, 18, flow, NULL, 0) == 0); /* cannot retire another fd's flow */
    CHECK(!lsk_necp_socket_uuid(fresh, flow, 1));
    close(foreign);
    CHECK(act(fd, 18, flow, NULL, 0) == 0 && act(fd, 18, flow, NULL, 0) == 0);
    ERROR(act(fd, 4, flow, out, sizeof(out)), 2);
    CHECK(lsk_necp_socket_uuid(fresh, flow, 1) == -ENOENT);
    CHECK(!lsk_necp_socket_uuid(fresh, out, 0) && !memcmp(out, empty, 16));
    CHECK(!lsk_necp_socket_uuid(fresh, other, 1));
    CHECK(act(fd, 2, client, NULL, 0) == 0);
    CHECK(lsk_necp_socket_uuid(fresh, other, 1) == -ENOENT);
    CHECK(lsk_necp_socket_uuid(fresh, client, 1) == -ENOENT);
    close(alias); close(fresh);
}

/* The zeus records give order, lengths and total size, not the values. Use
 * synthetic attribution, a numeric fixture endpoint, and this session's fd. */
static void cache_request(int fd, unsigned lo) {
    uint8_t p[256], remote[29] = {0}, tcp = 6, awdl = 4, stream = 2;
    uint8_t app[16] = {1}, real_app[16] = {2};
    int listener = socket(AF_INET, SOCK_STREAM, 0); CHECK(listener >= 0);
    struct sockaddr_in dst = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(listener, (const struct sockaddr *)&dst, sizeof(dst)) == 0 && listen(listener, 1) == 0);
    socklen_t salen = sizeof(dst); CHECK(getsockname(listener, (struct sockaddr *)&dst, &salen) == 0);
    char url[36]; /* The pinned producer includes the NUL in type 42. */
    CHECK(snprintf(url, sizeof(url), "http://127.0.0.1:%05u/fixture.json", ntohs(dst.sin_port)) == 35);
    uint16_t scheme_port = htons(80);
    uint32_t pid = getpid(), uid = getuid();
    uint32_t flags = 0x20000, options = 8;
    remote[1] = 16; remote[2] = 2; remote[5] = 127; remote[8] = 1;
    memcpy(remote + 3, &dst.sin_port, 2);
    unsigned n;
    for (int urlsession = 0; urlsession <= 1; urlsession++) {
        n = tlv(p, 1, app, 16);
        n += tlv(p + n, 2, real_app, 16);
        if (urlsession) n += tlv(p + n, 42, url, sizeof(url));
        n += tlv(p + n, 6, &pid, 4);
        n += tlv(p + n, 7, &uid, 4);
        n += tlv(p + n, 11, &tcp, 1);
        if (!urlsession) n += tlv(p + n, 250, &flags, 4);
        n += tlv(p + n, 152, &options, 4);
        n += tlv(p + n, 13, remote, sizeof(remote));
        n += tlv(p + n, 201, remote + 1, 28);
        if (urlsession) n += tlv(p + n, 37, &scheme_port, 2);
        n += tlv(p + n, 101, &awdl, 1);
        n += tlv(p + n, 151, &stream, 1);
        n += tlv(p + n, 235, &fd, 4);
        CHECK(n == (urlsession ? 211 : 172));
        round_trip(fd, p, n, lo, 1 | 32 | 4);
        flow_registration(fd, p, n, lo, listener, &dst);
    }
    close(listener);
    uint8_t id[16]; int foreign = lsk_necp_open(0); CHECK(foreign >= 0);
    ERROR(act(foreign, 1, id, p, n), 9);
    close(foreign);
    /* A bound nonlocal source must not turn into an unscoped route. */
    remote[5] = 198; remote[6] = 51; remote[7] = 100; remote[8] = 113;
    n += tlv(p + n, 12, remote, sizeof(remote)); round_trip(fd, p, n, 0, 0);
}

static void interface_restrictions(int fd, unsigned lo) {
    uint8_t params[64], loopback = 1, awdl = 4, cell = 5;
    unsigned n = address(params, AF_INET, "127.0.0.1");
    unsigned m = n + tlv(params + n, 111, &loopback, 1);
    m += tlv(params + m, 101, &cell, 1);
    round_trip(fd, params, m, lo, 32 | 4 | 1);
    round_trip(fd, params, n + tlv(params + n, 101, &loopback, 1), 0, 0);
    round_trip(fd, params, n + tlv(params + n, 111, &awdl, 1), 0, 0);
    round_trip(fd, params, n + tlv(params + n, 111, &cell, 1), 0, 0);
}

/* In the quiet test netns the first datagram must be a real unicast route
 * reply. Merely polling would also pass with the old NOOP on a desktop. */
static void initial_notification(int fd, unsigned lo) {
    uint8_t params[64], id[16], buf[128];
    unsigned n = address(params, AF_INET, "127.0.0.1");
    CHECK(act(fd, 1, id, params, n) == 0 && ready(fd, 500));
    struct sockaddr_nl sender;
    socklen_t len = sizeof(sender);
    struct { struct nlmsghdr h; struct rtmsg rt; } reply;
    CHECK(recvfrom(fd, &reply, sizeof(reply), MSG_PEEK | MSG_DONTWAIT,
                   (struct sockaddr *)&sender, &len) == sizeof(reply));
    CHECK(len == sizeof(sender) && sender.nl_family == AF_NETLINK &&
          !sender.nl_pid && !sender.nl_groups);
    CHECK(reply.h.nlmsg_type == RTM_NEWROUTE && !(reply.h.nlmsg_flags & NLM_F_MULTI) &&
          reply.rt.rtm_family == AF_INET && reply.rt.rtm_type == RTN_LOCAL);
    CHECK(result(fd, id, 4).index == lo && !ready(fd, 0));
    ERROR(act(fd, 16, NULL, buf, sizeof(buf)), 2);
    CHECK(act(fd, 2, id, NULL, 0) == 0);
}

static void errors(int fd) {
    uint8_t id[16] = {1}, buf[64] = {0};
    ERROR(lsk_necp_open(1), 45); ERROR(lsk_necp_open(5), 45);
    ERROR(lsk_necp_session_open(0), 45);
    ERROR(lsk_necp_session_action(fd, 1, buf, 4, buf, 4), 45);
    ERROR(lsk_necp_match_policy(buf, 1, buf), 45);
    ERROR(act(-1, 4, id, buf, sizeof(buf)), 9);
    ERROR(act(fd, 20, id, buf, sizeof(buf)), 45); /* SIGN, not ADD_FLOW */
    ERROR(act(fd, 13, id, buf, sizeof(buf)), 45);
    ERROR(act(fd, 1, id, NULL, 1), 22);
    ERROR(act(fd, 1, id, buf, 0), 22);
    ERROR(act(fd, 1, id, buf, 2049), 22);
    ERROR(act(fd, 1, id, buf, 4), 22);
    buf[0] = 201; buf[1] = 255; ERROR(act(fd, 1, id, buf, sizeof(buf)), 22);
    buf[1] = 2; buf[5] = 16; buf[6] = 2; ERROR(act(fd, 1, id, buf, 7), 22);
    uint8_t ip[29] = {0, 16, 2, 0, 80, 127, 0, 0, 1};
    ERROR(act(fd, 1, id, buf, tlv(buf, 13, ip, 28)), 22); /* missing last byte of the union */
    ip[1] = 28; /* IPv4 with the IPv6 sa_len, even though the outer TLV fits */
    ERROR(act(fd, 1, id, buf, tlv(buf, 13, ip, 29)), 22);
    ERROR(act(fd, 1, id, buf, tlv(buf, 201, ip + 1, 28)), 22);
    ip[1] = 16;
    unsigned addr_len = tlv(buf, 13, ip, 29);
    ERROR(lsk_necp_client_action(fd, 1, NULL, 16, buf, addr_len), 22);
    ERROR(lsk_necp_client_action(fd, 1, id, 15, buf, addr_len), 22);
    CHECK(!ready(fd, 0));
    memset(buf, 0, sizeof(buf)); buf[1] = 2;
    buf[0] = 112; ERROR(act(fd, 1, id, buf, 7), 45); /* required NE agent */
    buf[0] = 151; ERROR(act(fd, 1, id, buf, 7), 22);
    buf[1] = 1; buf[5] = 255; ERROR(act(fd, 1, id, buf, 6), 45);
    buf[5] = 1; CHECK(!act(fd, 1, id, buf, 6)); /* datagram mode */
    { /* WebKit Networking delegation: unique pid (210, u64) and pid (211, u32) */
        uint8_t delegated[16], dbuf[32];
        uint64_t upid = 4242; uint32_t dpid = 4242;
        unsigned n = tlv(dbuf, 210, &upid, 8);
        n += tlv(dbuf + n, 211, &dpid, 4);
        CHECK(!act(fd, 1, delegated, dbuf, n));
        CHECK(!act(fd, 2, delegated, NULL, 0));
        ERROR(act(fd, 1, delegated, dbuf, tlv(dbuf, 211, &upid, 8)), 22);
        ERROR(act(fd, 1, delegated, dbuf, tlv(dbuf, 210, &dpid, 4)), 22);
    }
    void *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(ro != MAP_FAILED);
    ERROR(act(fd, 17, id, ro, 36), 14); /* copyout fails without consuming a slot */
    CHECK(!munmap(ro, 4096));
    uint8_t registrations[16][16], request[36] = {0};
    for (unsigned i = 0; i < 16; i++) register_flow(fd, id, registrations[i]);
    ERROR(act(fd, 17, id, request, sizeof(request)), 28);
    CHECK(act(fd, 18, registrations[4], NULL, 0) == 0);
    register_flow(fd, id, registrations[4]);
    CHECK(!act(fd, 2, id, NULL, 0));
    ERROR(lsk_necp_client_action(fd, 4, id, 15, buf, 20), 34);
    ERROR(lsk_necp_client_action(fd, 9, NULL, 4, buf, 116), 22);
    uint8_t details[116]; uint32_t missing = 0x7fffffff;
    ERROR(lsk_necp_client_action(fd, 9, &missing, 4, details, sizeof(details)), 2);
    CHECK(!ready(fd, 0));
}
static void *worker(void *arg) {
    int fd = *(const int *)arg;
    uint8_t params[] = {250, 4, 0, 0, 0, 0, 0, 0, 0}, id[16], copy[9], route[100];
    for (int i = 0; i < 20; i++) {
        if (act(fd, 1, id, params, sizeof(params)) || act(fd, 3, id, copy, sizeof(copy)) != 9 ||
            memcmp(copy, params, sizeof(copy)) || act(fd, 4, id, route, sizeof(route)) <= 0 ||
            act(fd, 2, id, NULL, 0)) return arg;
    }
    return NULL;
}
static void lifecycle(int fd) {
    uint8_t params[64], a[16], b[16], out[100], zero[16] = {0};
    unsigned n = address(params, AF_INET, "127.0.0.1");
    int ep = epoll_create1(EPOLL_CLOEXEC); CHECK(ep >= 0);
    struct epoll_event event = { .events = EPOLLIN | EPOLLET };
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event) == 0);
    CHECK(act(fd, 1, a, params, n) == 0 && act(fd, 1, b, params, n) == 0);
    CHECK(memcmp(a, b, 16)); CHECK(epoll_wait(ep, &event, 1, 1000) == 1);
    int other = lsk_necp_open(0); CHECK(other >= 0);
    ERROR(act(other, 4, a, out, sizeof(out)), 2);
    close(other);
    struct decoded first = result(fd, NULL, 16);
    CHECK(!memcmp(first.id, a, 16) || !memcmp(first.id, b, 16));
    CHECK(ready(fd, 50));
    uint8_t *second = !memcmp(first.id, a, 16) ? b : a;
    ERROR(act(fd, 26, second, out, 1), 22); /* final discards small result */
    CHECK(act(fd, 16, second, out, sizeof(out)) == 0);
    ERROR(act(fd, 16, zero, out, sizeof(out)), 2);
    CHECK(!ready(fd, 0)); close(ep);
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; i++) CHECK(!pthread_create(&threads[i], NULL, worker, &fd));
    for (unsigned i = 0; i < 4; i++) {
        void *failed; CHECK(!pthread_join(threads[i], &failed) && !failed);
    }
    int alias = dup(fd); CHECK(alias >= 0); close(fd);
    int reused = lsk_necp_open(0); CHECK(reused == fd);
    ERROR(act(reused, 4, a, out, sizeof(out)), 2);
    int sock = socket(AF_INET, SOCK_DGRAM, 0); CHECK(sock >= 0);
    CHECK(!lsk_necp_socket_uuid(sock, a, 1)); /* alias still owns the client */
    for (unsigned i = 0; i < 1030; i++) { /* dead socket bindings can be reclaimed */
        int tmp = socket(AF_INET, SOCK_STREAM, 0); CHECK(tmp >= 0);
        CHECK(!lsk_necp_socket_uuid(tmp, b, 1)); close(tmp);
    }
    CHECK(!lsk_necp_socket_uuid(sock, out, 0) && !memcmp(out, a, 16));
    result(alias, a, 4); close(alias);
    CHECK(lsk_necp_socket_uuid(sock, a, 1) == -ENOENT); /* before next NECP open */
    close(sock);
    close(reused);
    for (int i = 0; i < 96; i++) {
        int fresh = lsk_necp_open(0); CHECK(fresh >= 0);
        ERROR(act(fresh, 4, a, out, sizeof(out)), 2);
        CHECK(act(fresh, 1, a, params, n) == 0);
        close(fresh); /* abandon unread result, no remove hook */
    }
    int foreign = socket(AF_INET, SOCK_DGRAM, 0); CHECK(foreign >= 0);
    ERROR(act(foreign, 4, a, out, sizeof(out)), 9); close(foreign);
}
static void sh(const char *cmd) {
    int r = system(cmd);
    if (r) fprintf(stderr, "necp_test: command failed (%d): %s\n", r, cmd);
    CHECK(r == 0);
}
static int64_t monotonic_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* Consume every pending update for `id`. Returns the last published path or
 * `current` when nothing changed. Every published result is checked against
 * `forbid_unsatisfied`: a quick re-attach must never surface as offline. */
static struct decoded settle(int fd, uint8_t *id, struct decoded current, int forbid_unsatisfied, int wait_ms) {
    while (ready(fd, wait_ms)) {
        uint8_t buf[256];
        int n = act(fd, 16, id, buf, sizeof(buf));
        CHECK(n >= 0);
        if (n > 0) {
            current = decode(buf, n);
            CHECK(!memcmp(current.id, id, 16));
            if (forbid_unsatisfied) CHECK(current.index && (current.flags & 32));
        }
        wait_ms = 100;
    }
    return current;
}
struct flap { const char *down, *up; int gap_ms; };
static void *flap_thread(void *arg) {
    const struct flap *f = arg;
    if (system(f->down)) return arg;
    usleep(f->gap_ms * 1000);
    return system(f->up) ? arg : NULL;
}
static void run_flap(int fd, uint8_t *monitor, struct decoded *current, const struct flap *f) {
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, flap_thread, (void *)f));
    int64_t end = monotonic_ms() + f->gap_ms + 1500;
    while (monotonic_ms() < end) *current = settle(fd, monitor, *current, 1, 50);
    void *failed; CHECK(!pthread_join(t, &failed) && !failed);
    *current = settle(fd, monitor, *current, 1, 100);
}
static uint32_t iface_flags(int fd, uint32_t index, uint32_t *type) {
    uint8_t details[116];
    CHECK(lsk_necp_client_action(fd, 9, &index, 4, details, sizeof(details)) == 0);
    *type = u32(details + 32);
    return u32(details + 40);
}
/* Android 14 cellular: the main table has no default route. netd installs it
 * in a per-network table selected by fwmark/oif/uid rules, ending with
 * `32000: unreachable`. IPv6 has no route. zeus layout from `ip rule`. */
static void android_policy_routing(int check_cost_flags) {
    sh("ip link add rmnet_data3 type dummy && ip addr add 192.0.2.65/30 dev rmnet_data3 && ip link set rmnet_data3 up");
    sh("ip route add 192.0.2.64/30 dev rmnet_data3 table 1003 && ip route add default via 192.0.2.66 dev rmnet_data3 table 1003");
    sh("ip link add dummy0 type dummy && ip link set dummy0 up && ip route add default dev dummy0 table 1099");
    sh("ip link add tailscale0 type dummy && ip addr add 203.0.113.72/32 dev tailscale0 && ip link set tailscale0 up"
       " && ip route add 203.0.113.73/32 dev tailscale0 table 52 && ip route add 203.0.113.74/32 dev tailscale0 table 52");
    sh("ip rule add pref 5270 lookup 52"
       " && ip rule add pref 11000 iif lo oif dummy0 uidrange 0-0 lookup 1099"
       " && ip rule add pref 17000 iif lo oif rmnet_data3 lookup 1003"
       " && ip rule add pref 29998 fwmark 0x0/0xffff iif lo lookup 1003"
       " && ip rule add pref 32000 unreachable && ip -6 rule add pref 32000 unreachable");
    FILE *p = popen("ip route show table main", "r"); CHECK(p);
    char line[256]; while (fgets(line, sizeof(line), p)) CHECK(strncmp(line, "default", 7));
    CHECK(pclose(p) == 0);

    int fd = lsk_necp_open(0); CHECK(fd >= 0);
    unsigned rmnet = if_nametoindex("rmnet_data3"); CHECK(rmnet);
    uint8_t params[96], monitor[16], v6[16], ts[16], named[16], scoped[16], out[256];
    uint32_t mflags = 0x1; /* nw_path_monitor: MULTIPATH, no peer */
    unsigned n = tlv(params, 250, &mflags, 4);
    CHECK(act(fd, 1, monitor, params, n) == 0);
    struct decoded cur = result(fd, monitor, 4);
    CHECK(cur.index == rmnet && (cur.flags & (32 | 4)) == (32 | 4) && !(cur.flags & (8 | 2)));
    uint32_t type, flags = iface_flags(fd, rmnet, &type);
    CHECK(type == 5 && (flags & 0x1) && (flags & 0x1000) && !(flags & 0x2000)); /* cellular, expensive, v4 only */
    if (check_cost_flags) {
        /* Disallow Low Data Mode but allow ordinary metered cellular. The
         * interface flags and path policy must agree about this same route. */
        uint32_t policy = 0x1000; /* NECP_CLIENT_PARAMETER_FLAG_PROHIBIT_CONSTRAINED */
        n = tlv(params, 250, &policy, sizeof(policy));
        CHECK(act(fd, 1, scoped, params, n) == 0);
        struct decoded d = result(fd, scoped, 4);
        printf("rmnet index=%u interface flags=%#x prohibit-constrained path index=%u flags=%#x\n",
               rmnet, flags, d.index, d.flags);
        CHECK(!(flags & 0x40) && d.index == rmnet && (d.flags & 32));
        CHECK(act(fd, 2, scoped, NULL, 0) == 0);
        policy = 4; /* PROHIBIT_EXPENSIVE must still reject this route. */
        n = tlv(params, 250, &policy, sizeof(policy));
        CHECK(act(fd, 1, scoped, params, n) == 0 && !result(fd, scoped, 4).index);
        close(fd);
        return;
    }
    sh("ip link add v4-rmnet_data3 type dummy && ip link set v4-rmnet_data3 up");
    CHECK(iface_flags(fd, if_nametoindex("v4-rmnet_data3"), &type) & 0x1); CHECK(type == 5); /* CLAT */
    sh("ip link del v4-rmnet_data3");

    n = address(params, AF_INET6, "2606:4700::1111"); /* IPv6 unreachable: that peer only */
    CHECK(act(fd, 1, v6, params, n) == 0 && !result(fd, v6, 4).index);
    n = address(params, AF_INET, "203.0.113.73"); /* a Tailscale peer's /32 stays on its tunnel */
    CHECK(act(fd, 1, ts, params, n) == 0);
    struct decoded d = result(fd, ts, 4); CHECK(d.index == if_nametoindex("tailscale0"));
    n = hostname(params, "www.youtube.com");
    CHECK(act(fd, 1, named, params, n) == 0);
    d = result(fd, named, 4); CHECK(d.index == rmnet && (d.flags & 32) && !(d.flags & 8));
    n = address(params, AF_INET, "1.1.1.1"); n += tlv(params + n, 9, "rmnet_data3", 12);
    CHECK(act(fd, 1, scoped, params, n) == 0);
    CHECK(result(fd, scoped, 4).index == rmnet);
    CHECK(act(fd, 2, v6, NULL, 0) == 0 && act(fd, 2, ts, NULL, 0) == 0 && act(fd, 2, named, NULL, 0) == 0);
    CHECK(act(fd, 2, scoped, NULL, 0) == 0);
    cur = settle(fd, monitor, cur, 1, 0);

    /* Wi-Fi joins: netd fills its table first (no visible change), then
     * replaces the default-network rule. Only the rule change moves traffic. */
    sh("ip link add wlan0 type dummy && ip addr add 203.0.113.20/27 dev wlan0 && ip link set wlan0 up"
       " && ip route add 203.0.113.0/27 dev wlan0 table 1004 && ip route add default via 203.0.113.1 dev wlan0 table 1004"
       " && ip rule add pref 17000 iif lo oif wlan0 lookup 1004");
    cur = settle(fd, monitor, cur, 1, 200);
    CHECK(cur.index == rmnet);
    unsigned wlan = if_nametoindex("wlan0");
    sh("ip rule add pref 29998 fwmark 0x0/0xffff iif lo lookup 1004 && ip rule del pref 29998 lookup 1003");
    CHECK(ready(fd, 500)); /* the rule multicast alone must wake path monitors */
    cur = settle(fd, monitor, cur, 1, 0);
    CHECK(cur.index == wlan && (cur.flags & (32 | 4)) == (32 | 4));
    flags = iface_flags(fd, wlan, &type); CHECK(type == 3 && !(flags & 0x1) && (flags & 0x1000));

    /* Wi-Fi leaves: default rule back to cellular, then the link goes. */
    sh("ip rule add pref 29998 fwmark 0x0/0xffff iif lo lookup 1003 && ip rule del pref 29998 lookup 1004"
       " && ip link set wlan0 down");
    CHECK(ready(fd, 500));
    cur = settle(fd, monitor, cur, 1, 0);
    CHECK(cur.index == rmnet && (cur.flags & 32));
    sh("ip rule del pref 17000 lookup 1004 && ip link del wlan0");

    /* Same-link flap: the default route vanishes for 150 ms. Never offline. */
    struct flap f = { "ip route del default table 1003",
                      "ip route add default via 192.0.2.66 dev rmnet_data3 table 1003", 150 };
    run_flap(fd, monitor, &cur, &f);
    CHECK(cur.index == rmnet && (cur.flags & 32));

    /* Cellular re-attach: the old network (rule, address, link) is torn down
     * and a new rmnet with a new address, index and table appears 150 ms
     * later. The monitor moves straight to the new interface. */
    f = (struct flap){
        "ip rule del pref 29998 lookup 1003 && ip rule del pref 17000 lookup 1003 && ip link del rmnet_data3",
        "ip link add rmnet_data2 type dummy && ip addr add 198.51.100.130/30 dev rmnet_data2 && ip link set rmnet_data2 up"
        " && ip route add 198.51.100.128/30 dev rmnet_data2 table 1005"
        " && ip route add default via 198.51.100.129 dev rmnet_data2 table 1005"
        " && ip rule add pref 17000 iif lo oif rmnet_data2 lookup 1005"
        " && ip rule add pref 29998 fwmark 0x0/0xffff iif lo lookup 1005", 150 };
    run_flap(fd, monitor, &cur, &f);
    unsigned rmnet2 = if_nametoindex("rmnet_data2");
    CHECK(rmnet2 && rmnet2 != rmnet && cur.index == rmnet2 && (cur.flags & (32 | 4)) == (32 | 4));
    n = hostname(params, "www.youtube.com");
    CHECK(act(fd, 1, named, params, n) == 0);
    CHECK(result(fd, named, 4).index == rmnet2);
    CHECK(act(fd, 2, named, NULL, 0) == 0);

    /* A real loss is published once the settle window ends, not held forever. */
    int64_t start = monotonic_ms();
    sh("ip rule del pref 29998 lookup 1005");
    CHECK(ready(fd, 500));
    d = result(fd, monitor, 16);
    int64_t took = monotonic_ms() - start;
    CHECK(!d.index && !d.flags && took >= 300 && took < 1500);
    sh("ip rule add pref 29998 fwmark 0x0/0xffff iif lo lookup 1005");
    CHECK(ready(fd, 500));
    start = monotonic_ms();
    d = result(fd, monitor, 16);
    CHECK(d.index == rmnet2 && monotonic_ms() - start < 200); /* recovery is never delayed */
    CHECK(act(fd, 16, monitor, out, sizeof(out)) == 0);
    CHECK(act(fd, 2, monitor, NULL, 0) == 0);
    close(fd);
}

static void isolated(void) {
    /* Requires CAP_NET_ADMIN only in a fresh user namespace (unshare -Ur).
     * Never touch the invoking namespace even if run with real privileges. */
    CHECK(unshare(CLONE_NEWNET) == 0);
    CHECK(system("ip link set lo up") == 0);
    int fd = lsk_necp_open(0); CHECK(fd >= 0);
    unsigned lo = if_nametoindex("lo");
    initial_notification(fd, lo);
    interface_restrictions(fd, lo);
    cache_request(fd, lo);
    uint8_t params[64], id[16], any[16], out[100];
    int n = address(params, AF_INET, "127.0.0.1");
    round_trip(fd, params, n, lo, 1 | 4 | 32);
    n = address(params, AF_INET6, "::1"); round_trip(fd, params, n, lo, 1 | 8 | 32);
    /* No default route in either family. Only RFC 6761 names stay local. */
    n = hostname(params, "feed.LocalHost."); round_trip(fd, params, n, lo, 1 | 4 | 8 | 32);
    n = hostname(params, "notlocalhost"); round_trip(fd, params, n, 0, 0);
    uint32_t flags = 0; n = tlv(params, 250, &flags, 4);
    CHECK(act(fd, 1, any, params, n) == 0 && !result(fd, any, 4).index);
    n = address(params, AF_INET, "198.51.100.7");
    CHECK(act(fd, 1, id, params, n) == 0 && !result(fd, id, 4).index);
    uint8_t flow[16]; register_flow(fd, id, flow);
    CHECK(!decode(out, act(fd, 4, flow, out, sizeof(out))).index);
    CHECK(!ready(fd, 0));
    CHECK(system("ip link add test0 type dummy && ip addr add 192.0.2.2/24 dev test0 && ip link set test0 up") == 0);
    CHECK(!result(fd, any, 4).index); /* connected prefix contains probe, still no default */
    n = address(params, AF_INET, "198.51.100.7"); n += tlv(params + n, 9, "test0", 6);
    uint8_t scoped[16]; CHECK(act(fd, 1, scoped, params, n) == 0);
    CHECK(!result(fd, scoped, 4).index); /* OIF cache entry alone is not a route */
    CHECK(system("ip route add 198.51.100.7/32 dev test0") == 0); CHECK(ready(fd, 500));
    uint32_t idx = if_nametoindex("test0"); CHECK(result(fd, id, 16).index == idx);
    CHECK(decode(out, act(fd, 4, flow, out, sizeof(out))).index == idx);
    CHECK(result(fd, scoped, 16).index == idx); CHECK(act(fd, 2, scoped, NULL, 0) == 0);
    CHECK(!result(fd, any, 4).index);
    CHECK(system("ip addr del 192.0.2.2/24 dev test0 && ip addr add 203.0.113.129/28 dev test0 && ip route add default via 203.0.113.130") == 0);
    CHECK(result(fd, any, 16).index == idx);
    /* Verify Wi-Fi / wired / cellular functional type classification and PROHIBIT_EXPENSIVE. */
    CHECK(system("ip link add wlan0 type dummy && ip addr add 203.0.113.162/28 dev wlan0 && ip link set wlan0 up && ip route add 198.51.100.8/32 dev wlan0") == 0);
    {
        int wfd = lsk_necp_open(0); CHECK(wfd >= 0);
        uint32_t widx = if_nametoindex("wlan0"); CHECK(widx);
        uint8_t details[116];
        CHECK(lsk_necp_client_action(wfd, 9, &widx, 4, details, sizeof(details)) == 0);
        CHECK(u32(details + 32) == 3 /* FUNCTIONAL_WIFI_INFRA */);
        uint32_t pflags = 0x4 /* PROHIBIT_EXPENSIVE */;
        uint8_t req_wifi = 3 /* FUNCTIONAL_WIFI_INFRA */;
        uint8_t proh_cell = 5 /* FUNCTIONAL_CELLULAR */;
        n = address(params, AF_INET, "198.51.100.8");
        n += tlv(params + n, 250, &pflags, 4);
        n += tlv(params + n, 111, &req_wifi, 1);
        n += tlv(params + n, 101, &proh_cell, 1);
        round_trip(wfd, params, n, widx, 32 | 4);
        /* NWPathMonitor sets NECP_CLIENT_PARAMETER_FLAG_MULTIPATH (0x1) or BROWSE (0x2) without a remote peer. */
        uint32_t mflags = 0x1 /* MULTIPATH */;
        n = tlv(params, 250, &mflags, 4);
        round_trip(wfd, params, n, idx, 32 | 4);
        uint32_t bflags = 0x2 /* BROWSE */;
        n = tlv(params, 250, &bflags, 4);
        round_trip(wfd, params, n, idx, 32 | 4);
        close(wfd);
    }
    CHECK(system("ip link del wlan0") == 0);
    CHECK(system("ip link add wg7 type dummy && ip addr add 203.0.113.177/28 dev wg7 && ip link set wg7 up && ip link set wg7 carrier off && ip route add 198.51.100.77/32 dev wg7") == 0);
    n = address(params, AF_INET, "198.51.100.77");
    int tunnel_fd = lsk_necp_open(0);
    CHECK(tunnel_fd >= 0);
    round_trip(tunnel_fd, params, n, if_nametoindex("wg7"), 32 | 4);
    close(tunnel_fd);
    CHECK(system("ip link del wg7") == 0);
    CHECK(system("ip link set lo down") == 0);
    uint8_t loopback_id[16]; n = address(params, AF_INET, "127.0.0.1");
    CHECK(act(fd, 1, loopback_id, params, n) == 0 && !result(fd, loopback_id, 4).index);
    CHECK(system("ip link set lo up && ip link del test0") == 0);
    CHECK(result(fd, loopback_id, 16).index == lo);
    CHECK(!result(fd, id, 16).index);
    CHECK(!decode(out, act(fd, 4, flow, out, sizeof(out))).index);
    CHECK(act(fd, 18, flow, NULL, 0) == 0);
    CHECK(!result(fd, any, 16).index);
    CHECK(act(fd, 16, any, out, sizeof(out)) == 0);
    close(fd);
}
static void client_capacity(void) {
    int fd = lsk_necp_open(0);
    CHECK(fd >= 0);
    uint8_t ids[512][16], overflow[16], params[64];
    unsigned n = address(params, AF_INET, "127.0.0.1");
    for (unsigned i = 0; i < 512; i++) {
        CHECK(act(fd, 1, ids[i], params, n) == 0);
        CHECK(result(fd, ids[i], 4).index != 0); /* drain route notification */
    }
    ERROR(act(fd, 1, overflow, params, n), 28);
    CHECK(act(fd, 2, ids[0], NULL, 0) == 0);
    CHECK(act(fd, 1, overflow, params, n) == 0);
    close(fd);
}

/* Run the Android cellular policy fixture in a private user+network
 * namespace when the host allows one (never in the invoking namespace). */
static void cellular_cost_userns(void) {
    if (system("unshare -Urn sh -c 'ip link add probe0 type dummy' >/dev/null 2>&1")) {
        printf("necp_test: SKIP --cellular-cost (no user/network namespace with dummy links)\n");
        return;
    }
    char self[4096], cmd[4200];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1); CHECK(n > 0);
    self[n] = 0;
    snprintf(cmd, sizeof(cmd), "unshare -Ur '%s' --cellular-cost", self);
    sh(cmd);
}

int main(int argc, char **argv) {
    int before = fd_count();
    if (argc == 2 && !strcmp(argv[1], "--cookie")) {
        socket_cookie_abi();
    } else if (argc == 2 && !strcmp(argv[1], "--isolated")) {
        isolated();
        android_policy_routing(0);
    } else if (argc == 2 && !strcmp(argv[1], "--cellular-cost")) {
        CHECK(unshare(CLONE_NEWNET) == 0);
        sh("ip link set lo up");
        android_policy_routing(1);
    } else {
        CHECK(argc == 1);
        client_capacity();
        socket_cookie_abi();
        int fd = lsk_necp_open(0); CHECK(fd >= 0);
        CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
        errors(fd);
        route_statistics(fd, AF_INET);
        route_statistics(fd, AF_INET6);
        unsigned lo = if_nametoindex("lo"); CHECK(lo);
        interface_restrictions(fd, lo);
        uint8_t p[80]; unsigned n = address(p + 1, AF_INET, "127.0.0.1");
        round_trip(fd, p + 1, n, lo, 1 | 32 | 4);
        n = address(p, AF_INET6, "::1"); round_trip(fd, p, n, lo, 1 | 32 | 8);
        n = hostname(p, "127.0.0.1"); round_trip(fd, p, n, lo, 1 | 32 | 4);
        n = hostname(p, "::1"); round_trip(fd, p, n, lo, 1 | 32 | 8);
        n = address(p, AF_INET, "127.0.0.1"); n += tlv(p + n, 9, "no-necp-if", 11);
        round_trip(fd, p, n, 0, 0);
        n = hostname(p, "LOCALHOST."); round_trip(fd, p, n, lo, 1 | 4 | 8 | 32);
        cache_request(fd, lo); host_route(fd, AF_INET); host_route(fd, AF_INET6); lifecycle(fd);
        cellular_cost_userns();
    }
    CHECK(before == fd_count());
    printf("necp_test: %d checks, 0 failures\n", checks);
    return 0;
}
