/*
 * kevent_filters_wave13_test.c - Host CTS tests for Wave 13 ordinary kqueue(2)
 * filters in libsystem_kernel/src/kevent.c:
 *   - EVFILT_TIMER (-7): relative ms/us/ns/s periodic & EV_ONESHOT, zero-period
 *     clamp, NOTE_ABSOLUTE, EV_DISABLE/EV_ENABLE/EV_DELETE, invalid unit bits
 *     (EINVAL=22), overflow (ERANGE=34), zero timerfd leak on close(kq).
 *   - EVFILT_VNODE (-4): NOTE_WRITE + NOTE_EXTEND on append, NOTE_WRITE without
 *     NOTE_EXTEND on in-place overwrite, NOTE_ATTRIB on fchmod, NOTE_RENAME on
 *     rename, NOTE_DELETE on unlink, non-vnode fd (pipe -> EINVAL=22), zero
 *     inotify fd leak on close(fd) and close(kq).
 *   - EVFILT_PROC (-5): forked child NOTE_EXIT | NOTE_EXITSTATUS with exit code,
 *     non-existent pid (ESRCH=3), EV_DELETE before exit, zero pidfd leak.
 */
#define _GNU_SOURCE
#define KEVENT_HOST_TEST 1

#include <asm/unistd.h>
#include "linux.h"

/* Translate aarch64 syscall numbers used by kevent.c's Wave 13 filters to the
 * host x86_64 kernel while preserving raw negative -errno return semantics. */
struct wave13_x86_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    int64_t  st_atime;
    int64_t  st_atime_nsec;
    int64_t  st_mtime;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime;
    int64_t  st_ctime_nsec;
    int64_t  __unused[3];
};

