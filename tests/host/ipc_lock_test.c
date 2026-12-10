/* Stress & syscall-count test for the 3-state (0/1/2) ipc_lock futex mutex. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sched.h>

#include "linux.h"

static const void *g_counted_lock_addr;
static const void *g_counted_gen_addr;
static _Atomic unsigned long g_lock_waits;
static _Atomic unsigned long g_lock_wakes;
static _Atomic unsigned long g_gen_wakes;
static _Atomic long g_last_gen_wake_count;

static inline long counted_sys6(long n, long a, long b, long c, long d,
                                long e, long f) {
    if (n == SYS_futex) {
        const void *addr = (const void *)a;
        if (addr == g_counted_lock_addr) {
            if (b == FUTEX_WAIT_PRIVATE) atomic_fetch_add_explicit(&g_lock_waits, 1, memory_order_relaxed);
            else if (b == FUTEX_WAKE_PRIVATE) atomic_fetch_add_explicit(&g_lock_wakes, 1, memory_order_relaxed);
        } else if (addr == g_counted_gen_addr && b == FUTEX_WAKE_PRIVATE) {
            atomic_fetch_add_explicit(&g_gen_wakes, 1, memory_order_relaxed);
            atomic_store_explicit(&g_last_gen_wake_count, c, memory_order_relaxed);
        }
    }
    return sim_sys6(n, a, b, c, d, e, f);
}

#undef sys6
#undef sys3
#undef sys4
#define sys6(n, a, b, c, d, e, f) \
    counted_sys6((long)(n), (long)(a), (long)(b), (long)(c), (long)(d), \
                 (long)(e), (long)(f))
#define sys3(n, a, b, c) sys6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define sys4(n, a, b, c, d) sys6(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)

#include "ipc.c"

enum {
    STRESS_THREADS = 8,
    STRESS_ITERS = 30000,
    HOOK_THREADS = 4,
    HOOK_ITERS = 2000,
    GEN_WAITERS = 4,
};

static uint64_t g_shared_counter;
static uint64_t g_shared_xor;
static pthread_barrier_t g_barrier;

static void *stress_worker(void *arg) {
    uintptr_t tid = (uintptr_t)arg;
    pthread_barrier_wait(&g_barrier);
    for (int i = 0; i < STRESS_ITERS; i++) {
        ipc_lock();
        uint64_t before = g_shared_counter;
        if ((i & 63) == 0) sched_yield();
        g_shared_counter = before + 1;
        g_shared_xor ^= (uint64_t)(tid + 1) * 0x9e3779b97f4a7c15ULL;
        if (i & 1) {
            ipc_unlock();
        } else {
            ipc_unlock_raw();
        }
    }
    return NULL;
}

static _Atomic unsigned long g_hooks_fired;
static _Atomic unsigned long g_hook_reentries;

static void reentrant_hook(mach_port_name_t name, uint32_t size) {
    (void)name;
    (void)size;
    atomic_fetch_add_explicit(&g_hooks_fired, 1, memory_order_relaxed);
    /* Re-entering ipc_lock/ipc_unlock from a hook must never deadlock or recurse. */
    ipc_lock();
    atomic_fetch_add_explicit(&g_hook_reentries, 1, memory_order_relaxed);
    ipc_unlock();
}

static void *hook_worker(void *arg) {
    uintptr_t tid = (uintptr_t)arg;
    pthread_barrier_wait(&g_barrier);
    for (int i = 0; i < HOOK_ITERS; i++) {
        ipc_lock();
        ipc_enqueue_hook_deferred((mach_port_name_t)(0x100 + tid), (uint32_t)(i + 1));
        ipc_unlock();
    }
    return NULL;
}

static _Atomic int g_gen_ready;
static _Atomic int g_gen_woken;
static uint32_t g_gen_snapshot;

static void *gen_waiter(void *arg) {
    (void)arg;
    atomic_fetch_add_explicit(&g_gen_ready, 1, memory_order_release);
    while (__atomic_load_n(&g_ipc_generation, __ATOMIC_SEQ_CST) == g_gen_snapshot) {
        sys4(SYS_futex, (long)&g_ipc_generation, FUTEX_WAIT_PRIVATE, g_gen_snapshot, 0);
    }
    atomic_fetch_add_explicit(&g_gen_woken, 1, memory_order_release);
    return NULL;
}

