/* Linux x86-64 host test.
 * Exercise mach.c itself against real futexes; section GC drops unrelated IPC. */
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "host-shim/linux.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); exit(1); \
} } while (0)
#define EXPECT(expr, want) do { int rc_ = (expr); if (rc_ != (want)) { \
    fprintf(stderr, "%s:%d: %s returned %d, expected %d\n", \
            __FILE__, __LINE__, #expr, rc_, (want)); exit(1); \
} } while (0)

#define MACH_HOST_TEST 1
#define SYS_getuid 174
#define SYS_geteuid 175
#define SYS_getgid 176
#define SYS_getegid 177
static long test_sys6(long, long, long, long, long, long, long);
#undef sys6
#define sys6(n,a,b,c,d,e,f) test_sys6((n),(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
#include "../../libsystem_kernel/src/mach.c"

enum { SELF = 0x103, INVALID = 4, SHORTAGE = 6, BAD_TIME = 18, TERMINATED = 37, TIMED_OUT = 49 };
static const struct mach_timespec zero;
static const struct mach_timespec long_wait = {30, 123};

static void down(sem_t *sem) {
    int ret;
    do { ret = sem_wait(sem); } while (ret == -1 && errno == EINTR);
    CHECK(ret == 0);
}

struct probe {
    sem_t *entered;      /* posted once, after queue insertion and unlock */
    sem_t *resume;       /* optional gate before the kernel's first compare */
    int calls;
    int interrupted;
    int check_deadline;
    int64_t first_deadline;
};
static _Thread_local struct probe *probe;

static int64_t ns(struct timespec t) { return t.tv_sec * INT64_C(1000000000) + t.tv_nsec; }
static int64_t now(void) {
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return ns(t);
}

static long test_sys6(long n, long a, long b, long c, long d, long e, long f) {
    int wait = probe && n == SYS_futex && a != (long)&g_mach_sem_lock &&
               (b == FUTEX_WAIT_PRIVATE || b == FUTEX_WAIT_BITSET_PRIVATE);
    if (wait) {
        probe->calls++;
        if (probe->check_deadline) {
            struct timespec t;
            CHECK(d != 0);
            memcpy(&t, (void *)d, sizeof(t));
            int64_t end = ns(t);
            if (b == FUTEX_WAIT_PRIVATE) end += now(); /* relative wait */
            if (probe->calls == 1) probe->first_deadline = end;
            else CHECK(end <= probe->first_deadline + 5000000); /* no restarted timeout */
        }
        if (probe->calls == 1) {
            if (probe->entered) CHECK(sem_post(probe->entered) == 0);
            if (probe->resume) down(probe->resume);
        }
    }
    long ret = host_sys6(n, a, b, c, d, e, f);
    /* The generic shim returns libc's -1/errno for futex, unlike arm64 svc. */
    if (n == SYS_futex && ret == -1) ret = -(long)errno;
    if (wait && ret == -EINTR) probe->interrupted++;
    return ret;
}

uint32_t *iosw_ref_mach_task_self_;
static _Thread_local uintptr_t tsd[9];
uintptr_t mach_host_tsd(void) { return (uintptr_t)tsd; }

/* Only identity/argument probes for the mach.c wrappers. IPC's own tables
 * are not part of this host test. Worker thread ports are 0x1001..0x100c. */
