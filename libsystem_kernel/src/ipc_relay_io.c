/* The target uses the LP64 Linux socket ABI directly. Host tests use the
 * same layout and kernel protocol, with native syscall numbers and pthreads. */
#include "ipc_relay_io.h"
#ifdef __linux__
#include <errno.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <unistd.h>
static long raw(long nr, long a, long b, long c, long d, long e, long f) {
    long rc = syscall(nr, a, b, c, d, e, f);
    return rc < 0 ? -errno : rc;
}
#else
#include "linux.h"
#define raw sys6
#define SYS_epoll_create1 20
#define SYS_epoll_ctl 21
#define SYS_epoll_pwait 22
#define SYS_sigaltstack 132
#endif
#define R(n,a,b,c,d,e,f) raw(SYS_##n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))

enum { LOCAL = 1, SEQPACKET = 5, CLOEXEC = 02000000, SOL = 1, RIGHTS = 1, CREDS = 2,
       PASSCRED = 16, TYPE = 3, DOMAIN = 39, COOKIE = 57, DONTWAIT = 0x40, NOSIGNAL = 0x4000 };
struct relay_iov { const void *base; size_t len; };
struct relay_msghdr {
    void *addr; unsigned addrlen; struct relay_iov *iov; size_t iovlen;
    void *control; size_t controllen; unsigned flags;
};
struct relay_cmsg { size_t len; int level, type; };
struct relay_cred { int pid; unsigned uid, gid; };
#define ALIGN8(x) (((x) + 7u) & ~(size_t)7u)
union relay_control { uint64_t align; unsigned char bytes[2*sizeof(struct relay_cmsg) +
    ALIGN8(sizeof(struct relay_cred)) + RELAY_MAX_FDS*sizeof(int)]; };

static int want_pid(int fd) {
    int on = 1;
    return R(setsockopt,fd,SOL,PASSCRED,&on,sizeof(on),0) == 0;
}
int relay_pair(int fds[2]) {
    if (R(socketpair,LOCAL,SEQPACKET | CLOEXEC,0,fds,0,0) < 0) return 0;
    if (want_pid(fds[0]) && want_pid(fds[1])) return 1;
    R(close,fds[0],0,0,0,0,0);
    R(close,fds[1],0,0,0,0,0);
    return 0;
}
int relay_identity(void) { return (int)R(socket,LOCAL,2 /* DGRAM */ | CLOEXEC,0,0,0,0); }
int relay_backing_info(int fd, uint64_t *dev, uint64_t *ino, uint64_t *size) {
    long seals = R(fcntl,fd,1034 /* F_GET_SEALS */,0,0,0,0);
    if (seals < 0 || !(seals & 2 /* F_SEAL_SHRINK */)) return 0;
#ifdef __linux__
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 0) return 0;
    *dev = st.st_dev; *ino = st.st_ino; *size = st.st_size;
#else
    struct { uint64_t dev, ino; uint32_t mode, links, uid, gid; uint64_t rdev, pad; int64_t size; uint64_t rest[9]; } st;
    if (R(fstat,fd,&st,0,0,0,0) || st.size < 0) return 0;
    *dev = st.dev; *ino = st.ino; *size = st.size;
#endif
    return 1;
}
uint64_t relay_cookie(int fd) {
    uint64_t cookie = 0;
    unsigned size = sizeof(cookie);
    return R(getsockopt,fd,SOL,COOKIE,&cookie,&size,0) ? 0 : cookie;
}
int relay_is_endpoint(int fd) {
    int type = 0, domain = 0;
    unsigned size = sizeof(int);
    return !R(getsockopt,fd,SOL,TYPE,&type,&size,0) && type == SEQPACKET &&
           !R(getsockopt,fd,SOL,DOMAIN,&domain,&size,0) && domain == LOCAL;
}

