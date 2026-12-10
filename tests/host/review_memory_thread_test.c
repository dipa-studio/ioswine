/* review_memory_thread_test.c - RED tests for XNU-semantics gaps in
 * libsystem_kernel/src/thread.c. Every check here FAILS on the tree it
 * was written against (main cdde489) and states the XNU contract it pins.
 *
 *  A. __psynch_cvwait must perform the mutex drop libpthread hands it.
 *     _pthread_cond_wait (23G90 0x1e2e94ac0..0x1e2e94b44) passes the mutex
 *     and mugen to __psynch_cvwait whenever _pthread_mutex_droplock returned
 *     _PTHREAD_MTX_OPT_NOTIFY (0x1000): the mutex already looks unlocked in
 *     user space and the KERNEL owes the blocked contender its wakeup
 *     (kern_synch.c _psynch_cvwait -> _psynch_mutexdrop_internal). The
 *     emulation ignores `mutex`, so the contender sleeps until some later
 *     unrelated drop (forever in a cond_wait loop).
 *  B. __ulock_wait2 with ULF_DEADLINE (0x02000000) takes an ABSOLUTE
 *     mach_absolute_time deadline (os_sync_wait_on_address_with_deadline,
 *     23G90 0x2a4ecd130 ORs 0x3000000). The emulation sleeps for the
 *     deadline value as a relative nanosecond count.
 *  C. thread_suspend never stops a thread while it holds kernel locks (XNU
 *     applies the suspension at the AST on return to user mode). The park
 *     signal lands anywhere, including inside lsk-internal critical
 *     sections, so a suspended thread can own lsk_mtx_table_lock (and
 *     likewise g_ipc_lock, kq/wq locks, vm/tlv locks) and every other
 *     thread's "syscall" that needs it stalls until thread_resume, or
 *     deadlocks if the suspender itself makes such a call first.
 *
 * Build: like thread_suspend_test (includes thread.c, -DTHREAD_HOST_TEST=1,
 * -Wl,--gc-sections). Exit status = number of failed checks.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include "thread.c"

int g_ipc_trace = 0;
static __thread int g_errno_seen;
void set_errno(int err) { g_errno_seen = err; }
int linux_to_darwin_errno(long e) { return (int)(e < 0 ? -e : e); }
long thread_test_gettid(void) { return syscall(__NR_gettid); }

static int g_checks, g_failures;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failures++; \
    printf("FAIL %s:%d: %s -- ", __FILE__, __LINE__, #cond); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ---------------- A. cvwait must drop the mutex ---------------- */
#define POLICY_FIRSTFIT 0x080u
#define MTX_OPT_NOTIFY  0x1000u
static uint64_t g_mutex_a[8], g_cond_a[8];
static atomic_int g_contender_done;

static void *contender(void *arg) {
    (void)arg;
    /* A firstfit contender that found the mutex held: L was 0x100, it took
     * seq 0x100 and blocks in the kernel until a drop grants it. */
    lsk_psynch_mutexwait(g_mutex_a, 0x100, 0, 1234, POLICY_FIRSTFIT);
    atomic_store(&g_contender_done, 1);
    return NULL;
}

static void test_cvwait_drops_mutex(void) {
    pthread_t t;
    assert(pthread_create(&t, NULL, contender, NULL) == 0);
    /* Wait until the contender is registered in the side table. */
    for (int i = 0; i < 2000; i++) {
        lsk_mtx_lock();
        struct lsk_mtx_state *st = lsk_mtx_find_locked(g_mutex_a);
        int n = st ? lsk_mtx_nwaiters_locked(st) : 0;
        lsk_mtx_unlock();
        if (n) break;
        usleep(1000);
    }
    /* The owner calls pthread_cond_wait: droplock saw a waiter and returned
     * NOTIFY, so libpthread passes (mutex, mugen = ugen<<32 | mgen) and the
     * mutex options to __psynch_cvwait. Timed 5 ms so the test cannot hang. */
    uint32_t mgen = 0x200, ugen = 0x100;
    lsk_psynch_cvwait(g_cond_a, 0x100, 0, g_mutex_a, ((uint64_t)ugen << 32) | mgen,
                      POLICY_FIRSTFIT, 0, 5000000);
    uint64_t t0 = now_ms();
    while (!atomic_load(&g_contender_done) && now_ms() - t0 < 500) usleep(1000);
    CHECK(atomic_load(&g_contender_done),
          "mutex contender still blocked 500 ms after __psynch_cvwait(mutex=%p) returned: "
          "the NOTIFY drop was never performed (lost wakeup)", (void *)g_mutex_a);
    if (!atomic_load(&g_contender_done)) lsk_psynch_mutexdrop(g_mutex_a, mgen, ugen, 0, POLICY_FIRSTFIT);
    pthread_join(t, NULL);
}

