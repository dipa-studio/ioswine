/*
 * mach_top25_wave13_test.c - Host CTS tests for Wave 13 Worker 13B Mach/VM/Thread/Fileport:
 *   1. _vm_read / _mach_vm_read / __kernelrpc_{mach_,}vm_read (vm.c):
 *      readable copy + vm_deallocate, zero-size read, unreadable source -> KERN_INVALID_ADDRESS(1)
 *      without leaking, invalid task/null args -> KERN_INVALID_ARGUMENT(4).
 *   2. _fileport_makeport / _fileport_makefd (ipc.c):
 *      round-trip open pipe fd after closing original fd, fd cleanup on port dealloc
 *      (zero fd leak), invalid fd -> EBADF(9), null port -> EFAULT(14), non-fileport -> EINVAL(22).
 *   3. _host_{get,set,swap}_exception_ports (mach.c):
 *      invalid host -> KERN_INVALID_HOST(22), fresh host *count == 0, set/get/swap
 *      mask coalescing and Mach send-right refcount accounting.
 *   4. _thread_terminate (thread.c):
 *      terminates running worker and parked (suspended) worker cleanly releasing
 *      g_thread_recs slot; rejects MACH_PORT_NULL/DEAD (KERN_INVALID_ARGUMENT=4)
 *      and refuses to terminate main thread (KERN_FAILURE=5).
 *   5. _clock_alarm (time.c):
 *      validates clock_serv / alarm_type / tv_nsec / alarm_port -> KERN_INVALID_ARGUMENT(4),
 *      returns KERN_NOT_SUPPORTED(46) for valid arguments (never -1).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include <asm/unistd.h>

#include "ipc.h"
#include "thread_suspend.h"

/* ---- Declarations of symbols under test ---- */
extern int lsk_mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                            uint64_t *data, uint32_t *dataCnt) __asm__("_mach_vm_read");
extern int lsk_vm_read(uint32_t task, uint64_t address, uint64_t size,
                       uint64_t *data, uint32_t *dataCnt) __asm__("_vm_read");
extern int lsk_kernelrpc_mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                                      uint64_t *data, uint32_t *dataCnt) __asm__("__kernelrpc_mach_vm_read");
extern int lsk_kernelrpc_vm_read(uint32_t task, uint64_t address, uint64_t size,
                                 uint64_t *data, uint32_t *dataCnt) __asm__("__kernelrpc_vm_read");
extern int lsk_mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");
extern int lsk_vm_deallocate(uint32_t target, uintptr_t address, size_t size) __asm__("_vm_deallocate");

extern int lsk_fileport_makeport(int fd, uint32_t *port) __asm__("_fileport_makeport");
extern int lsk_fileport_makefd(uint32_t port) __asm__("_fileport_makefd");

extern uint32_t lsk_mach_host_self(void) __asm__("_mach_host_self");
extern int lsk_host_get_exception_ports(uint32_t host, uint32_t mask,
                                        uint32_t *masks, uint32_t *count,
                                        uint32_t *ports, int *behaviors, int *flavors) __asm__("_host_get_exception_ports");
extern int lsk_host_set_exception_ports(uint32_t host, uint32_t mask, uint32_t new_port,
                                        int behavior, int flavor) __asm__("_host_set_exception_ports");
extern int lsk_host_swap_exception_ports(uint32_t host, uint32_t mask, uint32_t new_port,
                                         int behavior, int flavor, uint32_t *old_masks,
                                         uint32_t *old_count, uint32_t *old_ports,
                                         int *old_behaviors, int *old_flavors) __asm__("_host_swap_exception_ports");

extern int lsk_thread_terminate(uint32_t target_act) __asm__("_thread_terminate");
extern void lsk_thread_reg_add(long tid, void *func, void *arg, void *pthread,
                               uint32_t port, uint32_t flags);
extern int lsk_thread_names(struct lsk_thread_name names[LSK_MAX_THREAD_RECS], uint32_t *count);