long relay_send(int fd, const void *header, size_t hsize, const void *body, size_t size,
                const void *extra, size_t esize, const struct relay_fds *fds) {
    struct relay_iov iov[] = {{header,hsize}, {body,size}, {extra,esize}};
    struct relay_msghdr msg = { .iov = iov, .iovlen = esize ? 3 : 2 };
    union relay_control control = {0};
    if (fds->count) {
        struct relay_cmsg *c = (void *)control.bytes;
        c->len = sizeof(*c) + fds->count * sizeof(int);
        c->level = SOL;
        c->type = RIGHTS;
        __builtin_memcpy(c + 1, fds->fd, fds->count * sizeof(int));
        msg.control = c;
        msg.controllen = ALIGN8(c->len);
    }
    long n;
    do { n = R(sendmsg,fd,&msg,DONTWAIT | NOSIGNAL,0,0,0); } while (n == -4);
    return n;
}

long relay_recv(int fd, void *data, size_t size, struct relay_fds *fds, uint32_t *pid) {
    union relay_control control;
    struct relay_iov iov = {data, size};
    struct relay_msghdr msg = { .iov = &iov, .iovlen = 1, .control = &control, .controllen = sizeof(control) };
    long n;
    do { n = R(recvmsg,fd,&msg,DONTWAIT | 0x40000000 /* MSG_CMSG_CLOEXEC */,0,0,0); } while (n == -4);
    if (n < 0) return n;
    *pid = 0;
    for (size_t off = 0; off + sizeof(struct relay_cmsg) <= msg.controllen;) {
        struct relay_cmsg *c = (void *)(control.bytes + off);
        if (c->len < sizeof(*c) || c->len > msg.controllen - off) break;
        if (c->level == SOL && c->type == RIGHTS) {
            unsigned count = (c->len - sizeof(*c)) / sizeof(int);
            int *got = (void *)(c + 1);
            for (unsigned i = 0; i < count; ++i) {
                if (fds->count < RELAY_MAX_FDS) fds->fd[fds->count++] = got[i];
                else { R(close,got[i],0,0,0,0,0); msg.flags |= 8; }
            }
        } else if (c->level == SOL && c->type == CREDS && c->len == sizeof(*c) + sizeof(struct relay_cred)) {
            struct relay_cred cred;
            __builtin_memcpy(&cred, c + 1, sizeof(cred));
            if (cred.pid > 0) *pid = (uint32_t)cred.pid;
        }
        off += ALIGN8(c->len);
    }
    /* Return the fds even on malformed/truncated frames; caller closes all. */
    return msg.flags & (8 | 32) ? -90 /* EMSGSIZE */ : n;
}

/* Seed both bootstrap endpoints with the same unforgeable port identity.
 * Neither attach waits for the other process to start or sends to its guest
 * queue. Later re-exporting the bootstrap right coalesces in either space. */
static const uint64_t bootstrap_marker = UINT64_C(0x314449524d5749);
int relay_bootstrap_pair(int fds[2]) {
    if (!relay_pair(fds)) return 0;
    struct relay_fds identity = { .count = 1, .fd = {relay_identity()} };
    int ok = identity.fd[0] >= 0;
    for (unsigned i = 0; i < 2 && ok; ++i)
        ok = relay_send(fds[i], &bootstrap_marker, sizeof(bootstrap_marker), NULL, 0, NULL, 0, &identity) == sizeof(bootstrap_marker);
    if (identity.fd[0] >= 0) R(close,identity.fd[0],0,0,0,0,0);
    if (!ok) { R(close,fds[0],0,0,0,0,0); R(close,fds[1],0,0,0,0,0); }
    return ok;
}
int relay_bootstrap_identity(int fd) {
    uint64_t marker;
    struct relay_fds fds = {0};
    uint32_t pid;
    long n = relay_recv(fd, &marker, sizeof(marker), &fds, &pid);
    if (n == sizeof(marker) && marker == bootstrap_marker && fds.count == 1) return fds.fd[0];
    for (unsigned i = 0; i < fds.count; ++i) R(close,fds.fd[i],0,0,0,0,0);
    return -1;
}

