/*
 * kevent_pipe_test.c - Host unit tests for general kqueue(2) fd kevent engine
 * in libsystem_kernel/src/kevent.c (lsk_kevent_kq, lsk_kevent64_kq, lsk_kevent_qos).
 *
 * Covers:
 *   - EVFILT_READ on pipes (FIONREAD data count, partial read level-triggering,
 *     drain + short timeout returning 0, EV_EOF on write-end close with 0 and >0 bytes)
 *   - EVFILT_WRITE on pipes (writable capacity > 0, EV_EOF on read-end close)
 *   - Simultaneous EVFILT_READ + EVFILT_WRITE on AF_UNIX socketpair + shutdown EOF
 *   - EVFILT_READ on eventfd (FIONREAD unsupported fallback)
 *   - EV_ONESHOT, EV_DISPATCH, EV_CLEAR, EV_DISABLE/EV_ENABLE, EV_DELETE, EV_RECEIPT
 *   - EVFILT_USER + NOTE_TRIGGER on normal kqueue fd
 *   - lsk_kevent64_kq (48-byte kevent64_s with ext[0..1])
 *   - lsk_kevent_qos on normal kq fd >= 0, invalid fd < -1 (EBADF=9, not ENOTSOCK=38),
 *     and anonymous workqueue fd == -1
 *   - Invalid kq fd / non-epoll fd / invalid ident / invalid timeout error codes
 *   - kevent_close_fd retirement of kqueue and monitored fd watches
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "workq.h"

/* Structs matching Darwin LP64 ABI (verified in kevent.c with _Static_assert). */
struct darwin_kevent {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    uint64_t udata;
};
struct darwin_kevent64_s {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    uint64_t udata;
    uint64_t ext[2];
};

extern int lsk_kevent_kq(int kq, const void *changelist, int nchanges,
                         void *eventlist, int nevents, const void *timeout);
extern int lsk_kevent64_kq(int kq, const void *changelist, int nchanges,
                           void *eventlist, int nevents, unsigned int flags,
                           const void *timeout);
extern int lsk_kevent_qos(int fd, const void *changelist, int nchanges,
                          void *eventlist, int nevents,
                          void *data_out, size_t *data_available, unsigned int flags)
    __asm__("_kevent_qos");
extern long kevent_close_fd(int fd);

/* ---- Stubs required by kevent.c ---- */
static int g_last_errno = 0;
void set_errno(int err) { g_last_errno = err; }
int linux_to_darwin_errno(long linux_err) {
    long e = linux_err < 0 ? -linux_err : linux_err;
    if (e == 11) return 35; /* EAGAIN */
    if (e == 110) return 60; /* ETIMEDOUT */
    return (int)e;
}
int g_ipc_trace = 0;
uint64_t _mach_absolute_time(void) { return 1000000ULL; }
int _mach_timebase_info(void *info) {
    uint32_t *p = (uint32_t *)info;
    p[0] = 1; p[1] = 1;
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

static int g_checks;
static int g_failures;

static void check(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

static int make_kq(void) {
    int kq = epoll_create1(EPOLL_CLOEXEC);
    assert(kq >= 0);
    return kq;
}

static void test_pipe_read_drain_eof(void) {
    int kq = make_kq();
    int p[2];
    assert(pipe(p) == 0);

    struct darwin_kevent ch = {
        .ident = (uint64_t)p[0],
        .filter = EVFILT_READ,
        .flags = EV_ADD | EV_ENABLE,
        .udata = 0x12345678ULL,
    };
    struct darwin_kevent ev;
    struct { long tv_sec, tv_nsec; } ts_short = { 0, 20000000L }; /* 20 ms */
    struct { long tv_sec, tv_nsec; } ts_zero = { 0, 0 };

    /* Empty pipe: register + wait 20ms -> 0 events */
    int n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts_short);
    check(n == 0, "empty pipe kevent times out with 0 events");

    /* Write 13 bytes -> immediate EVFILT_READ with data == 13 */
    const char msg[] = "hello-ioswine";
    assert(write(p[1], msg, 13) == 13);
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 1, "readable pipe delivers 1 event");
    check(ev.ident == (uint64_t)p[0], "pipe read event ident matches p[0]");
    check(ev.filter == EVFILT_READ, "pipe read event filter == EVFILT_READ");
    check(ev.udata == 0x12345678ULL, "pipe read event preserves udata");
    check(ev.data == 13, "pipe read event data == 13 via FIONREAD");
    check((ev.flags & EV_EOF) == 0, "pipe read event has no EV_EOF while writer open");

    /* Partial read (5 bytes) -> level-triggered still ready with data == 8 */
    char buf[32];
    assert(read(p[0], buf, 5) == 5);
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_zero);
    check(n == 1 && ev.data == 8 && (ev.flags & EV_EOF) == 0,
          "partial read leaves level-triggered EVFILT_READ with data == 8");

    /* Drain remaining 8 bytes -> short timeout returns 0 */
    assert(read(p[0], buf, 8) == 8);
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 0, "drained pipe returns 0 after short timeout");

    /* Write 7 bytes then close write-end -> data == 7 AND EV_EOF */
    assert(write(p[1], "1234567", 7) == 7);
    close(p[1]);
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 1, "pipe with buffered bytes + closed writer delivers 1 event");
    check(ev.data == 7, "pipe with buffered bytes + closed writer reports data == 7");
    check((ev.flags & EV_EOF) != 0, "pipe with closed writer sets EV_EOF");

    /* Drain final 7 bytes -> EOF with data == 0 */
    assert(read(p[0], buf, 7) == 7);
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts_short);
    check(n == 1, "drained pipe with closed writer still delivers EOF");
    check(ev.data == 0 && (ev.flags & EV_EOF) != 0, "drained EOF reports data == 0 and EV_EOF");

    kevent_close_fd(p[0]);
    kevent_close_fd(kq);
}