/* ---------------- B. ULF_DEADLINE is absolute ---------------- */
#define UL_COMPARE_AND_WAIT 1u
#define ULF_NO_ERRNO  0x01000000u
#define ULF_DEADLINE  0x02000000u
static uint32_t g_word_b;
static atomic_int g_b_done;
static atomic_int g_b_ret;
static void *deadline_waiter(void *arg) {
    (void)arg;
    /* 2e9 ticks = 104 s of a 19.2 MHz counter after boot (or 83 s of
     * Apple's 24 MHz): a deadline in the past on any running phone, so XNU
     * returns -ETIMEDOUT immediately. */
    int r = lsk_ulock_wait2(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO | ULF_DEADLINE, &g_word_b, 0,
                            2000000000ull, 0);
    atomic_store(&g_b_ret, r);
    atomic_store(&g_b_done, 1);
    return NULL;
}
static void test_ulock_deadline(void) {
    pthread_t t;
    assert(pthread_create(&t, NULL, deadline_waiter, NULL) == 0);
    uint64_t t0 = now_ms();
    while (!atomic_load(&g_b_done) && now_ms() - t0 < 300) usleep(1000);
    CHECK(atomic_load(&g_b_done),
          "__ulock_wait2(ULF_DEADLINE, deadline=2e9 ticks, long past) still sleeping after 300 ms: "
          "the absolute deadline is used as a relative nanosecond timeout");
    pthread_join(t, NULL);
}

/* ---------------- C. suspend inside an lsk critical section ---------------- */
static const uint32_t worker_port = 0x903;
static atomic_int g_c_stop, g_c_ready;
static uint64_t g_mutex_c[8], g_mutex_c2[8];
static atomic_int g_c_helper_done;

static void park_handler(int sig, siginfo_t *info, void *uc) {
    int saved = errno;
    lsk_thread_park_handler(sig, info, uc);
    errno = saved;
}

static void *drop_loop(void *arg) {
    (void)arg;
    lsk_thread_reg_add(thread_test_gettid(), NULL, NULL, NULL, worker_port, 0);
    lsk_thread_child_unblock();
    atomic_store(&g_c_ready, 1);
    /* An ordinary thread unlocking a contended non-ulock mutex: every
     * iteration takes lsk_mtx_table_lock for a few hundred ns. */
    while (!atomic_load(&g_c_stop))
        lsk_psynch_mutexdrop(g_mutex_c, 0x200, 0x100, 0, POLICY_FIRSTFIT);
    lsk_thread_exiting();
    return NULL;
}

static void *other_thread(void *arg) {
    (void)arg;
    lsk_psynch_mutexdrop(g_mutex_c2, 0x200, 0x100, 0, POLICY_FIRSTFIT);
    atomic_store(&g_c_helper_done, 1);
    return NULL;
}