struct relay_timespec { long sec, nsec; };
int64_t relay_now_ns(void) {
    struct relay_timespec now;
    if (R(clock_gettime,1,&now,0,0,0,0)) return 0;
    return now.sec * INT64_C(1000000000) + now.nsec;
}
int relay_wait_send(int fd, int64_t deadline_ns) {
    struct { int fd; short events, revents; } pollfd = { fd, 4 /* POLLOUT */, 0 };
    for (;;) {
        struct relay_timespec ts, *timeout = NULL;
        if (deadline_ns >= 0) {
            int64_t left = deadline_ns - relay_now_ns();
            if (left <= 0) return 0;
            ts.sec = left / 1000000000;
            ts.nsec = left % 1000000000;
            timeout = &ts;
        }
        long n = R(ppoll,&pollfd,1,timeout,0,8,0);
        if (n != -4) return n > 0;
    }
}

struct relay_event { uint32_t events; uint64_t tag; }
#ifdef __x86_64__
__attribute__((packed))
#endif
;
static int epfd = -1;
__attribute__((used,visibility("hidden"))) void ipc_relay_worker(void) {
    for (;;) {
        struct relay_event events[16];
        long n = R(epoll_pwait,epfd,events,16,-1,0,8);
        if (n == -4) continue;
        if (n < 0) return;
        for (long i = 0; i < n; ++i) ipc_relay_ready(events[i].tag);
    }
}
#ifdef __linux__
static void *worker(void *unused) { (void)unused; ipc_relay_worker(); return NULL; }
static int start_worker(void) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, worker, NULL)) return 0;
    pthread_detach(tid);
    return 1;
}
#else
/* One loader-internal thread; no bionic, guest pthread or guest TLS calls. */
__asm__(".text\n.p2align 2\n_relay_clone:\n"
        "mov x2,#0\nmov x3,#0\nmov x4,#0\nmov x8,#220\nsvc #0\ncbz x0,1f\nret\n"
        "1: mov x29,#0\nbl _lsk_thread_private_tsd\nbl _ipc_relay_worker_entry\nmov x0,#0\nmov x8,#93\nsvc #0\n");
extern long relay_clone(unsigned long, void *);
/* Layout: [guard 16K][alt stack 64K][guard 16K][stack 512K]. Without the
 * guards an overflow silently corrupts a neighbouring mapping; without the
 * alternate stack the LSK crash handler cannot report it. */
enum { relay_guard = 16 * 1024, relay_alt = 64 * 1024, relay_stack = 512 * 1024,
       relay_map = 2 * relay_guard + relay_alt + relay_stack };
static char *relay_alt_base;
__attribute__((used,visibility("hidden"))) void ipc_relay_worker_entry(void) {
    struct { void *sp; int flags; size_t size; } ss = { relay_alt_base, 0, relay_alt };
    R(sigaltstack,&ss,0,0,0,0,0);
    ipc_relay_worker();
}
static int start_worker(void) {
    char *map = sys_mmap(NULL, relay_map, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)map >= (uintptr_t)-4095) return 0;
    sys_mprotect(map, relay_guard, 0);
    sys_mprotect(map + relay_guard + relay_alt, relay_guard, 0);
    relay_alt_base = map + relay_guard;
    if (relay_clone(0x50f00, map + relay_map) > 0) return 1;
    sys_munmap(map, relay_map);
    return 0;
}
#endif
/* Called under ipc_lock. Level-triggered, carrying a generation not an fd. */
int relay_watch(int fd, uint64_t tag, int input) {
    if (epfd < 0) {
        epfd = (int)R(epoll_create1,CLOEXEC,0,0,0,0,0);
        if (epfd < 0) return 0;
        if (!start_worker()) { R(close,epfd,0,0,0,0,0); epfd = -1; return 0; }
    }
    struct relay_event ev = { .events = input ? 1u : 0u, .tag = tag };
    return R(epoll_ctl,epfd,1,fd,&ev,0,0) == 0;
}
void relay_unwatch(int fd) { (void)R(epoll_ctl,epfd,2,fd,0,0,0); }
