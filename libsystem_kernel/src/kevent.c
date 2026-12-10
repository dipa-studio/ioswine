#include "workq.h"
#include "lsk_klock.h"
#include "net_trace.h"
#include "linux.h"
#include "errno.h"
#include "webkit_relay_api.h"

#define MAX_KNOTES 512

#define SYS_eventfd2          19
#define SYS_epoll_create1     20
#define SYS_epoll_ctl         21
#define SYS_epoll_pwait       22
#ifndef SYS_inotify_init1
#define SYS_inotify_init1     26
#endif
#ifndef SYS_inotify_add_watch
#define SYS_inotify_add_watch 27
#endif
#ifndef SYS_inotify_rm_watch
#define SYS_inotify_rm_watch  28
#endif
#ifndef SYS_fstat
#define SYS_fstat             80
#endif
#ifndef SYS_timerfd_create
#define SYS_timerfd_create    85
#endif
#ifndef SYS_timerfd_settime
#define SYS_timerfd_settime   86
#endif
#ifndef SYS_waitid
#define SYS_waitid            95
#endif
#ifndef SYS_kill
#define SYS_kill             129
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open       434
#endif

#define EPOLL_CTL_ADD       1
#define EPOLL_CTL_DEL       2
#define EPOLL_CTL_MOD       3

#define EPOLLIN             0x00000001
#define EPOLLOUT            0x00000004
#define EPOLLERR            0x00000008
#define EPOLLHUP            0x00000010
#define EPOLLRDHUP          0x00002000
#define EPOLLET             0x80000000

#define LINUX_FIONREAD      0x541b
#define LINUX_TIOCOUTQ      0x5411
#define LINUX_F_GETPIPE_SZ  1032

/* Darwin EVFILT_TIMER fflags. The ident is chosen by the caller. */
#define NOTE_SECONDS               0x001
#define NOTE_USECONDS              0x002
#define NOTE_NSECONDS              0x004
#define NOTE_ABSOLUTE              0x008
#define NOTE_MACHTIME              0x100
#define NOTE_MACH_CONTINUOUS_TIME  0x080

/* Darwin EVFILT_VNODE fflags */
#define NOTE_DELETE                0x00000001u
#define NOTE_WRITE                 0x00000002u
#define NOTE_EXTEND                0x00000004u
#define NOTE_ATTRIB                0x00000008u
#define NOTE_LINK                  0x00000010u
#define NOTE_RENAME                0x00000020u
#define NOTE_REVOKE                0x00000040u
#define NOTE_FUNLOCK               0x00000100u

/* Darwin EVFILT_PROC fflags */
#define NOTE_EXIT                  0x80000000u
#define NOTE_FORK                  0x40000000u
#define NOTE_EXEC                  0x20000000u
#define NOTE_EXITSTATUS            0x04000000u

/* Linux inotify masks & timerfd/pidfd/waitid constants */
#define LINUX_IN_MODIFY            0x00000002u
#define LINUX_IN_ATTRIB            0x00000004u
#define LINUX_IN_MOVED_FROM        0x00000040u
#define LINUX_IN_MOVED_TO          0x00000080u
#define LINUX_IN_CREATE            0x00000100u
#define LINUX_IN_DELETE            0x00000200u
#define LINUX_IN_DELETE_SELF       0x00000400u
#define LINUX_IN_MOVE_SELF         0x00000800u
#define LINUX_IN_UNMOUNT           0x00002000u

#define LINUX_TFD_NONBLOCK_CLOEXEC 0x80800
#define LINUX_TFD_TIMER_ABSTIME    1
#define LINUX_IN_NONBLOCK_CLOEXEC  0x80800
#define LINUX_PIDFD_NONBLOCK       0x800
#define LINUX_P_PIDFD              3
#define LINUX_WNOHANG              0x00000001
#define LINUX_WEXITED              0x00000004
#define LINUX_WNOWAIT              0x01000000

struct epoll_event {
    uint32_t events;
    uint64_t data;
}
#ifdef __x86_64__ /* Linux x86_64 packs this UAPI struct; arm64 aligns it. */
__attribute__((packed))
#endif
;

struct mach_timebase_info {
    uint32_t numer;
    uint32_t denom;
};
typedef struct mach_timebase_info *mach_timebase_info_t;

struct timespec {
    long tv_sec;
    long tv_nsec;
};

extern int lsk_mach_timebase_info(mach_timebase_info_t info) __asm__("_mach_timebase_info");
extern uint64_t lsk_mach_absolute_time(void) __asm__("_mach_absolute_time");
/* Defined in mach.c (read-only here): current thread's Mach port name, TSD[3], or 0x303 for the main thread when no TSD is set. */
extern uint32_t lsk_mach_thread_self(void) __asm__("_mach_thread_self");

struct knote {
    int in_use;
    uint64_t wlh;
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags;
    int64_t data;
    uint64_t ext[4];

    int enabled;
    int active;
    int watch_fd;          /* Per-knote duplicate, for independent epoll interests. */
    uint64_t watch_token;  /* Reject events returned before deletion / slot reuse. */
    int watch_eof;         /* Shutdown in the direction observed by this filter. */
    int reported_connected;
    uint32_t sock_fflags;    /* EVFILT_SOCK: NOTE_* being delivered */
    int64_t sock_data;       /* EVFILT_SOCK: Darwin so_error, or SOCKEV_* state */
    int sock_error;          /* EVFILT_SOCK: sock_data is so_error (EV_EOF) */
    /* EVFILT_MACHPORT only: size of the first queued message, remembered at notify time. XNU filt_machportprocess reports the first message size; the armed ext[0]/ext[1] are never overwritten with it. */
    uint32_t pending_msg_size;
    int machport_defer_delete; /* DISPATCH2: re-enable delivers the terminal acknowledgement. */

    uint64_t deadline_ticks; /* EVFILT_TIMER, Mach ticks in the domain below */
    uint64_t period_ticks;
    int timer_continuous;    /* NOTE_MACH_CONTINUOUS_TIME: deadline is mach_continuous_time */
};

static struct knote g_knotes[MAX_KNOTES];
/* Optional WebKit return receipt. Low bits are the remaining diagnostic
 * lines; the relay arms this without taking kq_lock under ipc_lock. */
static uint64_t g_reply_trace;
void kevent_trace_mach_reply(uint32_t port) {
    __atomic_store_n(&g_reply_trace, ((uint64_t)port << 32) | 4u, __ATOMIC_RELAXED);
    kq_print_str("[webkit-return] received on port=0x"); kq_print_hex(port); kq_print_str("\n");
}