int ipc_port_kernel_object(uint32_t task, uint32_t name, uint32_t *type, uint64_t *address) {
    CHECK(task == SELF);
    if (name < 0x1001 || name > 0x100c) return KERN_INVALID_NAME;
    if (type) *type = PORT_KOBJECT_THREAD;
    if (address) *address = UINT64_C(0xdeadbeef12345678);
    return 0;
}
static int dealloc_calls, destruct_calls, mod_calls;
static uint32_t deallocated, destructed, modified;
static int destruct_delta;
int ipc_port_deallocate(uint32_t task, uint32_t port) {
    CHECK(task == SELF);
    deallocated = port;
    dealloc_calls++;
    return 0;
}
int ipc_port_destruct(uint32_t task, uint32_t port, int delta, uint64_t guard) {
    CHECK(task == SELF && guard == 0);
    destructed = port;
    destruct_delta = delta;
    destruct_calls++;
    return 0;
}
int ipc_port_mod_refs(uint32_t task, uint32_t port, int right, int delta) {
    CHECK(task == SELF && right == MACH_PORT_RIGHT_RECEIVE && delta == -1);
    modified = port;
    mod_calls++;
    return 0;
}
int ipc_port_destroy(uint32_t task, uint32_t port) {
    (void)task; (void)port;
    CHECK(0); /* no generic destroy for these cached/referenced rights */
    return KERN_FAILURE;
}

static uint32_t create(int value) {
    uint32_t name;
    EXPECT(lsk_semaphore_create(SELF, &name, 0, value), 0);
    CHECK(name != 0 && name != MACH_PORT_DEAD);
    return name;
}
static void destroy(uint32_t name) { EXPECT(lsk_semaphore_destroy(SELF, name), 0); }

static void test_errors_and_handoff(void) {
    uint32_t sem = create(1), other = create(0), out = 123;
    EXPECT(lsk_semaphore_create(SELF, &out, 0, -1), INVALID);
    CHECK(out == 0);
    EXPECT(lsk_semaphore_create(SELF, &out, 8, 0), INVALID);
    EXPECT(lsk_semaphore_create(SELF, NULL, 0, 0), INVALID);
    EXPECT(lsk_semaphore_wait_signal(sem, 0), INVALID);
    EXPECT(lsk_semaphore_timedwait_signal(sem, MACH_PORT_DEAD, zero), INVALID);
    EXPECT(lsk_semaphore_wait_signal(0, other), INVALID);
    EXPECT(lsk_semaphore_timedwait_signal(0, other, zero), INVALID);
    EXPECT(lsk_semaphore_timedwait_signal_trap(sem, other, 0, 1000000000), BAD_TIME);
    EXPECT(lsk_semaphore_timedwait_trap(sem, 1, -1), BAD_TIME);
    EXPECT(lsk_semaphore_timedwait(other, zero), TIMED_OUT); /* invalid pair didn't post */
    EXPECT(lsk_semaphore_timedwait(sem, zero), 0);          /* or consume */
    EXPECT(lsk_semaphore_timedwait(sem, zero), TIMED_OUT);

    /* Empty, same-name poll decides timeout BEFORE posting. Blocking
     * wait_signal instead enqueues itself first and can wake itself. */
    EXPECT(lsk_semaphore_timedwait_signal_trap(sem, sem, 0, 0), TIMED_OUT);
    EXPECT(lsk_semaphore_wait_trap(sem), 0);
    EXPECT(lsk_semaphore_wait_signal_trap(sem, sem), 0);
    EXPECT(lsk_semaphore_timedwait(sem, zero), TIMED_OUT);
    EXPECT(lsk_semaphore_signal_trap(sem), 0);
    EXPECT(lsk_semaphore_signal_all_trap(sem), 0); /* preserves existing positive count */
    EXPECT(lsk_semaphore_timedwait(sem, zero), 0);
    EXPECT(lsk_semaphore_timedwait(sem, zero), TIMED_OUT);
    destroy(sem);
    EXPECT(lsk_semaphore_destroy(SELF, sem), INVALID);
    EXPECT(lsk_semaphore_wait(sem), INVALID);
    EXPECT(lsk_semaphore_signal(sem), INVALID);
    EXPECT(lsk_semaphore_signal_all(sem), INVALID);
    destroy(other);
}

enum { THREADS = 12, ITERATIONS = 2500 };
static pthread_barrier_t round_barrier;
static uint32_t names[THREADS];
static uint64_t ids[THREADS][ITERATIONS];

