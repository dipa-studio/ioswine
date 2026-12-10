/*
 * thread_reg_test.c - Host unit test for libsystem_kernel/src/thread.c (task 048).
 *
 * Exercises:
 *   1. Live-thread registry add/remove via bsdthread_create, bsdthread_terminate,
 *      and workqueue/workloop spawn hooks (lsk_wq_thread_on_spawn / _wlh).
 *   2. "[thread] wq-create ..." and "[thread] create ..." trace gating on g_ipc_trace.
 *   3. lsk_thread_dump() formatting (including ulock wait info and wq flags) and
 *      the invariant that every dumped line is emitted in a single write() call.
 *   4. Table-full handling (MAX_THREAD_RECS = 128) and slot reuse.
 *   5. Concurrent add/remove and lock-free dump under host pthreads.
 *   6. lsk_pthread_sigmask Darwin->Linux translation and SIGQUIT/SIGUSR2 protection.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <asm/unistd.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "thread_debug.h"
#include "thread_suspend.h"
#define MACH_INSPECTION_HOST_TEST 1
#include "vm.c"
/* The generic host shim maps open/read for /proc/stat, but not sysinfo. */
#define SYS_sysinfo 179
#undef sys1
#define sys1(n, a) ((n) == SYS_sysinfo ? syscall(__NR_sysinfo, (long)(a)) : sys6(n, (long)(a), 0, 0, 0, 0, 0))
#include "mach.c"

/* Use the real IPC table for inspection. The older clone-failure fixtures
 * below override only allocation/rollback to inject specific port names. */
#define ipc_port_allocate_thread real_allocate_thread_port
#define ipc_thread_port_rollback real_rollback_thread_port
#include "ipc.c"
#undef ipc_port_allocate_thread
#undef ipc_thread_port_rollback
/* This fixture does not send messages or run any of the service handlers. */
uint64_t mach_absolute_time(void) { return 0; }
int mach_timebase_info(struct mach_timebase_info *info) { (void)info; return 0; }
int launchd_process_msg(const mach_msg_header_t *m, uint32_t s, uint8_t *r, uint32_t c, uint32_t *rs) { (void)m;(void)s;(void)r;(void)c;(void)rs; return -1; }
int bks_display_process_msg(const mach_msg_header_t *m, uint32_t s, uint8_t *r, uint32_t c, uint32_t *rs) { (void)m;(void)s;(void)r;(void)c;(void)rs; return -1; }
int svchost_process_msg(const mach_msg_header_t *m, uint32_t s, uint8_t *r, uint32_t c, uint32_t *rs) { (void)m;(void)s;(void)r;(void)c;(void)rs; return -1; }
int iokit_process_msg(const mach_msg_header_t *m, uint32_t s, uint8_t *r, uint32_t c, uint32_t *rs) { (void)m;(void)s;(void)r;(void)c;(void)rs; return -1; }
int hidsys_process_msg(const mach_msg_header_t *m, uint32_t s, uint8_t *r, uint32_t c, uint32_t *rs) { (void)m;(void)s;(void)r;(void)c;(void)rs; return -1; }
int hidsys_is_enabled(void) { return 0; }
int notifyd_process_msg(const mach_msg_header_t *m, uint32_t s, uint8_t *r, uint32_t c, uint32_t *rs) { (void)m;(void)s;(void)r;(void)c;(void)rs; return -1; }
void fakeboard_note_w00t(uint32_t p, uint32_t e) { (void)p; (void)e; }
int fakeboard_next_callout(uint8_t *b, uint32_t c, uint32_t *l, uint32_t *id) { (void)b;(void)c;(void)l;(void)id; return 0; }
void carender_init(void) {}
void snapshot_init(void) {}

uint32_t *iosw_ref_mach_task_self_;
extern int thread_policy(uint32_t, int, const int *, uint32_t, int) __asm__("_thread_policy");
extern int thread_policy_set(uint32_t, unsigned, const uint32_t *, uint32_t) __asm__("_thread_policy_set");
extern int thread_policy_get(uint32_t, unsigned, uint32_t *, uint32_t *, int *) __asm__("_thread_policy_get");

/* Declarations from libsystem_kernel/src/thread.c (compiled with -DTHREAD_HOST_TEST). */
int lsk_bsdthread_register(void *threadstart, void *wqthread, int pthsize, void *dummy_val,
                           void *targetconc_ptr, uint64_t dispatchqueue_offset, uint64_t tsd_offset)
    __asm__("___bsdthread_register");
int lsk_bsdthread_create(void *func, void *arg, void *stack, void *pthread, unsigned int flags)
    __asm__("___bsdthread_create");
void lsk_bsdthread_terminate(void *stackaddr, size_t size, uint32_t kport, uint32_t sem)
    __asm__("___bsdthread_terminate");
int lsk_pthread_sigmask(int how, const void *set, void *oset)
    __asm__("___pthread_sigmask");

void lsk_thread_reg_add(long tid, void *func, void *arg, void *pthread, uint32_t kport, uint32_t wq_flags);
void lsk_thread_reg_remove(uint32_t kport);
void lsk_thread_reg_reset(void);
void lsk_thread_dump(void);
void lsk_wq_thread_on_spawn(void *pthread, uint32_t kport, uint32_t flags);
void lsk_wq_thread_on_spawn_wlh(void *pthread, uint32_t kport, uint32_t flags, uint64_t wlh);
void *workq_get_wqthread(void);

void lsk_test_ulock_dbg_set(uint32_t op, void *addr, uint64_t val, uint32_t sleeping);

/* ---- Stubs required by thread.c ---- */
static int g_last_errno = 0;
void set_errno(int err) { g_last_errno = err; }
int linux_to_darwin_errno(long linux_err) { return (int)(linux_err < 0 ? -linux_err : linux_err); }