static void test_pipe_write_and_eof(void) {
    int kq = make_kq();
    int p[2];
    assert(pipe(p) == 0);

    struct darwin_kevent ch = {
        .ident = (uint64_t)p[1],
        .filter = EVFILT_WRITE,
        .flags = EV_ADD | EV_ENABLE,
        .udata = 0xfeedULL,
    };
    struct darwin_kevent ev;
    struct { long tv_sec, tv_nsec; } ts = { 0, 20000000L };

    int n = lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts);
    check(n == 1, "writable pipe delivers 1 EVFILT_WRITE event");
    check(ev.ident == (uint64_t)p[1] && ev.filter == EVFILT_WRITE,
          "pipe write event has right ident/filter");
    check(ev.data > 0 && (ev.flags & EV_EOF) == 0,
          "writable pipe reports positive capacity and no EV_EOF");

    /* Close read-end -> EPOLLERR -> EV_EOF with data == 0 */
    close(p[0]);
    memset(&ev, 0, sizeof(ev));
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts);
    check(n == 1 && (ev.flags & EV_EOF) != 0 && ev.data == 0,
          "readerless pipe EVFILT_WRITE reports EV_EOF and data == 0");

    kevent_close_fd(p[1]);
    kevent_close_fd(kq);
}

static void test_socketpair_read_write_coexist(void) {
    int kq = make_kq();
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    struct darwin_kevent ch[2] = {
        { .ident = (uint64_t)sv[0], .filter = EVFILT_READ,  .flags = EV_ADD, .udata = 1 },
        { .ident = (uint64_t)sv[0], .filter = EVFILT_WRITE, .flags = EV_ADD, .udata = 2 },
    };
    assert(write(sv[1], "abcd", 4) == 4);

    struct darwin_kevent ev[2];
    struct { long tv_sec, tv_nsec; } ts = { 0, 20000000L };
    int n = lsk_kevent_kq(kq, ch, 2, ev, 2, &ts);
    check(n == 2, "socketpair delivers both EVFILT_READ and EVFILT_WRITE");
    int saw_r = 0, saw_w = 0;
    for (int i = 0; i < n; i++) {
        if (ev[i].filter == EVFILT_READ) {
            saw_r = 1;
            check(ev[i].data == 4 && ev[i].udata == 1, "socketpair READ data == 4");
        } else if (ev[i].filter == EVFILT_WRITE) {
            saw_w = 1;
            check(ev[i].data > 0 && ev[i].udata == 2, "socketpair WRITE data > 0");
        }
    }
    check(saw_r && saw_w, "both READ and WRITE filters observed on same fd");

    /* Remove WRITE, drain READ, shutdown peer -> EV_EOF on READ */
    struct darwin_kevent del = { .ident = (uint64_t)sv[0], .filter = EVFILT_WRITE, .flags = EV_DELETE };
    check(lsk_kevent_kq(kq, &del, 1, NULL, 0, &ts) == 0, "EV_DELETE on WRITE succeeds");
    char tmp[8];
    assert(read(sv[0], tmp, 4) == 4);
    assert(shutdown(sv[1], SHUT_WR) == 0);
    n = lsk_kevent_kq(kq, NULL, 0, ev, 1, &ts);
    check(n == 1 && ev[0].filter == EVFILT_READ && (ev[0].flags & EV_EOF) != 0,
          "socketpair peer shutdown delivers EV_EOF on EVFILT_READ");

    kevent_close_fd(sv[0]);
    close(sv[1]);
    kevent_close_fd(kq);
}

