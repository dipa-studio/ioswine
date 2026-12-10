/* Host regression + streaming throughput test for the Darwin socket / kevent
 * data path (bsd_sock.c + bsd_io.c + kevent.c + necp.c) over real Linux
 * loopback TCP sockets. */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#undef ESTALE
#include "workq.h"
#include "bsd_io.h"
#include "net_trace.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

/* Darwin ABI entry points compiled from bsd_sock.c / bsd_io.c / kevent.c. */
extern int d_socket(int, int, int) __asm__("_socket");
extern int d_bind(int, const void *, unsigned int) __asm__("_bind");
extern int d_listen(int, int) __asm__("_listen");
extern int d_accept(int, void *, unsigned int *) __asm__("_accept");
extern int d_getsockname(int, void *, unsigned int *) __asm__("_getsockname");
extern int d_connect(int, const void *, unsigned int) __asm__("_connect");
extern int d_setsockopt(int, int, int, const void *, unsigned int) __asm__("_setsockopt");
extern int d_getsockopt(int, int, int, void *, unsigned int *) __asm__("_getsockopt");
extern ssize_t d_sendto(int, const void *, size_t, int, const void *, unsigned int) __asm__("_sendto");
extern ssize_t d_recvfrom(int, void *, size_t, int, void *, unsigned int *) __asm__("_recvfrom");
extern ssize_t d_sendmsg(int, const void *, int) __asm__("_sendmsg");
extern ssize_t d_recvmsg(int, void *, int) __asm__("_recvmsg");
extern ssize_t d_sendmsg_x(int, void *, unsigned int, int) __asm__("_sendmsg_x");
extern ssize_t d_recvmsg_x(int, void *, unsigned int, int) __asm__("_recvmsg_x");
extern int d_ioctl(int, unsigned long, ...) __asm__("_ioctl");
extern int d_shutdown(int, int) __asm__("_shutdown");
extern void kevent_poll_fds(int timeout_ms);
extern long kevent_close_fd(int fd);
extern long kevent_dup2_fd(int oldfd, int newfd);

struct d_msghdr {
    void *name; uint32_t namelen, pad1;
    struct iovec *iov; int iovlen; uint32_t pad2;
    void *control; uint32_t controllen; int flags;
};
struct d_msghdr_x {
    void *name; uint32_t namelen, pad1;
    struct iovec *iov; int iovlen; uint32_t pad2;
    void *control; uint32_t controllen; int flags;
    size_t datalen;
};
struct d_linger { int l_onoff; int l_linger; };
struct d_ifreq { char name[16]; union { int mtu; int16_t flags; uint8_t raw[16]; } u; };
_Static_assert(sizeof(struct d_msghdr) == 48, "Darwin msghdr");
_Static_assert(sizeof(struct d_msghdr_x) == 56, "Darwin msghdr_x");
_Static_assert(sizeof(struct d_ifreq) == 32, "Darwin ifreq");

enum {
    D_SOL_SOCKET = 0xffff,
    D_SO_REUSEADDR = 0x0004,
    D_SO_KEEPALIVE = 0x0008,
    D_SO_LINGER = 0x0080,
    D_SO_REUSEPORT = 0x0200,
    D_SO_SNDBUF = 0x1001,
    D_SO_RCVBUF = 0x1002,
    D_SO_RCVLOWAT = 0x1004,
    D_SO_ERROR = 0x1007,
    D_SO_NREAD = 0x1020,
    D_SO_NOSIGPIPE = 0x1022,
    D_SO_NWRITE = 0x1024,
    D_SO_LINGER_SEC = 0x1080,
    D_SO_TRAFFIC_CLASS = 0x1086,
    D_SO_NET_SERVICE_TYPE = 0x1116,

    D_TCP_NODELAY = 0x0001,
    D_TCP_MAXSEG = 0x0002,
    D_TCP_NOPUSH = 0x0004,
    D_TCP_KEEPALIVE = 0x0010,
    D_TCP_CONNECTIONTIMEOUT = 0x0020,
    D_TCP_KEEPINTVL = 0x0101,
    D_TCP_KEEPCNT = 0x0102,
    D_TCP_NOTSENT_LOWAT = 0x0201,

    D_IP_TOS = 3,
    D_IP_TTL = 4,
    D_IPV6_UNICAST_HOPS = 4,
    D_IPV6_V6ONLY = 27,
    D_IPV6_TCLASS = 36,

    D_FIONBIO = 0x8004667e,
    D_FIONREAD = 0x4004667f,
    D_SIOCGIFMTU = 0xc0206933,
};

/* Host-test stubs for kevent.c / errno.c. */
int g_ipc_trace;
void ipc_set_enqueue_hook(void (*hook)(uint32_t, uint32_t)) { (void)hook; }
int ipc_port_has_receive_right(uint32_t p) { (void)p; return 0; }
uint32_t ipc_port_peek_size(uint32_t p) { (void)p; return 0; }
uint32_t ipc_port_get_pset_name(uint32_t p) { (void)p; return 0; }
uint32_t _mach_thread_self(void) { return 0x303; }
uint64_t _mach_absolute_time(void) { return 1; }
int _mach_timebase_info(uint32_t *tb) { tb[0] = tb[1] = 1; return 0; }
void workq_lock(void) {}
void workq_unlock(void) {}
int workq_is_wlh_busy(uint64_t wlh) { (void)wlh; return 0; }
int workq_set_wlh_busy(uint64_t wlh, int busy) { (void)wlh; (void)busy; return 1; }
static int dispatch_result;
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int n, int qos) {
    (void)wlh; (void)ev; (void)n; (void)qos;
    return dispatch_result;
}

static _Thread_local int g_errno;
void set_errno(int e) { g_errno = e; }
int linux_to_darwin_errno(long r) {
    if (r >= 0) return 0;
    switch (-r) {
        case EAGAIN: return 35;
        case EINPROGRESS: return 36;
        case ENOTSOCK: return 38;
        case EMSGSIZE: return 40;
        case ENOPROTOOPT: return 42;
        case EOPNOTSUPP: return 45;
        case EAFNOSUPPORT: return 47;
        case ECONNRESET: return 54;
        case EPIPE: return 32;
        default: return (int)-r;
    }
}

static int checks;
#define CHECK(expr) do { checks++; if (!(expr)) { \
    fprintf(stderr, "net_throughput_test:%d: FAIL %s (darwin_errno=%d host_errno=%d)\n", \
            __LINE__, #expr, g_errno, errno); exit(1); } } while (0)

static double now_sec(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void tcp_loopback_pair(int fds[2], int bufsize) {
    int listener = d_socket(2 /* AF_INET */, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    int on = 1;
    CHECK(d_setsockopt(listener, D_SOL_SOCKET, D_SO_REUSEADDR, &on, sizeof(on)) == 0);
    if (bufsize > 0) {
        CHECK(d_setsockopt(listener, D_SOL_SOCKET, D_SO_RCVBUF, &bufsize, sizeof(bufsize)) == 0);
        CHECK(d_setsockopt(listener, D_SOL_SOCKET, D_SO_SNDBUF, &bufsize, sizeof(bufsize)) == 0);
    }
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    uint8_t daddr[16];
    memcpy(daddr, &addr, 16);
    daddr[0] = 16; daddr[1] = 2;
    CHECK(d_bind(listener, daddr, 16) == 0);
    socklen_t alen = sizeof(addr);
    CHECK(getsockname(listener, (struct sockaddr *)&addr, &alen) == 0);
    CHECK(d_listen(listener, 4) == 0);

    int c = d_socket(2, SOCK_STREAM, 0);
    CHECK(c >= 0);
    if (bufsize > 0) {
        CHECK(d_setsockopt(c, D_SOL_SOCKET, D_SO_RCVBUF, &bufsize, sizeof(bufsize)) == 0);
        CHECK(d_setsockopt(c, D_SOL_SOCKET, D_SO_SNDBUF, &bufsize, sizeof(bufsize)) == 0);
    }
    memcpy(daddr, &addr, 16);
    daddr[0] = 16; daddr[1] = 2;
    CHECK(d_connect(c, daddr, 16) == 0);
    int s = d_accept(listener, NULL, NULL);
    CHECK(s >= 0);
    close(listener);
    if (bufsize > 0) {
        CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_RCVBUF, &bufsize, sizeof(bufsize)) == 0);
        CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_SNDBUF, &bufsize, sizeof(bufsize)) == 0);
    }
    fds[0] = c;
    fds[1] = s;
}