static uint32_t g_next_kport = 0x1003;
static uint32_t peer_port;
static uint32_t send_refs(uint32_t port) {
    uint32_t refs;
    assert(ipc_port_get_refs(0x103, port, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS);
    return refs;
}
static uint32_t rolled_back;
void ipc_thread_port_rollback(uint32_t port) {
    assert(rolled_back == 0);
    rolled_back = port;
}
uint32_t ipc_port_allocate_thread(void) {
    return __atomic_fetch_add(&g_next_kport, 4, __ATOMIC_RELAXED);
}

static _Thread_local long g_fake_tid = 2000;
long thread_test_gettid(void) {
    return g_fake_tid;
}

static long g_clone_ret = 3000;
static unsigned g_clone_calls;
long __iosw_raw_clone(unsigned long flags, void *newsp, int *parent_tid, unsigned long tls, int *child_tid) {
    (void)flags; (void)newsp; (void)parent_tid; (void)tls; (void)child_tid;
    g_clone_calls++;
    return g_clone_ret;
}

static int g_sigmask_last_how = -1;
static uint64_t g_sigmask_cur = 0;
int thread_test_rt_sigprocmask(int how, const uint64_t *set, uint64_t *oset) {
    if (oset) *oset = g_sigmask_cur;
    if (set) {
        g_sigmask_last_how = how;
        if (how == 0) g_sigmask_cur |= *set;
        else if (how == 1) g_sigmask_cur &= ~(*set);
        else if (how == 2) g_sigmask_cur = *set;
        else return 22;
    }
    return 0;
}

/* ---- Write capture for verifying exact single-write() per line ---- */
#define MAX_CAP_LINES 256
static char g_cap_lines[MAX_CAP_LINES][512];
static size_t g_cap_lens[MAX_CAP_LINES];
static int g_cap_count = 0;
static pthread_mutex_t g_cap_mu = PTHREAD_MUTEX_INITIALIZER;

long (*g_thread_test_write_hook)(int fd, const void *buf, size_t len) = NULL;

static long capture_write(int fd, const void *buf, size_t len) {
    assert(fd == 2);
    pthread_mutex_lock(&g_cap_mu);
    if (g_cap_count < MAX_CAP_LINES) {
        size_t copy = len < 511 ? len : 511;
        memcpy(g_cap_lines[g_cap_count], buf, copy);
        g_cap_lines[g_cap_count][copy] = '\0';
        g_cap_lens[g_cap_count] = len;
        g_cap_count++;
    }
    pthread_mutex_unlock(&g_cap_mu);
    return (long)len;
}

static void cap_reset(void) {
    pthread_mutex_lock(&g_cap_mu);
    g_cap_count = 0;
    pthread_mutex_unlock(&g_cap_mu);
}

static int g_checks = 0;
static int g_failures = 0;
#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void test_main_thread_identity(void) {
    /* 23G90 pthread_threadid_np reads pthread+216; an ERRORCHECK mutex
     * compares that ID to its initially zero owner even on the first lock. */
    uint64_t pthread_words[32] = {0};
    uint64_t *tsd = &pthread_words[224 / sizeof(uint64_t)];
    int main_errno = 0;
    lsk_thread_init_main_tsd(tsd, &main_errno);
    CHECK(pthread_words[216 / sizeof(uint64_t)] == (uint64_t)thread_test_gettid());
    CHECK(tsd[1] == (uintptr_t)&main_errno);
    CHECK(tsd[3] == LSK_MAIN_THREAD_PORT);
}

static void test_empty_dump(void) {
    lsk_thread_reg_reset();
    g_thread_test_write_hook = capture_write;
    cap_reset();

    lsk_thread_dump();
    CHECK(g_cap_count == 1);
    CHECK(strcmp(g_cap_lines[0], "[lsk THREADS] live threads:\n") == 0);
}