struct wave13_a64_stat {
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

static inline long wave13_kq_sys6(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    switch (n) {
    case 26: /* SYS_inotify_init1 */
        r = syscall(__NR_inotify_init1, (int)a);
        return r < 0 ? -(long)errno : r;
    case 27: /* SYS_inotify_add_watch */
        r = syscall(__NR_inotify_add_watch, (int)a, (const char *)b, (uint32_t)c);
        return r < 0 ? -(long)errno : r;
    case 28: /* SYS_inotify_rm_watch */
        r = syscall(__NR_inotify_rm_watch, (int)a, (int)b);
        return r < 0 ? -(long)errno : r;
    case 63: /* SYS_read: return -errno on EAGAIN */
        r = read((int)a, (void *)b, (size_t)c);
        return r < 0 ? -(long)errno : r;
    case 80: /* SYS_fstat: pack x86_64 stat into aarch64 layout */
        {
            struct wave13_x86_stat xst;
            r = syscall(__NR_fstat, (int)a, &xst);
            if (r < 0) return -(long)errno;
            struct wave13_a64_stat *ast = (struct wave13_a64_stat *)b;
            ast->st_dev = xst.st_dev;
            ast->st_ino = xst.st_ino;
            ast->st_mode = xst.st_mode;
            ast->st_nlink = (uint32_t)xst.st_nlink;
            ast->st_uid = xst.st_uid;
            ast->st_gid = xst.st_gid;
            ast->st_rdev = xst.st_rdev;
            ast->__pad1 = 0;
            ast->st_size = xst.st_size;
            ast->st_blksize = (int32_t)xst.st_blksize;
            ast->__pad2 = 0;
            ast->st_blocks = xst.st_blocks;
            ast->st_atime = xst.st_atime;
            ast->st_atime_nsec = xst.st_atime_nsec;
            ast->st_mtime = xst.st_mtime;
            ast->st_mtime_nsec = xst.st_mtime_nsec;
            ast->st_ctime = xst.st_ctime;
            ast->st_ctime_nsec = xst.st_ctime_nsec;
            ast->__unused[0] = 0;
            ast->__unused[1] = 0;
            return 0;
        }
    case 85: /* SYS_timerfd_create */
        r = syscall(__NR_timerfd_create, (int)a, (int)b);
        return r < 0 ? -(long)errno : r;
    case 86: /* SYS_timerfd_settime */
        r = syscall(__NR_timerfd_settime, (int)a, (int)b, (const void *)c, (void *)d);
        return r < 0 ? -(long)errno : r;
    case 95: /* SYS_waitid */
        r = syscall(__NR_waitid, (int)a, (int)b, (void *)c, (int)d, (void *)e);
        return r < 0 ? -(long)errno : r;
    case 129: /* SYS_kill */
        r = syscall(__NR_kill, (int)a, (int)b);
        return r < 0 ? -(long)errno : r;
    case 434: /* SYS_pidfd_open */
        r = syscall(__NR_pidfd_open, (int)a, (unsigned int)b);
        return r < 0 ? -(long)errno : r;
    default:
        return host_sys6(n, a, b, c, d, e, f);
    }
}

#undef sys6
#define sys6(n, a, b, c, d, e, f) \
    wave13_kq_sys6((long)(n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

#undef ESTALE
#define timespec lsk_kq_timespec
#include "kevent.c"
#undef timespec

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* ---- Stubs required by kevent.c ---- */
static int g_last_errno = 0;
void set_errno(int err) { g_last_errno = err; (void)g_last_errno; }
int linux_to_darwin_errno(long linux_err) {
    long e = linux_err < 0 ? -linux_err : linux_err;
    if (e == 11) return 35;  /* EAGAIN */
    if (e == 110) return 60; /* ETIMEDOUT */
    if (e == 95) return 45;  /* ENOTSUP */
    return (int)e;
}
int g_ipc_trace = 0;
uint64_t _mach_absolute_time(void) {
    struct timespec ts = {0, 0};
    syscall(__NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
int _mach_timebase_info(void *info) {
    uint32_t *p = (uint32_t *)info;
    p[0] = 1;
    p[1] = 1;
    return 0;
}
uint32_t _mach_thread_self(void) { return 0x303u; }
void ipc_set_enqueue_hook(void (*hook)(uint32_t, uint32_t)) { (void)hook; }
uint32_t ipc_port_get_pset_name(uint32_t name) { (void)name; return 0; }
int ipc_port_has_receive_right(uint32_t name) { (void)name; return 0; }
uint32_t ipc_port_peek_size(uint32_t name) { (void)name; return 0; }
int workq_dispatch_kevent(uint64_t wlh, const struct kevent_qos_s *ev, int nevents, int qos) {
    (void)wlh; (void)ev; (void)nevents; (void)qos;
    return 0;
}
void workq_lock(void) {}
void workq_unlock(void) {}
int workq_is_wlh_busy(uint64_t wlh) { (void)wlh; return 0; }
int workq_set_wlh_busy(uint64_t wlh, int busy) { (void)wlh; (void)busy; return 1; }

static int g_checks = 0;
static int g_failures = 0;

static void check(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d) != NULL) n++;
    closedir(d);
    return n;
}

static int make_kq(void) {
    long kq = syscall(__NR_epoll_create1, 0x80000 /* EPOLL_CLOEXEC */);
    check(kq >= 0, "epoll_create1 succeeds");
    return (int)kq;
}

static void test_evfilt_timer(void) {
    int base_fds = count_open_fds();
    int kq = make_kq();
    struct timespec ts_wait = { 0, 200000000L }; /* 200 ms */
    struct timespec ts_short = { 0, 40000000L }; /* 40 ms */
    struct darwin_kevent ch, ev;

    /* 1. Periodic ms timer (15 ms): fires at least twice with data >= 1 */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 101;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.data = 15;
    ch.udata = 0x11223344ULL;
    int n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1, "periodic ms timer first fire");
    check(ev.filter == EVFILT_TIMER && ev.ident == 101 && ev.udata == 0x11223344ULL,
          "periodic timer preserves ident/filter/udata");
    check(ev.data >= 1 && ev.fflags == 0, "periodic timer reports expirations >= 1");

    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_wait);
    check(n == 1 && ev.filter == EVFILT_TIMER && ev.ident == 101 && ev.data >= 1,
          "periodic ms timer fires a second time");

    /* 2. EV_DISABLE suppresses wakeups; EV_ENABLE re-arms; EV_DELETE removes */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 101;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_DISABLE;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_short);
    check(n == 0, "disabled timer produces 0 events");

