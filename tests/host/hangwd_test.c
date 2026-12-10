/* Host test for libsystem_kernel/src/hangwd.c (main-thread hang watchdog).
 * Build: cc -DHANGWD_HOST_TEST -D_GNU_SOURCE -I libsystem_kernel/src \
 *          tests/host/hangwd_test.c libsystem_kernel/src/hangwd.c -lpthread
 * Drives the real watchdog thread with a fake run loop: idle waits, a CPU
 * spin (expects state=R, cpu ~ busy, backoff 100/200/400 ms), a blocked RPC
 * (expects state=S, cpu ~ 0, rpc=<port>/<id>), short busy periods (no
 * report), and hooks from a secondary thread (ignored). */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "hangwd.h"

extern int g_hangwd_out_fd;
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}
static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static void spin_ms(int ms) {
    volatile unsigned long x = 0;
    double end = now_ms() + ms;
    while (now_ms() < end) x++;
}

#define RCV 0x2u
#define SEND 0x1u
#define RCV_TIMEOUT 0x100u

/* one run loop wait: pure receive, blocks for ms */
static void runloop_wait(int ms) {
    hangwd_msg_begin(RCV, 0, 0, 0);
    sleep_ms(ms);
    hangwd_msg_end();
}

static char out[65536];
static size_t outn;
static int rfd;
static void drain(void) {
    for (;;) {
        ssize_t n = read(rfd, out + outn, sizeof out - 1 - outn);
        if (n <= 0) break;
        outn += (size_t)n;
    }
    out[outn] = 0;
}
static int count(const char *needle, const char *from) {
    int c = 0;
    for (const char *p = strstr(from, needle); p; p = strstr(p + 1, needle)) c++;
    return c;
}

static void *other_thread(void *arg) {
    (void)arg;
    /* a background thread's receive must not end the main busy episode */
    hangwd_msg_begin(RCV, 0, 0, 0);
    sleep_ms(5);
    hangwd_msg_end();
    return NULL;
}

int main(void) {
    /* pure helpers */
    CHECK(hangwd_classify(RCV, 0) == HANGWD_MSG_IDLE, "pure receive is idle");
    CHECK(hangwd_classify(RCV | RCV_TIMEOUT, 0) == HANGWD_MSG_OTHER, "poll is not idle");
    CHECK(hangwd_classify(RCV | RCV_TIMEOUT, 5) == HANGWD_MSG_IDLE, "timed receive is idle");
    CHECK(hangwd_classify(SEND | RCV, 0) == HANGWD_MSG_RPC, "send+receive is rpc");
    CHECK(hangwd_classify(SEND, 0) == HANGWD_MSG_OTHER, "send only");

    char st; uint64_t ticks;
    const char *stat = "1234 (a) b) c) S 1 2 3 4 5 6 7 8 9 10 77 23 0 0 20 0";
    CHECK(hangwd_parse_stat(stat, (long)strlen(stat), &st, &ticks) == 0 && st == 'S' && ticks == 100,
          "stat with ')' in comm: st=%c ticks=%llu", st, (unsigned long long)ticks);
    CHECK(hangwd_parse_stat("", 0, &st, &ticks) != 0, "empty stat");
    long nr; uint64_t a[3], pc;
    const char *sc = "98 0x7f001000 0x80 0x2 0x0 0x0 0x0 0x7ffe0000 0x30001e4a8\n";
    CHECK(hangwd_parse_syscall(sc, (long)strlen(sc), &nr, a, &pc) == 0 && nr == 98 && a[0] == 0x7f001000 &&
          a[1] == 0x80 && a[2] == 2 && pc == 0x30001e4a8, "syscall line nr=%ld pc=%llx", nr, (unsigned long long)pc);
    CHECK(hangwd_parse_syscall("running\n", 8, &nr, a, &pc) == 0 && nr == -1, "running");

    /* integration */
    int p[2];
    if (pipe(p)) return 2;
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    rfd = p[0];
    g_hangwd_out_fd = p[1];
    hangwd_init("100", "0");
    drain();
    CHECK(strstr(out, "[hang] watchdog armed threshold=100ms") != NULL, "armed line: %s", out);
    runloop_wait(20); /* launch episode ends < 100 ms: no report */

    /* short busy periods: no report */
    for (int i = 0; i < 5; i++) { spin_ms(40); runloop_wait(10); }
    drain();
    CHECK(count("[hang] main busy=", out) == 0, "no report for 40 ms busy: %s", out);

    /* secondary-thread hooks are ignored while main spins */
    size_t mark = outn;
    pthread_t t;
    pthread_create(&t, NULL, other_thread, NULL);
    spin_ms(460);
    pthread_join(t, NULL);
    runloop_wait(30);
    drain();
    const char *spin = out + mark;
    int reports = count("[hang] main busy=", spin);
    CHECK(reports >= 2 && reports <= 3, "spin 460 ms -> 3 reports (100/200/400; 2 if the watchdog is starved), got %d: %s", reports, spin);
    CHECK(strstr(spin, "state=R") != NULL, "spinning main thread is R: %s", spin);
    /* cpu of the last report tracks the spin; host load can steal some of it */
    const char *last = NULL;
    for (const char *q = strstr(spin, "[hang] main busy="); q; q = strstr(q + 1, "[hang] main busy=")) last = q;
    unsigned cpu = 0;
    if (last && strstr(last, "cpu=")) cpu = (unsigned)atoi(strstr(last, "cpu=") + 4);
    CHECK(last && cpu >= 120, "cpu tracks spin (cpu=%u): %s", cpu, spin);
    CHECK(strstr(spin, "sys=running") != NULL, "spinning thread is not in a syscall: %s", spin);
    CHECK(strstr(spin, "[hang] main recovered busy=4") != NULL, "recovered line: %s", spin);

    /* blocked RPC */
    mark = outn;
    hangwd_msg_begin(SEND | RCV, 0, 0x1503, 0x10000000);
    sleep_ms(260);
    hangwd_msg_end();
    runloop_wait(30);
    drain();
    const char *rpc = out + mark;
    CHECK(count("[hang] main busy=", rpc) >= 1 && count("[hang] main busy=", rpc) <= 2, "blocked 260 ms -> 2 reports: %s", rpc);
    CHECK(strstr(rpc, "state=S") != NULL, "blocked main thread is S: %s", rpc);
    CHECK(strstr(rpc, "rpc=0x1503/0x10000000") != NULL, "rpc target named: %s", rpc);
    CHECK(strstr(rpc, " sys=") && !strstr(rpc, "sys=running"), "blocking syscall named: %s", rpc);
    const char *c2 = strstr(rpc, "cpu=");
    CHECK(c2 && atoi(c2 + 4) <= 30, "blocked: cpu ~ 0: %s", rpc);

    /* after the rpc completed, a busy period has no stale rpc field */
    mark = outn;
    spin_ms(130);
    runloop_wait(30);
    drain();
    CHECK(count("[hang] main busy=", out + mark) == 1 && !strstr(out + mark, "rpc="),
          "no stale rpc: %s", out + mark);

    printf("%s hangwd_test: %d checks, %d failures\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