static void test_bsdthread_and_wq_create(void) {
    lsk_thread_reg_reset();
    g_thread_test_write_hook = capture_write;

    void *fake_threadstart = (void *)0x180012340ULL;
    void *fake_wqthread = (void *)0x180056780ULL;
    int feat = lsk_bsdthread_register(fake_threadstart, fake_wqthread, 4096, NULL, NULL, 0, 224);
    CHECK(feat == 0x402000de);
    CHECK(workq_get_wqthread() == fake_wqthread);

    /* 1. bsdthread_create with g_ipc_trace = 1 */
    uint8_t pth_buf[1024] __attribute__((aligned(16)));
    uint8_t stk_buf[4096] __attribute__((aligned(16)));
    memset(pth_buf, 0, sizeof(pth_buf));
    *(uint64_t *)(pth_buf + 176) = (uint64_t)(stk_buf + sizeof(stk_buf));
    *(uint64_t *)(pth_buf + 184) = (uint64_t)stk_buf;

    g_ipc_trace = 1;
    g_clone_ret = 0x1111;
    cap_reset();
    int rc = lsk_bsdthread_create((void *)0x100004000ULL, (void *)0xdeadbeefULL,
                                  stk_buf + sizeof(stk_buf), pth_buf, 0);
    CHECK(rc == 0);
    CHECK(g_cap_count == 1);
    CHECK(strstr(g_cap_lines[0], "[thread] create func=0x100004000 arg=0xdeadbeef") != NULL);
    CHECK(strstr(g_cap_lines[0], "tid=1111\n") != NULL);

    /* 2. bsdthread_create with g_ipc_trace = 0 still registers without logging */
    g_ipc_trace = 0;
    g_clone_ret = 0x1112;
    cap_reset();
    rc = lsk_bsdthread_create((void *)0x100005000ULL, (void *)0xcafebabeULL,
                              stk_buf + sizeof(stk_buf), pth_buf, 0);
    CHECK(rc == 0);
    CHECK(g_cap_count == 0);

    /* The IPC allocator's exhaustion fallback must never start a second
     * guest thread with the main thread's identity. */
    uint32_t next_port = g_next_kport;
    unsigned clone_calls = g_clone_calls;
    g_next_kport = 0x303;
    CHECK(lsk_bsdthread_create(NULL, NULL, stk_buf + sizeof(stk_buf), pth_buf, 0) == -1);
    CHECK(g_last_errno == 11 && g_clone_calls == clone_calls);
    CHECK(rolled_back == 0);
    g_next_kport = next_port;
    g_clone_ret = -12; /* a real allocation followed by clone ENOMEM */
    CHECK(lsk_bsdthread_create(NULL, NULL, stk_buf + sizeof(stk_buf), pth_buf, 0) == -1);
    CHECK(g_last_errno == 12 && g_clone_calls == clone_calls + 1 && rolled_back == next_port);
    rolled_back = 0;

    /* 3. Workqueue/workloop spawns: kevent, workloop, plain workq */
    g_ipc_trace = 1;
    uint8_t wq_mem[0x600] __attribute__((aligned(16)));
    memset(wq_mem, 0, sizeof(wq_mem));
    void *wq_pth = wq_mem + 0x500;

    /* 3a. kevent (uses self - 0x488 via lsk_wq_thread_on_spawn) */
    *(uint64_t *)((uintptr_t)wq_pth - 0x488) = (uint64_t)-4; /* DISPATCH_WLH_ANON */
    g_fake_tid = 0x2221;
    cap_reset();
    lsk_wq_thread_on_spawn(wq_pth, 0x2003, 0x002c0006u /* TSD_BASE_SET | KEVENT | NEWSPI | PRIO_QOS | 6 */);
    CHECK(g_cap_count == 1);
    CHECK(strstr(g_cap_lines[0], "[thread] wq-create tid=0x2221 prio=0x2c0006 kevent id=0xfffffffffffffffc ") != NULL);
    CHECK(strstr(g_cap_lines[0], "kport=0x2003\n") != NULL);

    /* 3b. workloop */
    *(uint64_t *)((uintptr_t)wq_pth - 0x488) = 0x123456789abcdef0ULL;
    g_fake_tid = 0x2222;
    cap_reset();
    lsk_wq_thread_on_spawn(wq_pth, 0x2007, 0x00640004u /* TSD_BASE_SET | WORKLOOP | NEWSPI | PRIO_QOS | 4 */);
    CHECK(g_cap_count == 1);
    CHECK(strstr(g_cap_lines[0], "[thread] wq-create tid=0x2222 prio=0x640004 workloop id=0x123456789abcdef0 ") != NULL);

    /* 3c. plain reqthreads workq */
    *(uint64_t *)((uintptr_t)wq_pth - 0x488) = 0;
    g_fake_tid = 0x2223;
    cap_reset();
    lsk_wq_thread_on_spawn(wq_pth, 0x200b, 0x00240004u);
    CHECK(g_cap_count == 1);
    CHECK(strstr(g_cap_lines[0], "[thread] wq-create tid=0x2223 prio=0x240004 workq id=0x0 ") != NULL);

    /* 3d. Trace disabled: still registers, emits no wq-create line */
    g_ipc_trace = 0;
    g_fake_tid = 0x2224;
    cap_reset();
    lsk_wq_thread_on_spawn_wlh(wq_pth, 0x200f, 0x00640004u, 0x7777ULL);
    CHECK(g_cap_count == 0);

    /* Attach ulock wait state to tid 0x2222 */
    g_fake_tid = 0x2222;
    lsk_test_ulock_dbg_set(0x101, (void *)0x1800aabb0ULL, 0, 1);

    /* Dump all 6 threads and verify each line is one write() */
    cap_reset();
    lsk_thread_dump();
    CHECK(g_cap_count == 7);
    for (int i = 0; i < g_cap_count; i++) {
        CHECK(g_cap_lens[i] > 0);
        CHECK(g_cap_lines[i][g_cap_lens[i] - 1] == '\n');
        /* Exactly one newline per write() */
        char *first_nl = strchr(g_cap_lines[i], '\n');
        CHECK(first_nl == &g_cap_lines[i][g_cap_lens[i] - 1]);
    }
    CHECK(strcmp(g_cap_lines[0], "[lsk THREADS] live threads:\n") == 0);
    CHECK(strstr(g_cap_lines[1], "[lsk THREAD] tid=1111 func=0x100004000 ") != NULL);
    CHECK(strstr(g_cap_lines[3], "[lsk THREAD] tid=2221 func=0x180056780 arg=0xfffffffffffffffc ") != NULL);
    CHECK(strstr(g_cap_lines[3], " wq=0x2c0006") != NULL);
    CHECK(strstr(g_cap_lines[4], "[lsk THREAD] tid=2222 func=0x180056780 arg=0x123456789abcdef0 ") != NULL);
    CHECK(strstr(g_cap_lines[4], " ulock op=0x101 addr=0x1800aabb0\n") != NULL);
    CHECK(strstr(g_cap_lines[6], "[lsk THREAD] tid=2224 func=0x180056780 arg=0x7777 ") != NULL);
    lsk_test_ulock_dbg_set(0, NULL, 0, 0);

    /* Remove 0x2003 via lsk_bsdthread_terminate and 0x200f via lsk_thread_reg_remove */
    g_ipc_trace = 1;
    cap_reset();
    g_fake_tid = 0x2221; /* termination retires the calling thread */
    lsk_bsdthread_terminate(NULL, 0, 0x2003, 0);
    CHECK(g_cap_count == 1);
    CHECK(strcmp(g_cap_lines[0], "[thread] exit kport=0x2003\n") == 0);

    lsk_thread_reg_remove(0x200f);
    lsk_thread_reg_remove(0x99999); /* non-existent: safe no-op */

    cap_reset();
    lsk_thread_dump();
    CHECK(g_cap_count == 5);
    for (int i = 1; i < g_cap_count; i++) {
        CHECK(strstr(g_cap_lines[i], "kport=0x2003") == NULL);
        CHECK(strstr(g_cap_lines[i], "kport=0x200f") == NULL);
    }
}

static void test_capacity_and_reuse(void) {
    lsk_thread_reg_reset();
    g_thread_test_write_hook = capture_write;
    g_ipc_trace = 0;

    for (uint32_t i = 0; i < 128; i++) {
        lsk_thread_reg_add((long)(4000 + i), (void *)0x1000, (void *)(uintptr_t)i,
                           (void *)0x2000, 0x5000 + i, 0);
    }

    /* 129th fails silently in registry, still prints wq-create when traced */
    uint8_t pthread_buf[1024] __attribute__((aligned(16))) = {0};
    uint8_t stack_buf[4096] __attribute__((aligned(16)));
    uint32_t next_port = g_next_kport;
    unsigned clone_calls = g_clone_calls;
    CHECK(lsk_bsdthread_create(NULL, NULL, stack_buf + sizeof stack_buf, pthread_buf, 0) == -1);
    CHECK(g_clone_calls == clone_calls && rolled_back == next_port && g_last_errno == 11);
    rolled_back = 0;
    g_ipc_trace = 1;
    g_fake_tid = 9999;
    cap_reset();
    lsk_wq_thread_on_spawn_wlh((void *)0x3000, 0x6000, 0x640004u, 0xabcdULL);
    CHECK(g_cap_count == 1);
    CHECK(strstr(g_cap_lines[0], "[thread] wq-create tid=0x270f ") != NULL);

    cap_reset();
    lsk_thread_dump();
    CHECK(g_cap_count == 129); /* header + 128 entries */

    /* Remove one and verify reuse */
    lsk_thread_reg_remove(0x5005);
    lsk_wq_thread_on_spawn_wlh((void *)0x3000, 0x6001, 0x640004u, 0xbeefULL);

    cap_reset();
    lsk_thread_dump();
    CHECK(g_cap_count == 129);
    int found_beef = 0, found_5005 = 0;
    for (int i = 1; i < g_cap_count; i++) {
        if (strstr(g_cap_lines[i], "arg=0xbeef") && strstr(g_cap_lines[i], "kport=0x6001")) found_beef = 1;
        if (strstr(g_cap_lines[i], "kport=0x5005")) found_5005 = 1;
    }
    CHECK(found_beef == 1);
    CHECK(found_5005 == 0);
}