static void kq_change(uint64_t wlh, int fd, int16_t filter, uint16_t flags) {
    struct kevent_qos_s ch = { .ident = (uint64_t)fd, .filter = filter,
                               .flags = (uint16_t)(flags | EV_RECEIPT), .udata = 0x1234 };
    struct kevent_qos_s receipt = {0};
    CHECK(kevent_apply_changes(wlh, &ch, 1, &receipt, 1, KEVENT_FLAG_ERROR_EVENTS) == 1);
    CHECK(receipt.flags == (ch.flags | EV_ERROR) && receipt.data == 0);
}

static int kq_wait_event(uint64_t wlh, struct kevent_qos_s *out, int timeout_ms) {
    int n = kevent_apply_changes(wlh, NULL, 0, out, 1, 0);
    if (n > 0) return n;
    kevent_poll_fds(timeout_ms);
    return kevent_apply_changes(wlh, NULL, 0, out, 1, 0);
}

static void test_sockopts_and_ioctl(void) {
    int s = d_socket(2, SOCK_STREAM, 0);
    CHECK(s >= 0);

    /* SO_SNDBUF / SO_RCVBUF: Linux doubles internally; Darwin getsockopt must return logical size. */
    int want = 131072, got = 0, raw_linux = 0;
    unsigned int len = sizeof(got);
    socklen_t slen = sizeof(raw_linux);
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_RCVBUF, &want, sizeof(want)) == 0);
    CHECK(d_getsockopt(s, D_SOL_SOCKET, D_SO_RCVBUF, &got, &len) == 0 && len == sizeof(got));
    CHECK(getsockopt(s, SOL_SOCKET, SO_RCVBUF, &raw_linux, &slen) == 0);
    CHECK(got == raw_linux / 2 && got >= 65536);

    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_SNDBUF, &want, sizeof(want)) == 0);
    CHECK(d_getsockopt(s, D_SOL_SOCKET, D_SO_SNDBUF, &got, &len) == 0 && len == sizeof(got));
    CHECK(getsockopt(s, SOL_SOCKET, SO_SNDBUF, &raw_linux, &slen) == 0);
    CHECK(got == raw_linux / 2 && got >= 65536);

    /* TCP_NODELAY, TCP_KEEPALIVE/INTVL/CNT, TCP_CONNECTIONTIMEOUT, TCP_NOTSENT_LOWAT. */
    int on = 1, off = 0, val = 0;
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_NODELAY, &on, sizeof(on)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_NODELAY, &val, &len) == 0 && val == 4);
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_NODELAY, &off, sizeof(off)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_NODELAY, &val, &len) == 0 && val == 0);

    int idle = 45, intvl = 10, cnt = 5, cto = 15, lowat = 16384;
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_KEEPALIVE, &idle, sizeof(idle)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_KEEPALIVE, &val, &len) == 0 && val == idle);
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_KEEPINTVL, &intvl, sizeof(intvl)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_KEEPINTVL, &val, &len) == 0 && val == intvl);
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_KEEPCNT, &cnt, sizeof(cnt)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_KEEPCNT, &val, &len) == 0 && val == cnt);
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_CONNECTIONTIMEOUT, &cto, sizeof(cto)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_CONNECTIONTIMEOUT, &val, &len) == 0 && val == cto);
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_NOTSENT_LOWAT, &val, &len) == 0 && val == lowat);

    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_NOPUSH, &on, sizeof(on)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_TCP, D_TCP_NOPUSH, &val, &len) == 0 && val);
    CHECK(getsockopt(s, IPPROTO_TCP, TCP_CORK, &val, &len) == 0 && val);
    CHECK(d_setsockopt(s, IPPROTO_TCP, D_TCP_NOPUSH, &off, sizeof(off)) == 0);
    int hints[] = {0x103, 0x104, 0x208};
    for (unsigned i = 0; i < sizeof(hints) / sizeof(*hints); ++i) {
        CHECK(!d_setsockopt(s, IPPROTO_TCP, hints[i], &on, len));
        CHECK(!d_getsockopt(s, IPPROTO_TCP, hints[i], &val, &len) && !val);
    }
    int listener_option = d_socket(2, SOCK_STREAM, 0);
    CHECK(listener_option >= 0 && !d_setsockopt(listener_option, IPPROTO_TCP, 0x105, &on, len));
    CHECK(!getsockopt(listener_option, IPPROTO_TCP, TCP_FASTOPEN_CONNECT, &val, &len) && val);
    close(listener_option);
    unsigned sol_hints[] = {0x1104, 0x1118, 0x10000};
    for (unsigned i = 0; i < sizeof(sol_hints) / sizeof(*sol_hints); ++i)
        CHECK(!d_setsockopt(s, D_SOL_SOCKET, sol_hints[i], &on, len));
    uint8_t attributes[] = {1, 3, 0, 0, 0, 'a', 'p', 'p'};
    CHECK(!d_setsockopt(s, D_SOL_SOCKET, 0x1109, attributes, sizeof(attributes)));

    /* SO_RCVLOWAT, SO_LINGER (ticks), SO_LINGER_SEC, SO_NET_SERVICE_TYPE, SO_TRAFFIC_CLASS. */
    int rlow = 256;
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_RCVLOWAT, &rlow, sizeof(rlow)) == 0);
    CHECK(d_getsockopt(s, D_SOL_SOCKET, D_SO_RCVLOWAT, &val, &len) == 0 && val == rlow);

    struct d_linger lin = { 1, 200 }, lout = { 0, 0 };
    unsigned int llen = sizeof(lout);
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_LINGER, &lin, sizeof(lin)) == 0);
    CHECK(d_getsockopt(s, D_SOL_SOCKET, D_SO_LINGER, &lout, &llen) == 0 && llen == sizeof(lout));
    CHECK(lout.l_onoff == 1 && lout.l_linger == 200);
    struct d_linger lsec = { 1, 3 };
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_LINGER_SEC, &lsec, sizeof(lsec)) == 0);
    CHECK(d_getsockopt(s, D_SOL_SOCKET, D_SO_LINGER_SEC, &lout, &llen) == 0 && lout.l_onoff == 1 && lout.l_linger == 3);

    int svc = 1;
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_NET_SERVICE_TYPE, &svc, sizeof(svc)) == 0);
    CHECK(d_getsockopt(s, D_SOL_SOCKET, D_SO_NET_SERVICE_TYPE, &val, &len) == 0 && val == 0);
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_TRAFFIC_CLASS, &svc, sizeof(svc)) == 0);

    /* IP_TOS / IP_TTL / IPV6_V6ONLY / IPV6_TCLASS / IPV6_UNICAST_HOPS. */
    int tos = 0x28, ttl = 42;
    CHECK(d_setsockopt(s, IPPROTO_IP, D_IP_TOS, &tos, sizeof(tos)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_IP, D_IP_TOS, &val, &len) == 0 && val == tos);
    CHECK(d_setsockopt(s, IPPROTO_IP, D_IP_TTL, &ttl, sizeof(ttl)) == 0);
    CHECK(d_getsockopt(s, IPPROTO_IP, D_IP_TTL, &val, &len) == 0 && val == ttl);

    int s6 = d_socket(30 /* Darwin AF_INET6 */, SOCK_STREAM, 0);
    CHECK(s6 >= 0);
    CHECK(d_setsockopt(s6, IPPROTO_IPV6, D_IPV6_V6ONLY, &on, sizeof(on)) == 0);
    CHECK(d_getsockopt(s6, IPPROTO_IPV6, D_IPV6_V6ONLY, &val, &len) == 0 && val == 1);
    int tclass = 0x40, hops = 33;
    CHECK(d_setsockopt(s6, IPPROTO_IPV6, D_IPV6_TCLASS, &tclass, sizeof(tclass)) == 0);
    CHECK(d_getsockopt(s6, IPPROTO_IPV6, D_IPV6_TCLASS, &val, &len) == 0 && val == tclass);
    CHECK(d_setsockopt(s6, IPPROTO_IPV6, D_IPV6_UNICAST_HOPS, &hops, sizeof(hops)) == 0);
    CHECK(d_getsockopt(s6, IPPROTO_IPV6, D_IPV6_UNICAST_HOPS, &val, &len) == 0 && val == hops);
    close(s6);

    /* SIOCGIFMTU on lo via Darwin ioctl. */
    struct d_ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strcpy(ifr.name, "lo");
    CHECK(d_ioctl(s, D_SIOCGIFMTU, &ifr) == 0 && ifr.u.mtu >= 16384);
    /* Path cost/type ioctls: loopback is functional type 1, neither
     * expensive nor constrained; an unknown interface is ENXIO. */
    static const unsigned long cost_ioctls[] = {0xc02069a0 /* EXPENSIVE */, 0xc02069cc /* CONSTRAINED */,
                                                0xc02069da /* ULTRACONSTRAINED */, 0xc020699d /* DELEGATE */};
    for (unsigned i = 0; i < sizeof(cost_ioctls) / sizeof(cost_ioctls[0]); i++) {
        ifr.u.mtu = -1;
        CHECK(d_ioctl(s, cost_ioctls[i], &ifr) == 0 && ifr.u.mtu == 0);
    }
    CHECK(d_ioctl(s, 0xc02069ad /* FUNCTIONALTYPE */, &ifr) == 0 && ifr.u.mtu == 1);
    strcpy(ifr.name, "nosuchif0");
    CHECK(d_ioctl(s, 0xc02069a0, &ifr) == -1 && g_errno == 6 /* ENXIO */);

    /* SO_NREAD is read-only and rejects non-sockets. */
    CHECK(d_setsockopt(s, D_SOL_SOCKET, D_SO_NREAD, &on, sizeof(on)) == -1 && g_errno == 42);
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(d_getsockopt(p[0], D_SOL_SOCKET, D_SO_NREAD, &val, &len) == -1 && g_errno == 38);
    close(p[0]);
    close(p[1]);
    close(s);
}