static void machport_trace(const struct knote *kn, const char *action, uint16_t flags, uint32_t value) {
    uint64_t ticket = __atomic_load_n(&g_reply_trace, __ATOMIC_RELAXED);
    if (!(uint32_t)ticket || (ticket >> 32) != kn->ident) return;
    uint64_t next = (flags & EV_DELETE) && !value ? 0 : ticket - 1;
    if (!__atomic_compare_exchange_n(&g_reply_trace, &ticket, next, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    kq_print_str("[webkit-return] "); kq_print_str(action);
    kq_print_str(" port=0x"); kq_print_hex(kn->ident);
    kq_print_str(" wlh=0x"); kq_print_hex(kn->wlh);
    kq_print_str(" udata=0x"); kq_print_hex(kn->udata);
    kq_print_str(" registered=0x"); kq_print_hex(kn->flags);
    kq_print_str(" flags=0x"); kq_print_hex(flags);
    kq_print_str(" value="); kq_print_uint(value); kq_print_str("\n");
}
struct linux_itimerspec {
    struct timespec it_interval;
    struct timespec it_value;
};

static int g_epoll_fd = -1;
static int g_event_fd = -1;
/* CLOCK_BOOTTIME timerfd for the earliest continuous timer: epoll timeouts
 * stop during suspend, mach_continuous_time does not. */
static int g_boot_tfd = -1;
static int g_boot_tfd_armed;
#define KQ_BOOT_TFD_KEY (UINT64_MAX - 1)
static uint64_t g_watch_generation;
static struct mach_timebase_info g_tb = {0, 0};

struct kevent_lock {
    int val;
};
static struct kevent_lock g_kq_lock = {0};

/* 0 = unlocked, 1 = locked, 2 = locked with possible sleepers; same
 * algorithm as ipc_lock, so an uncontended release makes no syscall. */
static inline void kq_lock_acquire(void) {
    int expected = 0;
    lsk_kenter();
    if (__atomic_compare_exchange_n(&g_kq_lock.val, &expected, 1, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    while (__atomic_exchange_n(&g_kq_lock.val, 2, __ATOMIC_ACQUIRE) != 0) {
        sys4(SYS_futex, (long)&g_kq_lock.val, FUTEX_WAIT_PRIVATE, 2, 0);
    }
}

static inline void kq_lock_release(void) {
    if (__atomic_exchange_n(&g_kq_lock.val, 0, __ATOMIC_RELEASE) == 2) {
        sys3(SYS_futex, (long)&g_kq_lock.val, FUTEX_WAKE_PRIVATE, 1);
    }
    lsk_kexit();
}

static void kevent_wake_poller(void) {
    if (g_event_fd >= 0) {
        uint64_t val = 1;
        sys3(SYS_write, g_event_fd, (long)&val, 8);
    }
}

static struct knote *knote_find(uint64_t wlh, uint64_t ident, int16_t filter) {
    for (int i = 0; i < MAX_KNOTES; i++) {
        if (g_knotes[i].in_use && g_knotes[i].wlh == wlh &&
            g_knotes[i].ident == ident && g_knotes[i].filter == filter) {
            return &g_knotes[i];
        }
    }
    return NULL;
}

static struct knote *knote_alloc(void) {
    for (int i = 0; i < MAX_KNOTES; i++) {
        if (!g_knotes[i].in_use) {
            uint8_t *p = (uint8_t *)&g_knotes[i];
            for (size_t b = 0; b < sizeof(struct knote); b++) p[b] = 0;
            g_knotes[i].in_use = 1;
            g_knotes[i].enabled = 1;
            g_knotes[i].watch_fd = -1;
            return &g_knotes[i];
        }
    }
    return NULL;
}

static int fd_filter(int16_t filter) {
    return filter == EVFILT_READ || filter == EVFILT_WRITE || filter == EVFILT_SOCK;
}

static void fd_unwatch(struct knote *kn) {
    if (kn->watch_fd >= 0) {
        sys4(SYS_epoll_ctl, g_epoll_fd, EPOLL_CTL_DEL, kn->watch_fd, 0);
        sys1(SYS_close, kn->watch_fd);
        kn->watch_fd = -1;
    }
}

/* Called with kq_lock held. Registering READ, WRITE and SOCK on the same fd
 * must not replace one another. Linux keys epoll entries by (fd, file), so
 * a distinct duplicate per knote gives each its own mask and rearm. */
/* EVFILT_SOCK notes this shim can observe on a Linux socket. */
#define SOCK_NOTE_CONNRESET 0x1u
#define SOCK_NOTE_READCLOSED 0x2u
#define SOCK_NOTE_WRITECLOSED 0x4u
#define SOCK_NOTE_TIMEOUT 0x8u
#define SOCK_NOTE_DISCONNECTED 0x1000u
#define SOCK_NOTES (SOCK_NOTE_CONNRESET | SOCK_NOTE_READCLOSED | SOCK_NOTE_WRITECLOSED | SOCK_NOTE_TIMEOUT | \
                    NOTE_CONNECTED | SOCK_NOTE_DISCONNECTED)
static uint32_t kq_sock_error_fflags(int ident, int query_fd, int linux_err);

static int fd_arm(struct knote *kn) {
    if (kn->filter == EVFILT_SOCK && !(kn->fflags & SOCK_NOTES)) {
        fd_unwatch(kn);
        return 0;
    }
    int op = EPOLL_CTL_MOD;
    if (kn->watch_fd < 0) {
        if (kn->ident > 0x7fffffffU) return 9; /* EBADF */
        long fd = sys3(SYS_fcntl, kn->ident, 1030 /* F_DUPFD_CLOEXEC */, 0);
        /* F_DUPFD_CLOEXEC's EBADF/EINVAL/EMFILE/ENOMEM match Darwin. */
        if (fd < 0) return (int)-fd;
        kn->watch_fd = (int)fd;
        op = EPOLL_CTL_ADD;
    }
    kn->active = 0;
    kn->watch_eof = 0;
    kn->watch_token = ++g_watch_generation * MAX_KNOTES + (kn - g_knotes);
    uint32_t mask = kn->filter == EVFILT_READ ? (EPOLLIN | EPOLLRDHUP)
                  : kn->filter == EVFILT_SOCK ? (EPOLLOUT | EPOLLRDHUP) : EPOLLOUT;
    struct epoll_event ev = {
        .events = mask | EPOLLET,
        .data = kn->watch_token,
    };
    long r = sys4(SYS_epoll_ctl, g_epoll_fd, op, kn->watch_fd, &ev);
    if (r >= 0) return 0;
    fd_unwatch(kn);
    /* Linux rejects ordinary files with EPERM. Preserve the previous
     * inactive read/write registration for fds epoll cannot monitor. */
    if (r == -1 && kn->filter != EVFILT_SOCK) return 0;
    /* epoll_ctl's descriptor/argument/resource errors also match, except ELOOP. */
    return r == -40 ? 62 : (int)-r;
}

/* A duplicated watch must not keep the old description alive after close
 * or dup2. Serialize its retirement with registration on the reused fd. */
static void retire_kq_fd_watches(int fd);

static void retire_fd_watches(int fd) {
    for (int i = 0; i < MAX_KNOTES; i++) {
        struct knote *kn = &g_knotes[i];
        if (kn->in_use && fd_filter(kn->filter) && kn->ident == (uint64_t)fd) {
            fd_unwatch(kn);
            kn->in_use = 0;
        }
    }
    retire_kq_fd_watches(fd);
}

#ifdef __APPLE__
extern void lsk_sock_fd_invalidate(int fd);
#else
__attribute__((weak)) void lsk_sock_fd_invalidate(int fd) { (void)fd; }
#endif

long kevent_close_fd(int fd) {
    kq_lock_acquire();
    retire_fd_watches(fd);
    lsk_sock_fd_invalidate(fd);
    long ret = sys1(SYS_close, fd);
    kq_lock_release();
    return ret;
}

long kevent_dup2_fd(int oldfd, int newfd) {
    if (oldfd == newfd) {
        long r = sys3(SYS_fcntl, oldfd, 1 /* F_GETFD */, 0);
        return r < 0 ? r : newfd;
    }
    kq_lock_acquire();
    lsk_sock_fd_invalidate(newfd);
#ifdef KEVENT_HOST_TEST
    long r = dup2(oldfd, newfd);
    if (r < 0) r = -errno;
#else
    long r = sys3(24 /* Linux arm64 dup3 */, oldfd, newfd, 0);
#endif
    if (r >= 0) {
        retire_fd_watches(newfd);
        lsk_sock_fd_invalidate(newfd);
    }
    kq_lock_release();
    return r;
}

/* Report XNU-compatible byte counts in kevent.data so Network.framework and
 * dispatch read/write sources size their buffers to the full queued payload
 * (or available send window) instead of crawling 1 byte per wakeup. */
static int64_t fd_available_bytes(const struct knote *kn) {
    if (kn->filter == EVFILT_SOCK) return 0;
    int fd = kn->watch_fd >= 0 ? kn->watch_fd : (int)kn->ident;
    if (kn->filter == EVFILT_READ) {
        int avail = 0;
        if (sys3(SYS_ioctl, fd, LINUX_FIONREAD, &avail) == 0) {
            if (avail > 0) return (int64_t)avail;
            return kn->watch_eof ? 0 : 1;
        }
        return kn->watch_eof ? 0 : 1;
    }
    /* EVFILT_WRITE: socket usable send-buffer space, or pipe free capacity. */
    if (kn->watch_eof) return 0;
    int sndbuf = 0;
    unsigned int optlen = sizeof(sndbuf);
    if (sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 7 /* SO_SNDBUF */, &sndbuf, &optlen) == 0 &&
        optlen == sizeof(sndbuf) && sndbuf > 0) {
        /* Linux doubles SO_SNDBUF internally for sk_buff overhead. */
        int64_t cap = (int64_t)(sndbuf / 2);
        if (cap < 4096) cap = sndbuf;
        int outq = 0;
        if (sys3(SYS_ioctl, fd, LINUX_TIOCOUTQ, &outq) == 0 && outq >= 0) {
            int64_t avail = cap - (int64_t)outq;
            if (avail <= 0 && (int64_t)sndbuf > (int64_t)outq)
                avail = (int64_t)sndbuf - (int64_t)outq;
            if (avail > 0) return avail;
            return kn->watch_eof ? 0 : 1;
        }
        return cap;
    }
    long pipe_sz = sys3(SYS_fcntl, fd, LINUX_F_GETPIPE_SZ, 0);
    if (pipe_sz > 0) {
        int used = 0;
        if (sys3(SYS_ioctl, fd, LINUX_FIONREAD, &used) == 0 && used >= 0 && pipe_sz > used)
            return (int64_t)(pipe_sz - used);
        return kn->watch_eof ? 0 : 1;
    }
    return kn->watch_eof ? 0 : 1;
}

static void fd_event(const struct knote *kn, struct kevent_qos_s *ev) {
    uint16_t flags = kn->flags & (EV_DISPATCH | EV_ONESHOT | EV_CLEAR);
    if (kn->filter != EVFILT_SOCK && kn->watch_eof) flags |= EV_EOF;
    *ev = (struct kevent_qos_s){
        .ident = kn->ident, .filter = kn->filter, .udata = kn->udata, .qos = kn->qos,
        .flags = flags,
        .fflags = kn->filter == EVFILT_SOCK ? kn->sock_fflags : 0,
        .data = kn->filter == EVFILT_SOCK ? kn->sock_data : fd_available_bytes(kn),
    };
    if (kn->filter == EVFILT_SOCK && kn->sock_error) ev->flags |= EV_EOF; /* so_error */
}

static void fd_consume(struct knote *kn) {
    kn->active = 0;
    kn->watch_eof = 0;
    if (kn->flags & EV_DISPATCH) kn->enabled = 0;
    if (kn->flags & EV_ONESHOT) {
        fd_unwatch(kn);
        kn->in_use = 0;
    } else if (kn->enabled && !(kn->flags & EV_CLEAR) && kn->filter != EVFILT_SOCK) {
        /* Our edge-triggered watch does not spin the poller while a workloop
         * is busy. After a level event is consumed, ask epoll to re-evaluate
         * the current level: a partial read must not wait for a new packet. */
        fd_arm(kn);
    }
}

static int is_tcp_stream(int fd) {
    int value;
    unsigned int size = sizeof(value);
    if (sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 38 /* SO_PROTOCOL */, &value, &size) ||
        value != 6 /* IPPROTO_TCP */) return 0;
    return !sys5(SYS_getsockopt, fd, 1, 3 /* SO_TYPE */, &value, &size) && value == 1 /* SOCK_STREAM */;
}

static void fd_ready(uint64_t token, uint32_t events) {
    kq_lock_acquire();
    struct knote *kn = &g_knotes[token % MAX_KNOTES];
    /* Opt-in net trace: an edge consumed while the knote is disabled is not
     * reported again by edge-triggered epoll until the knote is re-armed. */
    if (nt_on() && kn->in_use && !kn->enabled && kn->watch_fd >= 0 && kn->watch_token == token)
        nt_note((int)kn->ident, "kq-edge-while-disabled", kn->filter, (long)events);
    if (kn->in_use && kn->enabled && kn->watch_fd >= 0 && kn->watch_token == token) {
        /* tcp_poll advertises HUP (and OUT if requested) before connect.
         * Real TCP shutdown also has RDHUP; connection errors include ERR.
         * Preserve bare HUP on pipes, where it actually denotes EOF. */
        if ((events & ~EPOLLOUT) == EPOLLHUP && is_tcp_stream(kn->watch_fd)) goto out;
        if (kn->filter == EVFILT_WRITE && !(events & (EPOLLOUT | EPOLLHUP | EPOLLERR))) goto out;
        if (kn->filter == EVFILT_SOCK) {
            /* XNU filt_sockev_common. Writability alone doesn't establish a
             * peer. A failed or timed-out connect (ERR, or HUP while not
             * connected) is NOTE_CONNRESET / NOTE_TIMEOUT plus DISCONNECTED
             * and both CLOSED notes, data = so_error with EV_EOF; the error
             * stays owed to the application's SO_ERROR/read. Level notes
             * (CONNECTED, DISCONNECTED, *CLOSED) are delivered once. */
            uint8_t peer[128];
            unsigned int size = sizeof(peer);
            int connected = sys3(SYS_getpeername, kn->watch_fd, peer, &size) >= 0;
            uint32_t ff = 0, level = 0;
            int64_t data = connected ? 1 /* SOCKEV_CONNECTED */ : 0;
            int sock_error = 0;
            if (connected) level |= NOTE_CONNECTED;
            /* Linux SO_ERROR reads are destructive: only consume it (into the
             * owed-error stash) when a failure note was actually requested. */
            if (((events & EPOLLERR) || ((events & EPOLLHUP) && !connected)) &&
                (kn->fflags & (SOCK_NOTES & ~NOTE_CONNECTED))) {
                uint32_t err = kq_sock_error_fflags((int)kn->ident, kn->watch_fd, !!(events & EPOLLERR));
                if (err == 61 /* ECONNREFUSED */ || err == 54 /* ECONNRESET */) ff |= SOCK_NOTE_CONNRESET;
                if (err == 60 /* ETIMEDOUT */) ff |= SOCK_NOTE_TIMEOUT;
                level |= SOCK_NOTE_DISCONNECTED | SOCK_NOTE_READCLOSED | SOCK_NOTE_WRITECLOSED;
                data = err ? (int64_t)err : 2 /* SOCKEV_DISCONNECTED */;
                sock_error = err != 0;
            }
            if (events & EPOLLRDHUP) level |= SOCK_NOTE_READCLOSED;
            level &= kn->fflags & SOCK_NOTES;
            ff &= kn->fflags & SOCK_NOTES;
            uint32_t fresh = level & ~(uint32_t)kn->reported_connected;
            if (!ff && !fresh) goto out;
            kn->reported_connected |= (int)level;
            kn->sock_fflags = ff | level;
            kn->sock_data = data;
            kn->sock_error = sock_error;
        }
        kn->watch_eof = (events & EPOLLHUP) || (kn->filter == EVFILT_READ && (events & EPOLLRDHUP));
        /* A readerless pipe reports ERR to its writer. An asynchronous UDP
         * error also reports ERR, but does not close either socket direction. */
        if (!kn->watch_eof && (events & EPOLLERR) && kn->filter == EVFILT_WRITE)
            kn->watch_eof = sys3(SYS_fcntl, kn->watch_fd, LINUX_F_GETPIPE_SZ, 0) >= 0;
        kn->active = 1;
        struct kevent_qos_s ev;
        fd_event(kn, &ev);
        if (nt_on()) nt_wake((int)kn->ident, kn->filter, kn->watch_eof, 0);
        if (g_ipc_trace) {
            kq_print_str("[kq] epoll ready idx=");
            kq_print_uint(token % MAX_KNOTES);
            kq_print_str(" fd=");
            kq_print_uint(kn->ident);
            kq_print_str(" wlh=0x");
            kq_print_hex(kn->wlh);
            kq_print_str("\n");
        }
        int delivered = workq_dispatch_kevent(kn->wlh, &ev, 1, kn->qos);
        if (nt_on() && (kn->filter == EVFILT_SOCK || delivered <= 0))
            nt_note((int)kn->ident, delivered > 0 ? "kq-sock-delivered" : "kq-undelivered", kn->filter,
                    (long)ev.fflags | (long)delivered << 32);
        if (delivered > 0) fd_consume(kn);
    }
out:
    kq_lock_release();
}

/* ---- Workloop owner state (XNU kqwl_owner, bsd/kern/kern_event.c) ----
 * The owner is the sync waiter that currently owns the workloop (a Mach port
 * name). Servicers are never owners. The owner field is the single record
 * that stops a thread request from being delivered while the workloop is
 * owned, and stops a workloop's events from being handed to a second thread.
 * All accesses happen with kq_lock held. */
#define MAX_WL_OWNERS 128
struct wl_owner_entry {
    uint64_t wlh;
    uint32_t owner;
};
static struct wl_owner_entry g_wl_owner[MAX_WL_OWNERS];

uint32_t kevent_wl_owner_locked(uint64_t wlh) {
    for (int i = 0; i < MAX_WL_OWNERS; i++) {
        if (g_wl_owner[i].wlh == wlh) return g_wl_owner[i].owner;
    }
    return 0;
}

static int wl_set_owner_locked(uint64_t wlh, uint32_t owner) {
    for (int i = 0; i < MAX_WL_OWNERS; i++) {
        if (g_wl_owner[i].wlh == wlh) {
            if (owner == 0) {
                g_wl_owner[i].wlh = 0;
                g_wl_owner[i].owner = 0;
            } else {
                g_wl_owner[i].owner = owner;
            }
            return 1;
        }
    }
    if (owner == 0) return 1;
    for (int i = 0; i < MAX_WL_OWNERS; i++) {
        if (g_wl_owner[i].wlh == 0) {
            g_wl_owner[i].wlh = wlh;
            g_wl_owner[i].owner = owner;
            return 1;
        }
    }
    if (g_ipc_trace) {
        kq_print_str("[kq] wl owner table full wlh=0x");
        kq_print_hex(wlh);
        kq_print_str("\n");
    }
    return 0;
}

/* Owner ports are (tid & ~3): dq_state stores the masked tid (the drain-lock
 * holder, per _dispatch_tid_self), while a sync change carries the raw
 * TSD[3]. Compare with the low 2 bits clear so a DISCOVER-learned owner and
 * a sync waiter's raw ident match for the same thread. */
static int wl_owner_is(uint64_t wlh, uint32_t tid) {
    uint32_t owner = kevent_wl_owner_locked(wlh);
    return owner != 0 && (owner & ~3U) == (tid & ~3U);
}

/* ---- Sync-waiter records (XNU workloop turnstile, filt_wlpost_register_wait) ----
 * A waiter that blocks in wl_apply_change waits on its record's futex. Records
 * are static and never freed, so a waker can never touch a dead record; only
 * the waiter itself clears its own record after waking. */
#define MAX_WL_WAITERS 128
struct wl_waiter {
    int in_use;
    uint64_t wlh;
    uint32_t tid;
    int futex;
    int woken;
    int error;
};
static struct wl_waiter g_wl_waiters[MAX_WL_WAITERS];

static struct wl_waiter *wl_waiter_find_locked(uint64_t wlh, uint32_t tid) {
    for (int i = 0; i < MAX_WL_WAITERS; i++) {
        if (g_wl_waiters[i].in_use && g_wl_waiters[i].wlh == wlh && g_wl_waiters[i].tid == tid) return &g_wl_waiters[i];
    }
    return NULL;
}

static struct wl_waiter *wl_waiter_find_any_locked(uint64_t wlh) {
    for (int i = 0; i < MAX_WL_WAITERS; i++) {
        if (g_wl_waiters[i].in_use && g_wl_waiters[i].wlh == wlh && !g_wl_waiters[i].woken) return &g_wl_waiters[i];
    }
    return NULL;
}

static struct wl_waiter *wl_waiter_alloc_locked(uint64_t wlh, uint32_t tid) {
    struct wl_waiter *rec = wl_waiter_find_locked(wlh, tid);
    if (rec) return rec;
    for (int i = 0; i < MAX_WL_WAITERS; i++) {
        if (!g_wl_waiters[i].in_use) {
            g_wl_waiters[i].in_use = 1;
            g_wl_waiters[i].wlh = wlh;
            g_wl_waiters[i].tid = tid;
            g_wl_waiters[i].futex = 0;
            g_wl_waiters[i].woken = 0;
            g_wl_waiters[i].error = 0;
            return &g_wl_waiters[i];
        }
    }
    return NULL;
}

static void wl_wake_waiter_locked(uint64_t wlh, uint32_t tid) {
    struct wl_waiter *rec = wl_waiter_find_locked(wlh, tid);
    if (!rec || rec->woken) return;
    __atomic_store_n(&rec->woken, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&rec->futex, 1, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&rec->futex, FUTEX_WAKE_PRIVATE, 1);
}

/* Build the delivered thread-request event from the knote, not from the change.
 * XNU filt_wlprocess (bsd/kern/kern_event.c:5304-5309): data = 0, fflags = the
 * knote's saved NOTE_WL_* bits, flags = the knote's saved flags (including
 * EV_CLEAR, set at attach), ext[] = the knote's remembered lane/debounce triple. */
static void wl_build_thread_request_event(struct knote *kn, struct kevent_qos_s *ev) {
    ev->ident = kn->ident;
    ev->filter = EVFILT_WORKLOOP;
    ev->flags = kn->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_EOF);
    ev->qos = kn->qos;
    ev->udata = kn->udata;
    ev->fflags = kn->fflags;
    ev->xflags = 0;
    ev->data = 0;
    for (int k = 0; k < 4; k++) ev->ext[k] = kn->ext[k];
}

/* XNU filt_wlprocess (bsd/kern/kern_event.c:5244-5263): if the workloop is owned, re-activate the knote instead of delivering; otherwise deliver the thread-request event. Returns 1 if an event was dispatched. */
static int wl_try_deliver_thread_request(struct knote *kn) {
    if (kevent_wl_owner_locked(kn->wlh) != 0) {
        kn->active = 1;
        return 0;
    }
    struct kevent_qos_s ev;
    wl_build_thread_request_event(kn, &ev);
    if (workq_dispatch_kevent(kn->wlh, &ev, 1, kn->qos) > 0) {
        kn->active = 0;
        /* XNU knote_fill_kevent_with_sdata: EV_CLEAR clears the knote's fflags on delivery. The next ASYNC change re-arms them. */
        if (kn->flags & EV_CLEAR) kn->fflags = 0;
        return 1;
    }
    kn->active = 1;
    return 0;
}

/* XNU filt_wlupdate END_OWNERSHIP: release ownership and let the held
 * thread request reach a servicer. Ownership never passes to a blocked sync
 * waiter here: in XNU the only wakeups of a SYNC_WAIT knote are an explicit
 * NOTE_WL_SYNC_WAKE touch and the drop of an unwoken SYNC_WAIT knote
 * (filt_wlupdate needs_wake, bsd/kern/kern_event.c:2174-2186). libdispatch
 * sends SYNC_WAKE only after it has popped the waiter's stack-allocated
 * dispatch_sync_context from the queue; waking it any other way returns
 * dispatch_sync while that context is still queued, and the next drain
 * calls through the dead stack frame (SpeedTest GO: SIGSEGV with pc on a
 * thread stack in _dispatch_lane_serial_drain). */
static void wl_release_owner_locked(uint64_t wlh) {
    wl_set_owner_locked(wlh, 0);
    struct knote *kn = knote_find(wlh, wlh, EVFILT_WORKLOOP);
    if (kn && kn->active && (kn->fflags & NOTE_WL_THREAD_REQUEST)) {
        wl_try_deliver_thread_request(kn);
    }
    kevent_wake_poller();
}

/* Servicer-return hook (workq.c WORKLOOP_RETURN and THREAD_RETURN). XNU
 * filt_wlupdate (4117-4123) and kqueue_threadreq_bind: servicers are never
 * owners, so a DISCOVER-learned owner naming the returning servicer is
 * forgotten and a thread request held by it is released. Blocked sync
 * waiters stay blocked until libdispatch hands them the queue with
 * SYNC_WAKE (see wl_release_owner_locked). */
void kevent_workloop_wake_waiter(uint64_t wlh) {
    if (wlh == 0 || wlh == DISPATCH_WLH_ANON) return;
    kq_lock_acquire();
    if (kevent_wl_owner_locked(wlh) != 0 && wl_owner_is(wlh, lsk_mach_thread_self())) {
        wl_release_owner_locked(wlh);
    }
    kq_lock_release();
}

/* XNU filt_wlupdate (bsd/kern/kern_event.c:3854): generic ext[] debounce compare.
 * Reads the uint64 at ext[1], compares (live & mask) vs (value & mask). Returns 0 if
 * fresh (and refreshes the knote's remembered ext[3] to the live value, per
 * filt_wlremember_last_update), ESTALE (70) if stale. No debounce address in the
 * change means no debounce (SYNC_WAIT, SYNC_END, handoff_end carry none).
 * An address outside the emulated guest window, or unaligned, is treated as stale
 * rather than faulting on a read. kn may be NULL (attach before any knote exists). */
static int wl_debounce_locked(const struct kevent_qos_s *ch, struct knote *kn, uint64_t *out_live) {
    uint64_t addr = ch->ext[EV_EXTIDX_WL_ADDR];
    uint64_t mask = ch->ext[EV_EXTIDX_WL_MASK];
    uint64_t expected = ch->ext[EV_EXTIDX_WL_VALUE];
    *out_live = 0;
    if (addr == 0) return 0;
    if ((addr & 7) != 0 || addr <= 0x100000000ULL || addr >= 0x7fffffffffULL) {
        return ESTALE;
    }
    uint64_t live = *(volatile uint64_t *)addr;
    *out_live = live;
    if ((live & mask) != (expected & mask)) return ESTALE;
    if (kn) {
        kn->ext[EV_EXTIDX_WL_ADDR] = addr;
        kn->ext[EV_EXTIDX_WL_MASK] = mask;
        kn->ext[EV_EXTIDX_WL_VALUE] = live;
    }
    return 0;
}

/* XNU filt_wlupdate END_OWNERSHIP: only the owner itself releases ownership. A servicer retargeting (RETARGET) must not drop a waiter's ownership. (XNU also has a discovered-owner transfer case in filt_wlupdate; the emulation does not implement it, see CHANGES.md.) */
static void wl_apply_end_ownership_locked(uint64_t wlh, const struct kevent_qos_s *ch) {
    uint32_t owner = kevent_wl_owner_locked(wlh);
    if (owner == 0) return;
    if (wl_owner_is(wlh, (uint32_t)ch->ident) || wl_owner_is(wlh, lsk_mach_thread_self())) {
        wl_release_owner_locked(wlh);
    } else if (g_ipc_trace) {
        kq_print_str("[kq] END_OWNERSHIP ignored: owner=0x");
        kq_print_hex(owner);
        kq_print_str(" ident=0x");
        kq_print_hex(ch->ident);
        kq_print_str("\n");
    }
}

/* A DISPATCH_SOURCE_TYPE_MACH_RECV knote asks for readiness only. A size or
 * Mach receive status would make 23G90 libdispatch enter its channel-specific
 * direct-receive handler before the registered IONotificationPort can drain.
 * A channel that actually requests MACH_RCV_MSG uses the size/retry path. */