static void *mt_worker(void *arg) {
    uint32_t base = (uint32_t)(uintptr_t)arg;
    g_fake_tid = 0x4000 + 64 * base; /* four writers collide on slot zero */
    for (int iter = 0; iter < 500; iter++) {
        lsk_test_ulock_dbg_set(base + 1, (void *)(uintptr_t)(base + 0x1000), base + 0x2000, 1);
        uint32_t kp = 0x8000u + base * 16u + (uint32_t)(iter % 4);
        lsk_thread_reg_add((long)(7000 + base * 16 + (iter % 4)),
                           (void *)0x180010000ULL, (void *)(uintptr_t)iter,
                           (void *)0x200000000ULL, kp, 0x640004u);
        if ((iter & 3) == 3) {
            for (uint32_t k = 0; k < 4; k++) {
                lsk_thread_reg_remove(0x8000u + base * 16u + k);
            }
        }
    }
    return NULL;
}

static long mt_check_write(int fd, const void *buf, size_t len) {
    assert(fd == 2);
    const char *s = (const char *)buf;
    assert(len > 0 && s[len - 1] == '\n');
    return (long)len;
}

static void test_concurrent_reg_and_dump(void) {
    lsk_thread_reg_reset();
    g_ipc_trace = 0;
    g_thread_test_write_hook = mt_check_write;

    pthread_t th[4];
    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&th[i], NULL, mt_worker, (void *)(uintptr_t)i) == 0);
    }
    for (int d = 0; d < 200; d++) {
        lsk_thread_dump();
        struct ulock_dbg dbg;
        if (lsk_ulock_dbg_read(0, &dbg)) {
            unsigned writer = (unsigned)(dbg.tid - 0x4000) / 64;
            assert(writer < 4 && dbg.op == writer + 1 && dbg.addr == writer + 0x1000 && dbg.val == writer + 0x2000);
        }
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    g_thread_test_write_hook = capture_write;
    cap_reset();
    lsk_thread_dump();
    CHECK(g_cap_count >= 1);
}

static void test_pthread_sigmask(void) {
    g_sigmask_cur = 0;
    g_sigmask_last_how = -1;

    /* Invalid how returns EINVAL (22) */
    uint32_t set = 0xffffffffu;
    uint32_t oset = 0;
    CHECK(lsk_pthread_sigmask(99, &set, &oset) == 22);

    /* Darwin SIG_BLOCK=1 translates to Linux 0 and strips SIGQUIT(3), SIGUSR2(12), SIGSYS(31) */
    CHECK(lsk_pthread_sigmask(1, &set, &oset) == 0);
    CHECK(g_sigmask_last_how == 0);
    CHECK((g_sigmask_cur & (1ULL << (3 - 1))) == 0);
    CHECK((g_sigmask_cur & (1ULL << (12 - 1))) == 0);
    CHECK((g_sigmask_cur & (1ULL << (31 - 1))) == 0);
    CHECK((g_sigmask_cur & (1ULL << (15 - 1))) != 0); /* SIGTERM still allowed */

    /* Darwin SIG_UNBLOCK=2 translates to Linux 1 */
    uint32_t unb = (1u << (15 - 1));
    CHECK(lsk_pthread_sigmask(2, &unb, &oset) == 0);
    CHECK(g_sigmask_last_how == 1);
    CHECK((oset & (1u << (15 - 1))) != 0);
    CHECK((g_sigmask_cur & (1ULL << (15 - 1))) == 0);

    /* Darwin SIG_SETMASK=3 translates to Linux 2 and protects SIGQUIT/SIGUSR2/SIGSYS */
    CHECK(lsk_pthread_sigmask(3, &set, NULL) == 0);
    CHECK(g_sigmask_last_how == 2);
    CHECK((g_sigmask_cur & (1ULL << (3 - 1))) == 0);
    CHECK((g_sigmask_cur & (1ULL << (12 - 1))) == 0);
    CHECK((g_sigmask_cur & (1ULL << (31 - 1))) == 0);
}

/* ---- __pthread_kill: thread port -> Linux tid, Darwin -> Linux signal ---- */
int lsk_pthread_kill(uint32_t port, int sig) __asm__("___pthread_kill");
static int g_guest_disp[32];
int lsk_sig_guest_disposition(int sig) { return sig > 0 && sig < 32 ? g_guest_disp[sig] : 0; }
static long g_tgkill_tid = -1;
static int g_tgkill_sig = -1, g_tgkill_real;
static long g_tgkill_ret;
long thread_test_tgkill(long tid, int sig) {
    g_tgkill_tid = tid;
    g_tgkill_sig = sig;
    if (g_tgkill_real) {
        long rc = syscall(__NR_tgkill, (long)getpid(), tid, sig);
        return rc < 0 ? -errno : rc;
    }
    return g_tgkill_ret;
}
static volatile sig_atomic_t g_usr1_hits;
static void on_usr1(int sig) { (void)sig; g_usr1_hits++; }

