/* Exercise the Darwin entry points with real Linux loopback sockets. */
#include <assert.h>
#include <errno.h>
#undef ESTALE
#include "workq.h"
#include "libkernel_funcs.h"
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

struct guest_timeval { int64_t sec; int32_t usec, pad; };
struct guest_endpoints { uint32_t srcif; void *src; uint32_t srclen; void *dst; uint32_t dstlen; };
typedef int select_fn(int, void *, void *, void *, const struct guest_timeval *);
extern select_fn select_ext __asm__("_select$DARWIN_EXTSN");
extern select_fn select_std __asm__("_select");
extern int guest_check_fd(int, const void *, int) __asm__("___darwin_check_fd_set_overflow");
extern int guest_ioctl(int, unsigned long, ...) __asm__("_ioctl");
extern int raw_ioctl(int, unsigned long, void *) __asm__("___ioctl");
extern int guest_connectx(int, const struct guest_endpoints *, uint32_t, uint32_t,
                          const void *, unsigned, size_t *, uint32_t *) __asm__("_connectx");
extern void kevent_poll_fds(int timeout_ms);
extern long kevent_close_fd(int fd);

/* Leave events pending for the normal workloop collection path. */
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
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int n, int qos) {
    (void)wlh; (void)ev; (void)n; (void)qos;
    return 0;
}

static void change(int fd, int16_t filter, uint16_t flags, uint32_t notes) {
    struct kevent_qos_s ev = {.ident = fd, .filter = filter, .flags = flags | EV_RECEIPT,
                              .fflags = notes, .udata = (uint64_t)-filter};
    struct kevent_qos_s receipt;
    assert(kevent_apply_changes(77, &ev, 1, &receipt, 1, KEVENT_FLAG_ERROR_EVENTS) == 1);
    assert(receipt.flags == (ev.flags | EV_ERROR) && receipt.data == 0);
}

static void expect_event(int fd, int16_t filter, unsigned notes) {
    struct kevent_qos_s events[4];
    kevent_poll_fds(filter ? 1000 : 0);
    int n = kevent_apply_changes(77, NULL, 0, events, 4, 0);
    assert(n == !!filter);
    if (n) {
        assert(events[0].ident == (unsigned)fd && events[0].filter == filter);
        assert(events[0].fflags == notes && events[0].udata == (uint64_t)-filter);
        if (filter == EVFILT_SOCK) assert(events[0].data == 1); /* XNU SOCKEV_CONNECTED */
    }
}

static int guest_errno;
void set_errno(int e) { guest_errno = e; }
int linux_to_darwin_errno(long r) {
    if (r == -EINPROGRESS) return 36;
    if (r == -EOPNOTSUPP) return 45;
    if (r == -EAFNOSUPPORT) return 47;
    return (int)-r;
}

static const struct guest_timeval now = {0, 0, -1}, deadline = {1, 0, -1};

const struct libkernel_funcs *g_kernel_funcs;
static const void *stack_set;
static int test_stack_contains(const void *set, size_t bytes) {
    assert(bytes == 128);
    return set == stack_set;
}

static void check_fd_mask_limits(void) {
    uint32_t set[32];
    stack_set = set;
    assert(guest_check_fd(-1, set, 0) == 0 && guest_check_fd(-1, set, 1) == 0);
    assert(guest_check_fd(0, set, 0) == 1 && guest_check_fd(1023, set, 0) == 1);
    assert(guest_check_fd(1024, set, 0) == 1); /* Before libSystem initialization. */
    struct libkernel_funcs funcs = {.version = 3, .stack_contains = test_stack_contains};
    g_kernel_funcs = &funcs;
    assert(guest_check_fd(1024, set, 0) == 1);
    funcs.version = 4;
    assert(guest_check_fd(1024, set, 0) == 0);
    assert(guest_check_fd(1024, set, 1) == 1);
    static uint32_t extended[33];
    assert(guest_check_fd(1024, extended, 0) == 1);
    funcs.stack_contains = NULL;
    assert(guest_check_fd(1024, set, 0) == 1);
    g_kernel_funcs = NULL;
    stack_set = NULL;
}