static void machport_build_event(struct knote *kn, struct kevent_qos_s *ev) {
    if (kn->machport_defer_delete) {
        /* XNU knote_process: this is a deletion, not a Mach receive. */
        *ev = (struct kevent_qos_s){ .ident = kn->ident, .filter = EVFILT_MACHPORT, .udata = kn->udata,
            .qos = kn->qos, .flags = EV_DISPATCH2 | EV_ONESHOT | EV_DELETE };
        return;
    }
    ev->ident = kn->ident;
    ev->filter = EVFILT_MACHPORT;
    ev->flags = kn->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC | EV_EOF);
    ev->qos = kn->qos;
    ev->udata = kn->udata;
    ev->xflags = 0;
    if (!(kn->fflags & MACH_RCV_MSG)) {
        ev->fflags = 0;
        ev->data = 1;
        for (int i = 0; i < 4; ++i) ev->ext[i] = 0;
        return;
    }
    ev->fflags = MACH_RCV_TOO_LARGE;
    ev->data = (int64_t)kn->ident;
    /* 23G90 libdispatch receives with exactly ext[1] + 68 and no
     * MACH_RCV_LARGE, so ext[1] must be the size of the message that
     * receive will dequeue now. A deferred enqueue hook can run after the
     * message it reported is gone and carry a stale, smaller size. */
    extern uint32_t ipc_port_peek_size(uint32_t name);
    uint32_t live = ipc_port_peek_size((uint32_t)kn->ident);
    if (live) kn->pending_msg_size = live;
    ev->ext[0] = kn->ext[0];
    ev->ext[1] = kn->pending_msg_size;
    ev->ext[2] = kn->ext[2];
    ev->ext[3] = 0;
}

/* Apply delivery once, whether the workqueue took the message immediately or
 * a later collect/park gathered it. A busy/failed worker has not consumed it. */
static void machport_consume(struct knote *kn, const struct kevent_qos_s *event) {
    machport_trace(kn, "deliver", event->flags, (uint32_t)event->ext[1]);
    kn->active = 0;
    kn->pending_msg_size = 0;
    if (kn->machport_defer_delete) {
        kn->in_use = 0;
    } else if (kn->flags & EV_ONESHOT) {
        if ((kn->flags & EV_DISPATCH2) == EV_DISPATCH2) {
            kn->enabled = 0;
            kn->machport_defer_delete = 1;
        } else {
            kn->in_use = 0;
        }
    } else if (kn->flags & EV_DISPATCH) {
        kn->enabled = 0;
    }
}

static void machport_activate(struct knote *kn, uint32_t msg_size) {
    if (!kn->active) kn->pending_msg_size = msg_size;
    kn->active = 1;
    struct kevent_qos_s ev;
    machport_build_event(kn, &ev);
    if (workq_dispatch_kevent(kn->wlh, &ev, 1, kn->qos) > 0) machport_consume(kn, &ev);
}

void kevent_workloop_clear_active(uint64_t wlh) {
    if (wlh == 0 || wlh == DISPATCH_WLH_ANON) return;
    kq_lock_acquire();
    for (int i = 0; i < MAX_KNOTES; i++) {
        if (g_knotes[i].in_use && g_knotes[i].wlh == wlh && g_knotes[i].filter == EVFILT_WORKLOOP) {
            g_knotes[i].active = 0;
        }
    }
    kq_lock_release();
}

/* The host regression drives this same epoll batch without spawning a
 * poller thread. The device poller also handles timers between batches. */
#ifndef KEVENT_HOST_TEST
static
#endif
void kevent_poll_fds(int timeout_ms) {
    struct epoll_event events[32];
    int n = (int)sys6(SYS_epoll_pwait, g_epoll_fd, (long)events, 32, timeout_ms, 0, 8);
    for (int i = 0; i < n; i++) {
        if (events[i].data == UINT64_MAX) {
            uint64_t val;
            sys3(SYS_read, g_event_fd, &val, sizeof(val));
        } else if (events[i].data == KQ_BOOT_TFD_KEY) {
            uint64_t val;
            sys3(SYS_read, g_boot_tfd, &val, sizeof(val));
        } else {
            fd_ready(events[i].data, events[i].events);
        }
    }
}

static uint64_t timer_scale(uint64_t value, uint32_t numer, uint32_t denom) {
    uint64_t whole = value / denom;
    uint64_t rem = (value % denom) * numer / denom;
    return whole > (UINT64_MAX - rem) / numer ? UINT64_MAX : whole * numer + rem;
}

#ifdef KEVENT_HOST_TEST
extern uint64_t lsk_mach_continuous_time(void) __asm__("_mach_continuous_time") __attribute__((weak));
#else
extern uint64_t lsk_mach_continuous_time(void) __asm__("_mach_continuous_time");
#endif
static uint64_t kevent_continuous_now(void) {
#ifdef KEVENT_HOST_TEST
    if (!lsk_mach_continuous_time) return lsk_mach_absolute_time();
#endif
    return lsk_mach_continuous_time();
}

/* NOTE_MACH_CONTINUOUS_TIME timers (Swift ContinuousClock sleeps, dispatch
 * continuous timers) keep their deadline in mach_continuous_time, which runs
 * ahead of mach_absolute_time by the device's accumulated sleep and keeps
 * running while suspended. Like XNU, the knote remembers that domain, so a
 * suspend after arming still expires the timer on resume. */