static void test_eventfd_and_flags(void) {
    int kq = make_kq();
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(efd >= 0);

    struct { long tv_sec, tv_nsec; } ts = { 0, 15000000L };
    struct darwin_kevent ch = {
        .ident = (uint64_t)efd,
        .filter = EVFILT_READ,
        .flags = EV_ADD | EV_CLEAR,
        .udata = 0x99ULL,
    };
    struct darwin_kevent ev;
    check(lsk_kevent_kq(kq, &ch, 1, &ev, 1, &ts) == 0, "empty eventfd times out with 0");

    uint64_t one = 1;
    assert(write(efd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    int n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts);
    check(n == 1 && ev.data == 1 && ev.udata == 0x99ULL,
          "readable eventfd delivers 1 event with data == 1");
    /* EV_CLEAR is edge-triggered: second poll without draining returns 0 */
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts);
    check(n == 0, "EV_CLEAR does not re-fire without new edge");

    /* EV_ONESHOT */
    int p[2];
    assert(pipe(p) == 0);
    assert(write(p[1], "x", 1) == 1);
    struct darwin_kevent oneshot = {
        .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_ADD | EV_ONESHOT,
    };
    check(lsk_kevent_kq(kq, &oneshot, 1, &ev, 1, &ts) == 1, "EV_ONESHOT delivers once");
    /* Now deleting it must return ENOENT (2) via EV_ERROR receipt */
    struct darwin_kevent del = {
        .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_DELETE,
    };
    n = lsk_kevent_kq(kq, &del, 1, &ev, 1, &ts);
    check(n == 1 && (ev.flags & EV_ERROR) != 0 && ev.data == 2,
          "EV_ONESHOT auto-deletes knote (subsequent EV_DELETE -> ENOENT)");

    /* EV_DISPATCH + EV_ENABLE */
    struct darwin_kevent disp = {
        .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_ADD | EV_DISPATCH,
    };
    check(lsk_kevent_kq(kq, &disp, 1, &ev, 1, &ts) == 1, "EV_DISPATCH delivers once");
    check(lsk_kevent_kq(kq, NULL, 0, &ev, 1, &ts) == 0, "EV_DISPATCH auto-disables after delivery");
    struct darwin_kevent en = {
        .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_ENABLE,
    };
    check(lsk_kevent_kq(kq, &en, 1, &ev, 1, &ts) == 1, "EV_ENABLE re-arms EV_DISPATCH knote");

    /* EV_RECEIPT */
    struct darwin_kevent rcpt = {
        .ident = 42, .filter = EVFILT_USER, .flags = EV_ADD | EV_RECEIPT, .udata = 0xabcULL,
    };
    n = lsk_kevent_kq(kq, &rcpt, 1, &ev, 1, &ts);
    check(n == 1 && (ev.flags & EV_ERROR) != 0 && ev.data == 0,
          "EV_RECEIPT returns EV_ERROR with data == 0 on success");

    /* EVFILT_USER NOTE_TRIGGER */
    struct darwin_kevent trig = {
        .ident = 42, .filter = EVFILT_USER, .flags = EV_CLEAR, .fflags = 0x01000000u,
    };
    n = lsk_kevent_kq(kq, &trig, 1, &ev, 1, &ts);
    check(n == 1 && ev.filter == EVFILT_USER && ev.ident == 42,
          "EVFILT_USER NOTE_TRIGGER delivers user event on normal kq");

    kevent_close_fd(p[0]);
    close(p[1]);
    kevent_close_fd(efd);
    kevent_close_fd(kq);
}