static void test_suspend_holding_internal_lock(void) {
    struct sigaction sa = { .sa_sigaction = park_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
    assert(sigaction(LSK_THREAD_PARK_SIGNAL, &sa, NULL) == 0);
    lsk_thread_park_init();
    pthread_t w;
    assert(pthread_create(&w, NULL, drop_loop, NULL) == 0);
    while (!atomic_load(&g_c_ready)) sched_yield();
    int hits = 0, tries = 0, stalled_ms = -1;
    for (; tries < 3000 && !hits; tries++) {
        if (lsk_thread_suspend(worker_port) != KERN_SUCCESS) continue;
        if (__atomic_load_n(&lsk_mtx_table_lock, __ATOMIC_ACQUIRE)) {
            hits++;
            /* Any other thread now needing the same lsk lock is stuck. */
            pthread_t o;
            atomic_store(&g_c_helper_done, 0);
            assert(pthread_create(&o, NULL, other_thread, NULL) == 0);
            uint64_t t0 = now_ms();
            while (!atomic_load(&g_c_helper_done) && now_ms() - t0 < 200) usleep(1000);
            stalled_ms = atomic_load(&g_c_helper_done) ? (int)(now_ms() - t0) : 200;
            lsk_thread_resume(worker_port);
            pthread_join(o, NULL);
        } else {
            lsk_thread_resume(worker_port);
        }
    }
    atomic_store(&g_c_stop, 1);
    pthread_join(w, NULL);
    CHECK(hits == 0,
          "thread_suspend parked the target while it held lsk_mtx_table_lock (after %d suspends); "
          "an unrelated thread's __psynch_mutexdrop on another mutex then stalled >= %d ms until "
          "thread_resume", tries, stalled_ms);
}

/* ---------------- D. psynch condition variables ---------------- */
static uint64_t g_cond_d[8];
struct cvw { uint32_t lseq; int64_t sec; uint32_t nsec; atomic_int done; int ret, err; };
static void *cv_waiter_thread(void *arg) {
    struct cvw *w = arg;
    g_errno_seen = 0;
    w->ret = lsk_psynch_cvwait(g_cond_d, w->lseq, 0, NULL, 0, 0, w->sec, w->nsec);
    w->err = g_errno_seen;
    atomic_store(&w->done, 1);
    return NULL;
}
static int cv_sleepers(void) {
    cv_lock();
    struct cv_state *st = cv_find_locked(g_cond_d);
    int n = 0;
    for (struct cv_waiter *w = st ? st->head : NULL; w; w = w->next) n++;
    cv_unlock();
    return n;
}
static void wait_sleepers(int n) {
    for (int i = 0; i < 2000 && cv_sleepers() != n; i++) usleep(500);
}
static void test_condvar(void) {
    /* Timed wait with no signal: -1 / ETIMEDOUT after the timeout. */
    struct cvw t = { .lseq = 0x100, .sec = 0, .nsec = 30000000 };
    uint64_t t0 = now_ms();
    cv_waiter_thread(&t);
    uint64_t dt = now_ms() - t0;
    CHECK(t.ret == -1 && t.err == 60, "timed cvwait returned %d errno %d, want -1/ETIMEDOUT(60)", t.ret, t.err);
    CHECK(dt >= 25 && dt < 500, "30 ms timed cvwait took %llu ms", (unsigned long long)dt);
    /* Untimed wait does not poll: it sleeps until signalled. */
    struct cvw a = { .lseq = 0x200 }, b = { .lseq = 0x300 };
    pthread_t ta, tb;
    pthread_create(&ta, NULL, cv_waiter_thread, &a);
    wait_sleepers(1);
    pthread_create(&tb, NULL, cv_waiter_thread, &b);
    wait_sleepers(2);
    usleep(200000);
    CHECK(!atomic_load(&a.done) && !atomic_load(&b.done), "untimed cvwait returned without a signal (polling)");
    /* cvsignal wakes exactly one (the oldest) and reports it for S. */
    int r = lsk_psynch_cvsignal(g_cond_d, ((uint64_t)0x100 << 32) | 0x300, 0x200, 0, NULL, 0, 0, 0);
    CHECK(r == 0x100, "cvsignal with sleepers returned 0x%x, want PTHRW_INC", r);
    pthread_join(ta, NULL);
    usleep(50000);
    CHECK(atomic_load(&a.done) && a.ret == 0, "oldest waiter not woken by cvsignal (ret %d)", a.ret);
    CHECK(!atomic_load(&b.done), "cvsignal woke more than one waiter");
    /* cvbroad wakes the rest. diffgen = L - max(S, U) = one waiter. */
    r = lsk_psynch_cvbroad(g_cond_d, ((uint64_t)0x200 << 32) | 0x300, ((uint64_t)0x200 << 32) | 0x100, 0, NULL, 0, 0);
    pthread_join(tb, NULL);
    CHECK(r == 0x100 && b.ret == 0, "cvbroad returned 0x%x, waiter ret %d", r, b.ret);
    /* A signal that lands before the waiter reaches the kernel is preposted:
     * the waiter returns at once and accounts S itself. */
    r = lsk_psynch_cvsignal(g_cond_d, ((uint64_t)0x300 << 32) | 0x400, 0x400, 0, NULL, 0, 0, 0);
    CHECK(r == 0, "cvsignal without sleepers returned 0x%x, want 0 (prepost)", r);
    struct cvw c = { .lseq = 0x400, .sec = 2 };
    t0 = now_ms();
    cv_waiter_thread(&c);
    CHECK(c.ret == 0x100 && now_ms() - t0 < 100, "preposted signal lost: cvwait ret 0x%x after %llu ms",
          c.ret, (unsigned long long)(now_ms() - t0));
    cv_lock();
    CHECK(cv_find_locked(g_cond_d) == NULL, "cv side-table entry not recycled");
    cv_unlock();
}

/* ---------------- E. __semwait_signal ---------------- */
static atomic_int g_e_done;
static void *semwait_sleeper(void *arg) {
    (void)arg;
    lsk_thread_reg_add(thread_test_gettid(), NULL, NULL, NULL, 0x905, 0);
    lsk_thread_child_unblock();
    g_errno_seen = 0;
    int r = lsk_semwait_signal(0, 0, 1, 1, 0, 150000000);
    atomic_store(&g_e_done, r == -1 && g_errno_seen == 60 ? 1 : 2);
    lsk_thread_exiting();
    return NULL;
}
static void test_semwait(void) {
    /* Relative 150 ms sleep under a suspend/resume storm: never cut short. */
    pthread_t t;
    uint64_t t0 = now_ms();
    pthread_create(&t, NULL, semwait_sleeper, NULL);
    usleep(5000);
    int parks = 0;
    while (!atomic_load(&g_e_done) && now_ms() - t0 < 1000) {
        if (lsk_thread_suspend(0x905) == KERN_SUCCESS) { parks++; lsk_thread_resume(0x905); }
        usleep(2000);
    }
    pthread_join(t, NULL);
    uint64_t dt = now_ms() - t0;
    CHECK(atomic_load(&g_e_done) == 1 && dt >= 150, "nanosleep(150 ms) returned after %llu ms (%d parks, state %d): "
          "park signals cut the sleep short", (unsigned long long)dt, parks, atomic_load(&g_e_done));
    /* Absolute deadline: 40 ms in the future sleeps ~40 ms, a past one returns at once. */
    uint64_t dl = semwait_abs_ns() + 40000000ULL;
    t0 = now_ms();
    lsk_semwait_signal(0, 0, 1, 0, (int64_t)(dl / 1000000000ULL), (int32_t)(dl % 1000000000ULL));
    dt = now_ms() - t0;
    CHECK(dt >= 35 && dt < 400, "absolute __semwait_signal 40 ms ahead slept %llu ms", (unsigned long long)dt);
    t0 = now_ms();
    lsk_semwait_signal(0, 0, 1, 0, 1, 0);
    CHECK(now_ms() - t0 < 20, "absolute __semwait_signal in the past slept %llu ms", (unsigned long long)(now_ms() - t0));
}

/* ---------------- F. park storm: parked threads hold no lsk lock ---------------- */
#define STORM_WORKERS 6
static atomic_int g_f_stop, g_f_ready;
static uint64_t g_f_cv[4][8], g_f_mtx[4][8];
static uint32_t g_f_word;
static void *storm_worker(void *arg) {
    uintptr_t i = (uintptr_t)arg;
    lsk_thread_reg_add(thread_test_gettid(), NULL, NULL, NULL, 0xa03 + (uint32_t)i * 4, 0);
    lsk_thread_child_unblock();
    atomic_fetch_add(&g_f_ready, 1);
    unsigned n = 0;
    while (!atomic_load(&g_f_stop)) {
        n++;
        uint64_t *cv = g_f_cv[n & 3], *m = g_f_mtx[(n >> 2) & 3];
        switch (n % 5) {
        case 0: lsk_psynch_mutexdrop(m, 0x200, 0x100, 0, POLICY_FIRSTFIT); break;
        case 1: lsk_psynch_cvsignal(cv, ((uint64_t)0x100 << 32) | 0x200, 0x200, 0, NULL, 0, 0, 0); break;
        case 2: lsk_psynch_cvwait(cv, 0x200, 0, NULL, 0, 0, 0, 200000); break;
        case 3: lsk_psynch_cvbroad(cv, 0x200, 0x100, 0, NULL, 0, 0); break;
        case 4: lsk_ulock_wake(1, &g_f_word, 0); break;
        }
    }
    lsk_thread_exiting();
    return NULL;
}
static void test_park_storm(void) {
    pthread_t w[STORM_WORKERS];
    for (uintptr_t i = 0; i < STORM_WORKERS; i++) pthread_create(&w[i], NULL, storm_worker, (void *)i);
    while (atomic_load(&g_f_ready) < STORM_WORKERS) usleep(1000);
    int rounds = 0, held = 0, failed = 0;
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < 3000) {
        int ok[STORM_WORKERS];
        for (int i = 0; i < STORM_WORKERS; i++) {
            ok[i] = lsk_thread_suspend(0xa03 + (uint32_t)i * 4) == KERN_SUCCESS;
            failed += !ok[i];
        }
        /* Everyone that takes these locks is parked now. */
        if (__atomic_load_n(&lsk_mtx_table_lock, __ATOMIC_ACQUIRE) || __atomic_load_n(&g_cv_lock, __ATOMIC_ACQUIRE))
            held++;
        for (int b = 0; b < 64; b++) held += __atomic_load_n(&unfair_buckets[b].lock, __ATOMIC_ACQUIRE) != 0;
        for (int i = 0; i < STORM_WORKERS; i++) if (ok[i]) lsk_thread_resume(0xa03 + (uint32_t)i * 4);
        rounds++;
    }
    atomic_store(&g_f_stop, 1);
    for (int i = 0; i < STORM_WORKERS; i++) pthread_join(w[i], NULL);
    printf("park storm: %d rounds x %d threads, %d suspend failures\n", rounds, STORM_WORKERS, failed);
    CHECK(held == 0, "%d times a fully suspended worker set still held an lsk lock", held);
    CHECK(failed == 0, "%d thread_suspend calls failed or timed out during the storm", failed);
    CHECK(rounds > 50, "only %d suspend-all rounds in 3 s (stalls)", rounds);
}