static int timer_deadline(const struct kevent_qos_s *ch, uint64_t *deadline, uint64_t *period,
                          int *continuous) {
    uint32_t flags = ch->fflags;
    uint64_t unit;
    switch (flags & (NOTE_SECONDS | NOTE_USECONDS | NOTE_NSECONDS | NOTE_MACHTIME)) {
    case 0:             unit = 1000000; break; /* milliseconds */
    case NOTE_SECONDS:  unit = 1000000000; break;
    case NOTE_USECONDS: unit = 1000; break;
    case NOTE_NSECONDS: unit = 1; break;
    case NOTE_MACHTIME: unit = 0; break; /* already Mach ticks */
    default: return 22; /* EINVAL: mutually exclusive units */
    }
    /* LSK uses the same architectural counter for mach_absolute_time and
     * mach_continuous_time. Neither its frequency nor its epoch is fixed. */
    uint64_t value = ch->data;
    *period = 0;
    *continuous = (flags & NOTE_MACH_CONTINUOUS_TIME) != 0;
    if (!unit && (flags & NOTE_ABSOLUTE)) {
        *deadline = value;
        return 0;
    }
    if (ch->data <= 0 && !(flags & NOTE_ABSOLUTE)) value = 0;
    if (unit) {
        if (__builtin_mul_overflow(value, unit, &value)) return 34; /* ERANGE */
        if (flags & NOTE_ABSOLUTE) {
            /* Convert the calendar deadline once at registration, like XNU. */
            struct timespec ts = {0};
            sys2(SYS_clock_gettime, 0 /* CLOCK_REALTIME */, (long)&ts);
            uint64_t now = (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
            value = value > now ? value - now : 0;
        }
        value = timer_scale(value, g_tb.denom, g_tb.numer);
    }
    if (!(flags & NOTE_ABSOLUTE) && ch->data > 0) *period = value ? value : 1;
    uint64_t now = *continuous ? kevent_continuous_now() : lsk_mach_absolute_time();
    return __builtin_add_overflow(now, value, deadline) ? 34 : 0;
}

/* Only continuous timers need it; ordinary ones keep the epoll timeout. */
static void kevent_boot_tfd_set(uint64_t delta_ns) {
    if (g_boot_tfd < 0 || (delta_ns == UINT64_MAX && !g_boot_tfd_armed)) return;
    struct linux_itimerspec its = { {0, 0}, {0, 0} };
    if (delta_ns != UINT64_MAX) {
        if (delta_ns == 0) delta_ns = 1;
        its.it_value.tv_sec = (long)(delta_ns / 1000000000ULL);
        its.it_value.tv_nsec = (long)(delta_ns % 1000000000ULL);
    }
    sys4(SYS_timerfd_settime, g_boot_tfd, 0, (long)&its, 0);
    g_boot_tfd_armed = delta_ns != UINT64_MAX;
}

static void timer_consume(struct knote *kn, uint64_t now) {
    kn->active = 0;
    if (kn->flags & EV_DISPATCH) kn->enabled = 0;
    if (kn->flags & EV_ONESHOT) {
        kn->in_use = kn->enabled = 0;
    } else {
        /* Skip missed periods without drifting away from the original phase. */
        uint64_t delta = kn->period_ticks - (now - kn->deadline_ticks) % kn->period_ticks;
        kn->deadline_ticks = now > UINT64_MAX - delta ? UINT64_MAX : now + delta;
    }
}

/* Poller thread */
void poller_thread_main(void) {
    while (1) {
        uint64_t min_delta_ns = (uint64_t)-1;
        uint64_t min_cont_delta_ns = (uint64_t)-1;
        int has_timers = 0;

        kq_lock_acquire();
        uint64_t abs_now = lsk_mach_absolute_time(), cont_now = 0;
        for (int i = 0; i < MAX_KNOTES; i++) {
            struct knote *kn = &g_knotes[i];
            if (!kn->in_use || !kn->enabled || kn->filter != EVFILT_TIMER) continue;

            has_timers = 1;
            if (kn->timer_continuous && !cont_now) cont_now = kevent_continuous_now();
            uint64_t now = kn->timer_continuous ? cont_now : abs_now;
            if (kn->active || now >= kn->deadline_ticks) {
                kn->active = 1;
                struct kevent_qos_s ev;
                ev.ident = kn->ident;
                ev.filter = -7;
                ev.flags = (kn->flags & EV_ONESHOT) ? EV_ONESHOT : 0;
                ev.qos = kn->qos;
                ev.udata = kn->udata;
                ev.fflags = 0;
                ev.xflags = 0;
                ev.data = 1;
                ev.ext[0] = 0;
                ev.ext[1] = kn->ext[1];
                ev.ext[2] = 0;
                ev.ext[3] = 0;

                if (g_ipc_trace) {
                    kq_print_str("[kq] timer fire: wlh=0x");
                    kq_print_hex(kn->wlh);
                    kq_print_str(" ident=0x");
                    kq_print_hex(kn->ident);
                    kq_print_str(" deadline=0x");
                    kq_print_hex(kn->deadline_ticks);
                    kq_print_str("\n");
                }

                int delivered = workq_dispatch_kevent(kn->wlh, &ev, 1, kn->qos);
                if (delivered > 0) timer_consume(kn, now);
                else if (delivered < 0 && min_delta_ns > 1000000) min_delta_ns = 1000000;
            }
            if (kn->enabled && !kn->active) {
                uint64_t delta_ns = timer_scale(kn->deadline_ticks - now, g_tb.numer, g_tb.denom);
                if (delta_ns < min_delta_ns) {
                    min_delta_ns = delta_ns;
                }
                if (kn->timer_continuous && delta_ns < min_cont_delta_ns) min_cont_delta_ns = delta_ns;
            }
        }
        kevent_boot_tfd_set(min_cont_delta_ns);
        kq_lock_release();

        int timeout_ms = -1;
        if (has_timers) {
            uint64_t ms = min_delta_ns / 1000000ULL;
            if (ms > 3600000) ms = 3600000;
            timeout_ms = (int)ms;
            if (timeout_ms == 0 && min_delta_ns > 0) timeout_ms = 1;
        }
        if (nt_on()) {
            /* Stall scan for the opt-in network trace: at least once a second. */
            nt_tick();
            if (timeout_ms < 0 || timeout_ms > 1000) timeout_ms = 1000;
        }

        kevent_poll_fds(timeout_ms);
    }
}

/* Poller thread starter.
 * Host-test guard (task 016): the clone trampoline is aarch64 asm, so it is
 * compiled out of host test builds (KEVENT_HOST_TEST). The poller is not
 * needed there: the test drives kevent_machport_notify directly. Device
 * behaviour is unchanged. */
#if defined(__aarch64__) && !defined(KEVENT_HOST_TEST)
__asm__(
".text\n"
".globl ___iosw_poller_clone\n"
".p2align 2\n"
"___iosw_poller_clone:\n"
"    mov  x2, #0\n"
"    mov  x3, #0\n"
"    mov  x4, #0\n"
"    mov  x8, #220\n" // SYS_clone
"    svc  #0\n"
"    cbz  x0, 1f\n"
"    ret\n"
"1:\n"
"    bl   _lsk_thread_private_tsd\n"
"    bl   _poller_thread_main\n"
"    mov  x8, #93\n"
"    mov  x0, #0\n"
"    svc  #0\n"
"    b    .\n"
);
extern long __iosw_poller_clone(unsigned long flags, void *newsp);
#endif

void kevent_init(void) {
    static int inited = 0;
    if (__atomic_load_n(&inited, __ATOMIC_ACQUIRE)) return;
    kq_lock_acquire();
    if (inited) { kq_lock_release(); return; }

    lsk_mach_timebase_info(&g_tb);
    if (g_tb.numer == 0 || g_tb.denom == 0) {
        g_tb.numer = 1;
        g_tb.denom = 1;
    }
    if (g_ipc_trace) {
        kq_print_str("[kq] kevent_init: tb.num=");
        kq_print_uint(g_tb.numer);
        kq_print_str(" tb.den=");
        kq_print_uint(g_tb.denom);
        kq_print_str(" now_ticks=0x");
        kq_print_hex(lsk_mach_absolute_time());
        kq_print_str("\n");
    }
    for (int i = 0; i < MAX_KNOTES; i++) g_knotes[i].in_use = 0;

    g_epoll_fd = (int)sys1(SYS_epoll_create1, 0x80000 /* EPOLL_CLOEXEC */);
    g_event_fd = (int)sys2(SYS_eventfd2, 0, 0x80000 /* EFD_CLOEXEC */);

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data = UINT64_MAX;
    sys4(SYS_epoll_ctl, g_epoll_fd, EPOLL_CTL_ADD, g_event_fd, (long)&ev);
    long boot_tfd = sys2(SYS_timerfd_create, 7 /* CLOCK_BOOTTIME */, LINUX_TFD_NONBLOCK_CLOEXEC);
    if (boot_tfd >= 0) {
        ev.events = EPOLLIN;
        ev.data = KQ_BOOT_TFD_KEY;
        if (sys4(SYS_epoll_ctl, g_epoll_fd, EPOLL_CTL_ADD, boot_tfd, (long)&ev) == 0) g_boot_tfd = (int)boot_tfd;
        else sys1(SYS_close, boot_tfd);
    }

    /* Hook into IPC message delivery for EVFILT_MACHPORT */
    extern void ipc_set_enqueue_hook(void (*hook)(uint32_t name, uint32_t msgh_size));
    ipc_set_enqueue_hook(kevent_machport_notify);

    /* Spawn poller thread (64 KiB stack). Not spawned in host test builds
     * (KEVENT_HOST_TEST): the poller serves timer/fd knotes only, and the
     * host test drives the machport notify path directly. */
#if defined(__aarch64__) && !defined(KEVENT_HOST_TEST)
    void *stack = sys_mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((long)stack > 0) {
        void *sp = (void *)((uintptr_t)stack + 0x10000 - 16);
        unsigned long clone_flags = 0x50f00; /* CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM */
        __iosw_poller_clone(clone_flags, sp);
    }
#endif
    __atomic_store_n(&inited, 1, __ATOMIC_RELEASE);
    kq_lock_release();
}

/* XNU filt_machportprocess on a port set (osfmk/ipc/ipc_pset.c): a knote
 * attached to a port SET fires when a message arrives on ANY member of the
 * set. The enqueue hook is called with the destination (member) name, so an
 * exact-ident match alone never fires a set knote. Look the member's set up
 * once per notify via ipc_port_get_pset_name (ipc.c; takes ipc_lock and
 * releases it raw, so it is safe to call with kq_lock held: the hook drain
 * is skipped and no AB-BA inversion is possible) and match set knotes
 * against it as well as exact-port knotes. The delivered event keeps the
 * knote's own ident (the set name), in both readiness and receive modes. */
extern uint32_t ipc_port_get_pset_name(uint32_t name);
extern uint32_t ipc_port_get_pset_names(uint32_t name, uint32_t *out, uint32_t max);
#ifdef KEVENT_HOST_TEST
/* Tests that link kevent.c without ipc.c stub only the one-set lookup. */
#pragma weak ipc_port_get_pset_names
#endif

/* A port may belong to several sets (XNU; CFRunLoop wakeup port). */
#define KQ_MAX_PSETS 32

static void kevent_machport_notify_locked(uint32_t port, uint32_t msg_size) {
    uint32_t psets[KQ_MAX_PSETS];
    uint32_t npsets;
#ifdef KEVENT_HOST_TEST
    if (!ipc_port_get_pset_names) {
        psets[0] = ipc_port_get_pset_name(port);
        npsets = psets[0] != 0;
    } else
#endif
        npsets = ipc_port_get_pset_names(port, psets, KQ_MAX_PSETS);
    for (int i = 0; i < MAX_KNOTES; i++) {
        struct knote *kn = &g_knotes[i];
        if (!kn->in_use || !kn->enabled || kn->filter != EVFILT_MACHPORT) continue;
        int match = kn->ident == port;
        for (uint32_t j = 0; !match && j < npsets; j++) match = kn->ident == psets[j];
        if (match) {
            if (g_ipc_trace) {
                kq_print_str("[kq] machport ready port=0x");
                kq_print_hex(port);
                kq_print_str(" sz=");
                kq_print_uint(msg_size);
                kq_print_str(" wlh=0x");
                kq_print_hex(kn->wlh);
                kq_print_str("\n");
            }

            machport_activate(kn, msg_size);
            /* XNU filt_machportprocess: no break; every matching knote fires. */
        }
    }
}

extern void dnssd_machport_notify(uint32_t port);
#ifdef KEVENT_HOST_TEST
#pragma weak dnssd_machport_notify
#endif

void kevent_machport_notify(uint32_t port, uint32_t msg_size) {
#ifdef KEVENT_HOST_TEST
    if (dnssd_machport_notify)
#endif
        dnssd_machport_notify(port);
    kq_lock_acquire();
    kevent_machport_notify_locked(port, msg_size);
    kq_lock_release();
}

/* Mach ports may have both a non-specific note and notes keyed by different
 * user-data values. Matching an ident alone can delete another reply's note. */
static struct knote *machport_find(uint64_t wlh, const struct kevent_qos_s *ch) {
    uint16_t keyed = ch->flags & EV_UDATA_SPECIFIC;
    for (int i = 0; i < MAX_KNOTES; ++i) {
        struct knote *kn = &g_knotes[i];
        if (kn->in_use && kn->wlh == wlh && kn->filter == EVFILT_MACHPORT && kn->ident == ch->ident &&
            (kn->flags & EV_UDATA_SPECIFIC) == keyed && (!keyed || kn->udata == ch->udata)) return kn;
    }
    return NULL;
}

static int machport_change(uint64_t wlh, const struct kevent_qos_s *ch) {
    int enable = (ch->flags & (EV_ENABLE | EV_DISABLE)) == EV_ENABLE;
    struct knote *kn = machport_find(wlh, ch);
    if (ch->flags & EV_DELETE) {
        if (!kn) return 2; /* ENOENT on a missing registration, including the wrong cookie. */
        if (!enable && !kn->enabled && (kn->flags & EV_DISPATCH2) == EV_DISPATCH2) {
            kn->machport_defer_delete = 1;
            kn->active = 0;
            kn->pending_msg_size = 0;
            machport_trace(kn, "delete", ch->flags, 36);
            return 36; /* Darwin EINPROGRESS until re-enabled or atomically deleted. */
        }
        machport_trace(kn, "delete", ch->flags, 0);
        kn->in_use = 0;
        return 0;
    }
    if (!kn) {
        if (!(ch->flags & EV_ADD)) return 2;
        extern int ipc_port_has_receive_right(uint32_t name);
        if (!ipc_port_has_receive_right((uint32_t)ch->ident)) return 22;
        kn = knote_alloc();
        if (!kn) return 12;
        kn->wlh = wlh;
        kn->ident = ch->ident;
        kn->filter = EVFILT_MACHPORT;
        kn->flags = ch->flags;
    }
    if ((ch->flags & EV_ADD) && !kn->machport_defer_delete) {
        kn->qos = ch->qos;
        kn->udata = ch->udata;
        kn->fflags = ch->fflags;
        kn->data = ch->data;
        for (int i = 0; i < 4; ++i) kn->ext[i] = ch->ext[i];
    }
    if (ch->flags & EV_DISABLE) kn->enabled = 0;
    if (enable) kn->enabled = 1;
    if (kn->enabled && (ch->flags & (EV_ADD | EV_ENABLE))) {
        if (kn->machport_defer_delete) {
            if (enable) machport_activate(kn, 0);
        } else {
            extern uint32_t ipc_port_peek_size(uint32_t name);
            uint32_t size = ipc_port_peek_size((uint32_t)ch->ident);
            if (size) machport_activate(kn, size);
        }
    }
    return 0;
}

/* ---- EVFILT_WORKLOOP change handling (XNU filt_wlattach / filt_wlupdate / filt_wlprocess) ----
 * Called with kq_lock held; returns an errno (0 on success). A SYNC_WAIT that blocks
 * releases kq_lock while blocked and re-acquires it before returning. */
static int wl_apply_change(uint64_t wlh, const struct kevent_qos_s *ch) {
    uint32_t fflags = ch->fflags;
    int is_thread_request = (fflags & NOTE_WL_THREAD_REQUEST) != 0;
    int is_sync_wait = (fflags & NOTE_WL_SYNC_WAIT) != 0;
    int is_sync_wake = (fflags & NOTE_WL_SYNC_WAKE) != 0;
    int is_sync_ipc = (fflags & NOTE_WL_SYNC_IPC) != 0;
    int is_add = (ch->flags & EV_ADD) != 0;
    int is_delete = (ch->flags & EV_DELETE) != 0;

    /* Plain delete (EV_DELETE without EV_ADD): includes SYNC_END. */
    if (is_delete && !is_add) {
        struct knote *kn = knote_find(wlh, ch->ident, EVFILT_WORKLOOP);
        if (!kn) return 2; /* ENOENT: XNU kevent_register, except soft delete. */
        /* Debounce first when the change carries a triple; a stale delete is rejected with ESTALE unless IGNORE_ESTALE pretends success without deleting. */
        uint64_t live = 0;
        if (wl_debounce_locked(ch, NULL, &live) == ESTALE) {
            if (fflags & NOTE_WL_END_OWNERSHIP) wl_apply_end_ownership_locked(wlh, ch);
            if (fflags & NOTE_WL_IGNORE_ESTALE) return 0;
            return ESTALE;
        }
        /* XNU filt_wlupdate (4071-4091): deleting an unwoken SYNC_WAIT knote wakes it. The waiter wakes with no event; libdispatch's wait loop treats zero returned events as no longer waiting and re-checks dq_state. */
        if (kn->ident != wlh) wl_wake_waiter_locked(wlh, (uint32_t)kn->ident);
        if (fflags & NOTE_WL_END_OWNERSHIP) wl_apply_end_ownership_locked(wlh, ch);
        kn->in_use = 0;
        kn->enabled = 0;
        kn->active = 0;
        return 0;
    }

    /* Soft delete (EV_ADD|EV_DELETE): LEAVE and RETARGET. XNU kevent_register pretends success even if the knote does not exist. */
    if (is_add && is_delete) {
        struct knote *kn = knote_find(wlh, ch->ident, EVFILT_WORKLOOP);
        if (!kn) {
            if (fflags & NOTE_WL_END_OWNERSHIP) wl_apply_end_ownership_locked(wlh, ch);
            return 0;
        }
        uint64_t live = 0;
        if (wl_debounce_locked(ch, NULL, &live) == ESTALE) {
            if (fflags & NOTE_WL_END_OWNERSHIP) wl_apply_end_ownership_locked(wlh, ch);
            if (fflags & NOTE_WL_IGNORE_ESTALE) return 0;
            return ESTALE;
        }
        if (fflags & NOTE_WL_END_OWNERSHIP) wl_apply_end_ownership_locked(wlh, ch);
        kn->in_use = 0;
        kn->enabled = 0;
        kn->active = 0;
        return 0;
    }

    /* Touch (EV_ENABLE/EV_DISABLE without ADD or DELETE). */
    if (!is_add && !is_delete) {
        struct knote *kn = knote_find(wlh, ch->ident, EVFILT_WORKLOOP);
        if (!kn) return 2; /* ENOENT */
        if (ch->flags & EV_DISABLE) kn->enabled = 0;
        if (ch->flags & EV_ENABLE) {
            kn->enabled = 1;
            /* Re-attempt delivery of an active thread-request knote (EV_DISPATCH re-enable on touch). */
            if (kn->ident == wlh && kn->active && (kn->fflags & NOTE_WL_THREAD_REQUEST)) {
                wl_try_deliver_thread_request(kn);
            }
        }
        return 0;
    }

    /* Add (EV_ADD without EV_DELETE). */
    if (is_thread_request) {
        /* XNU filt_wlattach: a thread-request ident must equal the dynamic id. */
        if (ch->ident != wlh) return 22; /* EINVAL */
    } else if (is_sync_wait || is_sync_wake) {
        /* XNU filt_wlattach: a sync waiter ident must not be the dynamic id. */
        if (ch->ident == wlh) return 22; /* EINVAL */
    } else if (!is_sync_ipc) {
        /* UPDATE_QOS-only or bare add: targets the thread-request knote. */
        if (ch->ident != wlh) return 22; /* EINVAL */
    }

    /* Debounce BEFORE mutating the knote: a stale update with IGNORE_ESTALE must leave it untouched. */
    uint64_t live = 0;
    if (wl_debounce_locked(ch, NULL, &live) == ESTALE) {
        if (fflags & NOTE_WL_END_OWNERSHIP) wl_apply_end_ownership_locked(wlh, ch);
        if (fflags & NOTE_WL_IGNORE_ESTALE) return 0;
        return ESTALE;
    }
    /* XNU filt_wlupdate (3988-4024): NOTE_WL_DISCOVER_OWNER learns the owner
     * from the freshly loaded debounce value (the drain-lock holder's port,
     * live & ~3). The debounce above already returned early on stale, so a
     * stale DISCOVER with IGNORE_ESTALE is a no-op here, exactly as XNU
     * requires (the operation does not happen). Learn only when the workloop
     * is currently unowned: a DISCOVER must not steal ownership from a
     * waiter that already holds it. Without this, a sync waiter that sent
     * DISCOVER naming the servicer would see owner == 0 and take ownership
     * itself while the servicer still drains (the drain lock in dq_state
     * says otherwise), so two threads drain one queue and the handoff the
     * waiter waits for never arrives. */
    struct knote *kn = knote_find(wlh, ch->ident, EVFILT_WORKLOOP);
    struct knote saved = {0};
    if (kn) saved = *kn;
    else {
        kn = knote_alloc();
        if (!kn) return 12;
        kn->wlh = wlh;
        kn->ident = ch->ident;
        kn->filter = EVFILT_WORKLOOP;
        kn->enabled = 1;
    }
    if ((fflags & NOTE_WL_DISCOVER_OWNER) != 0 && live != 0) {
        uint32_t discovered = (uint32_t)(live & ~3ULL);
        if (discovered != 0 && kevent_wl_owner_locked(wlh) == 0) {
            if (!wl_set_owner_locked(wlh, discovered)) goto no_capacity;
        }
    }

    kn->flags = ch->flags;
    kn->flags |= EV_CLEAR; /* XNU filt_wlattach sets EV_CLEAR at attach. */
    kn->qos = ch->qos;
    kn->udata = ch->udata;
    kn->fflags = ch->fflags;
    kn->data = 0; /* XNU filt_wlprocess delivers data = 0. */
    for (int k = 0; k < 4; k++) kn->ext[k] = ch->ext[k];
    /* Refresh the remembered debounce value to the live one (filt_wlremember_last_update). */
    if (ch->ext[EV_EXTIDX_WL_ADDR] != 0) kn->ext[EV_EXTIDX_WL_VALUE] = live;
    if (ch->flags & EV_DISABLE) kn->enabled = 0;
    if (ch->flags & EV_ENABLE) kn->enabled = 1;

    if (is_sync_ipc) {
        /* XNU filt_wlupdate_sync_ipc: the sync-IPC turnstile push has no in-process equivalent (no turnstile to push on). The knote is recorded so handoff_end finds it; the change is otherwise a no-op after debounce. */
        return 0;
    }

    if (is_sync_wake) {
        /* SYNC_DISCOVER carries IGNORE_ESTALE: the knote activation is a
         * probe result for the waiter itself, not a wake. The ownership
         * part of DISCOVER was handled above (owner learning from the
         * debounce value); this branch must not wake anyone and must not
         * take ownership. */
        if (fflags & NOTE_WL_IGNORE_ESTALE) {
            kn->active = 1;
            return 0;
        }
        /* SYNC_WAKE / SYNC_FAKE: a handoff from the drainer. Wake the waiter, make it the owner, and activate its knote so its own collect returns the wake event. Never block. */
        if (!wl_set_owner_locked(wlh, (uint32_t)ch->ident)) goto no_capacity;
        wl_wake_waiter_locked(wlh, (uint32_t)ch->ident);
        kn->active = 1;
        return 0;
    }

    if (is_sync_wait) {
        /* XNU kevent_register_wait_prepare + filt_wlpost_register_wait: block the waiter on the workloop turnstile. Only the waiter itself blocks (ident == this thread's Mach port), so a deferred changelist applied by a returning servicer never blocks here. */
        if (ch->ident != lsk_mach_thread_self()) {
            /* Not the waiter (or the port could not be determined): do not block. Leave the knote active so the waiter's own collect can return it. */
            kn->active = 1;
            return 0;
        }
        if (wl_owner_is(wlh, (uint32_t)ch->ident)) {
            /* Already the owner (re-entrant sync, or SYNC_WAKE posted
             * before this wait, which sets the owner). The masked compare matters here: a
             * DISCOVER-learned owner is the masked tid from dq_state,
             * while ident is the raw TSD[3]. */
            kn->active = 1;
            return 0;
        }
        /* XNU filt_wlpost_register_wait: block on the workloop turnstile
         * even when it is unowned and no servicer runs (thread request
         * still pending, or the drain lock held by an uncontended sync
         * owner the kernel has not discovered). Only SYNC_WAKE from the
         * thread that popped this waiter's context, or the drop of this
         * knote, ends the wait. */
        /* Contended: block until woken. */
        struct wl_waiter *rec = wl_waiter_alloc_locked(wlh, (uint32_t)ch->ident);
        if (!rec) goto no_capacity;
        /* Release kq_lock while blocked so the waker can take it. The knote pointer must not be used after re-acquiring. */
        kq_lock_release();
        while (__atomic_load_n(&rec->woken, __ATOMIC_ACQUIRE) == 0) {
            sys4(SYS_futex, (long)&rec->futex, FUTEX_WAIT_PRIVATE, 0, 0);
        }
        kq_lock_acquire();
        rec->in_use = 0;
        /* The waker set this thread as owner and activated the knote; the collect phase returns the wake event. */
        return rec->error;
    }

    /* Thread request (or a plain UPDATE_QOS on the thread-request knote): activate and deliver if unowned. */
    kn->active = 1;
    if (kn->fflags & NOTE_WL_THREAD_REQUEST) {
        wl_try_deliver_thread_request(kn);
    }
    return 0;
no_capacity:
    *kn = saved;
    return 12; /* ENOMEM; never grant ownership without a record */
}

int kevent_apply_changes(uint64_t wlh, const struct kevent_qos_s *changes, int nchanges,
                         struct kevent_qos_s *eventlist, int nevents, unsigned int flags) {
    kevent_init();
    kq_lock_acquire();

    if (g_ipc_trace) {
        kq_print_str("[kq] apply wlh=0x");
        kq_print_hex(wlh);
        kq_print_str(" nchanges=");
        kq_print_int(nchanges);
        kq_print_str(" nevents=");
        kq_print_int(nevents);
        kq_print_str(" flags=0x");
        kq_print_hex(flags);
        {
            uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
            for (int f = 0; f < 10 && fp && ((uintptr_t)fp > 0x1000) && (((uintptr_t)fp & 7) == 0); f++) {
                kq_print_str(" lr=0x");
                kq_print_hex(fp[1] & 0xffffffffffffULL);
                fp = (uint64_t *)fp[0];
            }
        }
        kq_print_str("\n");
        for (int i = 0; i < nchanges; i++) {
            const struct kevent_qos_s *ch = &changes[i];
            kq_print_str("[kq]   ch[");
            kq_print_uint(i);
            kq_print_str("] ident=0x");
            kq_print_hex(ch->ident);
            kq_print_str(" filt=");
            kq_print_int(ch->filter);
            kq_print_str(" flags=0x");
            kq_print_hex(ch->flags);
            kq_print_str(" fflags=0x");
            kq_print_hex(ch->fflags);
            kq_print_str(" data=0x");
            kq_print_hex((uint64_t)ch->data);
            kq_print_str(" udata=0x");
            kq_print_hex(ch->udata);
            kq_print_str("\n");
        }
    }

    int err_events_count = 0;

    for (int i = 0; i < nchanges; i++) {
        const struct kevent_qos_s *ch = &changes[i];
        int err = 0;

        if (ch->filter == EVFILT_WORKLOOP) {
            /* XNU filt_wlattach / filt_wlupdate / filt_wlprocess: all workloop changes go through the dedicated path. */
            err = wl_apply_change(wlh, ch);
        } else if (ch->filter == EVFILT_MACHPORT) {
            err = machport_change(wlh, ch);
        } else if ((ch->flags & EV_DELETE) && !(ch->flags & EV_ADD)) {
            struct knote *kn = knote_find(wlh, ch->ident, ch->filter);
            if (kn) {
                if (fd_filter(kn->filter)) fd_unwatch(kn);
                kn->in_use = 0;
                kn->enabled = 0;
                kn->active = 0;
                if (kn->filter == EVFILT_TIMER) {
                    kevent_wake_poller();
                }
            } else {
                err = 2; /* ENOENT */
            }
        } else if ((ch->flags & EV_ADD) || (ch->filter == EVFILT_USER && (ch->fflags & 0x01000000))) {
            uint64_t deadline, period;
            int continuous = 0;
            if (ch->filter == EVFILT_TIMER) err = timer_deadline(ch, &deadline, &period, &continuous);
            struct knote *kn = NULL;
            if (err == 0) {
                kn = knote_find(wlh, ch->ident, ch->filter);
                if (!kn) {
                    kn = knote_alloc();
                    if (!kn) {
                        err = 12; /* ENOMEM */
                    } else {
                        kn->wlh = wlh;
                        kn->ident = ch->ident;
                        kn->filter = ch->filter;
                        kn->enabled = 1;
                    }
                }
            }
            if (kn) {
                if (kn->filter == EVFILT_SOCK) {
                    /* Notes no longer requested may be delivered again once re-requested. */
                    kn->reported_connected &= (int)(ch->fflags & kn->fflags);
                    if (!(ch->fflags & kn->fflags & SOCK_NOTES)) kn->active = 0;
                }
                kn->flags = ch->flags;
                kn->qos = ch->qos;
                kn->udata = ch->udata;
                kn->fflags = ch->fflags;
                kn->data = ch->data;
                for (int k = 0; k < 4; k++) kn->ext[k] = ch->ext[k];

                if (ch->flags & EV_DISABLE) kn->enabled = 0;
                if (ch->flags & EV_ENABLE) kn->enabled = 1;

                if (kn->filter == EVFILT_USER) {
                    if (ch->fflags & 0x01000000 /* NOTE_TRIGGER */) {
                        kn->active = 1;
                        struct kevent_qos_s ev = *ch;
                        ev.flags = 0;
                        ev.data = 1;
                        if (workq_dispatch_kevent(wlh, &ev, 1, kn->qos) > 0) {
                            if (kn->flags & EV_CLEAR) kn->active = 0;
                        }
                    }
                } else if (kn->filter == EVFILT_TIMER) {
                    kn->deadline_ticks = deadline;
                    kn->period_ticks = period;
                    kn->timer_continuous = continuous;
                    kn->active = 0;
                    if ((ch->fflags & NOTE_ABSOLUTE) || ch->data <= 0) kn->flags |= EV_ONESHOT;
                    if (g_ipc_trace) {
                        kq_print_str("[kq]   timer arm: wlh=0x");
                        kq_print_hex(wlh);
                        kq_print_str(" ident=0x");
                        kq_print_hex(ch->ident);
                        kq_print_str(" fflags=0x");
                        kq_print_hex(ch->fflags);
                        kq_print_str(" deadline=0x");
                        kq_print_hex(kn->deadline_ticks);
                        kq_print_str("\n");
                    }
                    kevent_wake_poller();
                } else if (fd_filter(kn->filter)) {
                    err = fd_arm(kn);
                    if (nt_on()) nt_note((int)kn->ident, "kq-add", kn->filter, (long)kn->fflags | (long)kn->flags << 32);
                    if (err) kn->in_use = 0;
                }
            }
        } else if (ch->flags & EV_ENABLE) {
            struct knote *kn = knote_find(wlh, ch->ident, ch->filter);
            if (kn) {
                kn->enabled = 1;
                if (fd_filter(kn->filter)) err = fd_arm(kn);
                if (kn->filter == EVFILT_TIMER) kevent_wake_poller();
            }
        } else if (ch->flags & EV_DISABLE) {
            struct knote *kn = knote_find(wlh, ch->ident, ch->filter);
            if (kn) kn->enabled = 0;
        }

        if (ch->filter == EVFILT_WORKLOOP && err == 12 &&
            (!(flags & KEVENT_FLAG_ERROR_EVENTS) || !eventlist || err_events_count >= nevents)) {
            kq_lock_release();
            set_errno(err);
            return -1;
        }
        if ((ch->flags & EV_RECEIPT) || (err != 0 && (flags & KEVENT_FLAG_ERROR_EVENTS))) {
            if (eventlist && err_events_count < nevents) {
                eventlist[err_events_count] = *ch;
                /* A receipt describes the change. 23G90 cancel_waiter needs
                 * EV_DELETE on ENOENT to retry a waiter not registered yet. */
                eventlist[err_events_count].flags = (ch->flags & ~EV_SYSFLAGS) | EV_ERROR;
                eventlist[err_events_count].data = err;
                if (err == ESTALE && ch->filter == EVFILT_WORKLOOP &&
                    ch->ext[EV_EXTIDX_WL_ADDR] != 0) {
                    /* XNU filt_wlupdate writes the freshly loaded debounce
                     * value into ext[WL_VALUE] before returning ESTALE
                     * (filt_wlremember_last_update), and libdispatch's
                     * poke_drain reads dq_state from ext[3] on an EV_ERROR
                     * thread-request event (event_kevent.c:1788). Emitting
                     * the raw change would hand it the stale snapshot the
                     * caller built the change with. Refresh it to live. */
                    uint64_t live2 = 0;
                    wl_debounce_locked(ch, NULL, &live2);
                    if (live2 != 0) {
                        eventlist[err_events_count].ext[EV_EXTIDX_WL_VALUE] = live2;
                    }
                }
                err_events_count++;
            }
        }
    }

    if (flags & KEVENT_FLAG_ERROR_EVENTS) {
        kq_lock_release();
        return err_events_count;
    }

    int out_count = 0;
    if (eventlist && nevents > 0) {
        out_count = kevent_collect_events(wlh, eventlist, nevents);
    }
    kq_lock_release();
    return out_count;
}

int kevent_collect_events(uint64_t wlh, struct kevent_qos_s *events, int max_events) {
    int count = 0;
    for (int i = 0; i < MAX_KNOTES && count < max_events; i++) {
        struct knote *kn = &g_knotes[i];
        if (!kn->in_use || !kn->enabled || !kn->active || kn->wlh != wlh) continue;
        if (fd_filter(kn->filter)) {
            fd_event(kn, &events[count++]);
            fd_consume(kn);
            continue;
        }
        if (kn->filter == EVFILT_WORKLOOP) {
            /* XNU filt_wlprocess / kevent_id EXDEV: a thread-request event goes only to the bound servicer via dispatch or the park loop, never via a generic collect. Leave it active. */
            if (kn->ident == kn->wlh) continue;
            /* Sync-waiter knote: only the waiter itself may collect it. Anyone else leaves it active. */
            if (kn->ident != lsk_mach_thread_self()) continue;
            events[count].ident = kn->ident;
            events[count].filter = EVFILT_WORKLOOP;
            events[count].flags = (kn->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_EOF));
            events[count].qos = kn->qos;
            events[count].udata = kn->udata;
            events[count].fflags = kn->fflags;
            events[count].xflags = 0;
            events[count].data = 0;
            for (int k = 0; k < 4; k++) events[count].ext[k] = kn->ext[k];
            count++;
            kn->active = 0;
            if (kn->flags & EV_CLEAR) kn->fflags = 0;
            continue;
        }
        if (kn->filter == EVFILT_MACHPORT) {
            machport_build_event(kn, &events[count]);
            machport_consume(kn, &events[count++]);
            continue;
        }
        events[count].ident = kn->ident;
        events[count].filter = kn->filter;
        events[count].flags = (kn->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_EOF));
        events[count].qos = kn->qos;
        events[count].udata = kn->udata;
        events[count].fflags = kn->fflags;
        events[count].xflags = 0;
        events[count].data = kn->data ? kn->data : 1;
        for (int k = 0; k < 4; k++) events[count].ext[k] = kn->ext[k];
        count++;
        if (kn->filter == EVFILT_TIMER) {
            events[count - 1].data = 1;
            timer_consume(kn, lsk_mach_absolute_time());
            kevent_wake_poller();
            continue;
        }
        kn->active = 0;
        if (kn->flags & EV_DISPATCH) {
            kn->enabled = 0;
        }
        if (kn->flags & EV_ONESHOT) {
            kn->in_use = 0;
            kn->enabled = 0;
        }
    }
    return count;
}

