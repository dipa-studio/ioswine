/* Real Linux pthreads, directed signals and futexes. Read the request count
 * under the production registry lock only to place exit/unmask at a known
 * point in a pending call. No sleeps or guessed interleavings for these races. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include "thread.c"

static const uint32_t worker_port = 0x803;
static pthread_barrier_t ready;
static atomic_uint heartbeat;
static atomic_int command;
enum { SPIN, UNBLOCK, EXIT, SELF_SUSPEND };

long thread_test_gettid(void) { return syscall(__NR_gettid); }

static void park_handler(int sig, siginfo_t *info, void *uc) {
    int saved = errno;
    lsk_thread_park_handler(sig, info, uc);
    errno = saved;
}

static void *worker(void *arg) {
    int blocked = arg != NULL;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, LSK_THREAD_PARK_SIGNAL);
    if (blocked) assert(pthread_sigmask(SIG_BLOCK, &mask, NULL) == 0);
    lsk_thread_reg_add(thread_test_gettid(), NULL, NULL, NULL, worker_port, 0);
    pthread_barrier_wait(&ready);
    for (;;) {
        atomic_fetch_add(&heartbeat, 1);
        switch (atomic_exchange(&command, SPIN)) {
        case UNBLOCK: lsk_thread_child_unblock(); break;
        case EXIT: lsk_thread_exiting(); return NULL;
        case SELF_SUSPEND: assert(lsk_thread_suspend(worker_port) == KERN_SUCCESS); break;
        }
    }
}

static pthread_t start_worker(int blocked) {
    pthread_t t;
    assert(pthread_create(&t, NULL, worker, blocked ? &t : NULL) == 0);
    pthread_barrier_wait(&ready);
    return t;
}

static void *suspend_worker(void *arg) {
    (void)arg;
    return (void *)(intptr_t)lsk_thread_suspend(worker_port);
}

static void await_holds(uint32_t port, unsigned n, int parked) {
    for (;;) {
        uint64_t saved;
        assert(registry_enter(&saved));
        struct thread_rec *r = thread_find(port, 0);
        int found = r && r->holds == n && r->parked == parked;
        registry_leave(saved);
        if (found) return;
        sched_yield();
    }
}

static void await_progress(atomic_uint *counter, unsigned old) {
    while (atomic_load(counter) == old) sched_yield();
}

static void check_stopped(atomic_uint *counter) {
    unsigned old = atomic_load(counter);
    for (int i = 0; i < 512; i++) sched_yield();
    assert(atomic_load(counter) == old);
}

static void join_result(pthread_t t, int expected) {
    void *result;
    assert(pthread_join(t, &result) == 0 && (intptr_t)result == expected);
}

static void concurrent_suspend(void) {
    pthread_t t = start_worker(1), a, b;
    assert(pthread_create(&a, NULL, suspend_worker, NULL) == 0);
    assert(pthread_create(&b, NULL, suspend_worker, NULL) == 0);
    await_holds(worker_port, 2, 0);
    assert(lsk_thread_resume(worker_port) == KERN_FAILURE);
    atomic_store(&command, UNBLOCK);
    join_result(a, KERN_SUCCESS);
    join_result(b, KERN_SUCCESS);
    for (int i = 0; i < 100; i++) {
        assert(lsk_thread_suspend(worker_port) == KERN_SUCCESS);
        assert(lsk_thread_resume(worker_port) == KERN_SUCCESS);
    }
    assert(lsk_thread_resume(worker_port) == KERN_SUCCESS);
    check_stopped(&heartbeat);
    unsigned old = atomic_load(&heartbeat);
    assert(lsk_thread_resume(worker_port) == KERN_SUCCESS);
    await_progress(&heartbeat, old);
    /* Rapid final-resume/re-suspend: the previous handler may still be in
     * sigreturn when a new suspend is issued. */
    for (int i = 0; i < 500; i++) {
        assert(lsk_thread_suspend(worker_port) == KERN_SUCCESS);
        assert(lsk_thread_resume(worker_port) == KERN_SUCCESS);
    }
    atomic_store(&command, EXIT);
    join_result(t, 0);
    assert(lsk_thread_suspend(worker_port) == KERN_INVALID_ARGUMENT);
}