static void loopback(int family, unsigned srcif, int already_bound) {
    int listener = socket(family, SOCK_STREAM, 0);
    union { struct sockaddr_in in; struct sockaddr_in6 in6; } addr = {0};
    socklen_t alen;
    if (family == AF_INET) {
        addr.in.sin_family = family;
        addr.in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        alen = sizeof(addr.in);
    } else {
        addr.in6.sin6_family = family;
        addr.in6.sin6_addr = in6addr_loopback;
        alen = sizeof(addr.in6);
    }
    assert(listener >= 0 && bind(listener, (void *)&addr, alen) == 0);
    assert(getsockname(listener, (void *)&addr, &alen) == 0 && listen(listener, 1) == 0);
    uint8_t dst[sizeof(addr)];
    memcpy(dst, &addr, alen);
    dst[0] = alen;
    dst[1] = family == AF_INET ? 2 : 30;
    struct guest_endpoints ep = {.srcif = srcif, .dst = dst, .dstlen = alen};
    int fd = socket(family, SOCK_STREAM, 0);
    assert(fd >= 0 && fd < 32);
    int on = 1, off = 0;
    assert(guest_ioctl(fd, 0x8004667e, &on) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    assert(raw_ioctl(fd, 0x8004667e, &off) == 0 && !(fcntl(fd, F_GETFL) & O_NONBLOCK));
    assert(raw_ioctl(fd, 0x8004667e, NULL) == -1 && guest_errno == EFAULT);
    assert(guest_ioctl(fd, 0x8004667e, &on) == 0);
    /* Network.framework arms READ before connectx. Linux already reports
     * EPOLLHUP here, but neither input nor EOF has occurred on this socket. */
    change(fd, EVFILT_READ, EV_ADD | EV_CLEAR | EV_DISPATCH, 0);
    change(fd, EVFILT_SOCK, EV_ADD | EV_CLEAR, NOTE_CONNECTED | 1);
    expect_event(fd, 0, 0);
    assert(guest_connectx(fd, &ep, 0, 8, NULL, 0, NULL, NULL) == -1 && guest_errno == 45);
    assert(guest_connectx(fd, NULL, 0, 0, NULL, 0, NULL, NULL) == -1 && guest_errno == EFAULT);
    if (srcif) {
        if (already_bound) assert(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) == 0);
        ep.srcif = INT32_MAX; /* fits the Linux ABI, but names no interface */
        assert(guest_connectx(fd, &ep, 0, 0, NULL, 0, NULL, NULL) == -1 && guest_errno == ENXIO);
        struct pollfd p = {.fd = listener, .events = POLLIN};
        assert(poll(&p, 1, 0) == 0); /* a bad scope must never fall back to an ordinary connect */
        ep.srcif = srcif;
    }
    uint8_t source[sizeof(addr)];
    memcpy(source, dst, alen);
    source[2] = source[3] = 0;
    if (!srcif) {
        if (family == AF_INET) source[7] = 2; /* distinct from the default 127.0.0.1 */
        ep.src = source; ep.srclen = alen - 1;
        assert(guest_connectx(fd, &ep, 0, 7, NULL, 0, NULL, NULL) == -1 && guest_errno == EINVAL);
        ep.srclen = alen;
    }
    int connected = guest_connectx(fd, &ep, 0, 7, NULL, 0, NULL, NULL);
    assert(connected == 0 || (connected == -1 && guest_errno == 36));
    if (!srcif && family == AF_INET) {
        struct sockaddr_in bound;
        socklen_t len = sizeof(bound);
        assert(!getsockname(fd, (void *)&bound, &len) && ntohl(bound.sin_addr.s_addr) == 0x7f000002);
    }
    if (srcif) {
        char name[IF_NAMESIZE];
        socklen_t n = sizeof(name);
        assert(getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &n) == 0 && n > 0);
        assert(if_nametoindex(name) == srcif);
    }

    /* Four bytes abutting an inaccessible page, just as little storage as
     * CFSocket allocates. A direct 64-bit pselect6 copy yields EFAULT. */
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    char *mem = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED && mprotect(mem + page, page, PROT_NONE) == 0);
    uint32_t *wr = (void *)(mem + page - sizeof(*wr));
    uint32_t bit = UINT32_C(1) << fd, rd = bit;
    *wr = bit;
    assert(select_ext(32, &rd, wr, NULL, &deadline) == 1 && rd == 0 && *wr == bit);
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    expect_event(fd, EVFILT_SOCK, NOTE_CONNECTED);
    change(fd, EVFILT_WRITE, EV_ADD | EV_DISPATCH, 0);
    expect_event(fd, EVFILT_WRITE, 0);
    expect_event(fd, 0, 0);
    change(fd, EVFILT_WRITE, EV_ENABLE, 0);
    expect_event(fd, EVFILT_WRITE, 0); /* No new edge after the original delivery. */
    change(fd, EVFILT_WRITE, EV_DELETE, 0);
    static const char req[] = "GET /fixture.json HTTP/1.0\r\n\r\n", reply[] = "HTTP/1.0 200 OK\r\n";
    char buf[sizeof(req)];
    assert(write(fd, req, sizeof(req) - 1) == sizeof(req) - 1);
    assert(recv(peer, buf, sizeof(req) - 1, MSG_WAITALL) == sizeof(req) - 1 && !memcmp(buf, req, sizeof(req) - 1));
    rd = bit;
    assert(select_ext(fd + 1, &rd, NULL, NULL, &now) == 0 && rd == 0);
    assert(write(peer, reply, sizeof(reply) - 1) == sizeof(reply) - 1);
    expect_event(fd, EVFILT_READ, 0); /* Deleting WRITE did not delete READ. */
    rd = *wr = bit;
    assert(select_ext(32, &rd, wr, NULL, &deadline) == 2 && rd == bit && *wr == bit);
    int available = -1;
    assert(guest_ioctl(fd, 0x4004667f, &available) == 0 && available == sizeof(reply) - 1);
    assert(read(fd, buf, sizeof(buf)) == sizeof(reply) - 1 && !memcmp(buf, reply, sizeof(reply) - 1));
    change(fd, EVFILT_READ, EV_ENABLE, 0);
    assert(shutdown(peer, SHUT_WR) == 0);
    expect_event(fd, EVFILT_READ, 0);
    assert(read(fd, buf, sizeof(buf)) == 0); /* Peer FIN leaves our write half usable. */
    assert(write(fd, "x", 1) == 1 && read(peer, buf, 1) == 1 && buf[0] == 'x');
    assert(select_ext(32, mem + page, NULL, NULL, &now) == -1 && guest_errno == EFAULT);
    assert(munmap(mem, page * 2) == 0);
    assert(kevent_close_fd(fd) == 0); /* A watch must not keep the socket alive. */
    assert(read(peer, buf, sizeof(buf)) == 0);
    close(peer);
    close(listener);
}