static void test_nosigpipe_and_msg_flags(void) {
    /* Verify SO_NOSIGPIPE prevents SIGPIPE WITHOUT ignoring SIGPIPE globally! */
    int pair[2];
    tcp_loopback_pair(pair, 262144);
    int on = 1, val = -1;
    unsigned int len = sizeof(val);
    CHECK(d_getsockopt(pair[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &val, &len) == 0 && val == 0);
    CHECK(d_setsockopt(pair[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    CHECK(d_getsockopt(pair[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &val, &len) == 0 && val == 1);

    /* MSG_DONTWAIT (Darwin 0x80 -> Linux 0x40) on empty blocking socket returns EAGAIN (35). */
    char tmp[16];
    CHECK(d_recvfrom(pair[0], tmp, sizeof(tmp), D_MSG_DONTWAIT, NULL, NULL) == -1 && g_errno == 35);

    /* MSG_PEEK (0x02) + MSG_WAITALL (Darwin 0x40 -> Linux 0x100). */
    const char *msg1 = "hello-";
    const char *msg2 = "world!";
    CHECK(d_sendto(pair[1], msg1, 6, 0, NULL, 0) == 6);
    CHECK(d_recvfrom(pair[0], tmp, 6, D_MSG_PEEK, NULL, NULL) == 6 && memcmp(tmp, "hello-", 6) == 0);
    int nread = -1, fion = -1;
    CHECK(d_getsockopt(pair[0], D_SOL_SOCKET, D_SO_NREAD, &nread, &len) == 0 && nread == 6);
    CHECK(d_ioctl(pair[0], D_FIONREAD, &fion) == 0 && fion == 6);
    CHECK(d_sendto(pair[1], msg2, 6, 0, NULL, 0) == 6);
    CHECK(d_recvfrom(pair[0], tmp, 12, D_MSG_WAITALL, NULL, NULL) == 12 && memcmp(tmp, "hello-world!", 12) == 0);

    struct { uint32_t len; int level, type, value; } hint = {16, D_SOL_SOCKET, D_SO_NET_SERVICE_TYPE, 1};
    struct iovec hiov = {(void *)"h", 1};
    struct d_msghdr hinted = {.iov = &hiov, .iovlen = 1, .control = &hint, .controllen = sizeof(hint)};
    CHECK(d_sendmsg(pair[1], &hinted, 0) == 1 && d_recvfrom(pair[0], tmp, 1, 0, NULL, NULL) == 1 && *tmp == 'h');

    /* Guard-page check on Darwin recvmsg (48-byte header must not touch byte 48+). */
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *mem = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED && mprotect(mem + page, page, PROT_NONE) == 0);
    struct d_msghdr *gmsg = (struct d_msghdr *)(mem + page - sizeof(*gmsg));
    struct iovec riov = { tmp, 4 };
    uint8_t ctrl[64];
    *gmsg = (struct d_msghdr){ .iov = &riov, .iovlen = 1, .control = ctrl, .controllen = sizeof(ctrl), .flags = 0x80 };
    CHECK(d_sendto(pair[1], "ABCD", 4, 0, NULL, 0) == 4);
    CHECK(d_recvmsg(pair[0], gmsg, D_MSG_WAITALL) == 4);
    CHECK(memcmp(tmp, "ABCD", 4) == 0 && gmsg->controllen == 0 && gmsg->flags == D_MSG_WAITALL);
    CHECK(munmap(mem, page * 2) == 0);

    /* sendmsg_x / recvmsg_x batch transfer. */
    char sbuf0[8] = "BATCH_01", sbuf1[8] = "BATCH_02";
    struct iovec siov0 = { sbuf0, 8 }, siov1 = { sbuf1, 8 };
    struct d_msghdr_x sm[2] = {
        { .iov = &siov0, .iovlen = 1 },
        { .iov = &siov1, .iovlen = 1 },
    };
    CHECK(d_sendmsg_x(pair[1], sm, 2, 0) == 2 && sm[0].datalen == 8 && sm[1].datalen == 8);
    char rbuf0[8] = {0}, rbuf1[8] = {0};
    struct iovec riov0 = { rbuf0, 8 }, riov1 = { rbuf1, 8 };
    struct d_msghdr_x rm[2] = {
        { .iov = &riov0, .iovlen = 1 },
        { .iov = &riov1, .iovlen = 1 },
    };
    CHECK(d_recvmsg_x(pair[0], rm, 2, D_MSG_WAITALL) == 2);
    CHECK(rm[0].datalen == 8 && rm[1].datalen == 8);
    CHECK(memcmp(rbuf0, "BATCH_01", 8) == 0 && memcmp(rbuf1, "BATCH_02", 8) == 0);

    /* Abrupt close by peer: sending with SO_NOSIGPIPE=1 must NOT trigger SIGPIPE. */
    close(pair[1]);
    struct iovec piov = { (void *)"ping", 4 };
    struct d_msghdr pmsg = { .iov = &piov, .iovlen = 1 };
    ssize_t r = 0;
    for (int i = 0; i < 64; i++) {
        r = d_sendmsg(pair[0], &pmsg, 0);
        if (r < 0) break;
        usleep(1000);
    }
    CHECK(r == -1 && (g_errno == 32 /* EPIPE */ || g_errno == 54 /* ECONNRESET */));
    CHECK(d_sendto(pair[0], "ping", 4, 0, NULL, 0) == -1 && (g_errno == 32 || g_errno == 54));
    close(pair[0]);
}

/* A native peer checks the wire conversion independently in each direction. */
static int open_fds(void) {
    DIR *dir = opendir("/proc/self/fd");
    CHECK(dir != NULL);
    int count = 0;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
}

static void test_unix_rights(void) {
    int sv[2], p[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0 && pipe(p) == 0);
    struct { uint32_t len; int level, type, fd; } rights = {16, D_SOL_SOCKET, 1, p[1]};
    char ch = 'a';
    struct iovec iov = { &ch, 1 };
    struct d_msghdr msg = { .iov = &iov, .iovlen = 1, .control = &rights, .controllen = sizeof(rights) };
    rights.type = D_SO_NET_SERVICE_TYPE;
    CHECK(d_sendmsg(sv[0], &msg, 0) == -1 && g_errno == 45);
    rights.type = 1; rights.fd = -1;
    CHECK(d_sendmsg(sv[0], &msg, 0) == -1 && g_errno == EBADF);
    rights.fd = p[1];
    CHECK(d_sendmsg(sv[0], &msg, 0) == 1);
    union { struct cmsghdr align; char bytes[CMSG_SPACE(2 * sizeof(int))]; } control = {0};
    struct msghdr host = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control) };
    CHECK(recvmsg(sv[1], &host, 0) == 1);
    struct cmsghdr *c = CMSG_FIRSTHDR(&host);
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof(fd));
    CHECK(write(fd, "b", 1) == 1 && read(p[0], &ch, 1) == 1 && ch == 'b');
    close(fd);

    /* Two sent, room for one: the extra descriptor must not survive truncation. */
    int fds[] = {p[1], p[1]};
    c->cmsg_len = CMSG_LEN(sizeof(fds));
    memcpy(CMSG_DATA(c), fds, sizeof(fds));
    host.msg_controllen = CMSG_SPACE(sizeof(fds));
    int before = open_fds();
    CHECK(sendmsg(sv[1], &host, 0) == 1);
    memset(&rights, 0, sizeof(rights));
    CHECK(d_recvmsg(sv[0], &msg, 0) == 1 && msg.flags == D_MSG_CTRUNC);
    CHECK(msg.controllen == 16 && rights.len == 16 && rights.level == D_SOL_SOCKET && rights.type == 1);
    CHECK(write(rights.fd, "c", 1) == 1 && read(p[0], &ch, 1) == 1 && ch == 'c');
    close(rights.fd);
    CHECK(open_fds() == before);

    CHECK(sendmsg(sv[1], &host, 0) == 1);
    msg.control = NULL;
    msg.controllen = 0;
    CHECK(d_recvmsg(sv[0], &msg, 0) == 1 && msg.controllen == 0 && msg.flags == D_MSG_CTRUNC);
    CHECK(open_fds() == before);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    void *unwritable = mmap(NULL, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(unwritable != MAP_FAILED);
    CHECK(sendmsg(sv[1], &host, 0) == 1);
    msg.control = unwritable;
    msg.controllen = 16;
    CHECK(d_recvmsg(sv[0], &msg, 0) == -1 && g_errno == EFAULT);
    CHECK(open_fds() == before);
    CHECK(d_sendmsg(sv[0], NULL, 0) == -1 && g_errno == EFAULT);
    CHECK(d_sendmsg(-1, NULL, 0) == -1 && g_errno == EBADF);
    CHECK(d_sendmsg(p[1], NULL, 0) == -1 && g_errno == 38 /* ENOTSOCK */);
    CHECK(mprotect(unwritable, page, PROT_NONE) == 0);
    CHECK(d_sendmsg(sv[0], unwritable, 0) == -1 && g_errno == EFAULT);
    CHECK(d_sendmsg(sv[0], &msg, 0) == -1 && g_errno == EFAULT);
    munmap(unwritable, page);
    close(p[0]); close(p[1]); close(sv[0]); close(sv[1]);
}

static volatile sig_atomic_t pipe_signals;
static void count_sigpipe(int signo) { (void)signo; pipe_signals++; }

static void test_nosigpipe_aliases(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int alias = fcntl(sv[0], F_DUPFD_CLOEXEC, 0);
    CHECK(alias >= 0);
    int on = 1, got = -1;
    unsigned len = sizeof(got);
    CHECK(d_setsockopt(sv[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    CHECK(d_getsockopt(alias, D_SOL_SOCKET, D_SO_NOSIGPIPE, &got, &len) == 0 && got == 1);
    int off = 0;
    CHECK(d_setsockopt(alias, D_SOL_SOCKET, D_SO_NOSIGPIPE, &off, sizeof(off)) == 0);
    CHECK(d_getsockopt(sv[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &got, &len) == 0 && !got);
    struct rlimit lim;
    CHECK(getrlimit(RLIMIT_NOFILE, &lim) == 0);
    if (lim.rlim_cur > 4096) {
        int high = fcntl(alias, F_DUPFD_CLOEXEC, 4096);
        CHECK(high >= 4096);
        CHECK(d_setsockopt(high, D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
        close(high);
    } else CHECK(d_setsockopt(alias, D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    CHECK(kevent_close_fd(sv[0]) == 0);
    int fresh = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fresh == sv[0]);
    CHECK(d_getsockopt(fresh, D_SOL_SOCKET, D_SO_NOSIGPIPE, &got, &len) == 0 && got == 0);
    const uint64_t wlh = 0x6262;
    struct kevent_qos_s ev;
    kq_change(wlh, fresh, EVFILT_WRITE, EV_ADD | EV_ONESHOT);
    CHECK(kevent_dup2_fd(-1, fresh) == -EBADF && kevent_dup2_fd(fresh, fresh) == fresh);
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1 && ev.ident == (uint64_t)fresh);
    kq_change(wlh, fresh, EVFILT_WRITE, EV_ADD | EV_ONESHOT);
    CHECK(kevent_dup2_fd(alias, fresh) == fresh && kq_wait_event(wlh, &ev, 0) == 0);
    CHECK(d_getsockopt(fresh, D_SOL_SOCKET, D_SO_NOSIGPIPE, &got, &len) == 0 && got == 1);
    close(sv[1]);
    CHECK(d_sendto(alias, "x", 1, 0, NULL, 0) == -1 && g_errno == EPIPE);
    struct iovec iov = { (void *)"x", 1 };
    CHECK(lsk_socket_write(alias, iov.iov_base, 1, 0) == -EPIPE);
    CHECK(lsk_socket_write(alias, &iov, 1, 1) == -EPIPE);
    CHECK(d_setsockopt(alias, D_SOL_SOCKET, D_SO_NOSIGPIPE, &off, sizeof(off)) == 0);
    struct sigaction action = {.sa_handler = count_sigpipe}, old;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGPIPE, &action, &old) == 0);
    CHECK(d_sendto(alias, "x", 1, D_MSG_NOSIGNAL, NULL, 0) == -1 && g_errno == EPIPE && pipe_signals == 0);
    CHECK(d_sendto(alias, "x", 1, 0, NULL, 0) == -1 && g_errno == EPIPE && pipe_signals == 1);
    CHECK(sigaction(SIGPIPE, &old, NULL) == 0);
    close(alias); close(fresh);
}

static void test_udp_messages(void) {
    int s = d_socket(2, SOCK_DGRAM, 0), peer = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(s >= 0 && peer >= 0 && bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    CHECK(getsockname(s, (struct sockaddr *)&addr, &len) == 0);
    uint8_t short_addr[2] = {0, 0xab};
    unsigned cap = 1;
    CHECK(d_getsockname(s, short_addr, &cap) == 0 && cap == 16 && short_addr[0] == 16 && short_addr[1] == 0xab);
    CHECK(sendto(peer, "", 0, 0, (struct sockaddr *)&addr, len) == 0);
    CHECK(sendto(peer, "data", 4, 0, (struct sockaddr *)&addr, len) == 4);
    char ch = 0;
    struct iovec iov = { &ch, 1 };
    uint8_t name[16] = {0};
    struct d_msghdr_x msgs[2] = {
        {.iov = &iov, .iovlen = 1, .datalen = 99},
        {.name = name, .namelen = sizeof(name), .iov = &iov, .iovlen = 1},
    };
    CHECK(d_recvmsg_x(s, msgs, 2, 0) == 2);
    CHECK(msgs[0].datalen == 0 && msgs[0].flags == 0);
    CHECK(msgs[1].datalen == 1 && msgs[1].flags == D_MSG_TRUNC && ch == 'd');
    CHECK(msgs[1].namelen == 16 && name[0] == 16 && name[1] == 2);
    struct d_msghdr reply = {.name = name, .namelen = sizeof(name), .iov = &iov, .iovlen = 1};
    CHECK(d_sendmsg(s, &reply, 0) == 1 && recv(peer, &ch, 1, 0) == 1 && ch == 'd');
    close(peer); close(s);
}

static void test_udp_ancillary(int family) {
    int ipv6 = family == AF_INET6, level = ipv6 ? 41 : 0;
    int fd = d_socket(ipv6 ? 30 : 2, SOCK_DGRAM, 0);
    struct sockaddr_storage storage = {0};
    unsigned len = ipv6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    if (ipv6) {
        struct sockaddr_in6 *sa = (void *)&storage;
        sa->sin6_family = family; sa->sin6_addr = in6addr_loopback;
    } else {
        struct sockaddr_in *sa = (void *)&storage;
        sa->sin_family = family; sa->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    CHECK(fd >= 0 && bind(fd, (void *)&storage, len) == 0);
    CHECK(getsockname(fd, (void *)&storage, &len) == 0 && connect(fd, (void *)&storage, len) == 0);
    int on = 1, off = 0, value = 0;
    unsigned n = sizeof(value), lo = if_nametoindex("lo");
    CHECK(d_setsockopt(fd, level, ipv6 ? 125 : 25, &lo, n) == 0);
    CHECK(d_getsockopt(fd, level, ipv6 ? 125 : 25, &value, &n) == 0 && value == (int)lo);
    CHECK(d_setsockopt(fd, level, ipv6 ? 62 : 28, &on, n) == 0);
    CHECK(getsockopt(fd, level, ipv6 ? IPV6_MTU_DISCOVER : IP_MTU_DISCOVER, &value, &n) == 0 && value == 2);
    CHECK(d_setsockopt(fd, level, ipv6 ? 62 : 28, &off, n) == 0);
    CHECK(d_getsockopt(fd, level, ipv6 ? 62 : 28, &value, &n) == 0 && !value);
    CHECK(d_setsockopt(fd, level, ipv6 ? 61 : 26, &on, n) == 0);
    CHECK(d_setsockopt(fd, level, ipv6 ? 35 : 27, &on, n) == 0);
    CHECK(d_setsockopt(fd, level, ipv6 ? 37 : 24, &on, n) == 0);
    CHECK(d_setsockopt(fd, D_SOL_SOCKET, 0x400, &on, n) == 0);
    uint32_t controls[16] = {16, D_SOL_SOCKET, D_SO_NET_SERVICE_TYPE, 1,
                             16, level, ipv6 ? 36 : 3, 0x2a,
                             ipv6 ? 32 : 24, level, ipv6 ? 46 : 26};
    controls[ipv6 ? 15 : 11] = lo;
    char data[4] = "udp";
    struct iovec vec = {data, 3};
    struct d_msghdr msg = {.iov = &vec, .iovlen = 1, .control = controls, .controllen = ipv6 ? 64 : 56};
    CHECK(d_sendmsg(fd, &msg, 0) == 3);
    uint32_t received[40] = {0};
    msg.control = received; msg.controllen = sizeof(received); vec.iov_len = 1;
    CHECK(d_recvmsg(fd, &msg, D_MSG_TRUNC) == 3 && msg.flags == D_MSG_TRUNC && data[0] == 'u');
    unsigned seen = 0;
    for (unsigned i = 0; i * 4 < msg.controllen;) {
        uint32_t *c = received + i;
        CHECK(c[0] >= 12 && c[0] <= msg.controllen - i * 4);
        if (c[1] == D_SOL_SOCKET && c[2] == 2) { CHECK(c[0] == 28); seen |= 1; }
        else if (c[2] == (ipv6 ? 46u : 26u)) { CHECK(c[ipv6 ? 7 : 3] == lo); seen |= 2; }
        else if (c[2] == (ipv6 ? 36u : 27u)) { CHECK((c[3] & 255) == 0x2a); seen |= 4; }
        else if (c[2] == (ipv6 ? 47u : 24u)) { CHECK(c[3] > 0); seen |= 8; }
        i += (c[0] + 3) / 4;
    }
    CHECK(seen == 15);
    close(fd);
}

static void test_kevent_shutdown_directions(void) {
    int pair[2];
    tcp_loopback_pair(pair, 0);
    const uint64_t wlh = 0x6868;
    CHECK(d_sendto(pair[1], "end", 3, 0, NULL, 0) == 3 && d_shutdown(pair[1], SHUT_WR) == 0);
    /* Wait for the FIN separately: data and FIN need not arrive together. */
    struct pollfd read_half = {.fd = pair[0], .events = POLLRDHUP};
    CHECK(poll(&read_half, 1, 1000) == 1 && (read_half.revents & POLLRDHUP));
    struct kevent_qos_s ev;
    kq_change(wlh, pair[0], EVFILT_READ, EV_ADD | EV_ONESHOT);
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1 && (ev.flags & EV_EOF) && ev.data == 3);
    kq_change(wlh, pair[0], EVFILT_WRITE, EV_ADD | EV_ONESHOT);
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1 && !(ev.flags & EV_EOF) && ev.data > 0);
    CHECK(d_sendto(pair[0], "a", 1, 0, NULL, 0) == 1);
    char data[3] = {0};
    struct iovec vec = {data, sizeof(data)};
    struct d_msghdr msg = {.iov = &vec, .iovlen = 1};
    CHECK(d_recvmsg(pair[0], &msg, D_MSG_TRUNC) == -1 && g_errno == 45);
    CHECK(d_recvfrom(pair[0], data, sizeof(data), D_MSG_TRUNC, NULL, NULL) == -1 && g_errno == 45);
    CHECK(d_recvfrom(pair[0], data, sizeof(data), 0, NULL, NULL) == 3 && !memcmp(data, "end", 3));
    close(pair[0]); close(pair[1]);

    /* A pipe's writer is closed for good. A UDP error, on the other hand,
     * must leave a usable socket and its pending SO_ERROR for the caller. */
    CHECK(pipe(pair) == 0);
    close(pair[0]);
    kq_change(wlh, pair[1], EVFILT_WRITE, EV_ADD | EV_ONESHOT);
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1 && (ev.flags & EV_EOF) && ev.data == 0);
    close(pair[1]);
    int s = socket(AF_INET, SOCK_DGRAM, 0), peer = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(s >= 0 && peer >= 0 && bind(peer, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    CHECK(getsockname(peer, (struct sockaddr *)&addr, &len) == 0 && connect(s, (struct sockaddr *)&addr, len) == 0);
    kq_change(wlh, s, EVFILT_READ, EV_ADD | EV_ONESHOT);
    close(peer);
    CHECK(send(s, "u", 1, 0) == 1);
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1 && !(ev.flags & EV_EOF));
    int error = 0;
    len = sizeof(error);
    CHECK(getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == ECONNREFUSED);
    close(s);
}

static void test_kevent_partial_read(void) {
    const uint64_t wlh = 0x6969;
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    struct kevent_qos_s ev;
    char ch;
    for (int clear = 0; clear <= 1; clear++) {
        kq_change(wlh, pair[0], EVFILT_READ, EV_ADD | (clear ? EV_CLEAR : 0));
        CHECK(write(pair[1], "ab", 2) == 2);
        CHECK(kq_wait_event(wlh, &ev, 0) == 1 && ev.data == 2);
        CHECK(read(pair[0], &ch, 1) == 1 && ch == 'a');
        /* No new packet or timeout: only the level source remains ready. */
        CHECK(kq_wait_event(wlh, &ev, 0) == !clear);
        if (!clear) CHECK(ev.data == 1);
        CHECK(read(pair[0], &ch, 1) == 1 && ch == 'b');
        CHECK(kq_wait_event(wlh, &ev, 0) == 0);
        kq_change(wlh, pair[0], EVFILT_READ, EV_DELETE);
    }
    kq_change(wlh, pair[0], EVFILT_READ, EV_ADD | EV_CLEAR | EV_DISPATCH);
    CHECK(write(pair[1], "c", 1) == 1);
    dispatch_result = -1; /* workq_dispatch_kevent could not spawn the worker */
    CHECK(kq_wait_event(wlh, &ev, 0) == 1 && ev.data == 1);
    dispatch_result = 0;
    CHECK(kevent_close_fd(pair[0]) == 0);
    close(pair[1]);
}

static void test_kevent_large_data_counts(void) {
    enum { QUEUE_BYTES = 327680 }; /* 320 KiB >= 256 KiB */
    int pair[2];
    tcp_loopback_pair(pair, 1024 * 1024);
    int on = 1;
    CHECK(d_ioctl(pair[0], D_FIONBIO, &on) == 0);
    CHECK(d_ioctl(pair[1], D_FIONBIO, &on) == 0);

    int rcvbuf = 0, sndbuf = 0;
    unsigned int len = sizeof(rcvbuf);
    CHECK(d_getsockopt(pair[0], D_SOL_SOCKET, D_SO_RCVBUF, &rcvbuf, &len) == 0);
    CHECK(d_getsockopt(pair[1], D_SOL_SOCKET, D_SO_SNDBUF, &sndbuf, &len) == 0);
    CHECK(rcvbuf >= 262144 && sndbuf >= 262144);

    /* EVFILT_WRITE must report large send-buffer availability, not 1. */
    const uint64_t wlh = 0x5555;
    kq_change(wlh, pair[1], EVFILT_WRITE, EV_ADD | EV_CLEAR | EV_DISPATCH);
    struct kevent_qos_s ev = {0};
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1);
    CHECK(ev.filter == EVFILT_WRITE && ev.ident == (uint64_t)pair[1]);
    CHECK(ev.data >= 262144);
    kq_change(wlh, pair[1], EVFILT_WRITE, EV_DELETE);

    /* Queue >= 256 KiB from peer[1] -> peer[0], then check FIONREAD / SO_NREAD / EVFILT_READ.data. */
    uint8_t *payload = malloc(QUEUE_BYTES);
    CHECK(payload != NULL);
    for (size_t i = 0; i < QUEUE_BYTES; i++) payload[i] = (uint8_t)((i * 31u + 7u) & 0xffu);

    kq_change(wlh, pair[0], EVFILT_READ, EV_ADD | EV_CLEAR | EV_DISPATCH);
    size_t sent = 0;
    while (sent < QUEUE_BYTES) {
        struct iovec iov = { payload + sent, QUEUE_BYTES - sent };
        struct d_msghdr msg = { .iov = &iov, .iovlen = 1 };
        ssize_t n = d_sendmsg(pair[1], &msg, 0);
        if (n < 0 && g_errno == 35) { usleep(500); continue; }
        CHECK(n > 0);
        sent += (size_t)n;
    }

    /* Wait until kernel delivers at least 256 KiB into pair[0]'s receive queue. */
    int nread = 0, fion = 0;
    for (int tries = 0; tries < 200; tries++) {
        CHECK(d_getsockopt(pair[0], D_SOL_SOCKET, D_SO_NREAD, &nread, &len) == 0);
        if (nread >= 262144) break;
        usleep(500);
    }
    CHECK(d_ioctl(pair[0], D_FIONREAD, &fion) == 0);
    CHECK(nread >= 262144 && fion == nread);

    CHECK(kq_wait_event(wlh, &ev, 1000) == 1);
    CHECK(ev.filter == EVFILT_READ && ev.ident == (uint64_t)pair[0]);
    CHECK(ev.data >= 262144 && !(ev.flags & EV_EOF));

    /* Drain all QUEUE_BYTES and verify EOF sets EV_EOF + data == 0. */
    uint8_t *got = malloc(QUEUE_BYTES);
    CHECK(got != NULL);
    size_t recvd = 0;
    while (recvd < QUEUE_BYTES) {
        struct iovec iov = { got + recvd, QUEUE_BYTES - recvd };
        struct d_msghdr msg = { .iov = &iov, .iovlen = 1 };
        ssize_t n = d_recvmsg(pair[0], &msg, 0);
        if (n < 0 && g_errno == 35) { usleep(500); continue; }
        CHECK(n > 0);
        recvd += (size_t)n;
    }
    CHECK(memcmp(got, payload, QUEUE_BYTES) == 0);

    kq_change(wlh, pair[0], EVFILT_READ, EV_ENABLE);
    CHECK(d_shutdown(pair[1], SHUT_WR) == 0);
    CHECK(kq_wait_event(wlh, &ev, 1000) == 1);
    CHECK(ev.filter == EVFILT_READ && (ev.flags & EV_EOF) && ev.data == 0);

    free(got);
    free(payload);
    CHECK(kevent_close_fd(pair[0]) == 0);
    close(pair[1]);
}

struct stream_args {
    int fd;
    size_t total_bytes;
    int err;
};

static uint32_t pattern_word(uint32_t idx) {
    uint32_t x = idx * 2654435761u ^ 0xa5a55a5au;
    x ^= x >> 16;
    return x;
}

static void *sender_thread(void *arg) {
    struct stream_args *a = arg;
    enum { CHUNK = 256 * 1024 };
    uint32_t *buf = malloc(CHUNK);
    if (!buf) { a->err = 1; return NULL; }
    size_t sent = 0;
    uint32_t word_idx = 0;
    while (sent < a->total_bytes) {
        size_t todo = a->total_bytes - sent;
        if (todo > CHUNK) todo = CHUNK;
        size_t words = todo / 4;
        for (size_t i = 0; i < words; i++) buf[i] = pattern_word(word_idx + (uint32_t)i);
        size_t off = 0;
        while (off < todo) {
            size_t rem = todo - off;
            size_t first = rem > 65536 ? 65536 : rem;
            struct iovec iov[2] = {
                { (uint8_t *)buf + off, first },
                { (uint8_t *)buf + off + first, rem - first },
            };
            int iovcnt = rem > first ? 2 : 1;
            struct d_msghdr msg = { .iov = iov, .iovlen = iovcnt };
            ssize_t n = d_sendmsg(a->fd, &msg, 0);
            if (n < 0) {
                if (g_errno == 35 || g_errno == 4) continue;
                a->err = g_errno ? g_errno : 1;
                free(buf);
                return NULL;
            }
            off += (size_t)n;
        }
        sent += todo;
        word_idx += (uint32_t)words;
    }
    d_shutdown(a->fd, SHUT_WR);
    free(buf);
    return NULL;
}

static double test_streaming_throughput(void) {
    enum { TOTAL_BYTES = 32 * 1024 * 1024, MAX_READ_BUF = 512 * 1024 };
    int pair[2];
    tcp_loopback_pair(pair, 1024 * 1024);
    int on = 1;
    CHECK(d_setsockopt(pair[0], IPPROTO_TCP, D_TCP_NODELAY, &on, sizeof(on)) == 0);
    CHECK(d_setsockopt(pair[1], IPPROTO_TCP, D_TCP_NODELAY, &on, sizeof(on)) == 0);
    CHECK(d_setsockopt(pair[1], D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    CHECK(d_ioctl(pair[0], D_FIONBIO, &on) == 0);

    const uint64_t wlh = 0x7777;
    kq_change(wlh, pair[0], EVFILT_READ, EV_ADD | EV_CLEAR | EV_DISPATCH);

    struct stream_args sa = { .fd = pair[1], .total_bytes = TOTAL_BYTES, .err = 0 };
    pthread_t th;
    double t0 = now_sec();
    CHECK(pthread_create(&th, NULL, sender_thread, &sa) == 0);

    uint8_t *rbuf = malloc(MAX_READ_BUF);
    CHECK(rbuf != NULL);
    size_t received = 0;
    size_t wakeups = 0;
    uint64_t total_reported_data = 0;
    uint32_t word_idx = 0;
    uint8_t tail[4];
    size_t tail_len = 0;

    while (received < TOTAL_BYTES) {
        struct kevent_qos_s ev = {0};
        CHECK(kq_wait_event(wlh, &ev, 5000) == 1);
        CHECK(ev.filter == EVFILT_READ && ev.ident == (uint64_t)pair[0]);
        wakeups++;
        if (ev.data > 0) total_reported_data += (uint64_t)ev.data;

        /* Drive recvmsg sized from kevent.data, mirroring Network.framework's read loop. */
        size_t to_read = (ev.data > 0 && (size_t)ev.data < MAX_READ_BUF) ? (size_t)ev.data : MAX_READ_BUF;
        for (;;) {
            struct iovec iov = { rbuf, to_read };
            struct d_msghdr msg = { .iov = &iov, .iovlen = 1 };
            ssize_t n = d_recvmsg(pair[0], &msg, 0);
            if (n < 0) {
                CHECK(g_errno == 35 /* EAGAIN */);
                break;
            }
            CHECK(n > 0);
            size_t pos = 0;
            if (tail_len > 0) {
                while (tail_len < 4 && pos < (size_t)n) tail[tail_len++] = rbuf[pos++];
                if (tail_len == 4) {
                    uint32_t w;
                    memcpy(&w, tail, 4);
                    CHECK(w == pattern_word(word_idx++));
                    tail_len = 0;
                }
            }
            while (pos + 4 <= (size_t)n) {
                uint32_t w;
                memcpy(&w, rbuf + pos, 4);
                CHECK(w == pattern_word(word_idx++));
                pos += 4;
            }
            while (pos < (size_t)n) tail[tail_len++] = rbuf[pos++];
            received += (size_t)n;
            if (received == TOTAL_BYTES) break;
            to_read = MAX_READ_BUF;
        }
        if (received < TOTAL_BYTES) {
            kq_change(wlh, pair[0], EVFILT_READ, EV_ENABLE);
        }
    }

    double elapsed = now_sec() - t0;
    CHECK(pthread_join(th, NULL) == 0 && sa.err == 0);
    CHECK(received == TOTAL_BYTES && tail_len == 0 && word_idx == TOTAL_BYTES / 4);

    double mbps = ((double)TOTAL_BYTES / (1024.0 * 1024.0)) / (elapsed > 1e-6 ? elapsed : 1e-6);
    double avg_kevent_bytes = wakeups ? (double)total_reported_data / (double)wakeups : 0.0;
    CHECK(avg_kevent_bytes >= 16384.0);
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
    CHECK(mbps >= 50.0);
#else
    CHECK(mbps >= 100.0);
#endif

    free(rbuf);
    CHECK(kevent_close_fd(pair[0]) == 0);
    close(pair[1]);
    return mbps;
}

static void test_sock_cache_invalidation(void) {
    int before = open_fds();
    int pair[2];
    tcp_loopback_pair(pair, 0);
    int on = 1;
    CHECK(d_setsockopt(pair[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    struct { uint32_t len; int level, type, value; } hint = {16, D_SOL_SOCKET, D_SO_NET_SERVICE_TYPE, 1};
    char ch = 'Z', got = 0;
    struct iovec iov = { &ch, 1 };
    struct d_msghdr hmsg = { .iov = &iov, .iovlen = 1, .control = &hint, .controllen = sizeof(hint) };
    CHECK(d_sendmsg(pair[0], &hmsg, 0) == 1 && recv(pair[1], &got, 1, 0) == 1 && got == 'Z');
    CHECK(lsk_socket_write(pair[0], "W", 1, 0) == 1 && recv(pair[1], &got, 1, 0) == 1 && got == 'W');

    /* Reuse pair[0]'s fd number via kevent_close_fd -> AF_UNIX SOCK_DGRAM. */
    int target_fd = pair[0];
    CHECK(kevent_close_fd(target_fd) == 0);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    CHECK(sv[0] == target_fd || sv[1] == target_fd);
    int reused = sv[0] == target_fd ? sv[0] : sv[1];
    int other = sv[0] == target_fd ? sv[1] : sv[0];
    CHECK(d_sendmsg(reused, &hmsg, 0) == -1 && g_errno == 45 /* EOPNOTSUPP */);

    /* Non-socket pipe write path must not lose data or confuse socket cache. */
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(lsk_socket_write(p[1], "P", 1, 0) == 1 && read(p[0], &got, 1) == 1 && got == 'P');
    CHECK(lsk_socket_write(p[1], "Q", 1, 0) == 1 && read(p[0], &got, 1) == 1 && got == 'Q');

    /* Replace reused UNIX socket with a TCP socket via kevent_dup2_fd. */
    int tcp2[2];
    tcp_loopback_pair(tcp2, 0);
    CHECK(d_setsockopt(tcp2[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    CHECK(kevent_dup2_fd(tcp2[0], reused) == reused);
    CHECK(d_sendmsg(reused, &hmsg, 0) == 1 && recv(tcp2[1], &got, 1, 0) == 1 && got == 'Z');
    /* Toggling SO_NOSIGPIPE on tcp2[0] must invalidate alias reused's cached flag. */
    int off = 0;
    CHECK(d_setsockopt(tcp2[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &off, sizeof(off)) == 0);
    int val = -1;
    unsigned vlen = sizeof(val);
    CHECK(d_getsockopt(reused, D_SOL_SOCKET, D_SO_NOSIGPIPE, &val, &vlen) == 0 && val == 0);
    CHECK(d_setsockopt(tcp2[0], D_SOL_SOCKET, D_SO_NOSIGPIPE, &on, sizeof(on)) == 0);
    CHECK(kevent_close_fd(tcp2[1]) == 0);
    ssize_t r = 0;
    for (int i = 0; i < 64; i++) {
        r = d_sendmsg(reused, &hmsg, 0);
        if (r < 0) break;
        usleep(1000);
    }
    CHECK(r == -1 && (g_errno == 32 /* EPIPE */ || g_errno == 54 /* ECONNRESET */));

    CHECK(kevent_close_fd(reused) == 0);
    CHECK(kevent_close_fd(tcp2[0]) == 0);
    CHECK(kevent_close_fd(other) == 0);
    CHECK(kevent_close_fd(pair[1]) == 0);
    CHECK(kevent_close_fd(p[0]) == 0);
    CHECK(kevent_close_fd(p[1]) == 0);
    CHECK(open_fds() == before);
}

/* A SYN establishment deadline must not abort established TCP when the
 * receiver temporarily stops reading. Both peers have the same zero-window
 * backpressure; only the second sender gets TCP_CONNECTIONTIMEOUT. */
static int established_timeout(void) {
    int streams[2][2];
    struct pollfd senders[2];
    static const char data[65536];
    for (int i = 0; i < 2; i++) {
        tcp_loopback_pair(streams[i], 8192);
        int fd = streams[i][0], sendbuf = 131072, seconds = 1;
        CHECK(!d_setsockopt(fd, D_SOL_SOCKET, D_SO_SNDBUF, &sendbuf, sizeof(sendbuf)));
        if (i) CHECK(!d_setsockopt(fd, IPPROTO_TCP, D_TCP_CONNECTIONTIMEOUT, &seconds, sizeof(seconds)));
        ssize_t n;
        size_t queued = 0;
        while ((n = d_sendto(fd, data, sizeof(data), D_MSG_DONTWAIT, NULL, 0)) > 0) queued += n;
        CHECK(n == -1 && g_errno == 35 && queued > 32768);
        senders[i] = (struct pollfd){.fd = fd}; /* Only asynchronous errors / hangup. */
    }
    double start = now_sec();
    CHECK(poll(senders, 2, 2200) >= 0);
    int err[2];
    for (int i = 0; i < 2; i++) {
        socklen_t len = sizeof(err[i]);
        CHECK(!getsockopt(senders[i].fd, SOL_SOCKET, SO_ERROR, &err[i], &len));
        kevent_close_fd(streams[i][0]); kevent_close_fd(streams[i][1]);
    }
    printf("TCP after connect, peer paused: %.2f s, Linux SO_ERROR control=%d with setup timeout=%d\n",
           now_sec() - start, err[0], err[1]);
    return err[0] != 0 || err[1] != 0;
}

/* The opt-in per-socket trace sees connect, traffic and close through the
 * real Darwin entry points. */
static char nt_buf[32768];
static size_t nt_len;
static int nt_capture(const char *b, size_t n) {
    if (nt_len + n < sizeof(nt_buf)) {
        memcpy(nt_buf + nt_len, b, n);
        nt_len += n;
        nt_buf[nt_len] = 0;
    }
    return (int)n;
}
static void test_net_trace(void) {
    nt_len = 0;
    nt_buf[0] = 0;
    nt_host_init(1, nt_capture, NULL);
    int pair[2];
    tcp_loopback_pair(pair, 0);
    char want[64];
    snprintf(want, sizeof(want), "connect fd=%d tcp dst=127.0.0.1:", pair[0]);
    CHECK(strstr(nt_buf, want) && strstr(nt_buf, " rc=0 "));
    snprintf(want, sizeof(want), "accept fd=%d tcp", pair[1]);
    CHECK(strstr(nt_buf, want));
    CHECK(d_sendto(pair[0], "hello", 5, 0, NULL, 0) == 5);
    char b[8];
    CHECK(d_recvfrom(pair[1], b, sizeof(b), 0, NULL, NULL) == 5);
    CHECK(kevent_close_fd(pair[0]) == 0);
    CHECK(kevent_close_fd(pair[1]) == 0);
    snprintf(want, sizeof(want), "close fd=%d tcp dst=127.0.0.1:", pair[0]);
    char *c = strstr(nt_buf, want);
    CHECK(c && strstr(c, " rx=0 tx=5 "));
    snprintf(want, sizeof(want), "close fd=%d tcp", pair[1]);
    c = strstr(nt_buf, want);
    CHECK(c && strstr(c, " rx=5 tx=0 "));
    /* Every line is one complete "[net] " record. */
    for (char *l = nt_buf; *l; l = strchr(l, '\n') + 1) CHECK(!strncmp(l, "[net] t=", 8) && strchr(l, '\n'));
    nt_host_init(0, NULL, NULL);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--established-timeout")) return established_timeout();
    CHECK(argc == 1);
    CHECK(!established_timeout());
    test_udp_ancillary(AF_INET);
    test_udp_ancillary(AF_INET6);
    alarm(15);
    test_net_trace();
    test_kevent_partial_read();
    test_unix_rights();
    test_nosigpipe_aliases();
    test_udp_messages();
    test_kevent_shutdown_directions();
    test_sockopts_and_ioctl();
    test_nosigpipe_and_msg_flags();
    test_sock_cache_invalidation();
    test_kevent_large_data_counts();
    double mbps = test_streaming_throughput();
    printf("PASS net_throughput_test: %d checks, 32 MiB loopback @ %.1f MiB/s\n", checks, mbps);
    return 0;
}