static void barrier(void) {
    int ret = pthread_barrier_wait(&round_barrier);
    CHECK(ret == 0 || ret == PTHREAD_BARRIER_SERIAL_THREAD);
}
static void *churn(void *arg) {
    int lane = (int)(intptr_t)arg;
    for (int i = 0; i < ITERATIONS; i++) {
        barrier(); /* simultaneous creates, especially with an empty table */
        uint32_t self = names[lane] = create(0);
        barrier();
        uint32_t peer = names[(lane + 1) % THREADS];
        CHECK(self != peer);
        EXPECT(lsk_semaphore_signal(peer), 0);
        EXPECT(lsk_semaphore_wait(self), 0);
        EXPECT(lsk_semaphore_timedwait(self, zero), TIMED_OUT);
        destroy(self);

        /* count=16 reserves a range but the caller provides ONE word. */
        struct { uint64_t base, canary; } out = {0, UINT64_MAX};
        EXPECT(lsk_mach_generate_activity_id(SELF, 16, &out.base), 0);
        CHECK(out.canary == UINT64_MAX);
        ids[lane][i] = out.base;
    }
    return NULL;
}
static int compare_id(const void *a, const void *b) {
    uint64_t left = *(const uint64_t *)a, right = *(const uint64_t *)b;
    return (left > right) - (left < right);
}
static void test_churn(void) {
    pthread_t threads[THREADS];
    CHECK(pthread_barrier_init(&round_barrier, NULL, THREADS) == 0);
    for (int i = 0; i < THREADS; i++) CHECK(pthread_create(&threads[i], NULL, churn, (void *)(intptr_t)i) == 0);
    for (int i = 0; i < THREADS; i++) CHECK(pthread_join(threads[i], NULL) == 0);
    CHECK(pthread_barrier_destroy(&round_barrier) == 0);
    static uint64_t sorted[THREADS * ITERATIONS];
    memcpy(sorted, ids, sizeof(sorted));
    qsort(sorted, THREADS * ITERATIONS, sizeof(sorted[0]), compare_id);
    for (size_t i = 1; i < THREADS * ITERATIONS; i++) CHECK(sorted[i] == sorted[i-1] + 16);
}

struct worker {
    struct probe probe;
    uint32_t name, signal_name, thread_name;
    const struct mach_timespec *timeout;
    int result;
};
static void *waiter(void *arg) {
    struct worker *w = arg;
    probe = &w->probe;
    tsd[3] = w->thread_name;
    if (w->signal_name) {
        if (w->timeout) w->result = lsk_semaphore_timedwait_signal(w->name, w->signal_name, *w->timeout);
        else w->result = lsk_semaphore_wait_signal(w->name, w->signal_name);
    } else if (w->timeout) {
        w->result = lsk_semaphore_timedwait(w->name, *w->timeout);
    } else {
        w->result = lsk_semaphore_wait(w->name);
    }
    return NULL;
}