int kevent_get_next_ready(uint64_t *out_wlh, struct kevent_qos_s *out_ev, int max_events, int *out_qos) {
    kq_lock_acquire();
    workq_lock();
    for (int i = 0; i < MAX_KNOTES; i++) {
        struct knote *kn = &g_knotes[i];
        if (!kn->in_use || !kn->enabled || !kn->active) continue;
        /* A zero handle is never a real workloop: no knote should carry
         * it (lsk_kevent_id rejects id 0), and dispatching one would hand
         * __pthread_wqthread a WORKLOOP task with wlh 0, which libdispatch
         * traps on in __dispatch_kq_poll (Invalid wlh). Skip it rather
         * than dispatching poison. */
        if (kn->wlh == 0) continue;
        /* XNU filt_wlprocess / kevent_id EXDEV: an owned workloop is drained by its owner, never by a servicer. */
        if (kevent_wl_owner_locked(kn->wlh) != 0) continue;
        if (workq_is_wlh_busy(kn->wlh)) continue;
        uint64_t wlh = kn->wlh;
        /* Claim the wlh before collecting, so a full busy table cannot strand already-consumed events. */
        if (!workq_set_wlh_busy(wlh, 1)) continue;
        *out_wlh = wlh;
        int count = 0;
        int qos = 4;

        /* Thread-request event first (XNU kqueue_process delivers it to the bound servicer). This is the fix for the Round 3 hang: the event must actually reach the worker. */
        struct knote *trk = knote_find(wlh, wlh, EVFILT_WORKLOOP);
        if (trk && trk->in_use && trk->enabled && trk->active && (trk->fflags & NOTE_WL_THREAD_REQUEST)) {
            if (count < max_events) {
                wl_build_thread_request_event(trk, &out_ev[count]);
                if (trk->qos) qos = trk->qos;
                count++;
                trk->active = 0;
                if (trk->flags & EV_CLEAR) trk->fflags = 0;
            }
        }

        for (int j = 0; j < MAX_KNOTES && count < max_events; j++) {
            struct knote *k = &g_knotes[j];
            if (!k->in_use || !k->enabled || !k->active || k->wlh != wlh) continue;
            /* Workloop knotes: the thread request was delivered above; sync-waiter knotes never go to a servicer. */
            if (k->filter == EVFILT_WORKLOOP) continue;
            if (fd_filter(k->filter)) {
                fd_event(k, &out_ev[count++]);
                if (k->qos) qos = k->qos;
                fd_consume(k);
                continue;
            }
            if (k->filter == EVFILT_MACHPORT) {
                machport_build_event(k, &out_ev[count]);
                if (k->qos) qos = k->qos;
                machport_consume(k, &out_ev[count++]);
                continue;
            }

            out_ev[count].ident = k->ident;
            out_ev[count].filter = k->filter;
            out_ev[count].flags = (k->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_EOF));
            out_ev[count].qos = k->qos;
            out_ev[count].udata = k->udata;
            out_ev[count].fflags = k->fflags;
            out_ev[count].xflags = 0;
            out_ev[count].data = k->data ? k->data : 1;
            for (int m = 0; m < 4; m++) out_ev[count].ext[m] = k->ext[m];
            if (k->qos) qos = k->qos;

            if (k->filter == EVFILT_TIMER) {
                out_ev[count++].data = 1;
                timer_consume(k, lsk_mach_absolute_time());
                kevent_wake_poller();
                continue;
            }
            k->active = 0;
            if (k->flags & EV_DISPATCH) {
                k->enabled = 0;
            }
            if (k->flags & EV_ONESHOT) {
                k->in_use = 0;
                k->enabled = 0;
            }
            count++;
        }
        if (count == 0) {
            /* Nothing deliverable (e.g. only a sync-waiter knote was active): release the claim and keep scanning. Reset *out_wlh: the caller dispatches on *out_wlh != 0, so leaving the claimed wlh behind would hand __pthread_wqthread a WORKLOOP task with nevents == 0, which libdispatch's __dispatch_workloop_worker_thread assumes never happens (its dispatch_assume BUG trap fires on an empty list). */
            workq_set_wlh_busy(wlh, 0);
            *out_wlh = 0;
            continue;
        }
        workq_unlock();
        kq_lock_release();
        if (out_qos) *out_qos = qos;
        return count;
    }
    workq_unlock();
    kq_lock_release();
    /* No work found: report no workloop, never a stale one. */
    *out_wlh = 0;
    return 0;
}

/* ---- General kqueue(2) fd engine (kq >= 0, epoll-backed) ----
 * Serves EVFILT_READ, EVFILT_WRITE, and EVFILT_USER on normal kqueue fds
 * returned by kqueue() / guarded_kqueue_np() (which are Linux epoll fds).
 * Used directly by kevent_qos(fd >= 0, ...) and exposed via lsk_kevent_kq /
 * lsk_kevent64_kq for kevent(2) / kevent64(2). */

struct darwin_kevent {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    uint64_t udata;
};
_Static_assert(sizeof(struct darwin_kevent) == 32u,
               "Darwin LP64 struct kevent is 32 bytes");

struct darwin_kevent64_s {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    uint64_t udata;
    uint64_t ext[2];
};
_Static_assert(sizeof(struct darwin_kevent64_s) == 48u,
               "Darwin LP64 struct kevent64_s is 48 bytes");

_Static_assert(sizeof(struct kevent_qos_s) == 72u,
               "Darwin LP64 struct kevent_qos_s is 72 bytes");

#define MAX_FD_KNOTES 256
#define KQ_ABI_KEVENT   0
#define KQ_ABI_KEVENT64 1
#define KQ_ABI_QOS      2

struct linux_inotify_event {
    int32_t  wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
};

/* Linux arm64 (asm-generic/stat.h) struct stat: 128 bytes. */
struct linux_stat_a64 {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime;
    int64_t  st_atime_nsec;
    int64_t  st_mtime;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime;
    int64_t  st_ctime_nsec;
    uint32_t __unused[2];
};
_Static_assert(sizeof(struct linux_stat_a64) == 128u,
               "Linux arm64 struct stat is 128 bytes");

struct linux_siginfo_chld {
    int32_t  si_signo;
    int32_t  si_errno;
    int32_t  si_code;
    int32_t  __pad0;
    int32_t  si_pid;
    uint32_t si_uid;
    int32_t  si_status;
    uint8_t  __rest[128 - 28];
};
_Static_assert(sizeof(struct linux_siginfo_chld) == 128u,
               "Linux siginfo_t is 128 bytes");

struct fd_knote {
    int in_use;
    int kq;                  /* a live fd alias of the kqueue, for epoll_ctl */
    int kqi;                 /* kqueue instance (1-based), 0 = keyed by raw kq fd */
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[4];
    int enabled;
    int active;
    int watch_fd;
    int armed;
    int regular_fd;
    uint64_t token;
    int timer_clk;           /* EVFILT_TIMER: Linux clock id backing watch_fd */
    int inotify_wd;          /* EVFILT_VNODE: inotify watch descriptor */
    int64_t vnode_last_size; /* EVFILT_VNODE: detect NOTE_EXTEND */
    uint64_t vnode_last_nlink; /* EVFILT_VNODE: detect NOTE_LINK */
    int hold_edge;           /* READ/WRITE: readiness withheld; edge-armed until it changes */
};

static struct fd_knote g_fd_knotes[MAX_FD_KNOTES];
static uint64_t g_fd_watch_gen;

/*
 * kqueue identity. dup/F_DUPFD aliases of one kqueue share one epoll
 * instance, so knotes are keyed by instance, not by fd number. Linux gives
 * every epoll file the same anonymous inode, so fstat cannot tell
 * instances apart. Each instance instead owns a marker eventfd registered
 * with events = 0; EPOLL_CTL_MOD of that marker through an fd succeeds only
 * when the fd refers to the same epoll instance.
 */
#define MAX_KQ_INSTS   64
#define MAX_KQ_ALIASES 8
#define KQ_MARKER_TAG  0xffffffffffffffffULL

struct kq_inst {
    int in_use;
    int marker;
    int naliases;
    int aliases[MAX_KQ_ALIASES];
};

static struct kq_inst g_kq_insts[MAX_KQ_INSTS];

static int kq_probe_marker(int kq, int marker) {
    struct epoll_event ev = { .events = 0, .data = KQ_MARKER_TAG };
    return sys4(SYS_epoll_ctl, kq, EPOLL_CTL_MOD, marker, (long)&ev) == 0;
}

#ifndef SYS_getdents64
#define SYS_getdents64 61
#endif
#define KQ_ALIAS_SCAN_LIMIT 4096

/* Mark the open fds below KQ_ALIAS_SCAN_LIMIT from /proc/self/fd, so an
 * alias search probes only open fds instead of ~4k mostly-closed numbers.
 * Returns 0 if the listing is unavailable; callers then probe every fd. */
static int kq_open_fd_bitmap(uint64_t *bits) {
    long dfd = sys4(SYS_openat, AT_FDCWD, (long)"/proc/self/fd", 0 /* O_RDONLY */ | 02000000 /* O_CLOEXEC */, 0);
    if (dfd < 0) return 0;
    for (int i = 0; i < KQ_ALIAS_SCAN_LIMIT / 64; i++) bits[i] = 0;
    _Alignas(8) char buf[1024];
    int ok = 1;
    for (;;) {
        long n = sys3(SYS_getdents64, dfd, (long)buf, sizeof(buf));
        if (n <= 0) { ok = n == 0; break; }
        for (long off = 0; off + 19 < n;) {
            uint16_t reclen = *(uint16_t *)(buf + off + 16);
            if (reclen == 0) { ok = 0; break; }
            const char *name = buf + off + 19;
            long fd = 0;
            int digits = 0;
            for (; *name >= '0' && *name <= '9' && fd < KQ_ALIAS_SCAN_LIMIT; name++, digits++)
                fd = fd * 10 + (*name - '0');
            if (digits && !*name && fd < KQ_ALIAS_SCAN_LIMIT && fd != dfd)
                bits[fd >> 6] |= 1ULL << (fd & 63);
            off += reclen;
        }
        if (!ok) break;
    }
    sys1(SYS_close, dfd);
    return ok;
}

static void kq_inst_add_alias(struct kq_inst *in, int kq) {
    if (in->naliases < MAX_KQ_ALIASES) in->aliases[in->naliases++] = kq;
}

static void kq_inst_drop_alias(struct kq_inst *in, int idx) {
    in->aliases[idx] = in->aliases[--in->naliases];
}