/* ---------------- G. joiner frees pthread_t of an exiting thread ---------------- */
/* _pthread_terminate wakes the joiner before __bsdthread_terminate; the
 * joiner's mach_vm_deallocate of the pthread_t must not run while the
 * exiting thread may still touch its TSD (its registry record is live). */
static char g_g_struct[16384];
static atomic_int g_g_exited;
static void *g_exiting(void *arg) {
    (void)arg;
    lsk_thread_reg_add(thread_test_gettid(), NULL, NULL, g_g_struct, 0xb03, 0);
    lsk_thread_child_unblock();
    usleep(60000); /* still between joiner wake and terminate */
    atomic_store(&g_g_exited, 1);
    lsk_thread_exiting();
    return NULL;
}
static void test_struct_free_waits(void) {
    pthread_t t;
    pthread_create(&t, NULL, g_exiting, NULL);
    for (int i = 0; i < 1000 && !thread_find(0xb03, 0); i++) usleep(500);
    uint64_t t0 = now_ms();
    lsk_thread_wait_struct_free((uint64_t)(uintptr_t)g_g_struct, (uint64_t)(uintptr_t)g_g_struct + sizeof g_g_struct);
    int exited = atomic_load(&g_g_exited);
    uint64_t dt = now_ms() - t0;
    pthread_join(t, NULL);
    CHECK(exited && dt < 400, "pthread_t free did not wait for the exiting thread to detach "
          "(exited=%d after %llu ms)", exited, (unsigned long long)dt);
    /* A struct nobody runs on is freed at once. */
    t0 = now_ms();
    lsk_thread_wait_struct_free((uint64_t)(uintptr_t)g_g_struct, (uint64_t)(uintptr_t)g_g_struct + sizeof g_g_struct);
    CHECK(now_ms() - t0 < 20, "free of an unused pthread_t waited %llu ms", (unsigned long long)(now_ms() - t0));
}

int main(void) {
    alarm(30);
    test_cvwait_drops_mutex();
    test_ulock_deadline();
    test_suspend_holding_internal_lock();
    test_condvar();
    test_semwait();
    test_park_storm();
    test_struct_free_waits();
    printf("review_memory_thread: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures;
}