static void test_kevent64_and_qos(void) {
    int kq = make_kq();
    int p[2];
    assert(pipe(p) == 0);
    assert(write(p[1], "hello64", 7) == 7);

    /* kevent64_s (48 bytes) */
    struct darwin_kevent64_s ch64 = {
        .ident = (uint64_t)p[0],
        .filter = EVFILT_READ,
        .flags = EV_ADD,
        .udata = 0x6464ULL,
        .ext = { 0x1111ULL, 0x2222ULL },
    };
    struct darwin_kevent64_s ev64;
    struct { long tv_sec, tv_nsec; } ts = { 0, 20000000L };
    int n = lsk_kevent64_kq(kq, &ch64, 1, &ev64, 1, 0, &ts);
    check(n == 1 && ev64.data == 7 && ev64.udata == 0x6464ULL &&
          ev64.ext[0] == 0x1111ULL && ev64.ext[1] == 0x2222ULL,
          "lsk_kevent64_kq delivers pipe EVFILT_READ with data and ext[]");

    /* kevent_qos on normal kq fd >= 0 */
    struct kevent_qos_s evq;
    memset(&evq, 0, sizeof(evq));
    size_t avail = 999;
    n = lsk_kevent_qos(kq, NULL, 0, &evq, 1, NULL, &avail, KEVENT_FLAG_IMMEDIATE);
    check(n == 1 && evq.ident == (uint64_t)p[0] && evq.filter == EVFILT_READ &&
          evq.data == 7 && avail == 0,
          "lsk_kevent_qos(kq >= 0) delivers pipe EVFILT_READ with data == 7");

    /* Drain pipe -> kevent_qos IMMEDIATE returns 0 */
    char buf[16];
    assert(read(p[0], buf, 7) == 7);
    n = lsk_kevent_qos(kq, NULL, 0, &evq, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE);
    check(n == 0, "lsk_kevent_qos(kq >= 0, IMMEDIATE) returns 0 after drain");

    /* kevent_qos with fd < -1 -> EBADF (9), NOT 38 (ENOTSOCK) */
    g_last_errno = 0;
    n = lsk_kevent_qos(-2, NULL, 0, &evq, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE);
    check(n == -1 && g_last_errno == 9, "lsk_kevent_qos(fd < -1) returns -1 with EBADF (9)");

    /* kevent_qos with fd == -1 still routes to DISPATCH_WLH_ANON */
    n = lsk_kevent_qos(-1, NULL, 0, &evq, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE);
    check(n == 0, "lsk_kevent_qos(fd == -1) still succeeds on anonymous workloop");

    kevent_close_fd(p[0]);
    close(p[1]);
    kevent_close_fd(kq);
}

static void test_error_cases(void) {
    struct darwin_kevent ev;
    struct { long tv_sec, tv_nsec; } ts = { 0, 1000000L };

    /* Negative kq -> EBADF */
    g_last_errno = 0;
    check(lsk_kevent_kq(-1, NULL, 0, &ev, 1, &ts) == -1 && g_last_errno == 9,
          "negative kq returns -1 with EBADF");

    /* Non-epoll fd as kq -> EBADF */
    int p[2];
    assert(pipe(p) == 0);
    g_last_errno = 0;
    check(lsk_kevent_kq(p[0], NULL, 0, &ev, 1, &ts) == -1 && g_last_errno == 9,
          "non-epoll pipe fd passed as kq returns -1 with EBADF");
    close(p[0]);
    close(p[1]);

    /* Invalid timeout -> EINVAL */
    int kq = make_kq();
    struct { long tv_sec, tv_nsec; } bad_ts = { -1, 0 };
    g_last_errno = 0;
    check(lsk_kevent_kq(kq, NULL, 0, &ev, 1, &bad_ts) == -1 && g_last_errno == 22,
          "negative timeout returns -1 with EINVAL");
    struct { long tv_sec, tv_nsec; } bad_ts2 = { 0, 1000000000L };
    g_last_errno = 0;
    check(lsk_kevent_kq(kq, NULL, 0, &ev, 1, &bad_ts2) == -1 && g_last_errno == 22,
          "tv_nsec >= 1e9 returns -1 with EINVAL");

    /* Invalid ident fd in changelist -> EV_ERROR with EBADF (9) */
    struct darwin_kevent bad_ch = {
        .ident = 999999, .filter = EVFILT_READ, .flags = EV_ADD,
    };
    int n = lsk_kevent_kq(kq, &bad_ch, 1, &ev, 1, &ts);
    check(n == 1 && (ev.flags & EV_ERROR) != 0 && ev.data == 9,
          "invalid ident fd reports EV_ERROR with EBADF (9)");

    kevent_close_fd(kq);
}

int main(void) {
    alarm(20);
    test_pipe_read_drain_eof();
    test_pipe_write_and_eof();
    test_socketpair_read_write_coexist();
    test_eventfd_and_flags();
    test_kevent64_and_qos();
    test_error_cases();
    printf("kevent_pipe_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