static void cancellation_and_exit(void) {
    pthread_t t = start_worker(1), a;
    assert(lsk_thread_suspend(worker_port) == 49); /* blocked until deadline */
    assert(lsk_thread_resume(worker_port) == KERN_FAILURE);
    atomic_store(&command, UNBLOCK);
    while (atomic_load(&command) != SPIN) sched_yield();
    await_progress(&heartbeat, atomic_load(&heartbeat)); /* stale signal cannot park */
    atomic_store(&command, EXIT);
    join_result(t, 0);

    t = start_worker(1);
    assert(pthread_create(&a, NULL, suspend_worker, NULL) == 0);
    await_holds(worker_port, 1, 0);
    lsk_thread_port_invalidated(worker_port);
    join_result(a, KERN_INVALID_NAME);
    assert(lsk_thread_suspend(worker_port) == KERN_INVALID_ARGUMENT);
    atomic_store(&command, EXIT);
    join_result(t, 0);

    t = start_worker(1);
    assert(pthread_create(&a, NULL, suspend_worker, NULL) == 0);
    await_holds(worker_port, 1, 0);
    atomic_store(&command, EXIT);
    join_result(t, 0);
    /* Reuse the slot AND the numeric port while the old caller is returning. */
    t = start_worker(1);
    join_result(a, 37 /* KERN_TERMINATED */);
    assert(lsk_thread_resume(worker_port) == KERN_FAILURE);
    atomic_store(&command, SELF_SUSPEND);
    await_holds(worker_port, 1, 1);
    check_stopped(&heartbeat);
    assert(lsk_thread_resume(worker_port) == KERN_SUCCESS);
    atomic_store(&command, EXIT);
    join_result(t, 0);
}

static atomic_uint main_ticks;
static atomic_int main_done;
static void *stop_main(void *unused) {
    (void)unused;
    await_progress(&main_ticks, 0);
    assert(lsk_thread_suspend(LSK_MAIN_THREAD_PORT) == KERN_SUCCESS);
    check_stopped(&main_ticks);
    unsigned old = atomic_load(&main_ticks);
    assert(lsk_thread_resume(LSK_MAIN_THREAD_PORT) == KERN_SUCCESS);
    await_progress(&main_ticks, old);
    atomic_store(&main_done, 1);
    return NULL;
}

int main(void) {
    alarm(20);
    struct sigaction sa = { .sa_sigaction = park_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
    assert(sigaction(LSK_THREAD_PARK_SIGNAL, &sa, NULL) == 0);
    assert(pthread_barrier_init(&ready, NULL, 2) == 0);
    assert(lsk_thread_suspend(LSK_MAIN_THREAD_PORT) != 0);
    lsk_thread_park_init();
    assert(lsk_thread_suspend(0) != 0 && lsk_thread_resume(UINT32_MAX) != 0);
    assert(lsk_thread_suspend(0x103) != 0 && lsk_thread_resume(LSK_MAIN_THREAD_PORT) != 0);
    lsk_thread_reg_add(INT32_MAX, NULL, NULL, NULL, worker_port, 0); /* tgkill ESRCH */
    assert(lsk_thread_suspend(worker_port) == 37);
    lsk_thread_reg_remove(worker_port);
    concurrent_suspend();
    cancellation_and_exit();
    pthread_t t;
    assert(pthread_create(&t, NULL, stop_main, NULL) == 0);
    while (!atomic_load(&main_done)) atomic_fetch_add(&main_ticks, 1);
    join_result(t, 0);
    puts("thread_suspend: main, nesting, concurrent acknowledgement, timeout, exit/reuse, self: OK");
    return 0;
}