int main(void) {
    g_counted_lock_addr = &g_ipc_lock.val;
    g_counted_gen_addr = &g_ipc_generation;

    /* 1. Uncontended fast path: 0 FUTEX_WAIT and 0 FUTEX_WAKE syscalls. */
    for (int i = 0; i < 10000; i++) {
        ipc_lock();
        assert(g_ipc_lock.val == 1);
        if (i & 1) ipc_unlock();
        else ipc_unlock_raw();
        assert(g_ipc_lock.val == 0);
    }
    assert(atomic_load(&g_lock_waits) == 0);
    assert(atomic_load(&g_lock_wakes) == 0);

    /* 2. Heavy multi-threaded contention stress test. */
    g_shared_counter = 0;
    g_shared_xor = 0;
    assert(pthread_barrier_init(&g_barrier, NULL, STRESS_THREADS) == 0);
    pthread_t threads[STRESS_THREADS];
    for (uintptr_t t = 0; t < STRESS_THREADS; t++) {
        assert(pthread_create(&threads[t], NULL, stress_worker, (void *)t) == 0);
    }
    for (int t = 0; t < STRESS_THREADS; t++) {
        assert(pthread_join(threads[t], NULL) == 0);
    }
    pthread_barrier_destroy(&g_barrier);
    assert(g_shared_counter == (uint64_t)STRESS_THREADS * STRESS_ITERS);
    assert(g_shared_xor == 0); /* STRESS_ITERS is even so every thread's XOR cancels */
    assert(g_ipc_lock.val == 0);
    unsigned long contended_waits = atomic_load(&g_lock_waits);
    unsigned long contended_wakes = atomic_load(&g_lock_wakes);
    assert(contended_waits > 0 && contended_wakes > 0);

    /* 3. Returns cleanly to zero-syscall uncontended fast path after contention. */
    for (int i = 0; i < 10000; i++) {
        ipc_lock();
        assert(g_ipc_lock.val == 1);
        ipc_unlock();
        assert(g_ipc_lock.val == 0);
    }
    assert(atomic_load(&g_lock_waits) == contended_waits);
    assert(atomic_load(&g_lock_wakes) == contended_wakes);

    /* 4. Deferred hook drain ordering + re-entrancy under contention. */
    ipc_set_enqueue_hook(reentrant_hook);
    assert(pthread_barrier_init(&g_barrier, NULL, HOOK_THREADS) == 0);
    pthread_t hthreads[HOOK_THREADS];
    for (uintptr_t t = 0; t < HOOK_THREADS; t++) {
        assert(pthread_create(&hthreads[t], NULL, hook_worker, (void *)t) == 0);
    }
    for (int t = 0; t < HOOK_THREADS; t++) {
        assert(pthread_join(hthreads[t], NULL) == 0);
    }
    pthread_barrier_destroy(&g_barrier);
    ipc_set_enqueue_hook(NULL);
    assert(g_pending_hook_count == 0 && g_hook_draining == 0 && g_ipc_lock.val == 0);
    assert(atomic_load(&g_hooks_fired) + g_pending_hook_dropped ==
           (unsigned long)HOOK_THREADS * HOOK_ITERS);
    assert(atomic_load(&g_hook_reentries) == atomic_load(&g_hooks_fired));

    /* 5. Generation broadcast still wakes all waiting receivers. */
    g_gen_snapshot = __atomic_load_n(&g_ipc_generation, __ATOMIC_SEQ_CST);
    atomic_store(&g_gen_ready, 0);
    atomic_store(&g_gen_woken, 0);
    pthread_t gthreads[GEN_WAITERS];
    for (int t = 0; t < GEN_WAITERS; t++) {
        assert(pthread_create(&gthreads[t], NULL, gen_waiter, NULL) == 0);
    }
    while (atomic_load_explicit(&g_gen_ready, memory_order_acquire) < GEN_WAITERS) {
        sched_yield();
    }
    sched_yield();
    ipc_notify_all();
    for (int t = 0; t < GEN_WAITERS; t++) {
        assert(pthread_join(gthreads[t], NULL) == 0);
    }
    assert(atomic_load(&g_gen_woken) == GEN_WAITERS);
    assert(atomic_load(&g_gen_wakes) == 1);
    assert(atomic_load(&g_last_gen_wake_count) == 0x7fffffff);

    /* 6. 092 #3: only a first arm or an earlier deadline broadcasts. */
    mach_port_name_t timer = ipc_mk_timer_create();
    assert(timer != MACH_PORT_NULL);
    unsigned long w0 = atomic_load(&g_gen_wakes);
    assert(ipc_mk_timer_arm(timer, 1000000) == KERN_SUCCESS);
    assert(atomic_load(&g_gen_wakes) == w0 + 1);
    assert(ipc_mk_timer_arm(timer, 1000000) == KERN_SUCCESS);
    assert(ipc_mk_timer_arm(timer, 2000000) == KERN_SUCCESS);
    assert(atomic_load(&g_gen_wakes) == w0 + 1);
    assert(ipc_mk_timer_arm(timer, 500000) == KERN_SUCCESS);
    assert(atomic_load(&g_gen_wakes) == w0 + 2);
    assert(ipc_mk_timer_cancel(timer, NULL) == KERN_SUCCESS);
    assert(ipc_mk_timer_arm(timer, 9000000) == KERN_SUCCESS);
    assert(atomic_load(&g_gen_wakes) == w0 + 3);

    /* 7. 092 #2: the scan bound tracks the highest index ever used. */
    uint32_t peak0 = g_entry_peak;
    mach_port_name_t hi = (1900u << 8) | 3;
    assert(ipc_port_allocate_name(0x103, MACH_PORT_RIGHT_RECEIVE, hi) == KERN_SUCCESS);
    assert(g_entry_peak == 1900 && peak0 < 1900);
    assert(ipc_port_destroy(0x103, hi) == KERN_SUCCESS);
    assert(g_entry_peak == 1900);
    printf("ipc_lock_test: PASS (uncontended_wakes=0, contended_waits=%lu, contended_wakes=%lu, hooks=%lu)\n",
           contended_waits, contended_wakes, atomic_load(&g_hooks_fired));
    return 0;
}