static void test_pthread_kill(void) {
    lsk_thread_reg_reset();
    lsk_thread_reg_add(4242, NULL, NULL, NULL, 0x6003, 0);
    lsk_thread_reg_add(4343, NULL, NULL, NULL, 0x6007, 0);
#define KILL_EXPECT(port, dsig, rc, tid, lsig) do { \
        g_tgkill_tid = -1; g_tgkill_sig = -1; g_last_errno = 0; \
        CHECK(lsk_pthread_kill(port, dsig) == (rc)); \
        CHECK(g_tgkill_tid == (tid) && g_tgkill_sig == (lsig)); \
    } while (0)
    /* abort(): Darwin SIGABRT 6 to the caller's own Linux tid. */
    KILL_EXPECT(0x6003, 6, 0, 4242, 6);
    KILL_EXPECT(0x6007, 6, 0, 4343, 6);
    /* Numbers that differ: SIGUSR1 30 -> 10, SIGUSR2 31 -> 12, SIGBUS 10 -> 7. */
    KILL_EXPECT(0x6003, 30, 0, 4242, 10);
    KILL_EXPECT(0x6003, 31, 0, 4242, 12);
    KILL_EXPECT(0x6003, 10, 0, 4242, 7);
    /* sig 0, default-discarded signals and EMT/INFO: existence check only. */
    KILL_EXPECT(0x6003, 0, 0, 4242, 0);
    KILL_EXPECT(0x6003, 20 /* SIGCHLD */, 0, 4242, 0);
    KILL_EXPECT(0x6003, 28 /* SIGWINCH */, 0, 4242, 0);
    KILL_EXPECT(0x6003, 7 /* SIGEMT */, 0, 4242, 0);
    /* A guest handler (only shadowed) or SIG_IGN is not delivered. */
    g_guest_disp[30] = 2;
    KILL_EXPECT(0x6003, 30, 0, 4242, 0);
    g_guest_disp[6] = 1;
    KILL_EXPECT(0x6003, 6, 0, 4242, 0);
    g_guest_disp[6] = 0;
    g_guest_disp[30] = 0;
    /* Unknown, null or dead ports: ESRCH without a syscall. Bad signal: EINVAL. */
    KILL_EXPECT(0x6011, 6, -1, -1, -1);
    CHECK(g_last_errno == 3);
    KILL_EXPECT(0, 6, -1, -1, -1);
    CHECK(g_last_errno == 3);
    KILL_EXPECT(MACH_PORT_DEAD, 6, -1, -1, -1);
    CHECK(g_last_errno == 3);
    KILL_EXPECT(0x6003, 32, -1, -1, -1);
    CHECK(g_last_errno == 22);
    KILL_EXPECT(0x6003, -1, -1, -1, -1);
    CHECK(g_last_errno == 22);
    /* The thread exited between the lookup and tgkill. */
    g_tgkill_ret = -3;
    KILL_EXPECT(0x6003, 6, -1, 4242, 6);
    CHECK(g_last_errno == 3);
    g_tgkill_ret = 0;
    /* A retired port no longer resolves. */
    lsk_thread_reg_remove(0x6007);
    KILL_EXPECT(0x6007, 6, -1, -1, -1);

    /* Real delivery: Darwin SIGUSR1 reaches this thread's Linux handler. */
    struct sigaction sa = {0}, old;
    sa.sa_handler = on_usr1;
    CHECK(sigaction(SIGUSR1, &sa, &old) == 0);
    lsk_thread_reg_add((long)syscall(__NR_gettid), NULL, NULL, NULL, 0x600b, 0);
    g_tgkill_real = 1;
    CHECK(lsk_pthread_kill(0x600b, 30) == 0 && g_usr1_hits == 1);
    CHECK(lsk_pthread_kill(0x600b, 0) == 0 && g_usr1_hits == 1);
    g_tgkill_real = 0;
    sigaction(SIGUSR1, &old, NULL);
    lsk_thread_reg_reset();
#undef KILL_EXPECT
}

static void test_real_pipe_write(void) {
    /* Exercise real sys_write(2, ...) path with g_thread_test_write_hook == NULL */
    lsk_thread_reg_reset();
    lsk_thread_reg_add(0x42, (void *)0x1111, (void *)0x2222, (void *)0x3333, 0x403, 0);

    int pfd[2];
    assert(pipe(pfd) == 0);
    int saved_stderr = dup(2);
    assert(saved_stderr >= 0);
    assert(dup2(pfd[1], 2) == 2);
    close(pfd[1]);

    g_thread_test_write_hook = NULL;
    lsk_thread_dump();

    assert(dup2(saved_stderr, 2) == 2);
    close(saved_stderr);

    char rbuf[512];
    ssize_t n = read(pfd[0], rbuf, sizeof(rbuf) - 1);
    close(pfd[0]);
    assert(n > 0);
    rbuf[n] = '\0';
    CHECK(strstr(rbuf, "[lsk THREADS] live threads:\n") != NULL);
    CHECK(strstr(rbuf, "[lsk THREAD] tid=42 func=0x1111 arg=0x2222 pthread=0x3333 kport=0x403\n") != NULL);
}