struct mach_timespec_test {
    uint32_t tv_sec;
    uint32_t tv_nsec;
};
extern int lsk_host_get_clock_service(uint32_t host, int clock_id, uint32_t *clock_serv);
extern int lsk_clock_alarm(uint32_t clock_serv, int alarm_type,
                           struct mach_timespec_test alarm_time, uint32_t alarm_port);

/* ---- Host test stubs / shims required by vm.c, ipc.c, mach.c, time.c, thread.c ---- */
static int g_last_errno = 0;
void set_errno(int err) { g_last_errno = err; }
int linux_to_darwin_errno(long ret) {
    long e = ret < 0 ? -ret : ret;
    if (e == 11) return 35;
    if (e == 95) return 45;
    return (int)e;
}

/* Fault-safe copy using Linux process_vm_readv (same as bsd_io.c on host). */
long lsk_copy_bytes(void *dst, const void *src, size_t size) {
    if (size == 0) return 0;
    struct iovec local = { .iov_base = dst, .iov_len = size };
    struct iovec remote = { .iov_base = (void *)src, .iov_len = size };
    ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return (r == (ssize_t)size) ? 0 : -14;
}

uint32_t g_task_self_val = 0x103;
uint32_t g_bootstrap_val = 0x203;
uint32_t *iosw_ref_mach_task_self_ = &g_task_self_val;
uint32_t *iosw_ref_bootstrap_port = &g_bootstrap_val;

long thread_test_gettid(void) { return syscall(__NR_gettid); }
long (*g_thread_test_write_hook)(int fd, const void *buf, size_t len) = NULL;
int thread_test_rt_sigprocmask(int how, const uint64_t *set, uint64_t *oset) {
    return (int)syscall(__NR_rt_sigprocmask, how, set, oset, 8);
}

/* time.c host hooks */
uint64_t time_test_cntvct(void) { return 1000000ULL; }
uint64_t time_test_cntfrq(void) { return 24000000ULL; }
uint64_t time_test_boottime_usec(void) { return 1000ULL; }
long time_test_sys_clock_gettime(int lclk, void *tp) {
    long r = syscall(__NR_clock_gettime, lclk, tp);
    return r < 0 ? -(long)errno : r;
}
long time_test_sys_gettimeofday(void *tv, void *tz) {
    long r = syscall(__NR_gettimeofday, tv, tz);
    return r < 0 ? -(long)errno : r;
}
long time_test_sys_nanosleep(const void *req, void *rem) {
    long r = syscall(__NR_nanosleep, req, rem);
    return r < 0 ? -(long)errno : r;
}
long time_test_sys_clock_nanosleep(int lclk, int flags, const void *req, void *rem) {
    long r = syscall(__NR_clock_nanosleep, lclk, flags, req, rem);
    return r < 0 ? -(long)errno : r;
}

/* ipc.c optional subsystem stubs */
int launchd_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
int bks_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
int hidsys_is_enabled(void) { return 0; }
int hidsys_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
int svchost_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
int iokit_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
int notifyd_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
void iosurface_on_port_dead(uint32_t name) { (void)name; }
int cas_display_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
int trust_bridge_is_service(uint32_t name) { (void)name; return 0; }
int trust_bridge_handle(mach_msg_header_t *msg, uint32_t size, uint8_t *reply, uint32_t *reply_size) {
    (void)msg; (void)size; (void)reply; (void)reply_size; return 0;
}
void webkit_relay_on_port_dead(uint32_t name) { (void)name; }
const char *lsk_getenv(const char *name) { (void)name; return NULL; }
uint64_t lsk_mach_absolute_time(void) __asm__("_mach_absolute_time");
uint64_t lsk_mach_absolute_time(void) { return 1000000ULL; }
int lsk_mach_timebase_info_asm(void *info) __asm__("_mach_timebase_info");
int lsk_mach_timebase_info_asm(void *info) {
    uint32_t *p = (uint32_t *)info; p[0] = 1; p[1] = 1; return 0;
}
int lsk_ulock_dbg_is_waiting(long tid) { (void)tid; return 0; }
int fakeboard_next_callout(void *out) { (void)out; return 0; }
void fakeboard_note_w00t(uint32_t id) { (void)id; }
void snapshot_init(void) {}
void carender_init(void) {}
int bks_display_process_msg(mach_msg_header_t *msg, uint8_t *reply_buf, uint32_t *reply_size) {
    (void)msg; (void)reply_buf; (void)reply_size; return 0;
}
long __iosw_raw_clone(unsigned long flags, void *sp, int *ptid, unsigned long tls, int *ctid) {
    (void)flags; (void)sp; (void)ptid; (void)tls; (void)ctid; return -38;
}
uint64_t *mach_host_tsd(void) { return NULL; }
void iosurface_init(void) {}
uint32_t iokit_master_port(void) { return 0; }

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL (line %d): %s\n", __LINE__, (msg)); \
    } \
} while (0)