/* Returns the 1-based instance of kq, or 0 when kq is not an epoll fd. */
static int kq_inst_resolve_locked(int kq) {
    for (int i = 0; i < MAX_KQ_INSTS; i++) {
        struct kq_inst *in = &g_kq_insts[i];
        if (!in->in_use) continue;
        for (int a = 0; a < in->naliases; a++) {
            if (in->aliases[a] != kq) continue;
            if (kq_probe_marker(kq, in->marker)) return i + 1;
            kq_inst_drop_alias(in, a); /* fd reused behind our back */
            break;
        }
    }
    for (int i = 0; i < MAX_KQ_INSTS; i++) {
        struct kq_inst *in = &g_kq_insts[i];
        if (in->in_use && kq_probe_marker(kq, in->marker)) {
            kq_inst_add_alias(in, kq);
            return i + 1;
        }
    }
    for (int i = 0; i < MAX_KQ_INSTS; i++) {
        struct kq_inst *in = &g_kq_insts[i];
        if (in->in_use) continue;
        long m = sys2(SYS_eventfd2, 0, 0x80800 /* EFD_NONBLOCK | EFD_CLOEXEC */);
        if (m < 0) return 0;
        struct epoll_event ev = { .events = 0, .data = KQ_MARKER_TAG };
        if (sys4(SYS_epoll_ctl, kq, EPOLL_CTL_ADD, (int)m, (long)&ev) != 0) {
            sys1(SYS_close, (int)m);
            return 0;
        }
        in->in_use = 1;
        in->marker = (int)m;
        in->naliases = 0;
        kq_inst_add_alias(in, kq);
        return i + 1;
    }
    return 0;
}

static int fd_knote_on_kq(const struct fd_knote *kn, int kq, int kqi) {
    return kqi ? kn->kqi == kqi : (kn->kqi == 0 && kn->kq == kq);
}

static struct fd_knote *fd_knote_find(int kq, int kqi, uint64_t ident, int16_t filter) {
    for (int i = 0; i < MAX_FD_KNOTES; i++) {
        if (g_fd_knotes[i].in_use && fd_knote_on_kq(&g_fd_knotes[i], kq, kqi) &&
            g_fd_knotes[i].ident == ident && g_fd_knotes[i].filter == filter) {
            return &g_fd_knotes[i];
        }
    }
    return NULL;
}

static struct fd_knote *fd_knote_alloc(void) {
    for (int i = 0; i < MAX_FD_KNOTES; i++) {
        if (!g_fd_knotes[i].in_use) {
            uint8_t *p = (uint8_t *)&g_fd_knotes[i];
            for (size_t b = 0; b < sizeof(struct fd_knote); b++) p[b] = 0;
            g_fd_knotes[i].in_use = 1;
            g_fd_knotes[i].enabled = 1;
            g_fd_knotes[i].watch_fd = -1;
            g_fd_knotes[i].timer_clk = -1;
            g_fd_knotes[i].inotify_wd = -1;
            return &g_fd_knotes[i];
        }
    }
    return NULL;
}

static void fd_knote_disarm(struct fd_knote *kn) {
    if (kn->armed && kn->watch_fd >= 0) {
        sys4(SYS_epoll_ctl, kn->kq, EPOLL_CTL_DEL, kn->watch_fd, 0);
        kn->armed = 0;
    }
}

static void fd_knote_unwatch(struct fd_knote *kn) {
    fd_knote_disarm(kn);
    if (kn->watch_fd >= 0) {
        sys1(SYS_close, kn->watch_fd);
        kn->watch_fd = -1;
    }
    kn->regular_fd = 0;
    kn->timer_clk = -1;
    kn->inotify_wd = -1;
}

static void fd_knote_drop_on_close(struct fd_knote *fk) {
    if (fk->watch_fd >= 0) {
        sys1(SYS_close, fk->watch_fd);
        fk->watch_fd = -1;
    }
    fk->armed = 0;
    fk->regular_fd = 0;
    fk->timer_clk = -1;
    fk->inotify_wd = -1;
    fk->in_use = 0;
}

static void retire_kq_fd_watches(int fd) {
    for (int i = 0; i < MAX_KQ_INSTS; i++) {
        struct kq_inst *in = &g_kq_insts[i];
        if (!in->in_use) continue;
        for (int a = 0; a < in->naliases; a++) {
            if (in->aliases[a] != fd) continue;
            kq_inst_drop_alias(in, a);
            int kqi = i + 1;
            if (in->naliases == 0) {
                /* An alias we never saw in kevent (dup without use) may keep
                 * the epoll alive; find it before dropping the knotes. */
                int has_knotes = 0;
                for (int k = 0; k < MAX_FD_KNOTES && !has_knotes; k++)
                    has_knotes = g_fd_knotes[k].in_use && g_fd_knotes[k].kqi == kqi;
                uint64_t open_fds[KQ_ALIAS_SCAN_LIMIT / 64];
                int listed = has_knotes && kq_open_fd_bitmap(open_fds);
                for (int cand = 0; has_knotes && cand < KQ_ALIAS_SCAN_LIMIT; cand++) {
                    if (cand == fd || cand == in->marker) continue;
                    if (listed && !(open_fds[cand >> 6] & (1ULL << (cand & 63)))) continue;
                    if (kq_probe_marker(cand, in->marker)) {
                        kq_inst_add_alias(in, cand);
                        break;
                    }
                }
            }
            if (in->naliases > 0) {
                for (int k = 0; k < MAX_FD_KNOTES; k++) {
                    struct fd_knote *fk = &g_fd_knotes[k];
                    if (fk->in_use && fk->kqi == kqi && fk->kq == fd) fk->kq = in->aliases[0];
                }
            } else {
                for (int k = 0; k < MAX_FD_KNOTES; k++) {
                    struct fd_knote *fk = &g_fd_knotes[k];
                    if (fk->in_use && fk->kqi == kqi) fd_knote_drop_on_close(fk);
                }
                sys1(SYS_close, in->marker);
                in->marker = -1;
                in->in_use = 0;
            }
            break;
        }
    }
    for (int i = 0; i < MAX_FD_KNOTES; i++) {
        struct fd_knote *fk = &g_fd_knotes[i];
        if (!fk->in_use) continue;
        if (fk->kqi == 0 && fk->kq == fd) {
            fd_knote_drop_on_close(fk);
        } else if ((fd_filter(fk->filter) || fk->filter == EVFILT_VNODE) &&
                   fk->ident == (uint64_t)fd) {
            fd_knote_unwatch(fk);
            fk->in_use = 0;
        }
    }
}

static int kq_linux_errno(long r) {
    long e = r < 0 ? -r : r;
    if (e == 11)  return 35; /* EAGAIN */
    if (e == 36)  return 63; /* ENAMETOOLONG */
    if (e == 40)  return 62; /* ELOOP */
    if (e == 95)  return 45; /* ENOTSUP */
    if (e == 110) return 60; /* ETIMEDOUT */
    return (int)e;
}

static int fd_knote_epoll_register(struct fd_knote *kn, uint32_t mask) {
    kn->token = (++g_fd_watch_gen) * MAX_FD_KNOTES + (uint64_t)(kn - g_fd_knotes);
    struct epoll_event ev = {
        .events = mask,
        .data = kn->token,
    };
    int op = kn->armed ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    long r = sys4(SYS_epoll_ctl, kn->kq, op, kn->watch_fd, (long)&ev);
    if (r == -17 /* EEXIST */ && op == EPOLL_CTL_ADD) {
        r = sys4(SYS_epoll_ctl, kn->kq, EPOLL_CTL_MOD, kn->watch_fd, (long)&ev);
    } else if (r == -2 /* ENOENT */ && op == EPOLL_CTL_MOD) {
        r = sys4(SYS_epoll_ctl, kn->kq, EPOLL_CTL_ADD, kn->watch_fd, (long)&ev);
    }
    if (r >= 0) {
        kn->armed = 1;
        return 0;
    }
    return kq_linux_errno(r);
}

static int fd_knote_timer_validate(uint32_t fflags, int64_t data,
                                   int *out_clk, int *out_tfd_flags,
                                   struct linux_itimerspec *out_its,
                                   int *out_force_oneshot) {
    uint32_t unit_bits = fflags & (NOTE_SECONDS | NOTE_USECONDS | NOTE_NSECONDS | NOTE_MACHTIME);
    uint64_t unit_ns = 0;
    switch (unit_bits) {
    case 0:             unit_ns = 1000000ULL; break;    /* milliseconds */
    case NOTE_SECONDS:  unit_ns = 1000000000ULL; break;
    case NOTE_USECONDS: unit_ns = 1000ULL; break;
    case NOTE_NSECONDS: unit_ns = 1ULL; break;
    case NOTE_MACHTIME: unit_ns = 0; break;
    default: return 22; /* EINVAL: mutually exclusive units */
    }

    int is_abs = (fflags & NOTE_ABSOLUTE) != 0;
    int is_cont = (fflags & NOTE_MACH_CONTINUOUS_TIME) != 0;
    /* Wall-clock deadlines: CLOCK_REALTIME. Continuous intervals and Mach
     * deadlines keep counting through suspend: CLOCK_BOOTTIME. */
    int clk = (is_abs && unit_bits != NOTE_MACHTIME) ? 0 /* CLOCK_REALTIME */ :
              is_cont ? 7 /* CLOCK_BOOTTIME */ : 1 /* CLOCK_MONOTONIC */;
    struct linux_itimerspec its = { {0, 0}, {0, 0} };
    int tfd_flags = 0;
    int force_oneshot = 0;

    if (unit_bits == NOTE_MACHTIME && g_tb.denom == 0) {
        lsk_mach_timebase_info(&g_tb);
        if (g_tb.numer == 0 || g_tb.denom == 0) {
            g_tb.numer = 1;
            g_tb.denom = 1;
        }
    }

    if (is_abs) {
        uint64_t val = (uint64_t)data;
        uint64_t ns = 0;
        if (unit_bits == NOTE_MACHTIME) {
            uint64_t now_ticks = is_cont ? kevent_continuous_now() : lsk_mach_absolute_time();
            uint64_t delta_ticks = val > now_ticks ? val - now_ticks : 0;
            ns = timer_scale(delta_ticks, g_tb.numer, g_tb.denom);
            tfd_flags = 0;
        } else {
            if (__builtin_mul_overflow(val, unit_ns, &ns)) return 34; /* ERANGE */
            tfd_flags = LINUX_TFD_TIMER_ABSTIME;
        }
        its.it_value.tv_sec = (long)(ns / 1000000000ULL);
        its.it_value.tv_nsec = (long)(ns % 1000000000ULL);
        if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0)
            its.it_value.tv_nsec = 1;
        force_oneshot = 1;
    } else if (data <= 0) {
        its.it_value.tv_sec = 0;
        its.it_value.tv_nsec = 1;
        force_oneshot = 1;
    } else {
        uint64_t val = (uint64_t)data;
        uint64_t ns = 0;
        if (unit_bits == NOTE_MACHTIME) {
            ns = timer_scale(val, g_tb.numer, g_tb.denom);
        } else {
            if (__builtin_mul_overflow(val, unit_ns, &ns)) return 34; /* ERANGE */
        }
        if (ns == 0) ns = 1;
        its.it_value.tv_sec = (long)(ns / 1000000000ULL);
        its.it_value.tv_nsec = (long)(ns % 1000000000ULL);
    }

    if (out_clk) *out_clk = clk;
    if (out_tfd_flags) *out_tfd_flags = tfd_flags;
    if (out_its) *out_its = its;
    if (out_force_oneshot) *out_force_oneshot = force_oneshot;
    return 0;
}

static int fd_knote_timer_arm(struct fd_knote *kn) {
    if (!kn->enabled) {
        fd_knote_disarm(kn);
        if (kn->watch_fd >= 0) {
            struct linux_itimerspec zero = { {0, 0}, {0, 0} };
            sys4(SYS_timerfd_settime, kn->watch_fd, 0, (long)&zero, 0);
        }
        return 0;
    }
    int clk = 1, tfd_flags = 0, force_oneshot = 0;
    struct linux_itimerspec its;
    int verr = fd_knote_timer_validate(kn->fflags, kn->data, &clk, &tfd_flags, &its, &force_oneshot);
    if (verr) return verr;
    if (force_oneshot) kn->flags |= EV_ONESHOT;
    if (!(kn->flags & EV_ONESHOT)) its.it_interval = its.it_value;

    if (kn->watch_fd >= 0 && kn->timer_clk != clk)
        fd_knote_unwatch(kn);
    if (kn->watch_fd < 0) {
        long tfd = sys2(SYS_timerfd_create, clk, LINUX_TFD_NONBLOCK_CLOEXEC);
        if (tfd < 0 && clk == 7) tfd = sys2(SYS_timerfd_create, clk = 1, LINUX_TFD_NONBLOCK_CLOEXEC);
        if (tfd < 0) return kq_linux_errno(tfd);
        kn->watch_fd = (int)tfd;
        kn->timer_clk = clk;
        kn->armed = 0;
    }
    long sr = sys4(SYS_timerfd_settime, kn->watch_fd, tfd_flags, (long)&its, 0);
    if (sr < 0) {
        fd_knote_unwatch(kn);
        return kq_linux_errno(sr);
    }
    uint32_t mask = EPOLLIN | ((kn->flags & EV_CLEAR) ? EPOLLET : 0);
    int err = fd_knote_epoll_register(kn, mask);
    if (err) fd_knote_unwatch(kn);
    return err;
}