static void test_blocked(int terminate) {
    uint32_t target = create(0), ready = create(0), replacement = 0;
    sem_t entered, resume;
    CHECK(sem_init(&entered, 0, 0) == 0);
    CHECK(sem_init(&resume, 0, 0) == 0);
    pthread_t threads[THREADS];
    struct worker w[THREADS] = {0};
    for (int i = 0; i < THREADS; i++) {
        w[i].name = target;
        if (i & 1) w[i].timeout = &long_wait;
        if (i & 2) w[i].signal_name = ready;
        w[i].probe.entered = &entered;
        /* Half exercise the wake-before-futex window deterministically;
         * the others can sleep in the kernel during the wake. */
        if (i < THREADS / 2) w[i].probe.resume = &resume;
        CHECK(pthread_create(&threads[i], NULL, waiter, &w[i]) == 0);
        down(&entered);
        if (w[i].signal_name) EXPECT(lsk_semaphore_timedwait(ready, zero), 0);
    }
    if (terminate) {
        destroy(target);
        for (int i = 0; i < 1025; i++) {
            replacement = create(1);
            CHECK(replacement != target);
            EXPECT(lsk_semaphore_signal(target), INVALID);
            EXPECT(lsk_semaphore_timedwait(replacement, zero), 0);
            EXPECT(lsk_semaphore_timedwait(replacement, zero), TIMED_OUT);
            destroy(replacement);
        }
        replacement = create(1);
    } else {
        EXPECT(lsk_semaphore_signal(target), 0);     /* exactly one handoff */
        EXPECT(lsk_semaphore_signal_all(target), 0); /* everyone else */
        EXPECT(lsk_semaphore_signal_all(target), 0); /* no pending waiters */
        EXPECT(lsk_semaphore_timedwait(target, zero), TIMED_OUT);
        EXPECT(lsk_semaphore_signal(target), 0);
        EXPECT(lsk_semaphore_timedwait(target, zero), 0);
        destroy(target); /* already assigned wake results remain successful */
    }
    for (int i = 0; i < THREADS / 2; i++) CHECK(sem_post(&resume) == 0);
    for (int i = 0; i < THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
        EXPECT(w[i].result, terminate ? TERMINATED : 0);
    }
    if (terminate) {
        EXPECT(lsk_semaphore_timedwait(replacement, zero), 0);
        EXPECT(lsk_semaphore_timedwait(replacement, zero), TIMED_OUT);
        destroy(replacement);
    }
    destroy(ready);
    CHECK(sem_destroy(&entered) == 0 && sem_destroy(&resume) == 0);
}

static void test_capacity(void) {
    uint32_t live[512], extra = 123;
    for (int i = 0; i < 512; i++) live[i] = create(i & 1);
    EXPECT(lsk_semaphore_create(SELF, &extra, 0, 0), SHORTAGE);
    CHECK(extra == 0);
    for (int i = 0; i < 512; i++) {
        EXPECT(lsk_semaphore_timedwait(live[i], zero), (i & 1) ? 0 : TIMED_OUT);
        destroy(live[i]);
    }
}

static void test_wait_order(int policy) {
    uint32_t name;
    EXPECT(lsk_semaphore_create(SELF, &name, policy, 0), 0);
    sem_t entered;
    CHECK(sem_init(&entered, 0, 0) == 0);
    struct worker w[3] = {0};
    pthread_t threads[3];
    for (int i = 0; i < 3; i++) {
        w[i].name = name;
        w[i].thread_name = 0x1001 + i;
        w[i].probe.entered = &entered;
        CHECK(pthread_create(&threads[i], NULL, waiter, &w[i]) == 0);
        down(&entered);
    }
    EXPECT(lsk_semaphore_signal_thread(name, SELF), INVALID);
    EXPECT(lsk_semaphore_signal_thread(name, 0x1004), 48);
    EXPECT(lsk_semaphore_signal_thread_trap(name, w[1].thread_name), 0);
    CHECK(pthread_join(threads[1], NULL) == 0 && w[1].result == 0);
    EXPECT(lsk_semaphore_signal_thread(name, 0), 0);
    int first = policy == 2 ? 2 : 0;
    CHECK(pthread_join(threads[first], NULL) == 0 && w[first].result == 0);
    EXPECT(lsk_semaphore_signal(name), 0);
    CHECK(pthread_join(threads[2-first], NULL) == 0 && w[2-first].result == 0);
    EXPECT(lsk_semaphore_signal_thread(name, 0), 48);
    EXPECT(lsk_semaphore_timedwait(name, zero), TIMED_OUT);
    CHECK(sem_destroy(&entered) == 0);
    destroy(name);
}

