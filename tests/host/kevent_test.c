/*
 * kevent_test.c - EVFILT_USER across kqueue aliases (Rust tokio/mio waker).
 *
 * mio creates kq = kqueue(), kq2 = fcntl(kq, F_DUPFD_CLOEXEC), registers
 * EVFILT_USER (EV_ADD | EV_CLEAR | EV_RECEIPT) on kq2, sleeps in
 * kevent(kq, ...) and wakes the reactor with NOTE_TRIGGER on kq2. The knote
 * must be shared by both fds and the trigger must wake the sleeping thread.
 *
 * Build (plain / ASan+UBSan), from a dir holding kevent.c + host-shim linux.h:
 *   clang -std=gnu11 -O1 -g -w [-fsanitize=address,undefined -fno-sanitize-recover=all] \
 *     -DKEVENT_HOST_TEST=1 -iquote <src> -iquote tests/host \
 *     tests/host/kevent_test.c <src>/kevent.c -lpthread
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "workq.h"

#ifndef NOTE_TRIGGER
#define NOTE_TRIGGER 0x01000000u
#endif

struct darwin_kevent {
    uint64_t ident;
    int16_t  filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t  data;
    uint64_t udata;
};

extern int lsk_kevent_kq(int kq, const void *changelist, int nchanges,
                         void *eventlist, int nevents, const void *timeout);
extern long kevent_close_fd(int fd);

static int g_last_errno = 0;
void set_errno(int err) { g_last_errno = err; }
int linux_to_darwin_errno(long linux_err) {
    long e = linux_err < 0 ? -linux_err : linux_err;
    if (e == 11) return 35;
    if (e == 110) return 60;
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

static int g_checks, g_failures;
static void check(int cond, const char *what) {
    g_checks++;
    if (!cond) { g_failures++; fprintf(stderr, "FAIL: %s\n", what); }
}

struct ts { long tv_sec, tv_nsec; };
static const struct ts TS_ZERO = { 0, 0 };
static const struct ts TS_20MS = { 0, 20000000L };

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static int count_open_fds(void) {
    int n = 0;
    for (int fd = 0; fd < 1024; fd++)
        if (fcntl(fd, F_GETFD) >= 0) n++;
    return n;
}

#define WAKER_TOKEN 0x7a11ULL
#define WAKER_UDATA 0xfeedface1234ULL

static int register_waker(int kq2) {
    struct darwin_kevent ch = {
        .ident = WAKER_TOKEN, .filter = EVFILT_USER,
        .flags = EV_ADD | EV_CLEAR | EV_RECEIPT, .udata = WAKER_UDATA,
    };
    struct darwin_kevent rec;
    memset(&rec, 0, sizeof(rec));
    int n = lsk_kevent_kq(kq2, &ch, 1, &rec, 1, NULL);
    check(n == 1, "EV_RECEIPT registration returns 1 receipt");
    check((rec.flags & EV_ERROR) != 0, "receipt has EV_ERROR");
    check(rec.data == 0, "receipt data == 0");
    check(rec.ident == WAKER_TOKEN && rec.filter == EVFILT_USER, "receipt ident/filter");
    return n;
}

static void trigger(int kq) {
    /* mio: EV_ADD | EV_RECEIPT with NOTE_TRIGGER on an existing knote. */
    struct darwin_kevent ch = {
        .ident = WAKER_TOKEN, .filter = EVFILT_USER,
        .flags = EV_ADD | EV_RECEIPT, .fflags = NOTE_TRIGGER, .udata = WAKER_UDATA,
    };
    struct darwin_kevent rec;
    int n = lsk_kevent_kq(kq, &ch, 1, &rec, 1, NULL);
    check(n == 1 && (rec.flags & EV_ERROR) && rec.data == 0, "trigger receipt ok");
}

struct waiter {
    int kq;
    int n;
    struct darwin_kevent ev;
    uint64_t elapsed_ms;
};

static void *waiter_main(void *arg) {
    struct waiter *w = arg;
    struct ts t5 = { 5, 0 };
    uint64_t t0 = now_ms();
    memset(&w->ev, 0, sizeof(w->ev));
    w->n = lsk_kevent_kq(w->kq, NULL, 0, &w->ev, 1, &t5);
    w->elapsed_ms = now_ms() - t0;
    return NULL;
}