    ch.flags = EV_ENABLE;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && ev.ident == 101 && ev.data >= 1, "re-enabled timer fires again");

    ch.flags = EV_DELETE;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_short);
    check(n == 0, "deleted timer produces 0 events");

    /* Double delete returns EV_ERROR ENOENT(2) */
    ch.flags = EV_DELETE | EV_RECEIPT;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_short);
    check(n == 1 && (ev.flags & EV_ERROR) && ev.data == 2,
          "double EV_DELETE on timer reports ENOENT");

    /* 3. NOTE_USECONDS + EV_ONESHOT fires once and auto-deletes */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 102;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_ADD | EV_ENABLE | EV_ONESHOT;
    ch.fflags = NOTE_USECONDS;
    ch.data = 10000; /* 10 ms */
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && ev.ident == 102 && ev.data >= 1, "NOTE_USECONDS EV_ONESHOT fires once");
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 0, "EV_ONESHOT timer auto-deleted after first fire");

    /* 4. NOTE_NSECONDS + EV_ONESHOT */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 103;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_ADD | EV_ENABLE | EV_ONESHOT;
    ch.fflags = NOTE_NSECONDS;
    ch.data = 5000000; /* 5 ms */
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && ev.ident == 103 && ev.data >= 1, "NOTE_NSECONDS EV_ONESHOT fires");

    /* 5. Zero-period clamp {0, 1} fires immediately once */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 104;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_SECONDS;
    ch.data = 0;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && ev.ident == 104 && ev.data >= 1, "zero-period timer clamps to {0,1} and fires");
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 0, "zero-period timer auto-deletes (EV_ONESHOT)");

    /* 6. NOTE_ABSOLUTE | NOTE_NSECONDS (CLOCK_REALTIME now + 15ms) */
    struct timespec now_rt = {0, 0};
    syscall(__NR_clock_gettime, 0 /* CLOCK_REALTIME */, &now_rt);
    uint64_t target_ns = (uint64_t)now_rt.tv_sec * 1000000000ULL +
                         (uint64_t)now_rt.tv_nsec + 15000000ULL;
    memset(&ch, 0, sizeof(ch));
    ch.ident = 105;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_ABSOLUTE | NOTE_NSECONDS;
    ch.data = (int64_t)target_ns;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && ev.ident == 105 && ev.data >= 1, "NOTE_ABSOLUTE timer fires once");
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 0, "NOTE_ABSOLUTE timer auto-deletes");

    /* 7. Validation: conflicting units -> EINVAL(22); overflow -> ERANGE(34) */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 106;
    ch.filter = EVFILT_TIMER;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_SECONDS | NOTE_USECONDS;
    ch.data = 1;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_short);
    check(n == 1 && (ev.flags & EV_ERROR) && ev.data == 22,
          "conflicting timer unit bits return EV_ERROR EINVAL(22)");

    ch.fflags = NOTE_SECONDS;
    ch.data = INT64_MAX;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_short);
    check(n == 1 && (ev.flags & EV_ERROR) && ev.data == 34,
          "overflowing timer period returns EV_ERROR ERANGE(34)");

    /* Add one active timer and verify close(kq) leaks zero timerfds */
    ch.ident = 107;
    ch.fflags = 0;
    ch.data = 5000;
    n = lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL);
    check(n == 0, "register long timer succeeds");
    kevent_close_fd(kq);
    check(count_open_fds() == base_fds, "close(kq) closes all backing timerfds (zero fd leak)");
}

static void test_evfilt_vnode(void) {
    int base_fds = count_open_fds();
    int kq = make_kq();
    struct timespec ts_wait = { 0, 200000000L };
    struct darwin_kevent ch, ev;

    char path1[] = "/tmp/opencode/w13_vnode_XXXXXX";
    int fd = mkstemp(path1);
    check(fd >= 0, "mkstemp creates temp file for EVFILT_VNODE");
    if (fd < 0) {
        kevent_close_fd(kq);
        return;
    }

    memset(&ch, 0, sizeof(ch));
    ch.ident = (uint64_t)fd;
    ch.filter = EVFILT_VNODE;
    ch.flags = EV_ADD | EV_ENABLE | EV_CLEAR;
    ch.fflags = NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_RENAME | NOTE_DELETE;
    ch.udata = 0x55aaULL;
    int n = lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL);
    check(n == 0, "register EVFILT_VNODE succeeds");

    /* 1. Append -> NOTE_WRITE | NOTE_EXTEND */
    check(write(fd, "hello-vnode!", 12) == 12, "append to watched file");
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_wait);
    check(n == 1 && ev.filter == EVFILT_VNODE && ev.ident == (uint64_t)fd && ev.udata == 0x55aaULL,
          "append delivers EVFILT_VNODE");
    check((ev.fflags & (NOTE_WRITE | NOTE_EXTEND)) == (NOTE_WRITE | NOTE_EXTEND),
          "append sets both NOTE_WRITE and NOTE_EXTEND");

    /* 2. In-place overwrite (no size growth) -> NOTE_WRITE without NOTE_EXTEND */
    check(pwrite(fd, "ABCD", 4, 0) == 4, "in-place pwrite");
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_wait);
    check(n == 1 && (ev.fflags & NOTE_WRITE) && !(ev.fflags & NOTE_EXTEND),
          "in-place overwrite sets NOTE_WRITE without NOTE_EXTEND");

    /* 3. fchmod -> NOTE_ATTRIB */
    check(fchmod(fd, 0600) == 0, "fchmod watched file");
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_wait);
    check(n == 1 && (ev.fflags & NOTE_ATTRIB), "fchmod delivers NOTE_ATTRIB");

    /* 4. rename -> NOTE_RENAME */
    char path2[128];
    snprintf(path2, sizeof(path2), "%s.renamed", path1);
    check(rename(path1, path2) == 0, "rename watched file");
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_wait);
    check(n == 1 && (ev.fflags & NOTE_RENAME), "rename delivers NOTE_RENAME");

    /* 5. unlink -> NOTE_DELETE */
    check(unlink(path2) == 0, "unlink renamed file");
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_wait);
    check(n == 1 && (ev.fflags & NOTE_DELETE), "unlink delivers NOTE_DELETE");

    /* 6. Non-vnode fd (pipe) rejected with EV_ERROR EINVAL(22) */
    int p[2];
    check(pipe(p) == 0, "pipe created for non-vnode check");
    memset(&ch, 0, sizeof(ch));
    ch.ident = (uint64_t)p[0];
    ch.filter = EVFILT_VNODE;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_WRITE;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && (ev.flags & EV_ERROR) && ev.data == 22,
          "non-vnode pipe fd returns EV_ERROR EINVAL(22)");
    close(p[0]);
    close(p[1]);

    /* 7. Closing watched fd retires vnode knote and closes backing inotify fd */
    kevent_close_fd(fd);
    kevent_close_fd(kq);
    check(count_open_fds() == base_fds, "EVFILT_VNODE close(fd)+close(kq) leaks zero fds");
}