static void noop(int sig) { (void)sig; }
static void test_timeout(void) {
    uint32_t name = create(0);
    int64_t start = now();
    EXPECT(lsk_semaphore_timedwait_trap(name, 0, 20000000), TIMED_OUT);
    CHECK(now() - start >= 20000000);

    /* Deliver real EINTR without SA_RESTART; retries must share the original
     * deadline. sem_timedwait at the harness boundary is not involved. */
    struct sigaction action = {.sa_handler = noop};
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
    sem_t entered;
    CHECK(sem_init(&entered, 0, 0) == 0);
    struct mach_timespec interval = {0, 300000000};
    struct worker w = {.name = name, .timeout = &interval, .probe = {.entered = &entered, .check_deadline = 1}};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, waiter, &w) == 0);
    down(&entered);
    for (int i = 0; i < 12; i++) {
        struct timespec pause = {0, 5000000};
        CHECK(nanosleep(&pause, NULL) == 0);
        CHECK(pthread_kill(t, SIGUSR1) == 0);
    }
    CHECK(pthread_join(t, NULL) == 0);
    EXPECT(w.result, TIMED_OUT);
    CHECK(w.probe.interrupted > 0 && w.probe.calls > 1);
    EXPECT(lsk_semaphore_signal(name), 0); /* timed-out waiter was unlinked */
    EXPECT(lsk_semaphore_timedwait(name, zero), 0);

    interval = (struct mach_timespec){UINT32_MAX, 999999999};
    w = (struct worker){.name = name, .timeout = &interval, .probe = {.entered = &entered}};
    CHECK(pthread_create(&t, NULL, waiter, &w) == 0);
    down(&entered);
    EXPECT(lsk_semaphore_signal(name), 0);
    CHECK(pthread_join(t, NULL) == 0);
    EXPECT(w.result, 0);
    EXPECT(lsk_semaphore_timedwait(name, zero), TIMED_OUT);
    CHECK(sem_destroy(&entered) == 0);
    destroy(name);
}

static mach_msg_header_t header;
static int voucher_step;
static int voucher_set(mach_msg_header_t *p) { CHECK(p == &header); voucher_step++; return 1; }
static void voucher_clear(mach_msg_header_t *p) { CHECK(p == &header); voucher_step++; }
static struct voucher_state *voucher_adopt(mach_msg_header_t *p) { return (void *)p; }
static void voucher_revert(struct voucher_state *state) { CHECK((void *)state == &header); voucher_step++; }