static void kq_fmt_proc_fd(int fd, char *buf, size_t cap) {
    const char *pfx = "/proc/self/fd/";
    size_t p = 0;
    while (pfx[p] && p < cap - 1) { buf[p] = pfx[p]; p++; }
    char digits[16];
    int d = 0;
    unsigned int v = (unsigned int)fd;
    if (v == 0) {
        digits[d++] = '0';
    } else {
        while (v > 0 && d < 16) {
            digits[d++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    while (d > 0 && p < cap - 1) buf[p++] = digits[--d];
    buf[p] = '\0';
}

static int fd_knote_vnode_arm(struct fd_knote *kn, int reinit_watch) {
    if (!kn->enabled) {
        fd_knote_disarm(kn);
        return 0;
    }
    if (kn->watch_fd < 0 || reinit_watch) {
        if (kn->ident > 0x7fffffffU) return 9; /* EBADF */
        struct linux_stat_a64 st;
        long sr = sys2(SYS_fstat, (int)kn->ident, (long)&st);
        if (sr < 0) return kq_linux_errno(sr);

        char proc_path[32];
        char target_path[512];
        kq_fmt_proc_fd((int)kn->ident, proc_path, sizeof(proc_path));
        long plen = sys4(SYS_readlinkat, AT_FDCWD, (long)proc_path,
                         (long)target_path, (long)(sizeof(target_path) - 1));
        if (plen <= 0 || target_path[0] != '/') return 22; /* EINVAL: non-vnode */
        target_path[plen] = '\0';
        if (plen >= 10) {
            const char *suf = " (deleted)";
            int is_del = 1;
            for (int k = 0; k < 10; k++) {
                if (target_path[plen - 10 + k] != suf[k]) { is_del = 0; break; }
            }
            if (is_del) return 22; /* EINVAL */
        }

        uint32_t in_mask = 0;
        /* Include IN_ATTRIB for NOTE_DELETE because Linux inotify only emits
         * IN_DELETE_SELF once all open fds close; unlink() on an open watched
         * file immediately fires IN_ATTRIB with st_nlink == 0. */
        if (kn->fflags & NOTE_DELETE) in_mask |= LINUX_IN_DELETE_SELF | LINUX_IN_ATTRIB;
        if (kn->fflags & NOTE_WRITE)
            in_mask |= LINUX_IN_MODIFY | LINUX_IN_CREATE | LINUX_IN_DELETE |
                       LINUX_IN_MOVED_FROM | LINUX_IN_MOVED_TO;
        if (kn->fflags & NOTE_EXTEND) in_mask |= LINUX_IN_MODIFY;
        if (kn->fflags & NOTE_ATTRIB) in_mask |= LINUX_IN_ATTRIB;
        if (kn->fflags & NOTE_LINK)   in_mask |= LINUX_IN_ATTRIB;
        if (kn->fflags & NOTE_RENAME) in_mask |= LINUX_IN_MOVE_SELF;
        if (kn->fflags & NOTE_REVOKE) in_mask |= LINUX_IN_UNMOUNT;
        if (in_mask == 0) in_mask = LINUX_IN_ATTRIB;

        long ifd = sys1(SYS_inotify_init1, LINUX_IN_NONBLOCK_CLOEXEC);
        if (ifd < 0) return kq_linux_errno(ifd);
        long wd = sys3(SYS_inotify_add_watch, ifd, (long)target_path, (long)in_mask);
        if (wd < 0) {
            sys1(SYS_close, ifd);
            return kq_linux_errno(wd);
        }
        if (kn->watch_fd >= 0) fd_knote_unwatch(kn);
        kn->watch_fd = (int)ifd;
        kn->inotify_wd = (int)wd;
        kn->vnode_last_size = st.st_size;
        kn->vnode_last_nlink = (uint64_t)st.st_nlink;
        kn->armed = 0;
    }
    uint32_t mask = EPOLLIN | ((kn->flags & EV_CLEAR) ? EPOLLET : 0);
    int err = fd_knote_epoll_register(kn, mask);
    if (err) fd_knote_unwatch(kn);
    return err;
}

static int fd_knote_proc_arm(struct fd_knote *kn) {
    if (!kn->enabled) {
        fd_knote_disarm(kn);
        return 0;
    }
    if (kn->watch_fd < 0) {
        if (kn->ident == 0 || kn->ident > 0x7fffffffU) return 3; /* ESRCH */
        int pid = (int)kn->ident;
        long pfd = sys2(SYS_pidfd_open, pid, LINUX_PIDFD_NONBLOCK);
        if (pfd == -3 /* -ESRCH */) return 3; /* ESRCH */
        if (pfd == -38 /* -ENOSYS */) {
            long kr = sys2(SYS_kill, pid, 0);
            if (kr == -3 /* -ESRCH */) return 3; /* ESRCH */
            return 45; /* ENOTSUP */
        }
        if (pfd < 0) return kq_linux_errno(pfd);
        kn->watch_fd = (int)pfd;
        kn->armed = 0;
    }
    uint32_t mask = EPOLLIN | ((kn->flags & EV_CLEAR) ? EPOLLET : 0);
    int err = fd_knote_epoll_register(kn, mask);
    if (err) fd_knote_unwatch(kn);
    return err;
}

static int fd_knote_arm(struct fd_knote *kn, int is_add) {
    if (kn->filter == EVFILT_TIMER) return fd_knote_timer_arm(kn);
    if (kn->filter == EVFILT_VNODE) return fd_knote_vnode_arm(kn, is_add);
    if (kn->filter == EVFILT_PROC)  return fd_knote_proc_arm(kn);
    if (kn->filter != EVFILT_READ && kn->filter != EVFILT_WRITE) return 0;
    if (!kn->enabled) {
        fd_knote_disarm(kn);
        return 0;
    }
    if (kn->regular_fd) {
        kn->active = 1;
        return 0;
    }
    if (kn->watch_fd < 0) {
        if (kn->ident > 0x7fffffffU) return 9; /* EBADF */
        long dup_fd = sys3(SYS_fcntl, kn->ident, 1030 /* F_DUPFD_CLOEXEC */, 0);
        if (dup_fd < 0) return (int)-dup_fd;
        kn->watch_fd = (int)dup_fd;
        kn->armed = 0;
    }
    uint32_t mask = (kn->filter == EVFILT_READ) ? (EPOLLIN | EPOLLRDHUP) : EPOLLOUT;
    if ((kn->flags & EV_CLEAR) || kn->hold_edge) mask |= EPOLLET;
    kn->token = (++g_fd_watch_gen) * MAX_FD_KNOTES + (uint64_t)(kn - g_fd_knotes);
    struct epoll_event ev = {
        .events = mask,
        .data = kn->token,
    };
    int op = kn->armed ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    long r = sys4(SYS_epoll_ctl, kn->kq, op, kn->watch_fd, (long)&ev);
    if (r == -17 /* EEXIST */ && op == EPOLL_CTL_ADD) {
        r = sys4(SYS_epoll_ctl, kn->kq, EPOLL_CTL_MOD, kn->watch_fd, (long)&ev);
    } else if (r == -2 /* ENOENT */ && op == EPOLL_CTL_MOD) {
        r = sys4(SYS_epoll_ctl, kn->kq, EPOLL_CTL_ADD, kn->watch_fd, (long)&ev);
    }
    if (r >= 0) {
        kn->armed = 1;
        return 0;
    }
    if (r == -1 /* EPERM: regular file or /dev/null */) {
        sys1(SYS_close, kn->watch_fd);
        kn->watch_fd = -1;
        kn->armed = 0;
        kn->regular_fd = 1;
        kn->active = 1;
        return 0;
    }
    fd_knote_unwatch(kn);
    if (r == -40 /* ELOOP */) return 62;
    return (int)-r;
}

static void user_knote_signal(struct fd_knote *kn) {
    if (kn->watch_fd < 0) return;
    uint64_t one = 1;
    sys3(SYS_write, kn->watch_fd, (long)&one, 8); /* EAGAIN: already signalled */
}

static void user_knote_drain(struct fd_knote *kn) {
    if (kn->watch_fd < 0) return;
    uint64_t v;
    sys3(SYS_read, kn->watch_fd, (long)&v, 8);
}

/* Back an EVFILT_USER knote with an eventfd in the kqueue's epoll set, so a
 * NOTE_TRIGGER from any thread or kq alias wakes a sleeping epoll_pwait.
 * The eventfd is signalled exactly while the knote is active. */
static void user_knote_sync(struct fd_knote *kn) {
    if (kn->watch_fd < 0) {
        long efd = sys2(SYS_eventfd2, 0, 0x80800 /* EFD_NONBLOCK | EFD_CLOEXEC */);
        if (efd < 0) return; /* fall back to delivery on the next kevent call */
        kn->watch_fd = (int)efd;
        kn->armed = 0;
        if (kn->active) user_knote_signal(kn);
    }
    if (!kn->enabled) {
        fd_knote_disarm(kn);
    } else if (!kn->armed) {
        if (fd_knote_epoll_register(kn, EPOLLIN) != 0) fd_knote_unwatch(kn);
    }
}

/* Linux socket errno -> Darwin, for EV_EOF fflags (errno.c is not linked
 * into every kevent build). */
static uint32_t kq_sock_errno_darwin(int e) {
    switch (e) {
    case 111: return 61; /* ECONNREFUSED */
    case 104: return 54; /* ECONNRESET */
    case 110: return 60; /* ETIMEDOUT */
    case 113: return 65; /* EHOSTUNREACH */
    case 101: return 51; /* ENETUNREACH */
    case 103: return 53; /* ECONNABORTED */
    case 100: return 50; /* ENETDOWN */
    case 112: return 64; /* EHOSTDOWN */
    default: return e > 0 && e < 35 ? (uint32_t)e : 0;
    }
}

/* XNU filt_soread/filt_sowrite copy so_error into fflags without clearing
 * it. Linux can only read SO_ERROR destructively, so the error read here is
 * kept per socket (fd + SO_COOKIE) and handed back by getsockopt(SO_ERROR)
 * (bsd_sock.c) to the application exactly once. */
#define KQ_SOERR_CAP 4096
static struct { uint64_t cookie; int err; } g_kq_soerr[KQ_SOERR_CAP];

static uint64_t kq_sock_cookie(int fd) {
    uint64_t cookie = 0;
    unsigned int len = sizeof(cookie);
    if (sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 57 /* SO_COOKIE */, (long)&cookie, (long)&len) < 0) return 0;
    return cookie;
}

static uint32_t kq_sock_error_fflags(int ident, int query_fd, int linux_err) {
    int err = 0;
    unsigned int len = sizeof(err);
    if (linux_err &&
        sys5(SYS_getsockopt, query_fd, 1 /* SOL_SOCKET */, 4 /* SO_ERROR */, (long)&err, (long)&len) == 0 && err > 0) {
        if (ident >= 0 && ident < KQ_SOERR_CAP) {
            g_kq_soerr[ident].err = err;
            __atomic_store_n(&g_kq_soerr[ident].cookie, kq_sock_cookie(query_fd), __ATOMIC_RELEASE);
        }
        return kq_sock_errno_darwin(err);
    }
    /* Already consumed by an earlier report and still owed: XNU repeats
     * so_error on every EOF report until the application reads it. */
    if (ident < 0 || ident >= KQ_SOERR_CAP || !__atomic_load_n(&g_kq_soerr[ident].cookie, __ATOMIC_ACQUIRE)) return 0;
    uint64_t want = __atomic_load_n(&g_kq_soerr[ident].cookie, __ATOMIC_ACQUIRE);
    return want == kq_sock_cookie(query_fd) ? kq_sock_errno_darwin(g_kq_soerr[ident].err) : 0;
}

/* Linux errno consumed by a kevent for this socket, or 0. Clears it. */
int lsk_kevent_take_sock_error(int fd) {
    if (fd < 0 || fd >= KQ_SOERR_CAP || !__atomic_load_n(&g_kq_soerr[fd].cookie, __ATOMIC_ACQUIRE)) return 0;
    uint64_t cookie = kq_sock_cookie(fd);
    uint64_t want = __atomic_exchange_n(&g_kq_soerr[fd].cookie, 0, __ATOMIC_ACQ_REL);
    return cookie && cookie == want ? g_kq_soerr[fd].err : 0;
}

/* XNU soreceive returns a pending so_error once the receive buffer is
 * drained. When a kevent consumed it from Linux first, the socket's next
 * read sees EOF (0) or ENOTCONN instead: hand the owed error back there, so
 * a reset is not mistaken for a clean close. `ret` is the Linux result. */
long lsk_kevent_owed_recv_error(int fd, long ret) {
    if ((ret != 0 && ret != -107 /* ENOTCONN */) || fd < 0 || fd >= KQ_SOERR_CAP ||
        !__atomic_load_n(&g_kq_soerr[fd].cookie, __ATOMIC_RELAXED))
        return ret;
    int err = lsk_kevent_take_sock_error(fd);
    return err ? -(long)err : ret;
}

static int kq_is_tcp_stream(int fd) {
    int value;
    unsigned int size = sizeof(value);
    if (sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 38 /* SO_PROTOCOL */, (long)&value, (long)&size) ||
        value != 6 /* IPPROTO_TCP */) return 0;
    return !sys5(SYS_getsockopt, fd, 1, 3 /* SO_TYPE */, (long)&value, (long)&size) && value == 1 /* SOCK_STREAM */;
}

static int64_t fd_knote_available_bytes(int fd, int16_t filter, int eof) {
    if (filter == EVFILT_READ) {
        int avail = 0;
        if (sys3(SYS_ioctl, fd, LINUX_FIONREAD, (long)&avail) == 0) {
            if (avail > 0) return (int64_t)avail;
            return eof ? 0 : 1;
        }
        return eof ? 0 : 1;
    }
    if (filter == EVFILT_WRITE) {
        if (eof) return 0;
        int sndbuf = 0;
        unsigned int optlen = sizeof(sndbuf);
        if (sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 7 /* SO_SNDBUF */,
                 (long)&sndbuf, (long)&optlen) == 0 &&
            optlen == sizeof(sndbuf) && sndbuf > 0) {
            int64_t cap = (int64_t)(sndbuf / 2);
            if (cap < 4096) cap = sndbuf;
            int outq = 0;
            if (sys3(SYS_ioctl, fd, LINUX_TIOCOUTQ, (long)&outq) == 0 && outq >= 0) {
                int64_t avail = cap - (int64_t)outq;
                if (avail <= 0 && (int64_t)sndbuf > (int64_t)outq)
                    avail = (int64_t)sndbuf - (int64_t)outq;
                return avail > 0 ? avail : 1;
            }
            return cap;
        }
        long pipe_sz = sys3(SYS_fcntl, fd, LINUX_F_GETPIPE_SZ, 0);
        if (pipe_sz > 0) {
            int used = 0;
            if (sys3(SYS_ioctl, fd, LINUX_FIONREAD, (long)&used) == 0 && used >= 0 && pipe_sz > used)
                return (int64_t)(pipe_sz - used);
            return 1;
        }
        return 1;
    }
    return 0;
}

static void kq_read_change(const void *list, int idx, int abi, struct kevent_qos_s *out) {
    uint8_t *p = (uint8_t *)out;
    for (size_t b = 0; b < sizeof(*out); b++) p[b] = 0;
    if (abi == KQ_ABI_KEVENT) {
        const struct darwin_kevent *k = &((const struct darwin_kevent *)list)[idx];
        out->ident = k->ident;
        out->filter = k->filter;
        out->flags = k->flags;
        out->fflags = k->fflags;
        out->data = k->data;
        out->udata = k->udata;
    } else if (abi == KQ_ABI_KEVENT64) {
        const struct darwin_kevent64_s *k = &((const struct darwin_kevent64_s *)list)[idx];
        out->ident = k->ident;
        out->filter = k->filter;
        out->flags = k->flags;
        out->fflags = k->fflags;
        out->data = k->data;
        out->udata = k->udata;
        out->ext[0] = k->ext[0];
        out->ext[1] = k->ext[1];
    } else {
        *out = ((const struct kevent_qos_s *)list)[idx];
    }
}

static void kq_write_event(void *list, int idx, int abi, const struct kevent_qos_s *ev) {
    if (abi == KQ_ABI_KEVENT) {
        struct darwin_kevent *k = &((struct darwin_kevent *)list)[idx];
        k->ident = ev->ident;
        k->filter = ev->filter;
        k->flags = ev->flags;
        k->fflags = ev->fflags;
        k->data = ev->data;
        k->udata = ev->udata;
    } else if (abi == KQ_ABI_KEVENT64) {
        struct darwin_kevent64_s *k = &((struct darwin_kevent64_s *)list)[idx];
        k->ident = ev->ident;
        k->filter = ev->filter;
        k->flags = ev->flags;
        k->fflags = ev->fflags;
        k->data = ev->data;
        k->udata = ev->udata;
        k->ext[0] = ev->ext[0];
        k->ext[1] = ev->ext[1];
    } else {
        ((struct kevent_qos_s *)list)[idx] = *ev;
    }
}

static int kq_apply_fd_change_locked(int kq, int kqi, const struct kevent_qos_s *ch) {
    if (ch->filter != EVFILT_READ && ch->filter != EVFILT_WRITE &&
        ch->filter != EVFILT_USER && ch->filter != EVFILT_TIMER &&
        ch->filter != EVFILT_VNODE && ch->filter != EVFILT_PROC)
        return 22; /* EINVAL */

    if ((ch->flags & EV_DELETE) && !(ch->flags & EV_ADD)) {
        struct fd_knote *kn = fd_knote_find(kq, kqi, ch->ident, ch->filter);
        if (!kn) return 2; /* ENOENT */
        kn->kq = kq;
        fd_knote_unwatch(kn);
        kn->in_use = 0;
        return 0;
    }

    if ((ch->flags & EV_ADD) || (ch->filter == EVFILT_USER && (ch->fflags & 0x01000000))) {
        if (ch->filter == EVFILT_TIMER) {
            int verr = fd_knote_timer_validate(ch->fflags, ch->data, NULL, NULL, NULL, NULL);
            if (verr) return verr;
        }
        struct fd_knote *kn = fd_knote_find(kq, kqi, ch->ident, ch->filter);
        int created = 0;
        if (!kn) {
            if (!(ch->flags & EV_ADD)) return 2; /* ENOENT */
            kn = fd_knote_alloc();
            if (!kn) return 12; /* ENOMEM */
            kn->kqi = kqi;
            kn->ident = ch->ident;
            kn->filter = ch->filter;
            kn->enabled = 1;
            created = 1;
        }
        kn->kq = kq;
        /* XNU keeps an existing EVFILT_USER knote's EV_CLEAR/ONESHOT/DISPATCH
         * when it is re-added or triggered (mio triggers with EV_ADD). */
        if (created || ch->filter != EVFILT_USER)
            kn->flags = (uint16_t)(ch->flags & ~EV_SYSFLAGS);
        kn->qos = ch->qos;
        if (created || (ch->flags & EV_ADD)) kn->udata = ch->udata;
        if (ch->filter == EVFILT_USER) {
            uint32_t ctrl = ch->fflags & 0xc0000000u; /* NOTE_FFCTRLMASK */
            uint32_t data_bits = ch->fflags & 0x00ffffffu;
            if (ctrl == 0xc0000000u /* NOTE_FFCOPY */) kn->fflags = data_bits;
            else if (ctrl == 0x80000000u /* NOTE_FFOR */) kn->fflags |= data_bits;
            else if (ctrl == 0x40000000u /* NOTE_FFAND */) kn->fflags &= data_bits;
            if ((ch->fflags & 0x01000000u /* NOTE_TRIGGER */) && !kn->active) {
                kn->active = 1;
                user_knote_signal(kn);
            }
        } else {
            kn->fflags = ch->fflags;
        }
        kn->data = ch->data;
        kn->hold_edge = 0;
        for (int k = 0; k < 4; k++) kn->ext[k] = ch->ext[k];
        if (ch->flags & EV_DISABLE) kn->enabled = 0;
        if (ch->flags & EV_ENABLE) kn->enabled = 1;

        if (kn->filter != EVFILT_USER) {
            int err = fd_knote_arm(kn, 1);
            if (err) {
                if (created) kn->in_use = 0;
                return err;
            }
        } else if (kqi) {
            user_knote_sync(kn);
        }
        return 0;
    }

    if (ch->flags & (EV_ENABLE | EV_DISABLE)) {
        struct fd_knote *kn = fd_knote_find(kq, kqi, ch->ident, ch->filter);
        if (!kn) return 2; /* ENOENT */
        kn->kq = kq;
        if (ch->flags & EV_DISABLE) kn->enabled = 0;
        if (ch->flags & EV_ENABLE) kn->enabled = 1;
        if (kn->filter != EVFILT_USER) {
            return fd_knote_arm(kn, 0);
        }
        if (kqi) user_knote_sync(kn);
        return 0;
    }

    return 0;
}

static int kq_collect_ready_locked(int kq, int kqi, void *eventlist, int out_count,
                                   int nevents, int abi) {
    for (int i = 0; i < MAX_FD_KNOTES && out_count < nevents; i++) {
        struct fd_knote *kn = &g_fd_knotes[i];
        if (!kn->in_use || !kn->enabled || !fd_knote_on_kq(kn, kq, kqi) || !kn->active) continue;
        if (kn->filter != EVFILT_USER && !kn->regular_fd) continue;

        struct kevent_qos_s ev = {0};
        ev.ident = kn->ident;
        ev.filter = kn->filter;
        ev.flags = (uint16_t)(kn->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH));
        ev.qos = kn->qos;
        ev.fflags = (kn->filter == EVFILT_USER) ? (kn->fflags & 0x00ffffffu) : 0;
        ev.data = kn->regular_fd ? 1 : 0;
        ev.udata = kn->udata;
        for (int k = 0; k < 4; k++) ev.ext[k] = kn->ext[k];
        kq_write_event(eventlist, out_count++, abi, &ev);

        if (kn->flags & EV_ONESHOT) {
            fd_knote_unwatch(kn);
            kn->in_use = 0;
            continue;
        }
        if (kn->filter == EVFILT_USER && (kn->flags & EV_CLEAR)) {
            kn->active = 0;
            kn->fflags = 0;
            user_knote_drain(kn);
        }
        if (kn->flags & EV_DISPATCH) {
            kn->enabled = 0;
            if (kn->filter == EVFILT_USER) fd_knote_disarm(kn);
        }
    }
    return out_count;
}