static void test_evfilt_proc(void) {
    int base_fds = count_open_fds();
    int kq = make_kq();
    struct timespec ts_wait = { 1, 0 };
    struct darwin_kevent ch, ev;

    /* 1. Invalid / non-existent pid returns EV_ERROR ESRCH(3) */
    memset(&ch, 0, sizeof(ch));
    ch.ident = 0;
    ch.filter = EVFILT_PROC;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_EXIT;
    int n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && (ev.flags & EV_ERROR) && ev.data == 3,
          "pid 0 returns EV_ERROR ESRCH(3)");

    ch.ident = 999999;
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1 && (ev.flags & EV_ERROR) && ev.data == 3,
          "non-existent pid returns EV_ERROR ESRCH(3)");

    /* 2. Fork child that exits with code 42 -> EVFILT_PROC delivers EV_EOF + status */
    pid_t child = fork();
    check(child >= 0, "fork child for EVFILT_PROC");
    if (child == 0) {
        usleep(20000);
        _exit(42);
    }
    memset(&ch, 0, sizeof(ch));
    ch.ident = (uint64_t)child;
    ch.filter = EVFILT_PROC;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_EXIT | NOTE_EXITSTATUS;
    ch.udata = 0xdeadbeefULL;
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_wait);
    check(n == 1, "EVFILT_PROC delivers child exit event");
    check(ev.filter == EVFILT_PROC && ev.ident == (uint64_t)child && ev.udata == 0xdeadbeefULL,
          "EVFILT_PROC preserves ident/filter/udata");
    check((ev.flags & EV_EOF) != 0, "EVFILT_PROC sets EV_EOF");
    check((ev.fflags & (NOTE_EXIT | NOTE_EXITSTATUS)) == (NOTE_EXIT | NOTE_EXITSTATUS),
          "EVFILT_PROC sets NOTE_EXIT | NOTE_EXITSTATUS");
    check(ev.data == (42 << 8), "EVFILT_PROC reports exit code 42 << 8");

    int wstatus = 0;
    check(waitpid(child, &wstatus, 0) == child && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 42,
          "WNOWAIT leaves child reapable via waitpid");

    /* 3. EV_DELETE before child exits leaks zero pidfds */
    int p[2];
    check(pipe(p) == 0, "pipe for EV_DELETE child sync");
    pid_t child2 = fork();
    if (child2 == 0) {
        close(p[1]);
        char b;
        (void)read(p[0], &b, 1);
        _exit(0);
    }
    close(p[0]);
    memset(&ch, 0, sizeof(ch));
    ch.ident = (uint64_t)child2;
    ch.filter = EVFILT_PROC;
    ch.flags = EV_ADD | EV_ENABLE;
    ch.fflags = NOTE_EXIT;
    check(lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL) == 0, "register EVFILT_PROC for EV_DELETE");
    ch.flags = EV_DELETE;
    check(lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL) == 0, "EV_DELETE EVFILT_PROC succeeds");
    close(p[1]);
    waitpid(child2, &wstatus, 0);

    kevent_close_fd(kq);
    check(count_open_fds() == base_fds, "EVFILT_PROC leaks zero pidfds");
}

int main(void) {
    test_evfilt_timer();
    test_evfilt_vnode();
    test_evfilt_proc();
    printf("kevent_filters_wave13_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