static void wake_cycle(int kq, int kq2, const char *label) {
    struct waiter w = { .kq = kq };
    pthread_t th;
    pthread_create(&th, NULL, waiter_main, &w);
    usleep(20000);
    trigger(kq2);
    pthread_join(th, NULL);
    char buf[160];
    snprintf(buf, sizeof(buf), "%s: waiter woke with 1 event (n=%d, %llu ms)", label, w.n,
             (unsigned long long)w.elapsed_ms);
    check(w.n == 1, buf);
    snprintf(buf, sizeof(buf), "%s: waiter woke < 500 ms (%llu ms)", label,
             (unsigned long long)w.elapsed_ms);
    check(w.elapsed_ms < 500, buf);
    check(w.ev.filter == EVFILT_USER, "woken event filter == EVFILT_USER");
    check(w.ev.ident == WAKER_TOKEN, "woken event ident matches");
    check(w.ev.udata == WAKER_UDATA, "woken event udata matches");
    check((w.ev.flags & EV_CLEAR) != 0, "woken event keeps EV_CLEAR");
    struct darwin_kevent ev;
    check(lsk_kevent_kq(kq, NULL, 0, &ev, 1, &TS_ZERO) == 0, "EV_CLEAR: no redelivery");
}

static void test_mio_waker(void) {
    int base = count_open_fds();
    int kq = epoll_create1(EPOLL_CLOEXEC);
    int kq2 = fcntl(kq, F_DUPFD_CLOEXEC, 3);
    register_waker(kq2);
    wake_cycle(kq, kq2, "cycle 1");
    wake_cycle(kq, kq2, "cycle 2");
    wake_cycle(kq, kq2, "cycle 3");
    /* Trigger on kq, wait on kq2: the other direction. */
    wake_cycle(kq2, kq, "reverse");

    /* Idle wait times out cleanly (no spurious wake from the eventfd). */
    struct darwin_kevent ev;
    uint64_t t0 = now_ms();
    check(lsk_kevent_kq(kq, NULL, 0, &ev, 1, &TS_20MS) == 0, "idle wait returns 0");
    check(now_ms() - t0 >= 15, "idle wait actually sleeps");

    /* EV_DELETE via kq2, gone on kq. */
    struct darwin_kevent del = { .ident = WAKER_TOKEN, .filter = EVFILT_USER, .flags = EV_DELETE };
    check(lsk_kevent_kq(kq2, &del, 1, NULL, 0, NULL) == 0, "EV_DELETE on kq2 succeeds");
    check(lsk_kevent_kq(kq, &del, 1, NULL, 0, NULL) == -1 && g_last_errno == 2,
          "EV_DELETE again on kq is ENOENT");
    struct darwin_kevent trig = { .ident = WAKER_TOKEN, .filter = EVFILT_USER, .fflags = NOTE_TRIGGER };
    check(lsk_kevent_kq(kq, &trig, 1, NULL, 0, NULL) == -1 && g_last_errno == 2,
          "NOTE_TRIGGER on deleted knote is ENOENT");

    kevent_close_fd(kq2);
    kevent_close_fd(kq);
    check(count_open_fds() == base, "no fds leaked after mio waker test");
}