static int count_open_fds(void) {
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d) != NULL) n++;
    closedir(d);
    return n;
}

static void test_vm_read(void) {
    const uint32_t task = 0x103;
    const char payload[] = "Wave13-vm_read-Google-Gemini-payload-0123456789abcdef";
    uint64_t out_addr = 0;
    uint32_t out_cnt = 0;

    /* 1. Readable copy via _mach_vm_read */
    int kr = lsk_mach_vm_read(task, (uint64_t)(uintptr_t)payload, sizeof(payload), &out_addr, &out_cnt);
    CHECK(kr == KERN_SUCCESS, "mach_vm_read readable memory returns KERN_SUCCESS");
    CHECK(out_addr != 0 && out_cnt == sizeof(payload), "mach_vm_read sets out_addr and out_cnt");
    CHECK(memcmp((const void *)(uintptr_t)out_addr, payload, sizeof(payload)) == 0,
          "mach_vm_read copied exact bytes");
    CHECK(lsk_mach_vm_deallocate(task, out_addr, out_cnt) == KERN_SUCCESS,
          "mach_vm_deallocate frees mach_vm_read buffer");

    /* 2. _vm_read & __kernelrpc_vm_read & __kernelrpc_mach_vm_read aliases */
    out_addr = 0; out_cnt = 0;
    kr = lsk_vm_read(task, (uint64_t)(uintptr_t)payload, 16, &out_addr, &out_cnt);
    CHECK(kr == KERN_SUCCESS && out_cnt == 16 &&
          memcmp((const void *)(uintptr_t)out_addr, payload, 16) == 0,
          "vm_read copies 16 bytes");
    CHECK(lsk_vm_deallocate(task, (uintptr_t)out_addr, out_cnt) == KERN_SUCCESS,
          "vm_deallocate frees vm_read buffer");

    out_addr = 0; out_cnt = 0;
    kr = lsk_kernelrpc_mach_vm_read(task, (uint64_t)(uintptr_t)payload, 8, &out_addr, &out_cnt);
    CHECK(kr == KERN_SUCCESS && out_cnt == 8, "__kernelrpc_mach_vm_read succeeds");
    CHECK(lsk_mach_vm_deallocate(task, out_addr, out_cnt) == KERN_SUCCESS,
          "deallocate __kernelrpc_mach_vm_read buffer");

    out_addr = 0; out_cnt = 0;
    kr = lsk_kernelrpc_vm_read(task, (uint64_t)(uintptr_t)payload, 8, &out_addr, &out_cnt);
    CHECK(kr == KERN_SUCCESS && out_cnt == 8, "__kernelrpc_vm_read succeeds");
    CHECK(lsk_mach_vm_deallocate(task, out_addr, out_cnt) == KERN_SUCCESS,
          "deallocate __kernelrpc_vm_read buffer");

    /* 3. Zero-size read succeeds with *data == 0, *dataCnt == 0 */
    out_addr = 0xdeadbeefULL; out_cnt = 99;
    kr = lsk_mach_vm_read(task, (uint64_t)(uintptr_t)payload, 0, &out_addr, &out_cnt);
    CHECK(kr == KERN_SUCCESS && out_addr == 0 && out_cnt == 0,
          "size == 0 returns KERN_SUCCESS with zeroed outputs");

    /* 4. Unreadable (PROT_NONE / unmapped) source -> KERN_INVALID_ADDRESS(1) */
    void *guard = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    out_addr = 0; out_cnt = 0;
    kr = lsk_mach_vm_read(task, (uint64_t)(uintptr_t)guard, 64, &out_addr, &out_cnt);
    CHECK(kr == KERN_INVALID_ADDRESS && out_addr == 0 && out_cnt == 0,
          "PROT_NONE source returns KERN_INVALID_ADDRESS without mutating outputs");
    munmap(guard, 4096);

    kr = lsk_mach_vm_read(task, 0x1000ULL, 64, &out_addr, &out_cnt);
    CHECK(kr == KERN_INVALID_ADDRESS, "unmapped low address returns KERN_INVALID_ADDRESS");

    /* 5. Invalid task / null out pointers -> KERN_INVALID_ARGUMENT(4) */
    CHECK(lsk_mach_vm_read(0x999, (uint64_t)(uintptr_t)payload, 8, &out_addr, &out_cnt) == KERN_INVALID_ARGUMENT,
          "invalid task returns KERN_INVALID_ARGUMENT");
    CHECK(lsk_mach_vm_read(task, (uint64_t)(uintptr_t)payload, 8, NULL, &out_cnt) == KERN_INVALID_ARGUMENT,
          "NULL data ptr returns KERN_INVALID_ARGUMENT");
    CHECK(lsk_mach_vm_read(task, (uint64_t)(uintptr_t)payload, 8, &out_addr, NULL) == KERN_INVALID_ARGUMENT,
          "NULL dataCnt ptr returns KERN_INVALID_ARGUMENT");
}