static pthread_barrier_t registered;
static atomic_int done;
static _Atomic uint64_t interrupted_pc, interrupted_sp;
static void park_handler(int sig, siginfo_t *info, void *uc) {
    int saved = errno;
#if defined(__x86_64__)
    interrupted_pc = ((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
    interrupted_sp = ((ucontext_t *)uc)->uc_mcontext.gregs[REG_RSP];
#elif defined(__aarch64__)
    interrupted_pc = ((ucontext_t *)uc)->uc_mcontext.pc;
    interrupted_sp = ((ucontext_t *)uc)->uc_mcontext.sp;
#endif
    lsk_thread_park_handler(sig, info, uc);
    errno = saved;
}

static void *inspection_peer(void *unused) {
    (void)unused;
    g_fake_tid = syscall(__NR_gettid);
    lsk_thread_reg_add(g_fake_tid, NULL, NULL, NULL, peer_port, 0);
    lsk_thread_child_unblock();
    pthread_barrier_wait(&registered);
    while (!atomic_load(&done)) sched_yield();
    lsk_thread_exiting();
    return NULL;
}

static void *enumerate_peer(void *unused) {
    (void)unused;
    for (unsigned j = 0; j < 20; j++) {
        uint32_t *ports, count;
        assert(lsk_task_threads(0x103, &ports, &count) == 0 && count == 2);
        for (unsigned i = 0; i < count; i++) assert(ipc_port_deallocate(0x103, ports[i]) == 0);
        assert(lsk_vm_deallocate(0x103, (uintptr_t)ports, count * sizeof(*ports)) == 0);
    }
    return NULL;
}

static void test_thread_inspection(void) {
    lsk_thread_reg_reset();
    struct sigaction action = {.sa_sigaction = park_handler, .sa_flags = SA_SIGINFO | SA_RESTART}, old;
    sigemptyset(&action.sa_mask);
    assert(sigaction(LSK_THREAD_PARK_SIGNAL, &action, &old) == 0);
    assert(pthread_barrier_init(&registered, NULL, 2) == 0);
    g_fake_tid = syscall(__NR_gettid);
    lsk_thread_park_init();
    peer_port = real_allocate_thread_port();
    assert(peer_port && peer_port != LSK_MAIN_THREAD_PORT);
    pthread_t peer;
    assert(pthread_create(&peer, NULL, inspection_peer, NULL) == 0);
    pthread_barrier_wait(&registered);

    uint32_t *ports = NULL, n = 0;
    CHECK(lsk_task_threads(0, &ports, &n) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_task_threads(peer_port, &ports, &n) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_task_threads(0x103, NULL, &n) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_task_threads(0x103, &ports, NULL) == KERN_INVALID_ARGUMENT);
    uint32_t main_refs = send_refs(LSK_MAIN_THREAD_PORT);
    /* A stale record after two valid names forces partial-reference rollback. */
    lsk_thread_reg_add(INT32_MAX, NULL, NULL, NULL, 0xdead03, 0);
    CHECK(lsk_task_threads(0x103, &ports, &n) == KERN_INVALID_NAME);
    CHECK(ports == NULL && n == 0 && send_refs(LSK_MAIN_THREAD_PORT) == main_refs && send_refs(peer_port) == 1);
    lsk_thread_reg_remove(0xdead03);
    assert(lsk_task_threads(0x103, &ports, &n) == 0 && n == 2);
    CHECK(ports[0] == LSK_MAIN_THREAD_PORT && ports[1] == peer_port);
    CHECK(send_refs(LSK_MAIN_THREAD_PORT) == main_refs + 1 && send_refs(peer_port) == 2);
    for (unsigned i = 0; i < n; i++) CHECK(ipc_port_deallocate(0x103, ports[i]) == 0);
    CHECK(send_refs(LSK_MAIN_THREAD_PORT) == main_refs && send_refs(peer_port) == 1);
    CHECK(lsk_vm_deallocate(0x103, (uintptr_t)ports, n * sizeof(*ports)) == 0);
    unsigned char resident;
    CHECK(mincore(ports, 1, &resident) == -1 && errno == ENOMEM);
    pthread_t readers[2];
    for (unsigned i = 0; i < 2; i++) assert(pthread_create(&readers[i], NULL, enumerate_peer, NULL) == 0);
    for (unsigned i = 0; i < 2; i++) assert(pthread_join(readers[i], NULL) == 0);
    CHECK(send_refs(LSK_MAIN_THREAD_PORT) == main_refs && send_refs(peer_port) == 1);

    struct { uint64_t regs[33]; uint32_t cpsr, flags, guard; } state = {.guard = 99};
    n = 69;
    CHECK(lsk_thread_get_state(LSK_MAIN_THREAD_PORT, 6, &state, &n) == 0);
    CHECK(n == 68 && state.regs[31] && state.regs[32] && state.flags == 1 && state.guard == 99);
    /* A running peer is stopped for the read and released again, as XNU's
     * thread_stop/thread_unstop do (Crashpad reads unsuspended threads). */
    interrupted_pc = interrupted_sp = 0;
    CHECK(lsk_thread_get_state(peer_port, 6, &state, &n) == 0 && n == 68);
    CHECK(interrupted_pc && state.regs[31] == interrupted_sp && state.regs[32] == interrupted_pc);
    CHECK(lsk_thread_resume(peer_port) == KERN_FAILURE); /* no suspension left behind */
    struct { uint64_t v[64]; uint32_t fpsr, fpcr; uint64_t pad; uint32_t guard; } neon;
    memset(&neon, 0x5a, sizeof(neon));
    n = 132;
    CHECK(lsk_thread_get_state(peer_port, 17, &neon, &n) == 0 && n == 132);
    CHECK(neon.guard == 0x5a5a5a5a);
    n = 131;
    CHECK(lsk_thread_get_state(peer_port, 17, &neon, &n) == KERN_INVALID_ARGUMENT);
    struct { uint64_t w[65]; uint32_t guard; } dbg;
    memset(&dbg, 0x5a, sizeof(dbg));
    n = 130;
    CHECK(lsk_thread_get_state(peer_port, 15, &dbg, &n) == 0 && n == 130);
    CHECK(dbg.w[0] == 0 && dbg.w[64] == 0 && dbg.guard == 0x5a5a5a5a);
    struct { uint64_t far; uint32_t esr, exception, guard; } exc = {1, 2, 3, 99};
    n = 4;
    CHECK(lsk_thread_get_state(peer_port, 7, &exc, &n) == 0 && n == 4);
    CHECK(!exc.far && !exc.esr && !exc.exception && exc.guard == 99);
    struct { uint32_t flavor, count; uint64_t regs[33]; uint32_t cpsr, flags, guard; } unified = {.guard = 99};
    n = 70;
    CHECK(lsk_thread_get_state(peer_port, 1, &unified, &n) == 0 && n == 70);
    CHECK(unified.flavor == 6 && unified.count == 68 && unified.flags == 1 && unified.guard == 99);
    CHECK(unified.regs[31] == interrupted_sp && unified.regs[32] == interrupted_pc);
    CHECK(lsk_thread_get_state(0x9999, 15, &dbg, &(uint32_t){130}) == KERN_INVALID_ARGUMENT);
    n = 69;
    CHECK(lsk_thread_get_state(0, 6, &state, &n) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_get_state(peer_port, 5, &state, &n) == KERN_INVALID_ARGUMENT);
    n = 67;
    CHECK(lsk_thread_get_state(peer_port, 6, &state, &n) == KERN_INVALID_ARGUMENT && n == 67);
    n = 69;
    CHECK(lsk_thread_get_state(peer_port, 6, NULL, &n) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_get_state(peer_port, 6, &state, NULL) == KERN_INVALID_ARGUMENT);
    assert(lsk_thread_suspend(peer_port) == 0);
    CHECK(lsk_thread_suspend(peer_port) == 0);
    CHECK(lsk_thread_get_state(peer_port, 6, &state, &n) == 0 && n == 68);
    CHECK(state.regs[31] == interrupted_sp && state.regs[32] == interrupted_pc && interrupted_pc);
    CHECK(state.flags == 1 && state.guard == 99);
    CHECK(lsk_thread_resume(peer_port) == 0 && lsk_thread_get_state(peer_port, 6, &state, &n) == 0);
    CHECK(lsk_thread_resume(peer_port) == 0 && lsk_thread_get_state(peer_port, 6, &state, &n) == 0);
    CHECK(lsk_thread_resume(peer_port) == KERN_FAILURE);

    uint32_t hint[] = {50, 20, 30, 0}, returned[5] = {0, 0, 0, 0, 99};
    int defaults = 0, base[] = {31, 10};
    CHECK(thread_policy(peer_port, 2, base, 1, 0) == KERN_INVALID_ARGUMENT);
    CHECK(thread_policy(peer_port, 2, base, 2, 0) == 0);
    CHECK(thread_policy_set(peer_port, 2, hint, 3) == KERN_INVALID_ARGUMENT);
    CHECK(thread_policy_set(peer_port, 2, hint, 4) == 0);
    n = 5;
    CHECK(thread_policy_get(peer_port, 2, returned, &n, &defaults) == 0);
    CHECK(!defaults && n == 4 && !memcmp(hint, returned, 16) && returned[4] == 99);
    CHECK(thread_policy_get(LSK_MAIN_THREAD_PORT, 2, returned, &n, &defaults) == 0 && defaults == 1);

    atomic_store(&done, 1);
    assert(pthread_join(peer, NULL) == 0);
    CHECK(thread_policy_set(peer_port, 2, hint, 4) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_thread_get_state(peer_port, 6, &state, &(uint32_t){68}) == KERN_INVALID_ARGUMENT);
    assert(lsk_task_threads(0x103, &ports, &n) == 0 && n == 1);
    CHECK(ports[0] == LSK_MAIN_THREAD_PORT && ipc_port_deallocate(0x103, ports[0]) == 0);
    CHECK(lsk_vm_deallocate(0x103, (uintptr_t)ports, sizeof(*ports)) == 0);
    assert(sigaction(LSK_THREAD_PARK_SIGNAL, &old, NULL) == 0);
    assert(pthread_barrier_destroy(&registered) == 0);
    real_rollback_thread_port(peer_port);
}

static void test_host_statistics(void) {
    uint32_t info[42], count;
    for (unsigned i = 0; i <= 41; i++) {
        memset(info, 0xff, sizeof(info));
        count = i;
        CHECK(lsk_host_statistics(0x104, 2, info, &count) == (i < 12 ? KERN_FAILURE : 0));
        CHECK(count == (i < 12 ? i : i < 14 ? 12 : i < 15 ? 14 : 15));
        CHECK(info[count] == UINT32_MAX);
        if (i >= 12) CHECK(info[1] > 0 && info[1] != UINT32_MAX);
        memset(info, 0xff, sizeof(info));
        count = i;
        CHECK(lsk_host_statistics64(0x104, 4, info, &count) == (i < 24 ? KERN_FAILURE : 0));
        CHECK(count == (i < 24 ? i : i < 38 ? 24 : i < 40 ? 38 : 40));
        CHECK(info[count] == UINT32_MAX);
        if (count >= 38) CHECK(info[34] && info[35] && info[33] == 0 && info[36] == 0);
    }
    CHECK(lsk_host_statistics(0, 2, info, &count) == KERN_INVALID_HOST);
    CHECK(lsk_host_statistics64(0, 4, info, &count) == KERN_INVALID_HOST);
    CHECK(lsk_host_statistics64(0x104, 4, NULL, &count) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_host_statistics(0x104, 2, info, NULL) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_host_statistics64(0x104, 99, info, &count) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_host_statistics64(0x104, 3, info, &count) == 0 && count == 4);
    CHECK((info[0] | info[1] | info[2]) != 0);
    count = 6;
    CHECK(lsk_host_statistics(0x104, 1, info, &count) == 0 && count == 6);
}

static void test_identity_token(void) {
    uint32_t tok = 0xdead, tok2 = 0, port = 0xdead;
    CHECK(lsk_task_create_identity_token(0x103, NULL) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_task_create_identity_token(0x9999, &tok) == KERN_INVALID_ARGUMENT && tok == 0);
    tok = 0xdead;
    CHECK(lsk_task_create_identity_token(0, &tok) == KERN_INVALID_ARGUMENT && tok == 0);
    CHECK(lsk_task_create_identity_token(0x103, &tok) == KERN_SUCCESS && tok != 0);
    CHECK(ipc_port_has_receive_right(tok));
    CHECK(lsk_task_create_identity_token(0x103, &tok2) == KERN_SUCCESS && tok2 && tok2 != tok);
    CHECK(lsk_task_identity_token_get_task_port(tok, 0, &port) == KERN_SUCCESS && port == 0x103);
    CHECK(ipc_port_deallocate(0x103, port) == KERN_SUCCESS);
    port = 0xdead;
    CHECK(lsk_task_identity_token_get_task_port(0x9999, 0, &port) == KERN_INVALID_ARGUMENT && port == 0);
    CHECK(lsk_task_identity_token_get_task_port(tok, 7, &port) == KERN_INVALID_ARGUMENT);
    CHECK(ipc_port_destroy(0x103, tok) == KERN_SUCCESS);
    CHECK(lsk_task_identity_token_get_task_port(tok, 0, &port) == KERN_INVALID_ARGUMENT);
    CHECK(ipc_port_destroy(0x103, tok2) == KERN_SUCCESS);
}

#ifndef __has_feature
#define __has_feature(x) 0
#endif
static sigjmp_buf g_alt_jmp;
static void alt_segv(int sig) {
    char probe;
    stack_t cur;
    sigaltstack(NULL, &cur);
    (void)sig;
    siglongjmp(g_alt_jmp, (cur.ss_flags & SS_ONSTACK) &&
               (char *)&probe >= (char *)cur.ss_sp &&
               (char *)&probe < (char *)cur.ss_sp + cur.ss_size ? 1 : 2);
}
static __attribute__((noinline)) int alt_recurse(volatile char *p, int n) {
    volatile char buf[4096];
    buf[0] = (char)n;
    if (p && p == buf) return 0;
    return alt_recurse(buf, n + 1) + buf[0];
}
static void *alt_overflow_thread(void *arg) {
    int *res = arg;
    stack_t st;
    CHECK(lsk_thread_setup_altstack() >= 0);
    CHECK(sigaltstack(NULL, &st) == 0 && st.ss_size == LSK_ALTSTACK_SIZE && !(st.ss_flags & SS_DISABLE));
    struct sigaction sa = {0};
    sa.sa_handler = alt_segv;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER;
    struct sigaction old;
    sigaction(SIGSEGV, &sa, &old);
    int r = sigsetjmp(g_alt_jmp, 1);
    if (!r) alt_recurse(NULL, 0);
    sigaction(SIGSEGV, &old, NULL);
    *res = r;
    lsk_thread_exiting();
    CHECK(sigaltstack(NULL, &st) == 0 && (st.ss_flags & SS_DISABLE));
    return NULL;
}
static void *alt_reuse_thread(void *arg) {
    *(int *)arg = lsk_thread_setup_altstack();
    lsk_thread_release_altstack();
    return NULL;
}
static void test_thread_altstack(void) {
    int idx1 = -1, idx2 = -1, res = 0;
    pthread_t t;
    pthread_attr_t a;
    pthread_create(&t, NULL, alt_reuse_thread, &idx1);
    pthread_join(t, NULL);
    pthread_create(&t, NULL, alt_reuse_thread, &idx2);
    pthread_join(t, NULL);
    CHECK(idx1 >= 0 && idx1 == idx2); /* released slot is reused, no new mapping */
#if !defined(__SANITIZE_ADDRESS__) && !__has_feature(address_sanitizer)
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256 * 1024);
    pthread_create(&t, &a, alt_overflow_thread, &res);
    pthread_join(t, NULL);
    pthread_attr_destroy(&a);
    CHECK(res == 1); /* overflow fault handled on the per-thread altstack */
#else
    (void)a; (void)res;
#endif
}

/* 084: apps pair mach_thread_self() (no uref in LSK) with
 * mach_port_deallocate(). That used to free the live thread's TSD[3] name;
 * after 63 generation bumps another thread got the identical name and
 * libdispatch saw its own dq_state owner ("dispatch_sync called on queue
 * already owned by current thread", pc 0x1be01e6e0). */
#define SELF_THREADS 6
static uint32_t self_ports[SELF_THREADS];
static pthread_barrier_t self_barrier;
static void *self_dealloc_thread(void *arg) {
    unsigned idx = (unsigned)(uintptr_t)arg;
    uint32_t me = self_ports[idx];
    pthread_barrier_wait(&self_barrier);
    for (unsigned i = 0; i < 300; i++) {
        mach_port_name_t churn = 0;
        assert(ipc_port_allocate(0x103, MACH_PORT_RIGHT_RECEIVE, &churn) == KERN_SUCCESS);
        switch (i % 4) {
        case 0: assert(ipc_port_deallocate(0x103, me) == KERN_SUCCESS); break;
        case 1: assert(ipc_port_mod_refs(0x103, me, MACH_PORT_RIGHT_SEND, -1) == KERN_SUCCESS); break;
        case 2: assert(ipc_port_destroy(0x103, me) == KERN_SUCCESS); break;
        default:
            assert(ipc_port_mod_refs(0x103, me, MACH_PORT_RIGHT_SEND, 2) == KERN_SUCCESS);
            assert(ipc_port_mod_refs(0x103, me, MACH_PORT_RIGHT_SEND, -3) == KERN_SUCCESS);
            break;
        }
        assert(ipc_port_mod_refs(0x103, churn, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
    }
    return NULL;
}
static void test_thread_self_name_pinned(void) {
    for (unsigned i = 0; i < SELF_THREADS; i++) self_ports[i] = real_allocate_thread_port();
    assert(pthread_barrier_init(&self_barrier, NULL, SELF_THREADS) == 0);
    pthread_t t[SELF_THREADS];
    for (unsigned i = 0; i < SELF_THREADS; i++)
        assert(pthread_create(&t[i], NULL, self_dealloc_thread, (void *)(uintptr_t)i) == 0);
    for (unsigned i = 0; i < SELF_THREADS; i++) assert(pthread_join(t[i], NULL) == 0);
    pthread_barrier_destroy(&self_barrier);
    for (unsigned i = 0; i < SELF_THREADS; i++) {
        uint32_t kind = 0;
        CHECK(ipc_port_kernel_object(0x103, self_ports[i], &kind, NULL) == KERN_SUCCESS &&
              kind == PORT_KOBJECT_THREAD);
        CHECK(send_refs(self_ports[i]) == 1);
    }
    /* A new thread never aliases a live one, even after heavy churn. */
    uint32_t fresh[64];
    for (unsigned i = 0; i < 64; i++) {
        fresh[i] = real_allocate_thread_port();
        for (unsigned j = 0; j < SELF_THREADS; j++) CHECK((fresh[i] & ~3u) != (self_ports[j] & ~3u));
    }
    for (unsigned i = 0; i < 64; i++) real_rollback_thread_port(fresh[i]);
    for (unsigned i = 0; i < SELF_THREADS; i++) real_rollback_thread_port(self_ports[i]);
    mach_port_name_t probe = 0;
    CHECK(ipc_port_allocate(0x103, MACH_PORT_RIGHT_RECEIVE, &probe) == KERN_SUCCESS);
    CHECK(ipc_port_mod_refs(0x103, probe, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
}

/* The Linux arm64 rt_sigframe FPSIMD record -> Darwin arm_neon_state64. */
extern int lsk_neon_from_linux_reserved(void *ns, const uint8_t *res, size_t len);
static void test_neon_from_sigframe(void) {
    uint8_t res[1024] = {0};
    struct { uint64_t v[64]; uint32_t fpsr, fpcr; uint64_t pad; } ns;
    /* An ESR record first, then FPSIMD (magic 0x46508001, size 528). */
    uint32_t esr_hdr[2] = {0x45535201, 16}, fp_hdr[4] = {0x46508001, 528, 0x08000010, 0x03000000};
    memcpy(res, esr_hdr, 8);
    memcpy(res + 16, fp_hdr, 16);
    for (unsigned i = 0; i < 512; i++) res[32 + i] = (uint8_t)(i * 7 + 1);
    memset(&ns, 0xee, sizeof(ns));
    CHECK(lsk_neon_from_linux_reserved(&ns, res, sizeof(res)) == 1);
    CHECK(ns.fpsr == 0x08000010 && ns.fpcr == 0x03000000 && ns.pad == 0);
    CHECK(((uint8_t *)ns.v)[0] == 1 && ((uint8_t *)ns.v)[511] == (uint8_t)(511 * 7 + 1));
    /* Truncated or missing record: zeros, never a read past len. */
    memset(&ns, 0xee, sizeof(ns));
    CHECK(lsk_neon_from_linux_reserved(&ns, res, 100) == 0 && ns.fpsr == 0 && ns.v[63] == 0);
    uint32_t bad[2] = {0x45535201, 4};
    memcpy(res, bad, 8);
    CHECK(lsk_neon_from_linux_reserved(&ns, res, sizeof(res)) == 0);
}

int main(void) {
    test_neon_from_sigframe();
    test_main_thread_identity();
    test_empty_dump();
    test_bsdthread_and_wq_create();
    test_capacity_and_reuse();
    test_concurrent_reg_and_dump();
    test_pthread_sigmask();
    test_pthread_kill();
    test_real_pipe_write();
    test_thread_inspection();
    test_host_statistics();
    test_identity_token();
    test_thread_self_name_pinned();
    test_thread_altstack();
    printf("TOTAL: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