static void test_abi(void) {
    uint64_t id;
    EXPECT(lsk_mach_generate_activity_id(SELF, 0, &id), INVALID);
    EXPECT(lsk_mach_generate_activity_id(SELF, 17, &id), INVALID);
    EXPECT(lsk_mach_generate_activity_id(SELF, 1, NULL), 1);
    _Alignas(8) uint32_t words[14];
    memset(words, 0xa5, sizeof(words));
    static const struct iosw_dyld_all_image_infos infos = { .version = 2 };
    ioswine_task_dyld_infos = &infos;
    uint32_t count = 3;
    EXPECT(lsk_task_info(SELF, 17, words + 1, &count), INVALID);
    CHECK(count == 3 && words[1] == 0xa5a5a5a5);
    count = 4;
    EXPECT(lsk_task_info(SELF, 17, words + 1, &count), 0);
    uint64_t pair[2];
    memcpy(pair, words + 1, sizeof(pair));
    CHECK(count == 4 && pair[0] == (uintptr_t)&infos && pair[1] == sizeof(infos) && words[5] == 0xa5a5a5a5);
    count = 10;
    EXPECT(lsk_task_info(0, 17, words + 1, &count), INVALID);
    EXPECT(lsk_task_info(SELF, 17, words + 1, &count), 0);
    CHECK(count == 5 && words[5] == 1 && words[6] == 0xa5a5a5a5);
    ioswine_task_dyld_infos = NULL;
    EXPECT(lsk_task_info(SELF, 17, words + 1, &count), 0);
    memcpy(pair, words + 1, sizeof(pair));
    CHECK(pair[0] == 0 && pair[1] == 0 && words[5] == 1);
    memset(words, 0xa5, sizeof(words));
    uint32_t n = 6;
    EXPECT(lsk_host_info(0x104, 1, words + 1, &n), 0);
    CHECK(n == 5 && words[6] == 0xa5a5a5a5);
    n = 12;
    EXPECT(lsk_host_info(0x104, 1, words + 1, &n), 0);
    CHECK(n == 12 && words[0] == 0xa5a5a5a5 && words[13] == 0xa5a5a5a5);
    CHECK(words[4] == 0x0100000c && words[5] == 2 && words[11] == 0 && words[12] == 2);
    n = 4;
    EXPECT(lsk_host_info(0x104, 1, words + 1, &n), 5);
    uint32_t port;
    EXPECT(lsk_task_get_special_port(SELF, 2, &port), 0);
    CHECK(port == lsk_mach_host_self());
    EXPECT(lsk_task_get_special_port(SELF, 10, &port), 0);
    CHECK(port == 0);
    EXPECT(lsk_host_info(0x104, 7, NULL, &n), 0);
    CHECK(n == 0);

    struct { uint32_t address, canary; } obj = {0, UINT32_MAX};
    EXPECT(lsk_krpc_mach_port_kernel_object(SELF, 0x1001, NULL, &obj.address), 0);
    CHECK(obj.address == 0x12345678 && obj.canary == UINT32_MAX);
    EXPECT(lsk_mach_port_kobject(SELF, 0x1001, NULL, &id), 0);
    CHECK(id == UINT64_C(0xdeadbeef12345678));
    tsd[2] = 0x123;
    lsk_mig_dealloc_reply_port(0x123);
    CHECK(!tsd[2] && modified == 0x123 && mod_calls == 1 && dealloc_calls == 0);
    tsd[8] = 0x456;
    lsk_mig_dealloc_special_reply_port(0x678);
    /* 23G90 libsyscall: ALL is mach_port_destruct(port, -1, 0); +1 is KERN_INVALID_VALUE. */
    CHECK(!tsd[8] && destruct_calls == 1 && destructed == 0x456 && destruct_delta == -1);
    CHECK(dealloc_calls == 1 && deallocated == 0x678);
    EXPECT(lsk_thread_destruct_special_reply_port(0x123, 1), 0);
    CHECK(destructed == 0x123 && destruct_delta == 0 && destruct_calls == 2);
    EXPECT(lsk_thread_destruct_special_reply_port(0x345, 2), 0);
    CHECK(dealloc_calls == 2 && deallocated == 0x345 && destruct_calls == 2);
    EXPECT(lsk_thread_destruct_special_reply_port(0x345, 3), INVALID);
    EXPECT(lsk_mach_voucher_deallocate(0x567), 0);
    CHECK(dealloc_calls == 3 && deallocated == 0x567);

    CHECK(lsk_voucher_mach_msg_set(&header) == 0);
    CHECK((uintptr_t)lsk_voucher_mach_msg_adopt(&header) == UINTPTR_MAX);
    static const struct voucher_functions table = {1, voucher_set, voucher_clear, voucher_adopt, voucher_revert};
    g_voucher_table = (const void *)&table;
    CHECK(lsk_voucher_mach_msg_set(&header) == 1);
    lsk_voucher_mach_msg_clear(&header);
    lsk_voucher_mach_msg_revert(lsk_voucher_mach_msg_adopt(&header));
    CHECK(voucher_step == 3);
}

int main(void) {
    alarm(60); /* A lost wakeup fails the test instead of hanging the suite. */
    test_churn();
    test_errors_and_handoff();
    test_capacity();
    test_blocked(1);
    test_blocked(0);
    test_wait_order(0);
    test_wait_order(2);
    test_timeout();
    test_abi();
    puts("mach_sem_test: PASS (12 threads x 2500 lifecycles, destroy/reuse, broadcast, timeout and ABI)");
    return 0;
}