static void test_level_triggered(void) {
    int kq = epoll_create1(EPOLL_CLOEXEC);
    int kq2 = dup(kq);
    struct darwin_kevent ch = { .ident = 9, .filter = EVFILT_USER, .flags = EV_ADD, .udata = 3 };
    check(lsk_kevent_kq(kq2, &ch, 1, NULL, 0, NULL) == 0, "level knote add");
    struct darwin_kevent tr = { .ident = 9, .filter = EVFILT_USER, .fflags = NOTE_TRIGGER };
    check(lsk_kevent_kq(kq, &tr, 1, NULL, 0, NULL) == 0, "level knote trigger via kq");
    struct darwin_kevent ev[4];
    for (int i = 0; i < 3; i++) {
        memset(ev, 0, sizeof(ev));
        int n = lsk_kevent_kq(i & 1 ? kq : kq2, NULL, 0, ev, 4, &TS_ZERO);
        check(n == 1 && ev[0].ident == 9 && ev[0].udata == 3, "level-triggered persists (once per call)");
    }
    /* A sleeping waiter also sees it immediately. */
    struct waiter w = { .kq = kq };
    waiter_main(&w);
    check(w.n == 1 && w.elapsed_ms < 500, "level-triggered wakes blocking wait at once");

    /* Close kq2, kq keeps the knote. */
    kevent_close_fd(kq2);
    int n = lsk_kevent_kq(kq, NULL, 0, ev, 4, &TS_ZERO);
    check(n == 1 && ev[0].ident == 9, "knote survives close of alias kq2");
    struct darwin_kevent del = { .ident = 9, .filter = EVFILT_USER, .flags = EV_DELETE };
    check(lsk_kevent_kq(kq, &del, 1, NULL, 0, NULL) == 0, "delete via surviving kq");
    check(lsk_kevent_kq(kq, NULL, 0, ev, 4, &TS_ZERO) == 0, "deleted knote not delivered");
    kevent_close_fd(kq);
}

static void test_close_kq2_waker_still_works(void) {
    int base = count_open_fds();
    int kq = epoll_create1(EPOLL_CLOEXEC);
    int kq2 = fcntl(kq, F_DUPFD_CLOEXEC, 3);
    register_waker(kq2);
    kevent_close_fd(kq2);
    int kq3 = dup(kq);
    wake_cycle(kq, kq3, "after kq2 close");
    kevent_close_fd(kq3);
    kevent_close_fd(kq);
    check(count_open_fds() == base, "no fds leaked after alias close");
}

static void test_distinct_kqueues_isolated(void) {
    int a = epoll_create1(EPOLL_CLOEXEC);
    int b = epoll_create1(EPOLL_CLOEXEC);
    struct darwin_kevent ch = { .ident = 5, .filter = EVFILT_USER, .flags = EV_ADD | EV_CLEAR };
    check(lsk_kevent_kq(a, &ch, 1, NULL, 0, NULL) == 0, "add on a");
    struct darwin_kevent tr = { .ident = 5, .filter = EVFILT_USER, .fflags = NOTE_TRIGGER };
    check(lsk_kevent_kq(b, &tr, 1, NULL, 0, NULL) == -1 && g_last_errno == 2,
          "trigger on unrelated kqueue is ENOENT");
    struct darwin_kevent ev;
    check(lsk_kevent_kq(b, NULL, 0, &ev, 1, &TS_ZERO) == 0, "unrelated kqueue sees nothing");
    check(lsk_kevent_kq(a, &tr, 1, NULL, 0, NULL) == 0, "trigger on a");
    check(lsk_kevent_kq(b, NULL, 0, &ev, 1, &TS_ZERO) == 0, "b still sees nothing");
    check(lsk_kevent_kq(a, NULL, 0, &ev, 1, &TS_ZERO) == 1 && ev.ident == 5, "a delivers");
    kevent_close_fd(a);
    kevent_close_fd(b);
}

static void test_read_filter_across_alias(void) {
    int kq = epoll_create1(EPOLL_CLOEXEC);
    int kq2 = fcntl(kq, F_DUPFD_CLOEXEC, 3);
    int p[2];
    if (pipe(p) != 0) { check(0, "pipe"); return; }
    struct darwin_kevent ch = { .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_ADD };
    check(lsk_kevent_kq(kq2, &ch, 1, NULL, 0, NULL) == 0, "EVFILT_READ add on kq2");
    check(write(p[1], "x", 1) == 1, "pipe write");
    struct darwin_kevent ev;
    check(lsk_kevent_kq(kq, NULL, 0, &ev, 1, &TS_20MS) == 1 && ev.ident == (uint64_t)p[0] &&
          ev.filter == EVFILT_READ, "EVFILT_READ from kq2 delivered on kq");
    struct darwin_kevent del = { .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_DELETE };
    check(lsk_kevent_kq(kq, &del, 1, NULL, 0, NULL) == 0, "EVFILT_READ delete via kq");
    kevent_close_fd(p[0]);
    kevent_close_fd(p[1]);
    kevent_close_fd(kq2);
    kevent_close_fd(kq);
}