static void test_fileport(void) {
    int base_fds = count_open_fds();
    int p[2];
    assert(pipe(p) == 0);

    /* 1. Round-trip pipe read end after closing original fd */
    uint32_t fp = MACH_PORT_NULL;
    g_last_errno = 0;
    CHECK(lsk_fileport_makeport(p[0], &fp) == 0 && fp != MACH_PORT_NULL,
          "fileport_makeport succeeds on pipe fd");
    close(p[0]); /* close original read end; fileport still holds dup */

    int rfd = lsk_fileport_makefd(fp);
    CHECK(rfd >= 0, "fileport_makefd returns valid duplicated fd");
    CHECK((fcntl(rfd, F_GETFD) & FD_CLOEXEC) == 0,
          "fileport_makefd returns non-CLOEXEC fd (XNU contract)");

    const char msg[] = "fileport-ok";
    CHECK(write(p[1], msg, sizeof(msg)) == (ssize_t)sizeof(msg), "write to pipe");
    char buf[32] = {0};
    CHECK(read(rfd, buf, sizeof(msg)) == (ssize_t)sizeof(msg) &&
          memcmp(buf, msg, sizeof(msg)) == 0,
          "read from fileport_makefd fd receives exact data");

    close(rfd);
    close(p[1]);

    /* 2. Dropping last send right closes the underlying duplicated fd */
    CHECK(ipc_port_deallocate(ipc_task_self(), fp) == KERN_SUCCESS,
          "deallocate fileport send right");
    CHECK(count_open_fds() == base_fds,
          "deallocating fileport closes internal dup fd (zero fd leak)");

    /* 3. Using deallocated fileport fails with EINVAL(22) */
    g_last_errno = 0;
    CHECK(lsk_fileport_makefd(fp) == -1 && g_last_errno == 22,
          "fileport_makefd on deallocated port returns -1 / EINVAL");

    /* 4. Error handling: bad fd -> EBADF(9), NULL port -> EFAULT(14), non-fileport -> EINVAL(22) */
    g_last_errno = 0;
    CHECK(lsk_fileport_makeport(-1, &fp) == -1 && g_last_errno == 9,
          "fileport_makeport(-1) returns EBADF(9)");
    g_last_errno = 0;
    CHECK(lsk_fileport_makeport(99999, &fp) == -1 && g_last_errno == 9,
          "fileport_makeport(99999) returns EBADF(9)");
    g_last_errno = 0;
    CHECK(lsk_fileport_makeport(0, NULL) == -1 && g_last_errno == 14,
          "fileport_makeport(0, NULL) returns EFAULT(14)");
    g_last_errno = 0;
    CHECK(lsk_fileport_makefd(MACH_PORT_NULL) == -1 && g_last_errno == 22,
          "fileport_makefd(MACH_PORT_NULL) returns EINVAL(22)");
    g_last_errno = 0;
    CHECK(lsk_fileport_makefd(ipc_task_self()) == -1 && g_last_errno == 22,
          "fileport_makefd(task_self) returns EINVAL(22)");
    CHECK(count_open_fds() == base_fds, "fileport error paths leak zero fds");
}

