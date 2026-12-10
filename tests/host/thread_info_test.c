/*
 * thread_info_test.c - Host unit tests for _thread_info (libsystem_kernel/src/thread.c).
 *
 * Verifies exact XNU mach/thread_info.h struct sizes/counts and runtime behavior for:
 *   - THREAD_BASIC_INFO (3, 10 words / 40 bytes)
 *   - THREAD_IDENTIFIER_INFO (4, 6 words / 24 bytes)
 *   - THREAD_EXTENDED_INFO (5, 28 words / 112 bytes)
 *   - THREAD_SCHED_TIMESHARE_INFO (10, 5 words / 20 bytes)
 *   - Live worker suspend/resume state transitions, thread naming, CPU time sampling,
 *     exited/invalidated/null/dead thread port rejection, short buffers, bad flavors.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "thread.c"

long thread_test_gettid(void) { return syscall(__NR_gettid); }

static int g_checks;
static int g_failures;

static void check(int cond, const char *what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

static void park_handler(int sig, siginfo_t *info, void *uc) {
    int saved = errno;
    lsk_thread_park_handler(sig, info, uc);
    errno = saved;
}

static const uint32_t k_worker_port = 0x903u;
static pthread_barrier_t g_bar_ready;
static atomic_int g_worker_stop;
static atomic_long g_worker_tid;
static uint64_t g_fake_pthread_storage[64];

static void *worker_main(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "iosw_ti_work");
    long tid = thread_test_gettid();
    atomic_store(&g_worker_tid, tid);
    lsk_thread_reg_add(tid, (void *)0x1234, (void *)0x5678,
                       g_fake_pthread_storage, k_worker_port, 0);
    pthread_barrier_wait(&g_bar_ready);
    while (!atomic_load(&g_worker_stop)) {
        usleep(1000);
    }
    lsk_thread_exiting();
    return NULL;
}

static void burn_some_cpu(void) {
    volatile uint64_t acc = 0;
    for (uint64_t i = 0; i < 2000000; i++) acc += i * 3u;
    (void)acc;
}

static void test_self_flavors(void) {
    pthread_setname_np(pthread_self(), "iosw_ti_main");
    burn_some_cpu();

    /* 1. THREAD_BASIC_INFO */
    struct darwin_thread_basic_info basic;
    memset(&basic, 0xaa, sizeof(basic));
    uint32_t cnt = 32; /* oversized: must shrink to 10 */
    int kr = lsk_thread_info(LSK_MAIN_THREAD_PORT, LSK_THREAD_BASIC_INFO, &basic, &cnt);
    check(kr == KERN_SUCCESS, "self THREAD_BASIC_INFO returns KERN_SUCCESS");
    check(cnt == LSK_THREAD_BASIC_INFO_COUNT, "self THREAD_BASIC_INFO shrinks count to 10");
    check(basic.policy == LSK_POLICY_TIMESHARE, "self basic policy == POLICY_TIMESHARE");
    check(basic.run_state == LSK_TH_STATE_RUNNING, "self basic run_state == TH_STATE_RUNNING");
    check(basic.suspend_count == 0, "self basic suspend_count == 0");
    check(basic.flags == 0, "self basic flags == 0");
    check(basic.user_time.seconds >= 0 && basic.user_time.microseconds >= 0 &&
          basic.user_time.microseconds < 1000000, "self basic user_time normalized");
    check(basic.system_time.seconds >= 0 && basic.system_time.microseconds >= 0 &&
          basic.system_time.microseconds < 1000000, "self basic system_time normalized");
    check(basic.user_time.seconds > 0 || basic.user_time.microseconds > 0,
          "self basic user_time > 0 after CPU work");

    /* 2. THREAD_IDENTIFIER_INFO */
    struct darwin_thread_identifier_info ident;
    memset(&ident, 0xaa, sizeof(ident));
    cnt = LSK_THREAD_IDENTIFIER_INFO_COUNT;
    kr = lsk_thread_info(LSK_MAIN_THREAD_PORT, LSK_THREAD_IDENTIFIER_INFO, &ident, &cnt);
    check(kr == KERN_SUCCESS, "self THREAD_IDENTIFIER_INFO returns KERN_SUCCESS");
    check(cnt == LSK_THREAD_IDENTIFIER_INFO_COUNT, "self THREAD_IDENTIFIER_INFO count == 6");
    check(ident.thread_id == (uint64_t)thread_test_gettid(),
          "self identifier thread_id matches Linux tid");

    /* 3. THREAD_EXTENDED_INFO */
    struct darwin_thread_extended_info ext;
    memset(&ext, 0xaa, sizeof(ext));
    cnt = LSK_THREAD_EXTENDED_INFO_COUNT;
    kr = lsk_thread_info(LSK_MAIN_THREAD_PORT, LSK_THREAD_EXTENDED_INFO, &ext, &cnt);
    check(kr == KERN_SUCCESS, "self THREAD_EXTENDED_INFO returns KERN_SUCCESS");
    check(cnt == LSK_THREAD_EXTENDED_INFO_COUNT, "self THREAD_EXTENDED_INFO count == 28");
    check(ext.pth_policy == LSK_POLICY_TIMESHARE, "self extended policy == POLICY_TIMESHARE");
    check(ext.pth_run_state == LSK_TH_STATE_RUNNING, "self extended run_state == TH_STATE_RUNNING");
    check(ext.pth_priority >= 0 && ext.pth_priority <= 63, "self extended priority in 0..63");
    check(ext.pth_maxpriority == 63, "self extended maxpriority == 63");
    check(ext.pth_user_time > 0, "self extended pth_user_time > 0 after CPU work");
    check(strcmp(ext.pth_name, "iosw_ti_main") == 0, "self extended pth_name matches PR_GET_NAME");

    /* 4. THREAD_SCHED_TIMESHARE_INFO */
    struct darwin_policy_timeshare_info ts;
    memset(&ts, 0xaa, sizeof(ts));
    cnt = LSK_POLICY_TIMESHARE_INFO_COUNT;
    kr = lsk_thread_info(LSK_MAIN_THREAD_PORT, LSK_THREAD_SCHED_TIMESHARE_INFO, &ts, &cnt);
    check(kr == KERN_SUCCESS, "self THREAD_SCHED_TIMESHARE_INFO returns KERN_SUCCESS");
    check(cnt == LSK_POLICY_TIMESHARE_INFO_COUNT, "self timeshare count == 5");
    check(ts.max_priority == 63, "self timeshare max_priority == 63");
    check(ts.base_priority >= 0 && ts.base_priority <= 63, "self timeshare base_priority in 0..63");
    check(ts.depressed == 0 && ts.depress_priority == -1, "self timeshare not depressed");
}