static void test_dispatch_and_oneshot(void) {
    int kq = epoll_create1(EPOLL_CLOEXEC);
    struct darwin_kevent ch[2] = {
        { .ident = 1, .filter = EVFILT_USER, .flags = EV_ADD | EV_DISPATCH | EV_CLEAR },
        { .ident = 2, .filter = EVFILT_USER, .flags = EV_ADD | EV_ONESHOT },
    };
    check(lsk_kevent_kq(kq, ch, 2, NULL, 0, NULL) == 0, "add dispatch+oneshot");
    struct darwin_kevent tr[2] = {
        { .ident = 1, .filter = EVFILT_USER, .fflags = NOTE_TRIGGER },
        { .ident = 2, .filter = EVFILT_USER, .fflags = NOTE_TRIGGER },
    };
    check(lsk_kevent_kq(kq, tr, 2, NULL, 0, NULL) == 0, "trigger both");
    struct darwin_kevent ev[4];
    check(lsk_kevent_kq(kq, NULL, 0, ev, 4, &TS_ZERO) == 2, "both delivered");
    check(lsk_kevent_kq(kq, tr, 1, NULL, 0, NULL) == 0, "re-trigger dispatched knote");
    check(lsk_kevent_kq(kq, NULL, 0, ev, 4, &TS_20MS) == 0, "disabled knote not delivered");
    struct darwin_kevent en = { .ident = 1, .filter = EVFILT_USER, .flags = EV_ENABLE };
    check(lsk_kevent_kq(kq, &en, 1, NULL, 0, NULL) == 0, "re-enable");
    check(lsk_kevent_kq(kq, NULL, 0, ev, 4, &TS_20MS) == 1 && ev[0].ident == 1,
          "re-enabled pending trigger delivered");
    check(lsk_kevent_kq(kq, &tr[1], 1, NULL, 0, NULL) == -1 && g_last_errno == 2,
          "oneshot knote consumed");
    kevent_close_fd(kq);
}

/* 092 #4: the alias search after the last known alias closes lists open fds
 * from /proc/self/fd; a never-observed dup at a sparse high number must
 * still be found so its knotes survive. */
static void test_unobserved_high_alias_survives(void) {
    int kq = epoll_create1(EPOLL_CLOEXEC);
    int p[2];
    if (pipe(p) != 0) { check(0, "pipe"); return; }
    struct darwin_kevent ch = { .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_ADD };
    check(lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL) == 0, "EVFILT_READ add on kq");
    int hi = dup2(kq, 3001);
    check(hi == 3001, "sparse high dup of kq");
    kevent_close_fd(kq);
    check(write(p[1], "x", 1) == 1, "pipe write after alias close");
    struct darwin_kevent ev;
    check(lsk_kevent_kq(hi, NULL, 0, &ev, 1, &TS_20MS) == 1 && ev.ident == (uint64_t)p[0] &&
          ev.filter == EVFILT_READ, "knote survives via unobserved high alias");
    struct darwin_kevent del = { .ident = (uint64_t)p[0], .filter = EVFILT_READ, .flags = EV_DELETE };
    check(lsk_kevent_kq(hi, &del, 1, NULL, 0, NULL) == 0, "EVFILT_READ delete via high alias");
    kevent_close_fd(p[0]);
    kevent_close_fd(p[1]);
    kevent_close_fd(hi);
}

/* Ordinary kqueue ABI, as used by event loops. Unlike a throughput test,
 * these checks exercise the states immediately before/after a transition. */
int lsk_kevent_take_sock_error(int fd);
long lsk_kevent_owed_recv_error(int fd, long ret);