static void refused_connect(void) {
    /* The port is reserved for the lifetime of the test and has no listener. */
    int bound = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bound >= 0 && bind(bound, (void *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(bound, (void *)&addr, &len) == 0);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(fd >= 0);
    change(fd, EVFILT_READ, EV_ADD | EV_DISPATCH, 0);
    change(fd, EVFILT_SOCK, EV_ADD | EV_CLEAR, NOTE_CONNECTED);
    expect_event(fd, 0, 0);
    assert(connect(fd, (void *)&addr, len) < 0 && errno == EINPROGRESS);
    expect_event(fd, EVFILT_READ, 0); /* Pending socket error wakes the read filter. */
    expect_event(fd, 0, 0);
    int err;
    len = sizeof(err);
    assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == ECONNREFUSED);
    assert(kevent_close_fd(fd) == 0);
    close(bound);
}

/* Network.framework learns connect completion and failure from EVFILT_SOCK
 * (DISPATCH_SOURCE_TYPE_SOCK); a READ wake alone (EOF before connected) does
 * not finish the attempt. XNU filt_sockev_common: refused = NOTE_CONNRESET |
 * NOTE_DISCONNECTED (+ both CLOSED notes), timed out = NOTE_TIMEOUT | ..., with
 * data = so_error and EV_EOF; the error stays owed to the application. */