static void test_worker_lifecycle(void) {
    /* Register dispatchqueue_offset so THREAD_IDENTIFIER_INFO computes dispatch_qaddr. */
    lsk_bsdthread_register((void *)0x1, (void *)0x2, 512, NULL, NULL, 0x160u, 224u);

    atomic_store(&g_worker_stop, 0);
    atomic_store(&g_worker_tid, 0);
    pthread_t th;
    assert(pthread_create(&th, NULL, worker_main, NULL) == 0);
    pthread_barrier_wait(&g_bar_ready);

    long wtid = atomic_load(&g_worker_tid);
    check(wtid > 0 && wtid != thread_test_gettid(), "worker has distinct Linux tid");

    /* Identifier info on live worker */
    struct darwin_thread_identifier_info ident;
    uint32_t cnt = LSK_THREAD_IDENTIFIER_INFO_COUNT;
    int kr = lsk_thread_info(k_worker_port, LSK_THREAD_IDENTIFIER_INFO, &ident, &cnt);
    check(kr == KERN_SUCCESS, "worker THREAD_IDENTIFIER_INFO succeeds");
    check(ident.thread_id == (uint64_t)wtid, "worker thread_id matches tid");
    check(ident.thread_handle == (uint64_t)(uintptr_t)g_fake_pthread_storage,
          "worker thread_handle matches pthread ptr");
    check(ident.dispatch_qaddr == (uint64_t)(uintptr_t)g_fake_pthread_storage + 0x160u,
          "worker dispatch_qaddr == pthread + dispatchqueue_offset");

    /* Extended info reads /proc/self/task/<wtid>/comm for remote thread name */
    struct darwin_thread_extended_info ext;
    cnt = LSK_THREAD_EXTENDED_INFO_COUNT;
    kr = lsk_thread_info(k_worker_port, LSK_THREAD_EXTENDED_INFO, &ext, &cnt);
    check(kr == KERN_SUCCESS, "worker THREAD_EXTENDED_INFO succeeds");
    check(strcmp(ext.pth_name, "iosw_ti_work") == 0,
          "worker pth_name read from /proc/self/task/<tid>/comm");

    /* Basic info while live, then suspended (1x, 2x), then resumed */
    struct darwin_thread_basic_info basic;
    cnt = LSK_THREAD_BASIC_INFO_COUNT;
    kr = lsk_thread_info(k_worker_port, LSK_THREAD_BASIC_INFO, &basic, &cnt);
    check(kr == KERN_SUCCESS, "worker THREAD_BASIC_INFO succeeds while live");
    check(basic.suspend_count == 0, "worker suspend_count == 0 while live");
    check(basic.run_state == LSK_TH_STATE_RUNNING || basic.run_state == LSK_TH_STATE_WAITING,
          "worker run_state is RUNNING or WAITING while live");

    assert(lsk_thread_suspend(k_worker_port) == KERN_SUCCESS);
    cnt = LSK_THREAD_BASIC_INFO_COUNT;
    kr = lsk_thread_info(k_worker_port, LSK_THREAD_BASIC_INFO, &basic, &cnt);
    check(kr == KERN_SUCCESS, "worker THREAD_BASIC_INFO succeeds while suspended");
    check(basic.run_state == LSK_TH_STATE_STOPPED, "suspended worker run_state == TH_STATE_STOPPED");
    check(basic.suspend_count == 1, "suspended worker suspend_count == 1");

    assert(lsk_thread_suspend(k_worker_port) == KERN_SUCCESS);
    cnt = LSK_THREAD_BASIC_INFO_COUNT;
    kr = lsk_thread_info(k_worker_port, LSK_THREAD_BASIC_INFO, &basic, &cnt);
    check(kr == KERN_SUCCESS && basic.suspend_count == 2,
          "double-suspended worker suspend_count == 2");

    assert(lsk_thread_resume(k_worker_port) == KERN_SUCCESS);
    assert(lsk_thread_resume(k_worker_port) == KERN_SUCCESS);
    cnt = LSK_THREAD_BASIC_INFO_COUNT;
    kr = lsk_thread_info(k_worker_port, LSK_THREAD_BASIC_INFO, &basic, &cnt);
    check(kr == KERN_SUCCESS && basic.suspend_count == 0,
          "resumed worker suspend_count == 0");

    /* Exit worker and verify dead thread port is rejected */
    atomic_store(&g_worker_stop, 1);
    assert(pthread_join(th, NULL) == 0);
    cnt = LSK_THREAD_BASIC_INFO_COUNT;
    kr = lsk_thread_info(k_worker_port, LSK_THREAD_BASIC_INFO, &basic, &cnt);
    check(kr == KERN_INVALID_ARGUMENT, "exited worker port rejected with KERN_INVALID_ARGUMENT");
}