static void test_host_exception_ports(void) {
    uint32_t host = lsk_mach_host_self();
    uint32_t masks[16], ports[16], count = 16;
    int behaviors[16], flavors[16];

    /* 1. Invalid host -> KERN_INVALID_HOST(22) */
    CHECK(lsk_host_get_exception_ports(0x999, 0x7ffe, masks, &count, ports, behaviors, flavors) == KERN_INVALID_HOST,
          "host_get_exception_ports rejects invalid host with KERN_INVALID_HOST");
    CHECK(lsk_host_set_exception_ports(0x999, 1u << 1, MACH_PORT_NULL, 1, 6) == KERN_INVALID_HOST,
          "host_set_exception_ports rejects invalid host with KERN_INVALID_HOST");
    CHECK(lsk_host_swap_exception_ports(0x999, 1u << 1, MACH_PORT_NULL, 1, 6, masks, &count, ports, behaviors, flavors) == KERN_INVALID_HOST,
          "host_swap_exception_ports rejects invalid host with KERN_INVALID_HOST");
    CHECK(lsk_host_get_exception_ports(host, 0x7ffe, masks, NULL, ports, behaviors, flavors) == KERN_INVALID_ARGUMENT,
          "host_get_exception_ports rejects NULL count");

    /* 2. Fresh host has 0 exception ports */
    count = 16;
    CHECK(lsk_host_get_exception_ports(host, 0x7ffe, masks, &count, ports, behaviors, flavors) == KERN_SUCCESS &&
          count == 0, "fresh host reports count == 0");

    /* 3. Create two real Mach ports with send rights and test set/get/swap */
    mach_port_name_t p1 = MACH_PORT_NULL, p2 = MACH_PORT_NULL;
    CHECK(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &p1) == KERN_SUCCESS, "alloc p1");
    CHECK(ipc_port_insert_right(ipc_task_self(), p1, p1, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS, "send p1");
    CHECK(ipc_port_allocate(ipc_task_self(), MACH_PORT_RIGHT_RECEIVE, &p2) == KERN_SUCCESS, "alloc p2");
    CHECK(ipc_port_insert_right(ipc_task_self(), p2, p2, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS, "send p2");

    const uint32_t m1 = (1u << 1) | (1u << 2); /* BAD_ACCESS | BAD_INSTRUCTION */
    CHECK(lsk_host_set_exception_ports(host, m1, p1, 2, 6) == KERN_SUCCESS,
          "host_set_exception_ports installs p1");

    count = 16;
    CHECK(lsk_host_get_exception_ports(host, 0x7ffe, masks, &count, ports, behaviors, flavors) == KERN_SUCCESS,
          "host_get_exception_ports succeeds");
    CHECK(count == 1 && masks[0] == m1 && ports[0] == p1 && behaviors[0] == 2 && flavors[0] == 6,
          "host_get_exception_ports coalesces mask for p1");
    CHECK(ipc_port_deallocate(ipc_task_self(), ports[0]) == KERN_SUCCESS,
          "deallocate returned send right from host_get_exception_ports");

    /* Swap one bit to p2 */
    count = 16;
    CHECK(lsk_host_swap_exception_ports(host, 1u << 2, p2, 1, 1, masks, &count, ports, behaviors, flavors) == KERN_SUCCESS,
          "host_swap_exception_ports succeeds");
    CHECK(count == 1 && masks[0] == (1u << 2) && ports[0] == p1 && behaviors[0] == 2 && flavors[0] == 6,
          "host_swap_exception_ports returns previous port p1");
    CHECK(ipc_port_deallocate(ipc_task_self(), ports[0]) == KERN_SUCCESS,
          "deallocate returned send right from host_swap_exception_ports");

    /* Clear all host exception ports */
    CHECK(lsk_host_set_exception_ports(host, 0x7ffe, MACH_PORT_NULL, 0, 0) == KERN_SUCCESS,
          "clear all host exception ports");
    count = 16;
    CHECK(lsk_host_get_exception_ports(host, 0x7ffe, masks, &count, ports, behaviors, flavors) == KERN_SUCCESS &&
          count == 0, "cleared host reports count == 0");

    CHECK(ipc_port_destroy(ipc_task_self(), p1) == KERN_SUCCESS, "destroy p1");
    CHECK(ipc_port_destroy(ipc_task_self(), p2) == KERN_SUCCESS, "destroy p2");
}

static _Thread_local sigjmp_buf g_worker_exit_jmp;
static _Thread_local int g_worker_exit_armed = 0;

void thread_test_exit_self(void) {
    if (g_worker_exit_armed) {
        g_worker_exit_armed = 0;
        siglongjmp(g_worker_exit_jmp, 1);
    }
    syscall(__NR_exit, 0);
}

static void park_sig_handler(int sig, siginfo_t *info, void *uc) {
    int saved = errno;
    lsk_thread_park_handler(sig, info, uc);
    errno = saved;
}

struct term_worker_arg {
    uint32_t port;
    pthread_barrier_t *ready;
};

static void *term_worker_fn(void *varg) {
    struct term_worker_arg *arg = (struct term_worker_arg *)varg;
    if (sigsetjmp(g_worker_exit_jmp, 1) != 0) {
        return NULL;
    }
    g_worker_exit_armed = 1;
    lsk_thread_reg_add(thread_test_gettid(), NULL, NULL, NULL, arg->port, 0);
    pthread_barrier_wait(arg->ready);
    for (;;) {
        sched_yield();
    }
    return NULL;
}

static int thread_port_is_registered(uint32_t port) {
    struct lsk_thread_name names[LSK_MAX_THREAD_RECS];
    uint32_t n = 0;
    if (lsk_thread_names(names, &n) != KERN_SUCCESS) return 0;
    for (uint32_t i = 0; i < n; i++) {
        if (names[i].port == port) return 1;
    }
    return 0;
}

static void test_thread_terminate(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = park_sig_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    assert(sigaction(LSK_THREAD_PARK_SIGNAL, &sa, NULL) == 0);
    lsk_thread_park_init();

    /* 1. Validation & main thread protection */
    CHECK(lsk_thread_terminate(MACH_PORT_NULL) == KERN_INVALID_ARGUMENT,
          "thread_terminate(MACH_PORT_NULL) returns KERN_INVALID_ARGUMENT");
    CHECK(lsk_thread_terminate(MACH_PORT_DEAD) == KERN_INVALID_ARGUMENT,
          "thread_terminate(MACH_PORT_DEAD) returns KERN_INVALID_ARGUMENT");
    CHECK(lsk_thread_terminate(0x7777) == KERN_INVALID_ARGUMENT,
          "thread_terminate(unknown) returns KERN_INVALID_ARGUMENT");
    CHECK(lsk_thread_terminate(LSK_MAIN_THREAD_PORT) == KERN_FAILURE,
          "thread_terminate(main_thread) refuses with KERN_FAILURE");

    /* 2. Terminate a running worker thread */
    pthread_barrier_t b1;
    pthread_barrier_init(&b1, NULL, 2);
    struct term_worker_arg a1 = { .port = 0x9103, .ready = &b1 };
    pthread_t t1;
    assert(pthread_create(&t1, NULL, term_worker_fn, &a1) == 0);
    pthread_barrier_wait(&b1);
    CHECK(thread_port_is_registered(0x9103), "running worker registered");
    CHECK(lsk_thread_terminate(0x9103) == KERN_SUCCESS, "thread_terminate running worker succeeds");
    assert(pthread_join(t1, NULL) == 0);
    CHECK(!thread_port_is_registered(0x9103), "running worker slot released after terminate");
    pthread_barrier_destroy(&b1);

    /* 3. Terminate a suspended (parked) worker thread */
    pthread_barrier_t b2;
    pthread_barrier_init(&b2, NULL, 2);
    struct term_worker_arg a2 = { .port = 0x9203, .ready = &b2 };
    pthread_t t2;
    assert(pthread_create(&t2, NULL, term_worker_fn, &a2) == 0);
    pthread_barrier_wait(&b2);
    CHECK(lsk_thread_suspend(0x9203) == KERN_SUCCESS, "suspend worker before terminate");
    CHECK(lsk_thread_terminate(0x9203) == KERN_SUCCESS, "thread_terminate parked worker succeeds");
    assert(pthread_join(t2, NULL) == 0);
    CHECK(!thread_port_is_registered(0x9203), "parked worker slot released after terminate");
    pthread_barrier_destroy(&b2);
}

static void test_clock_alarm(void) {
    uint32_t clk = 0;
    CHECK(lsk_host_get_clock_service(lsk_mach_host_self(), 0 /* SYSTEM_CLOCK */, &clk) == KERN_SUCCESS,
          "host_get_clock_service(SYSTEM_CLOCK) succeeds");
    struct mach_timespec_test ts = { .tv_sec = 1, .tv_nsec = 500 };

    CHECK(lsk_clock_alarm(clk, 0 /* TIME_RELATIVE */, ts, 0x403) == KERN_NOT_SUPPORTED,
          "clock_alarm with valid args returns KERN_NOT_SUPPORTED(46)");
    CHECK(lsk_clock_alarm(0x9999, 0, ts, 0x403) == KERN_INVALID_ARGUMENT,
          "clock_alarm rejects invalid clock_serv");
    CHECK(lsk_clock_alarm(clk, 99, ts, 0x403) == KERN_INVALID_ARGUMENT,
          "clock_alarm rejects invalid alarm_type");
    struct mach_timespec_test bad_ts = { .tv_sec = 1, .tv_nsec = 1000000000u };
    CHECK(lsk_clock_alarm(clk, 0, bad_ts, 0x403) == KERN_INVALID_ARGUMENT,
          "clock_alarm rejects tv_nsec >= 1e9");
    CHECK(lsk_clock_alarm(clk, 0, ts, MACH_PORT_NULL) == KERN_INVALID_ARGUMENT,
          "clock_alarm rejects MACH_PORT_NULL alarm_port");
    CHECK(lsk_clock_alarm(clk, 0, ts, MACH_PORT_DEAD) == KERN_INVALID_ARGUMENT,
          "clock_alarm rejects MACH_PORT_DEAD alarm_port");
}

int main(void) {
    ipc_init();
    test_vm_read();
    test_fileport();
    test_host_exception_ports();
    test_thread_terminate();
    test_clock_alarm();
    printf("mach_top25_wave13_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