static int kq_kevent_common(int kq, const void *changelist, int nchanges,
                            void *eventlist, int nevents, unsigned int flags,
                            const void *timeout, int abi) {
    if (kq < 0) {
        set_errno(9 /* EBADF */);
        return -1;
    }
    if (nchanges < 0 || nevents < 0) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    if ((nchanges > 0 && !changelist) || (nevents > 0 && !eventlist)) {
        set_errno(14 /* EFAULT */);
        return -1;
    }
    if (sys3(SYS_fcntl, kq, 1 /* F_GETFD */, 0) < 0) {
        set_errno(9 /* EBADF */);
        return -1;
    }

    int timeout_ms = -1;
    if (flags & KEVENT_FLAG_IMMEDIATE) {
        timeout_ms = 0;
    } else if (timeout) {
        const struct timespec *ts = (const struct timespec *)timeout;
        if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) {
            set_errno(22 /* EINVAL */);
            return -1;
        }
        if (ts->tv_sec == 0 && ts->tv_nsec == 0) {
            timeout_ms = 0;
        } else {
            int64_t ms = (int64_t)ts->tv_sec * 1000 + ((int64_t)ts->tv_nsec + 999999) / 1000000;
            if (ms > 0x7fffffff) ms = 0x7fffffff;
            timeout_ms = (int)ms;
        }
    }

    int out_count = 0;
    kq_lock_acquire();
    int kqi = kq_inst_resolve_locked(kq);

    for (int i = 0; i < nchanges; i++) {
        struct kevent_qos_s ch;
        kq_read_change(changelist, i, abi, &ch);
        int err = kq_apply_fd_change_locked(kq, kqi, &ch);
        if ((ch.flags & EV_RECEIPT) || err != 0) {
            if (eventlist && out_count < nevents) {
                struct kevent_qos_s rec = ch;
                rec.flags = (uint16_t)((ch.flags & ~EV_SYSFLAGS) | EV_ERROR);
                rec.data = err;
                kq_write_event(eventlist, out_count++, abi, &rec);
            } else if (err != 0) {
                kq_lock_release();
                set_errno(err);
                return -1;
            }
        }
    }

    if ((flags & KEVENT_FLAG_ERROR_EVENTS) || nevents == 0 || out_count > 0) {
        kq_lock_release();
        return out_count;
    }

    /* Collect immediately-ready EVFILT_USER and regular-file knotes. */
    out_count = kq_collect_ready_locked(kq, kqi, eventlist, out_count, nevents, abi);

    if (out_count >= nevents) {
        kq_lock_release();
        return out_count;
    }

    int max_ep = nevents - out_count;
    if (max_ep > 64) max_ep = 64;
    int wait_ms = out_count > 0 ? 0 : timeout_ms;
    int collected_before_wait = out_count;
    struct kq_timespec_ns { long sec, nsec; } wait_start = {0, 0};
    if (wait_ms > 0) sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&wait_start);
    kq_lock_release();

    struct epoll_event ep_ev[64];
    int withheld = 0;
wait_again:
    withheld = 0;
    /* A park signal (thread_suspend) is invisible on XNU: restart with the
     * remaining time instead of reporting EINTR. */
    struct kq_timespec_ns kq_t0 = {0, 0};
    if (wait_ms > 0) sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&kq_t0);
    long n;
    for (int left = wait_ms;;) {
        n = sys6(SYS_epoll_pwait, kq, (long)ep_ev, max_ep, left, 0, 8);
#ifdef KEVENT_HOST_TEST
        if (n == -1) n = -errno;
#endif
        if (n != -4 /* EINTR */) break;
        if (wait_ms > 0) {
            struct kq_timespec_ns now = {0, 0};
            sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&now);
            long spent = (now.sec - kq_t0.sec) * 1000 + (now.nsec - kq_t0.nsec) / 1000000;
            left = spent >= wait_ms ? 0 : wait_ms - (int)spent;
        }
    }
    if (n < 0) {
        if (out_count > 0) return out_count;
        /* Linux returns EINVAL when kq is not an epoll fd; Darwin returns EBADF.
         * EINTR (4), EBADF (9), ENOMEM (12), and EFAULT (14) match on Linux/Darwin. */
        int d_err;
        if (n == -22 || n == -9) d_err = 9;       /* EBADF */
        else if (n == -4) d_err = 4;              /* EINTR */
        else if (n == -12) d_err = 12;            /* ENOMEM */
        else if (n == -14) d_err = 14;            /* EFAULT */
        else d_err = 22;                          /* EINVAL */
        set_errno(d_err);
        return -1;
    }

    kq_lock_acquire();
    int user_woke = 0;
    for (long i = 0; i < n && out_count < nevents; i++) {
        uint64_t tok = ep_ev[i].data;
        uint32_t evmask = ep_ev[i].events;
        if (tok == KQ_MARKER_TAG) continue;
        struct fd_knote *kn = &g_fd_knotes[tok % MAX_FD_KNOTES];
        if (!kn->in_use || !kn->enabled || !fd_knote_on_kq(kn, kq, kqi) || kn->token != tok) continue;
        if (kn->filter == EVFILT_USER) {
            /* Wake only; delivery happens in kq_collect_ready_locked. */
            if (kn->active) user_woke = 1;
            else user_knote_drain(kn);
            continue;
        }

        struct kevent_qos_s ev = {0};
        ev.ident = kn->ident;
        ev.filter = kn->filter;
        ev.flags = (uint16_t)(kn->flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH));
        ev.qos = kn->qos;
        ev.udata = kn->udata;
        for (int k = 0; k < 4; k++) ev.ext[k] = kn->ext[k];

        if (kn->filter == EVFILT_TIMER) {
            uint64_t exp = 0;
            long rn = sys3(SYS_read, kn->watch_fd, (long)&exp, (long)sizeof(exp));
            if (rn < 0 && exp == 0) {
                if (rn == -11 /* -EAGAIN */) continue;
                exp = 1;
            }
            ev.fflags = 0;
            ev.data = (int64_t)(exp ? exp : 1);
            kq_write_event(eventlist, out_count++, abi, &ev);
            if (kn->flags & EV_ONESHOT) {
                fd_knote_unwatch(kn);
                kn->in_use = 0;
            } else if (kn->flags & EV_DISPATCH) {
                kn->enabled = 0;
                fd_knote_disarm(kn);
                if (kn->watch_fd >= 0) {
                    struct linux_itimerspec zero = { {0, 0}, {0, 0} };
                    sys4(SYS_timerfd_settime, kn->watch_fd, 0, (long)&zero, 0);
                }
            }
            continue;
        }

        if (kn->filter == EVFILT_VNODE) {
            uint32_t combined = 0;
            for (;;) {
                uint8_t ibuf[512] __attribute__((aligned(8)));
                long rn = sys3(SYS_read, kn->watch_fd, (long)ibuf, (long)sizeof(ibuf));
                if (rn <= 0) break;
                long off = 0;
                while (off + (long)sizeof(struct linux_inotify_event) <= rn) {
                    struct linux_inotify_event iev;
                    const uint8_t *src = ibuf + off;
                    uint8_t *dst = (uint8_t *)&iev;
                    for (size_t b = 0; b < sizeof(iev); b++) dst[b] = src[b];
                    combined |= iev.mask;
                    off += (long)sizeof(struct linux_inotify_event) + (long)iev.len;
                }
            }
            uint32_t matched = 0;
            if ((kn->fflags & NOTE_DELETE) && (combined & LINUX_IN_DELETE_SELF))
                matched |= NOTE_DELETE;
            if ((kn->fflags & NOTE_WRITE) &&
                (combined & (LINUX_IN_MODIFY | LINUX_IN_CREATE | LINUX_IN_DELETE |
                             LINUX_IN_MOVED_FROM | LINUX_IN_MOVED_TO)))
                matched |= NOTE_WRITE;
            if ((kn->fflags & NOTE_ATTRIB) && (combined & LINUX_IN_ATTRIB))
                matched |= NOTE_ATTRIB;
            if ((kn->fflags & NOTE_RENAME) && (combined & LINUX_IN_MOVE_SELF))
                matched |= NOTE_RENAME;
            if ((kn->fflags & NOTE_REVOKE) && (combined & LINUX_IN_UNMOUNT))
                matched |= NOTE_REVOKE;
            if ((kn->fflags & (NOTE_EXTEND | NOTE_LINK | NOTE_DELETE)) &&
                (combined & (LINUX_IN_MODIFY | LINUX_IN_ATTRIB))) {
                struct linux_stat_a64 st;
                if (sys2(SYS_fstat, (int)kn->ident, (long)&st) == 0) {
                    if ((kn->fflags & NOTE_EXTEND) && (combined & LINUX_IN_MODIFY) &&
                        st.st_size > kn->vnode_last_size) {
                        matched |= NOTE_EXTEND;
                    }
                    kn->vnode_last_size = st.st_size;
                    if ((kn->fflags & NOTE_LINK) && (combined & LINUX_IN_ATTRIB) &&
                        (uint64_t)st.st_nlink != kn->vnode_last_nlink) {
                        matched |= NOTE_LINK;
                    }
                    if ((kn->fflags & NOTE_DELETE) && (combined & LINUX_IN_ATTRIB) &&
                        st.st_nlink == 0) {
                        matched |= NOTE_DELETE;
                    }
                    kn->vnode_last_nlink = (uint64_t)st.st_nlink;
                }
            }
            if (matched == 0) continue;
            ev.fflags = matched;
            ev.data = 0;
            kq_write_event(eventlist, out_count++, abi, &ev);
            if (kn->flags & EV_ONESHOT) {
                fd_knote_unwatch(kn);
                kn->in_use = 0;
            } else if (kn->flags & EV_DISPATCH) {
                kn->enabled = 0;
                fd_knote_disarm(kn);
            }
            continue;
        }

        if (kn->filter == EVFILT_PROC) {
            int64_t status = 0;
            if (kn->fflags & NOTE_EXITSTATUS) {
                struct linux_siginfo_chld si;
                uint8_t *p = (uint8_t *)&si;
                for (size_t b = 0; b < sizeof(si); b++) p[b] = 0;
                long wr = sys5(SYS_waitid, LINUX_P_PIDFD, kn->watch_fd, (long)&si,
                               LINUX_WEXITED | LINUX_WNOWAIT | LINUX_WNOHANG, 0);
                if (wr == 0 && si.si_pid != 0) {
                    if (si.si_code == 1 /* CLD_EXITED */) {
                        status = (int64_t)((si.si_status & 0xff) << 8);
                    } else if (si.si_code == 2 /* CLD_KILLED */) {
                        status = (int64_t)(si.si_status & 0x7f);
                    } else if (si.si_code == 3 /* CLD_DUMPED */) {
                        status = (int64_t)((si.si_status & 0x7f) | 0x80);
                    }
                }
            }
            ev.flags |= EV_EOF;
            ev.fflags = kn->fflags & (NOTE_EXIT | NOTE_EXITSTATUS);
            if (!(ev.fflags & NOTE_EXIT)) ev.fflags |= NOTE_EXIT;
            ev.data = status;
            kq_write_event(eventlist, out_count++, abi, &ev);
            /* XNU EVFILT_PROC NOTE_EXIT is terminal. */
            fd_knote_unwatch(kn);
            kn->in_use = 0;
            continue;
        }

        int eof = ((evmask & EPOLLHUP) != 0) ||
                  (kn->filter == EVFILT_READ && (evmask & EPOLLRDHUP) != 0) ||
                  (kn->filter == EVFILT_WRITE && (evmask & EPOLLERR) != 0);
        int query_fd = kn->watch_fd >= 0 ? kn->watch_fd : (int)kn->ident;
        /* tcp_poll reports bare HUP on a TCP socket that never connected;
         * XNU raises EOF only once receive is shut down. A refusal or reset
         * also carries ERR, a real shutdown RDHUP. */
        int withhold = (evmask & ~(uint32_t)EPOLLOUT) == EPOLLHUP && kq_is_tcp_stream(query_fd);
        ev.fflags = 0;
        if (!withhold && eof) ev.fflags = kq_sock_error_fflags((int)kn->ident, query_fd, !!(evmask & EPOLLERR));
        if (eof && !withhold) ev.flags |= EV_EOF;
        ev.data = fd_knote_available_bytes(query_fd, kn->filter, eof && !withhold);
        /* XNU filt_soread: NOTE_LOWAT makes data >= kn_sdata the read
         * condition (EOF and errors still fire). */
        if (!withhold && !eof && kn->filter == EVFILT_READ && (kn->fflags & 0x1 /* NOTE_LOWAT */) &&
            kn->data > 1 && ev.data < kn->data)
            withhold = 1;
        if (withhold) {
            /* Level epoll would report the same state again at once: wait
             * for the next readiness change instead. */
            if (!kn->hold_edge) {
                kn->hold_edge = 1;
                fd_knote_arm(kn, 0);
            }
            withheld++;
            continue;
        }
        if (kn->hold_edge) {
            kn->hold_edge = 0;
            if (!(kn->flags & (EV_ONESHOT | EV_DISPATCH))) fd_knote_arm(kn, 0);
        }
        if (nt_on()) nt_wake((int)kn->ident, kn->filter, (ev.flags & EV_EOF) != 0, ev.fflags);
        kq_write_event(eventlist, out_count++, abi, &ev);

        if (kn->flags & EV_ONESHOT) {
            fd_knote_unwatch(kn);
            kn->in_use = 0;
        } else if (kn->flags & EV_DISPATCH) {
            kn->enabled = 0;
            fd_knote_disarm(kn);
        }
    }
    if (user_woke && collected_before_wait == 0 && out_count < nevents)
        out_count = kq_collect_ready_locked(kq, kqi, eventlist, out_count, nevents, abi);
    kq_lock_release();
    if (out_count == 0 && withheld && wait_ms != 0) {
        /* Every ready knote was withheld: keep waiting out the caller's timeout. */
        if (wait_ms > 0) {
            struct kq_timespec_ns now = {0, 0};
            sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, (long)&now);
            long spent = (now.sec - wait_start.sec) * 1000 + (now.nsec - wait_start.nsec) / 1000000;
            if (spent >= timeout_ms) return 0;
            wait_ms = timeout_ms - (int)spent;
        }
        goto wait_again;
    }
    return out_count;
}

int lsk_kevent_kq(int kq, const void *changelist, int nchanges,
                  void *eventlist, int nevents, const void *timeout) {
    return kq_kevent_common(kq, changelist, nchanges, eventlist, nevents,
                            0, timeout, KQ_ABI_KEVENT);
}

int lsk_kevent64_kq(int kq, const void *changelist, int nchanges,
                    void *eventlist, int nevents, unsigned int flags,
                    const void *timeout) {
    return kq_kevent_common(kq, changelist, nchanges, eventlist, nevents,
                            flags, timeout, KQ_ABI_KEVENT64);
}

int lsk_kevent_qos(int fd, const void *changelist, int nchanges,
                   void *eventlist, int nevents,
                   void *data_out, size_t *data_available, unsigned int flags) __asm__("_kevent_qos");
int lsk_kevent_qos(int fd, const void *changelist, int nchanges,
                   void *eventlist, int nevents,
                   void *data_out, size_t *data_available, unsigned int flags) {
    (void)data_out;
    if (data_available) *data_available = 0;

    if (fd == -1) {
        return kevent_apply_changes(DISPATCH_WLH_ANON,
                                    (const struct kevent_qos_s *)changelist, nchanges,
                                    (struct kevent_qos_s *)eventlist, nevents, flags);
    }
    if (fd < -1) {
        set_errno(9 /* EBADF */);
        return -1;
    }
    return kq_kevent_common(fd, changelist, nchanges, eventlist, nevents,
                            flags, NULL, KQ_ABI_QOS);
}

int lsk_kevent_id(uint64_t id, const void *changelist, int nchanges,
                  void *eventlist, int nevents,
                  void *data_out, size_t *data_available, unsigned int flags) __asm__("_kevent_id");
int lsk_kevent_id(uint64_t id, const void *changelist, int nchanges,
                  void *eventlist, int nevents,
                  void *data_out, size_t *data_available, unsigned int flags) {
    (void)data_out;
    if (data_available) *data_available = 0;

    if (id == 0) {
        /* XNU kevent_id requires a valid dynamic workloop id (an id of 0
         * is not a workloop). Accepting 0 would create knotes with wlh 0,
         * which kevent_get_next_ready would hand to __pthread_wqthread as
         * a WORKLOOP task with wlh 0; libdispatch then calls
         * __dispatch_kq_poll with wlh 0 and traps (BUG IN LIBDISPATCH:
         * Invalid wlh). Reject it here, at the boundary. */
        set_errno(22 /* EINVAL */);
        return -1;
    }

    return kevent_apply_changes(id,
                                (const struct kevent_qos_s *)changelist, nchanges,
                                (struct kevent_qos_s *)eventlist, nevents, flags);
}