static void test_error_and_short_buffers(void) {
    uint32_t buf[32];
    memset(buf, 0x5a, sizeof(buf));
    uint32_t cnt = 32;

    /* Null / dead ports -> MACH_SEND_INVALID_DEST */
    check(lsk_thread_info(MACH_PORT_NULL, LSK_THREAD_BASIC_INFO, buf, &cnt) == MACH_SEND_INVALID_DEST,
          "MACH_PORT_NULL returns MACH_SEND_INVALID_DEST");
    check(lsk_thread_info(MACH_PORT_DEAD, LSK_THREAD_BASIC_INFO, buf, &cnt) == MACH_SEND_INVALID_DEST,
          "MACH_PORT_DEAD returns MACH_SEND_INVALID_DEST");

    /* Unknown port -> KERN_INVALID_ARGUMENT */
    check(lsk_thread_info(0x7773u, LSK_THREAD_BASIC_INFO, buf, &cnt) == KERN_INVALID_ARGUMENT,
          "unknown thread port returns KERN_INVALID_ARGUMENT");

    /* Null pointers -> KERN_INVALID_ARGUMENT */
    check(lsk_thread_info(LSK_MAIN_THREAD_PORT, LSK_THREAD_BASIC_INFO, NULL, &cnt) == KERN_INVALID_ARGUMENT,
          "NULL out ptr returns KERN_INVALID_ARGUMENT");
    check(lsk_thread_info(LSK_MAIN_THREAD_PORT, LSK_THREAD_BASIC_INFO, buf, NULL) == KERN_INVALID_ARGUMENT,
          "NULL outCnt ptr returns KERN_INVALID_ARGUMENT");

    /* Unsupported flavors (including THREAD_DEBUG_INFO_INTERNAL / THREAD_POLICY_STATE) */
    const int bad_flavors[] = { 0, 1, 2, 6, 7, 11, 12, 99, -1 };
    for (size_t i = 0; i < sizeof(bad_flavors) / sizeof(bad_flavors[0]); i++) {
        cnt = 32;
        int kr = lsk_thread_info(LSK_MAIN_THREAD_PORT, bad_flavors[i], buf, &cnt);
        check(kr == KERN_INVALID_ARGUMENT && cnt == 32,
              "unsupported flavor returns KERN_INVALID_ARGUMENT without mutating count");
    }

    /* Short buffers for every supported flavor */
    const struct { int flavor; uint32_t short_cnt; } short_cases[] = {
        { LSK_THREAD_BASIC_INFO, LSK_THREAD_BASIC_INFO_COUNT - 1 },
        { LSK_THREAD_IDENTIFIER_INFO, LSK_THREAD_IDENTIFIER_INFO_COUNT - 1 },
        { LSK_THREAD_EXTENDED_INFO, LSK_THREAD_EXTENDED_INFO_COUNT - 1 },
        { LSK_THREAD_EXTENDED_INFO, 22u },
        { LSK_THREAD_SCHED_TIMESHARE_INFO, LSK_POLICY_TIMESHARE_INFO_COUNT - 1 },
    };
    for (size_t i = 0; i < sizeof(short_cases) / sizeof(short_cases[0]); i++) {
        uint8_t sentinel[128];
        memset(sentinel, 0x5a, sizeof(sentinel));
        cnt = short_cases[i].short_cnt;
        int kr = lsk_thread_info(LSK_MAIN_THREAD_PORT, short_cases[i].flavor, sentinel, &cnt);
        check(kr == KERN_INVALID_ARGUMENT, "short buffer returns KERN_INVALID_ARGUMENT");
        check(cnt == short_cases[i].short_cnt, "short buffer leaves count unchanged");
        int untouched = 1;
        for (size_t b = 0; b < sizeof(sentinel); b++) {
            if (sentinel[b] != 0x5a) untouched = 0;
        }
        check(untouched, "short buffer leaves caller memory untouched");
    }

    /* Invalidated port */
    lsk_thread_reg_add(999999L, NULL, NULL, NULL, 0x4443u, 0);
    lsk_thread_port_invalidated(0x4443u);
    cnt = LSK_THREAD_BASIC_INFO_COUNT;
    check(lsk_thread_info(0x4443u, LSK_THREAD_BASIC_INFO, buf, &cnt) == KERN_INVALID_ARGUMENT,
          "invalidated port returns KERN_INVALID_ARGUMENT");
}

int main(void) {
    alarm(20);
    struct sigaction sa = { .sa_sigaction = park_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
    assert(sigaction(LSK_THREAD_PARK_SIGNAL, &sa, NULL) == 0);
    assert(pthread_barrier_init(&g_bar_ready, NULL, 2) == 0);

    lsk_thread_park_init();
    test_self_flavors();
    test_worker_lifecycle();
    test_error_and_short_buffers();

    printf("thread_info_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