static void socket_readiness(void) {
    int kq = epoll_create1(EPOLL_CLOEXEC);
    int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int bound = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    assert(kq >= 0 && client >= 0 && bound >= 0);
    /* A bound port without listen() gives a deterministic TCP refusal. */
    assert(!bind(bound, (void *)&addr, len) && !getsockname(bound, (void *)&addr, &len));
    struct darwin_kevent ch = {.ident = client, .filter = EVFILT_READ, .flags = EV_ADD};
    struct darwin_kevent ev = {0};
    assert(!lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL));
    int n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &TS_ZERO);
    printf("TCP before connect: events=%d flags=%#x data=%lld\n", n, ev.flags, (long long)ev.data);
    check(n == 0, "fresh TCP socket must not report EOF before connect");
    assert(connect(client, (void *)&addr, len) < 0 && errno == EINPROGRESS);
    const struct ts deadline = {1, 0};
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &deadline);
    printf("TCP refused: events=%d flags=%#x fflags=%#x\n", n, ev.flags, ev.fflags);
    check(n == 1 && (ev.flags & EV_EOF) && ev.fflags == 61, "refused TCP carries Darwin ECONNREFUSED in EOF fflags");
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &TS_ZERO);
    check(n == 1 && (ev.flags & EV_EOF) && ev.fflags == 61, "a repeated level EOF report still carries the error");
    /* Linux SO_ERROR reads are destructive; the error the knote consumed is
     * owed to the application's next getsockopt(SO_ERROR) (bsd_sock.c). */
    check(lsk_kevent_take_sock_error(client) == ECONNREFUSED,
          "reading the knote must leave SO_ERROR for the application");
    check(lsk_kevent_take_sock_error(client) == 0, "the owed SO_ERROR is handed back once");
    kevent_close_fd(client); close(bound);

    /* Established stream reset by the peer: the knote consumes ECONNRESET,
     * and the next read must still fail with it rather than see a clean EOF. */
    int lst = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_port = 0;
    len = sizeof(addr);
    assert(lst >= 0 && !bind(lst, (void *)&addr, len) && !listen(lst, 1) && !getsockname(lst, (void *)&addr, &len));
    client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0 && !connect(client, (void *)&addr, len));
    int server = accept(lst, NULL, NULL);
    assert(server >= 0);
    ch = (struct darwin_kevent){.ident = client, .filter = EVFILT_READ, .flags = EV_ADD};
    assert(!lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL));
    struct linger hard = {1, 0};
    assert(!setsockopt(server, SOL_SOCKET, SO_LINGER, &hard, sizeof(hard)));
    close(server);
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &deadline);
    printf("TCP reset: events=%d flags=%#x fflags=%#x\n", n, ev.flags, ev.fflags);
    check(n == 1 && (ev.flags & EV_EOF) && ev.fflags == 54, "reset TCP carries Darwin ECONNRESET in EOF fflags");
    char byte;
    long got = recv(client, &byte, 1, MSG_DONTWAIT);
    got = lsk_kevent_owed_recv_error(client, got < 0 ? -errno : got);
    check(got == -ECONNRESET, "the read after a consumed reset still fails with ECONNRESET");
    check(lsk_kevent_owed_recv_error(client, 0) == 0, "the owed reset is handed back once");
    kevent_close_fd(client); close(lst);

    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    ch = (struct darwin_kevent){.ident = pair[0], .filter = EVFILT_READ, .flags = EV_ADD,
                                .fflags = 1 /* NOTE_LOWAT */, .data = 8};
    assert(!lsk_kevent_kq(kq, &ch, 1, NULL, 0, NULL));
    assert(write(pair[1], "1", 1) == 1);
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &TS_ZERO);
    printf("NOTE_LOWAT=8, queued=1: events=%d data=%lld\n", n, (long long)ev.data);
    check(n == 0, "one byte does not satisfy an eight-byte receive threshold");
    assert(write(pair[1], "2345678", 7) == 7);
    n = lsk_kevent_kq(kq, NULL, 0, &ev, 1, &deadline);
    check(n == 1 && ev.data == 8 && !(ev.flags & EV_EOF), "threshold crossing delivers full byte count");
    kevent_close_fd(pair[0]); close(pair[1]);
    kevent_close_fd(kq);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--socket-readiness")) {
        socket_readiness();
        return !!g_failures;
    }
    assert(argc == 1);
    socket_readiness();
    test_mio_waker();
    test_level_triggered();
    test_close_kq2_waker_still_works();
    test_distinct_kqueues_isolated();
    test_read_filter_across_alias();
    test_dispatch_and_oneshot();
    test_unobserved_high_alias_survives();
    printf("kevent_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