int lsk_kevent_take_sock_error(int fd);
enum { N_CONNRESET = 1, N_READCLOSED = 2, N_WRITECLOSED = 4, N_TIMEOUT = 8, N_DISCONNECTED = 0x1000 };
static const unsigned sock_notes = NOTE_CONNECTED | N_CONNRESET | N_READCLOSED | N_WRITECLOSED | N_TIMEOUT | N_DISCONNECTED;

static int wait_event(int16_t filter, struct kevent_qos_s *out, int ms) {
    for (int waited = 0; waited <= ms; waited += 50) {
        kevent_poll_fds(50);
        struct kevent_qos_s events[4];
        int n = kevent_apply_changes(77, NULL, 0, events, 4, 0);
        for (int i = 0; i < n; i++)
            if (events[i].filter == filter) { *out = events[i]; return 1; }
    }
    return 0;
}

static void sock_filter_refused(void) {
    int bound = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    assert(bound >= 0 && !bind(bound, (void *)&addr, len) && !getsockname(bound, (void *)&addr, &len));
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    change(fd, EVFILT_SOCK, EV_ADD | EV_CLEAR, sock_notes);
    expect_event(fd, 0, 0);
    assert(connect(fd, (void *)&addr, len) < 0 && errno == EINPROGRESS);
    struct kevent_qos_s ev;
    assert(wait_event(EVFILT_SOCK, &ev, 1000));
    printf("refused: SOCK fflags=%#x data=%lld flags=%#x\n", ev.fflags, (long long)ev.data, ev.flags);
    assert((ev.fflags & (N_CONNRESET | N_DISCONNECTED)) == (N_CONNRESET | N_DISCONNECTED) && !(ev.fflags & NOTE_CONNECTED));
    assert(ev.data == 61 && (ev.flags & EV_EOF));
    assert(lsk_kevent_take_sock_error(fd) == ECONNREFUSED);
    assert(!wait_event(EVFILT_SOCK, &ev, 100)); /* level notes once */
    assert(kevent_close_fd(fd) == 0);
    close(bound);
}

/* A listener whose accept queue is full drops SYNs: a local blackhole. */
static int full_listener(struct sockaddr_in *addr, int *queued) {
    int l = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t len = sizeof(*addr);
    *addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(l >= 0 && !bind(l, (void *)addr, len) && !getsockname(l, (void *)addr, &len) && !listen(l, 0));
    *queued = socket(AF_INET, SOCK_STREAM, 0);
    assert(*queued >= 0 && !connect(*queued, (void *)addr, len));
    usleep(20000);
    return l;
}

static void sock_filter_blackhole(void) {
    struct sockaddr_in addr;
    int queued, l = full_listener(&addr, &queued);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int ms = 400;
    assert(!setsockopt(fd, IPPROTO_TCP, 18 /* TCP_USER_TIMEOUT */, &ms, sizeof(ms)));
    change(fd, EVFILT_SOCK, EV_ADD | EV_CLEAR, sock_notes);
    assert(connect(fd, (void *)&addr, sizeof(addr)) < 0 && errno == EINPROGRESS);
    struct kevent_qos_s ev;
    assert(wait_event(EVFILT_SOCK, &ev, 4000));
    printf("blackhole: SOCK fflags=%#x data=%lld flags=%#x\n", ev.fflags, (long long)ev.data, ev.flags);
    assert((ev.fflags & (N_TIMEOUT | N_DISCONNECTED)) == (N_TIMEOUT | N_DISCONNECTED) && ev.data == 60 &&
           (ev.flags & EV_EOF));
    assert(lsk_kevent_take_sock_error(fd) == ETIMEDOUT);
    assert(kevent_close_fd(fd) == 0);
    close(queued);
    close(l);
}

static void sock_filter_slow_connect(void) {
    struct sockaddr_in addr;
    int queued, l = full_listener(&addr, &queued);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    change(fd, EVFILT_SOCK, EV_ADD | EV_CLEAR, sock_notes);
    assert(connect(fd, (void *)&addr, sizeof(addr)) < 0 && errno == EINPROGRESS);
    struct kevent_qos_s ev;
    assert(!wait_event(EVFILT_SOCK, &ev, 200)); /* SYN dropped: still connecting */
    int first = accept(l, NULL, NULL); /* room for the retransmitted SYN (~1 s) */
    assert(first >= 0);
    assert(wait_event(EVFILT_SOCK, &ev, 4000));
    printf("slow connect: SOCK fflags=%#x data=%lld\n", ev.fflags, (long long)ev.data);
    assert(ev.fflags == NOTE_CONNECTED && ev.data == 1 && !(ev.flags & EV_EOF));
    int err = -1;
    socklen_t len = sizeof(err);
    assert(!getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) && err == 0);
    assert(kevent_close_fd(fd) == 0);
    close(first);
    close(queued);
    close(l);
}

static void pipe_hangup(void) {
    int p[2];
    assert(pipe(p) == 0);
    change(p[0], EVFILT_READ, EV_ADD | EV_DISPATCH, 0);
    close(p[1]); /* A pipe's sole EPOLLHUP really is EOF. */
    expect_event(p[0], EVFILT_READ, 0);
    char byte;
    assert(read(p[0], &byte, 1) == 0);
    assert(kevent_close_fd(p[0]) == 0);
}

static void extended_set(void) {
    int p[2];
    assert(pipe(p) == 0);
    int fd = fcntl(p[0], F_DUPFD_CLOEXEC, 1024);
    assert(fd == 1024);
    uint32_t rd[34] = {0};
    rd[32] = UINT32_MAX; /* Bits above nfds do not request further fds. */
    rd[33] = 0x12345678;
    assert(select_std(1025, rd, NULL, NULL, &now) == -1 && guest_errno == EINVAL);
    assert(write(p[1], "x", 1) == 1);
    assert(select_ext(1025, rd, NULL, NULL, &deadline) == 1);
    assert(rd[32] == 1 && rd[33] == 0x12345678);
    close(fd);
    assert(select_ext(1025, rd, NULL, NULL, &now) == -1 && guest_errno == EBADF && rd[32] == 1);
    const struct guest_timeval invalid = {0, 1000000, 0};
    assert(select_ext(0, NULL, NULL, NULL, &invalid) == -1 && guest_errno == EINVAL);
    assert(select_ext(-1, NULL, NULL, NULL, &now) == -1 && guest_errno == EINVAL);
    assert(select_ext(0, NULL, NULL, NULL, &now) == 0);
    close(p[0]);
    close(p[1]);
}

int main(void) {
    alarm(5);
    check_fd_mask_limits();
    unsigned lo = if_nametoindex("lo");
    assert(lo);
    loopback(AF_INET, 0, 0);
    loopback(AF_INET, lo, 0);
    loopback(AF_INET, lo, 1);
    loopback(AF_INET6, 0, 0);
    loopback(AF_INET6, lo, 0);
    loopback(AF_INET6, lo, 1);
    refused_connect();
    sock_filter_refused();
    sock_filter_blackhole();
    sock_filter_slow_connect();
    pipe_hangup();
    extended_set();
    puts("PASS: IPv4/IPv6 unscoped/scoped Darwin connectx, invalid scope, socket ioctl, select, socket knotes and loopback HTTP");
    return 0;
}
