/* Wave 14 host test: the last app-imported LSK code stubs.
 *
 * Built three times from this one file:
 *   -DFINAL9_BSD      bsd.c: getitimer/setitimer, setpriority, shmdt, syscall,
 *                     quotactl, ledger, gethostuuid, audit_session_self
 *   -DFINAL9_MACH     mach.c: pid_for_task, host_processor_info, mach_error,
 *                     exception_raise
 *   -DFINAL9_SVCHOST  svchost.c: com.apple.SBUserNotification immediate cancel
 *   -DFINAL9_TIME     time.c: mach_continuous_time >= mach_absolute_time (Gemini)
 */
#if defined(FINAL9_BSD)
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#undef st_atime
#undef st_mtime
#undef st_ctime
#undef AT_FDCWD
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR
#undef PROT_NONE
#undef PROT_READ
#undef PROT_WRITE
#undef PROT_EXEC
#undef MAP_SHARED
#undef MAP_PRIVATE
#undef MAP_FIXED
#undef MAP_ANONYMOUS
#undef MAP_FIXED_NOREPLACE

#define __asm__(label)
#define BSD_WAVE13_HOST_TEST 1
#include "../../libsystem_kernel/src/linux.h"

static long host_call(long n, long a, long b, long c, long d, long e, long f);
#undef sys6
#define sys6(n, a, b, c, d, e, f) \
    host_call((long)(n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define sys_write(fd, buf, count) host_call(SYS_write, (long)(fd), (long)(buf), (long)(count), 0, 0, 0)
#define sys_mmap(addr, len, prot, flags, fd, off) \
    ((void *)host_call(SYS_mmap, (long)(addr), (long)(len), (long)(prot), (long)(flags), (long)(fd), (long)(off)))
#define sys_munmap(addr, len) host_call(SYS_munmap, (long)(addr), (long)(len), 0, 0, 0, 0)

/* Include production sources under test. */
#include "../../libsystem_kernel/src/bsd.c"
#include "../../libsystem_kernel/src/posix_spawn.c"
#include "../../libsystem_kernel/src/select.c"
#include "../../libsystem_kernel/src/utimes.c"
#undef __asm__

/* bsd_io.c is linked separately via host_tests.sh or we include _sendfile here
 * cleanly? Let's declare lsk_sendfile from bsd_io.c? Wait: bsd_io.c uses
 * host-shim/linux.h when linked separately, so include bsd_io.c's sendfile
 * directly by including bsd_io.c? No, bsd_io.c defines lsk_copy_bytes which
 * would collide with nothing if we don't define it ourselves! Let's check:
 * bsd_io.c is linked in host_tests.sh for appstore_bsd_test, OR we can include
 * bsd_io.c directly right here so host_call handles SYS_sendfile/SYS_sendto/
 * SYS_getsockopt/SYS_pread64 on x86_64! */
#define __asm__(label)
#include "../../libsystem_kernel/src/bsd_io.c"
#undef __asm__

static int guest_errno;
static int g_rt_sigaction_calls;
static int g_last_rt_sigaction_sig;
static void *g_last_rt_sigaction_handler;
static int g_pselect_seen_sigmask;
static uint64_t g_pselect_last_lmask;

void set_errno(int e) { guest_errno = e; }
int linux_to_darwin_errno(long r) {
    int e = (int)-r;
    switch (e) {
    case EAGAIN:       return 35;
    case ENAMETOOLONG: return 63;
    case ENOTSOCK:     return 38;
    case EOPNOTSUPP:   return 45;
    case ELOOP:        return 62;
    case ERANGE:       return 34;
    default:           return e;
    }
}
const char *lsk_getenv(const char *key) { return getenv(key); }
uint64_t lsk_mach_boottime_usec(void) { return UINT64_C(1700000012000000); }
int lsk_net_sysctl(const int *n, uint32_t count, void *out, size_t *len,
                   const void *input, size_t input_len) {
    (void)n; (void)count; (void)out; (void)len; (void)input; (void)input_len;
    abort();
}
int webkit_relay_control(void *out, size_t *len, const void *input, size_t input_len) {
    (void)out; (void)len; (void)input; (void)input_len;
    abort();
}
int lsk_close_for_guarded(int fd) { return close(fd); }

/* Stub for g_kernel_funcs referenced by select.c */
const struct libkernel_funcs *g_kernel_funcs = NULL;

static int translate_arm64_open_flags(int f) {
    int out = f & ~(0100000 | 0400000);
    if (f & 0100000) out |= O_NOFOLLOW;
    return out;
}

static void fill_arm64_stat64(struct linux_stat64 *dst, const struct stat *src) {
    memset(dst, 0, sizeof(*dst));
    dst->st_dev = src->st_dev;
    dst->st_ino = src->st_ino;
    dst->st_mode = src->st_mode;
    dst->st_nlink = src->st_nlink;
    dst->st_uid = src->st_uid;
    dst->st_gid = src->st_gid;
    dst->st_rdev = src->st_rdev;
    dst->st_size = src->st_size;
    dst->st_blksize = (int32_t)src->st_blksize;
    dst->st_blocks = src->st_blocks;
    dst->st_atime = src->st_atim.tv_sec;
    dst->st_atimensec = (unsigned long)src->st_atim.tv_nsec;
    dst->st_mtime = src->st_mtim.tv_sec;
    dst->st_mtimensec = (unsigned long)src->st_mtim.tv_nsec;
    dst->st_ctime = src->st_ctim.tv_sec;
    dst->st_ctimensec = (unsigned long)src->st_ctim.tv_nsec;
}

static long host_call(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    switch (n) {
    case SYS_getpid: return getpid();
    case SYS_getppid: return getppid();
    case SYS_getuid: return getuid();
    case SYS_getgid: return getgid();
    case SYS_getpgid: r = getpgid((pid_t)a); break;
    case SYS_setpgid: r = setpgid((pid_t)a, (pid_t)b); break;
    case SYS_setsid: r = setsid(); break;
    case SYS_setuid: r = setuid((uid_t)a); break;
    case SYS_setgid: r = setgid((gid_t)a); break;
    case SYS_setgroups: r = syscall(__NR_setgroups, a, b); break;
    case SYS_getresuid: r = getresuid((uid_t *)a, (uid_t *)b, (uid_t *)c); break;
    case SYS_getresgid: r = getresgid((gid_t *)a, (gid_t *)b, (gid_t *)c); break;
    case SYS_clock_gettime: r = clock_gettime((clockid_t)a, (struct timespec *)b); break;
    case SYS_openat:
        r = openat((int)a, (const char *)b, translate_arm64_open_flags((int)c), (mode_t)d);
        break;
    case SYS_close: r = close((int)a); break;
    case SYS_read: r = read((int)a, (void *)b, (size_t)c); break;
    case SYS_write: r = write((int)a, (const void *)b, (size_t)c); break;
    case SYS_pread64: r = pread((int)a, (void *)b, (size_t)c, (off_t)d); break;
    case SYS_pwrite64: r = pwrite((int)a, (const void *)b, (size_t)c, (off_t)d); break;
    case SYS_unlinkat: r = unlinkat((int)a, (const char *)b, (int)c); break;
    case SYS_readlinkat: r = readlinkat((int)a, (const char *)b, (char *)c, (size_t)d); break;
    case SYS_mknodat: r = mknodat((int)a, (const char *)b, (mode_t)c, (dev_t)d); break;
    case SYS_renameat2: r = syscall(__NR_renameat2, a, b, c, d, e); break;
    case SYS_utimensat: r = syscall(__NR_utimensat, a, b, c, d); break;
    case SYS_fcntl: r = fcntl((int)a, (int)b, c); break;
    case SYS_ioctl: r = ioctl((int)a, (unsigned long)b, c); break;
    case SYS_fstat: {
        struct stat st;
        r = fstat((int)a, &st);
        if (r == 0) fill_arm64_stat64((struct linux_stat64 *)b, &st);
        break;
    }
    case SYS_newfstatat: {
        struct stat st;
        r = fstatat((int)a, (const char *)b, &st, (int)d);
        if (r == 0) fill_arm64_stat64((struct linux_stat64 *)c, &st);
        break;
    }
    case SYS_prlimit64: r = syscall(__NR_prlimit64, a, b, c, d); break;
    case SYS_mmap: {
        void *p = mmap((void *)a, (size_t)b, (int)c, (int)d, (int)e, (off_t)f);
        return p == MAP_FAILED ? -(long)errno : (long)p;
    }
    case SYS_munmap: r = munmap((void *)a, (size_t)b); break;
    case SYS_memfd_create: r = syscall(__NR_memfd_create, a, b); break;
    case SYS_getsockopt: r = getsockopt((int)a, (int)b, (int)c, (void *)d, (socklen_t *)e); break;
    case SYS_sendto: r = sendto((int)a, (const void *)b, (size_t)c, (int)d, (const struct sockaddr *)e, (socklen_t)f); break;
    case SYS_sendfile: r = sendfile((int)a, (int)b, (off_t *)c, (size_t)d); break;
    case SYS_pselect6: {
        if (f) {
            const struct linux_pselect6_sigarg *sa = (const struct linux_pselect6_sigarg *)f;
            g_pselect_seen_sigmask = 1;
            g_pselect_last_lmask = *sa->sigmask;
        }
        r = syscall(__NR_pselect6, a, b, c, d, e, f);
        break;
    }
    case SYS_rt_sigaction: {
        g_rt_sigaction_calls++;
        g_last_rt_sigaction_sig = (int)a;
        const struct bsd_linux_k_sigaction *lsa = (const struct bsd_linux_k_sigaction *)b;
        g_last_rt_sigaction_handler = lsa ? lsa->handler : NULL;
        /* Forward SIGPIPE disposition via libc sigaction so broken-pipe write is truly tested! */
        if (a == SIGPIPE && lsa) {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = (void (*)(int))lsa->handler;
            r = sigaction(SIGPIPE, &sa, NULL);
            break;
        }
        r = 0;
        break;
    }
    case SYS_rt_sigpending: r = syscall(__NR_rt_sigpending, a, b); break;
    case SYS_process_vm_readv: r = syscall(__NR_process_vm_readv, a, b, c, d, e, f); break;
    case SYS_geteuid: return geteuid();
    case SYS_getegid: return getegid();
    case SYS_gettid: return syscall(__NR_gettid);
    case 102 /* arm64 getitimer */: r = syscall(__NR_getitimer, a, b); break;
    case 103 /* arm64 setitimer */: r = syscall(__NR_setitimer, a, b, c); break;
    case 140 /* arm64 setpriority */: r = syscall(__NR_setpriority, a, b, c); break;
    case 197 /* arm64 shmdt */: r = syscall(__NR_shmdt, a); break;
    default:
        fprintf(stderr, "unhandled host_call syscall=%ld\n", n);
        abort();
    }
    return r < 0 ? -(long)errno : r;
}

static void test_itimer(void) {
    struct lsk_darwin_itimerval v, o;
    memset(&v, 0, sizeof(v));
    v.it_value.tv_sec = 100;
    v.it_value.tv_usec = 250000;
    v.it_interval.tv_sec = 7;
    v.it_interval.tv_usec = 5;
    v.it_value.pad = 0x5a5a5a5a;
    assert(lsk_setitimer(0 /* ITIMER_REAL */, &v, NULL) == 0);
    memset(&o, 0xff, sizeof(o));
    assert(lsk_getitimer(0, &o) == 0);
    assert(o.it_value.tv_sec == 100 || o.it_value.tv_sec == 99);
    assert(o.it_value.tv_usec >= 0 && o.it_value.tv_usec < 1000000);
    assert(o.it_interval.tv_sec == 7 && o.it_interval.tv_usec == 5);
    assert(o.it_value.pad == 0 && o.it_interval.pad == 0);
    /* Disarm and read the old value back through ovalue. */
    memset(&v, 0, sizeof(v));
    memset(&o, 0xff, sizeof(o));
    assert(lsk_setitimer(0, &v, &o) == 0);
    assert(o.it_interval.tv_sec == 7 && o.it_interval.tv_usec == 5 && o.it_value.pad == 0);
    assert(lsk_getitimer(0, &o) == 0 && o.it_value.tv_sec == 0 && o.it_value.tv_usec == 0);
    /* Errors. */
    v.it_value.tv_usec = 1000000;
    assert(lsk_setitimer(0, &v, NULL) == -1 && guest_errno == 22);
    v.it_value.tv_usec = -1;
    assert(lsk_setitimer(0, &v, NULL) == -1 && guest_errno == 22);
    assert(lsk_getitimer(0, NULL) == -1 && guest_errno == 14);
    assert(lsk_getitimer(77, &o) == -1 && guest_errno == 22);
}

static void test_setpriority_shmdt(void) {
    int cur = getpriority(PRIO_PROCESS, 0);
    assert(lsk_setpriority(0 /* PRIO_PROCESS */, 0, cur) == 0);
    assert(lsk_setpriority(3 /* PRIO_DARWIN_THREAD */, 0, 1) == 0);
    assert(lsk_setpriority(0x1000 /* PRIO_DARWIN_BG */, 0, 1) == 0);
    assert(lsk_setpriority(99, 0, 0) == -1 && guest_errno == 22);
    assert(lsk_setpriority(0, 0x7ffffff0u, 0) == -1 && guest_errno == ESRCH);
    /* Unmapped address: Linux EINVAL -> Darwin EINVAL. */
    assert(lsk_shmdt((void *)0x1000) == -1 && guest_errno == 22);
}

static void test_syscall_and_misc(void) {
    assert(lsk_syscall(20) == getpid());
    assert(lsk_syscall(24) == (int)getuid());
    assert(lsk_syscall(25) == (int)geteuid());
    assert(lsk_syscall(39) == getppid());
    assert(lsk_syscall(43) == (int)getegid());
    assert(lsk_syscall(47) == (int)getgid());
    assert(lsk_syscall(372) == (int)syscall(__NR_gettid));
    guest_errno = 0;
    assert(lsk_syscall(5 /* open */, "/x", 0) == -1 && guest_errno == 78);
    assert(lsk_syscall(-1) == -1 && guest_errno == 78);

    guest_errno = 0;
    assert(lsk_quotactl("/", 0x0300, 0, NULL) == -1 && guest_errno == 45);
    guest_errno = 0;
    assert(lsk_ledger(0, NULL, NULL, NULL) == -1 && guest_errno == 45);
    assert(lsk_audit_session_self() == 0);

    uint8_t a[16], b[16];
    memset(a, 0, sizeof(a));
    memset(b, 0xee, sizeof(b));
    assert(lsk_gethostuuid(a, NULL) == 0);
    assert(lsk_gethostuuid(b, NULL) == 0);
    assert(memcmp(a, b, 16) == 0);
    int nonzero = 0;
    for (int i = 0; i < 16; i++) nonzero |= a[i];
    assert(nonzero);
    assert(lsk_gethostuuid(NULL, NULL) == -1 && guest_errno == 14);

    uint8_t u[16];
    assert(lsk_parse_uuid_hex("0123456789abcdef-0123-4567-89ab-cdef\n", 37, u));
    assert(u[0] == 0x01 && u[7] == 0xef && u[15] == 0xef);
    assert(!lsk_parse_uuid_hex("0123", 4, u));
    assert(!lsk_parse_uuid_hex("zz23456789abcdef0123456789abcdef", 32, u));
}

int main(void) {
    test_itimer();
    test_setpriority_shmdt();
    test_syscall_and_misc();
    printf("final9_stubs_wave14 bsd: all checks passed\n");
    return 0;
}
#elif defined(FINAL9_MACH)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
    exit(1); \
} } while (0)

#define MACH_HOST_TEST 1
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#define FUTEX_PRIVATE_FLAG 128

static char g_stderr_buf[512];
static size_t g_stderr_len;

static long host_mach_sys6(long n, long a, long b, long c, long d, long e, long f) {
    (void)e; (void)f;
    switch (n) {
    case SYS_getpid: return (long)getpid();
    case SYS_openat: {
        int dirfd = (a == -100) ? AT_FDCWD : (int)a;
        int fd = openat(dirfd, (const char *)(uintptr_t)b, O_RDONLY | O_CLOEXEC, (mode_t)d);
        return fd < 0 ? -errno : fd;
    }
    case SYS_read: {
        ssize_t r = read((int)a, (void *)(uintptr_t)b, (size_t)c);
        return r < 0 ? -errno : (long)r;
    }
    case SYS_close: return close((int)a) < 0 ? -errno : 0;
    case SYS_write:
        if (a == 2) {
            size_t len = (size_t)c;
            if (len > sizeof(g_stderr_buf) - g_stderr_len - 1) len = sizeof(g_stderr_buf) - g_stderr_len - 1;
            memcpy(g_stderr_buf + g_stderr_len, (const void *)(uintptr_t)b, len);
            g_stderr_len += len;
            g_stderr_buf[g_stderr_len] = 0;
            return (long)c;
        }
        return -EBADF;
    default:
        return -ENOSYS;
    }
}

#define sys6(n,a,b,c,d,e,f) host_mach_sys6((n),(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
#define sys0(n)             sys6(n,0,0,0,0,0,0)
#define sys1(n,a)           sys6(n,a,0,0,0,0,0)
#define sys2(n,a,b)         sys6(n,a,b,0,0,0,0)
#define sys3(n,a,b,c)       sys6(n,a,b,c,0,0,0)
#define sys4(n,a,b,c,d)     sys6(n,a,b,c,d,0,0)
#define sys5(n,a,b,c,d,e)   sys6(n,a,b,c,d,e,0)

static int g_test_errno;
void set_errno(int err) { g_test_errno = err; }

#include "../../libsystem_kernel/src/mach.c"

uint32_t *iosw_ref_mach_task_self_;
uintptr_t mach_host_tsd(void) { return 0; }
int ipc_port_mod_refs(uint32_t task, uint32_t name, int right, int delta) {
    (void)task; (void)name; (void)right; (void)delta;
    return KERN_SUCCESS;
}
int ipc_port_deallocate(uint32_t task, uint32_t name) { (void)task; (void)name; return KERN_SUCCESS; }

static int g_allocs;
int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    CHECK(target == 0x103 && flags == 1 && size > 0);
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 3; /* KERN_NO_SPACE */
    *address = (uint64_t)(uintptr_t)p;
    g_allocs++;
    return KERN_SUCCESS;
}
int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) {
    CHECK(target == 0x103);
    munmap((void *)(uintptr_t)address, size);
    g_allocs--;
    return KERN_SUCCESS;
}

static void test_pid_for_task(void) {
    int pid = 0;
    CHECK(lsk_pid_for_task(0x103, &pid) == KERN_SUCCESS && pid == getpid());
    pid = 0;
    CHECK(lsk_pid_for_task(0x4444, &pid) == KERN_FAILURE && pid == -1);
    CHECK(lsk_pid_for_task(0, &pid) == KERN_FAILURE);
    CHECK(lsk_pid_for_task(0x103, NULL) == KERN_INVALID_ARGUMENT);
}

static void test_host_processor_info(void) {
    long host_cpus = sysconf(_SC_NPROCESSORS_CONF);
    uint32_t count = 0, cnt = 0;
    uint64_t info = 0;
    CHECK(lsk_host_processor_info(0x203, 2 /* CPU_LOAD */, &count, &info, &cnt) == KERN_SUCCESS);
    CHECK(count >= 1 && (long)count <= host_cpus && cnt == count * 4 && info != 0);
    const uint32_t *t = (const uint32_t *)(uintptr_t)info;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < cnt; i++) sum += t[i];
    CHECK(sum > 0);
    CHECK(mach_vm_deallocate(0x103, info, cnt * sizeof(uint32_t)) == KERN_SUCCESS);

    CHECK(lsk_host_processor_info(0x203, 1 /* BASIC */, &count, &info, &cnt) == KERN_SUCCESS);
    CHECK(cnt == count * 5);
    const uint32_t *b = (const uint32_t *)(uintptr_t)info;
    for (uint32_t c = 0; c < count; c++) {
        CHECK(b[c * 5 + 0] == 0x0100000C && b[c * 5 + 2] == 1 && b[c * 5 + 3] == c);
        CHECK(b[c * 5 + 4] == (c == 0));
    }
    CHECK(mach_vm_deallocate(0x103, info, cnt * sizeof(uint32_t)) == KERN_SUCCESS);
    CHECK(g_allocs == 0);

    CHECK(lsk_host_processor_info(0x203, 99, &count, &info, &cnt) == KERN_INVALID_ARGUMENT);
    CHECK(lsk_host_processor_info(0x203, 2, NULL, &info, &cnt) == KERN_INVALID_ARGUMENT);
    CHECK(g_allocs == 0);
}

static void test_mach_error_and_exception_raise(void) {
    g_stderr_len = 0;
    lsk_mach_error("task_info:", 5);
    CHECK(strcmp(g_stderr_buf, "task_info: (os/kern) failure (5)\n") == 0);
    g_stderr_len = 0;
    lsk_mach_error(NULL, 0x10000003);
    CHECK(strstr(g_stderr_buf, "(10000003)\n") != NULL);
    int code[2] = {1, 2};
    CHECK(lsk_exception_raise(0x500, 0x600, 0x103, 1, code, 2) == 46);
}

int main(void) {
    test_pid_for_task();
    test_host_processor_info();
    test_mach_error_and_exception_raise();
    printf("final9_stubs_wave14 mach: all checks passed\n");
    return 0;
}

#elif defined(FINAL9_SVCHOST)
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "xpcwire.h"
#include "svchost.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
    exit(1); \
} } while (0)

int svchost_register_sbusernotification(void);

int g_ipc_trace = 0;
const char *lsk_getenv(const char *name) { return getenv(name); }
mach_port_name_t ipc_task_self(void) { return 1; }
static uint32_t g_next_port = 0x1000;
mach_port_name_t ipc_svchost_port_create(void) { return g_next_port++; }
mach_port_name_t ipc_mach_reply_port(void) { return g_next_port++; }
struct ipc_port *ipc_port_from_name(mach_port_name_t name) { (void)name; return NULL; }
int ipc_port_deallocate(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return KERN_SUCCESS; }
int ipc_port_destroy(mach_port_t task, mach_port_name_t name) { (void)task; (void)name; return KERN_SUCCESS; }

/* bootstrap_register2: answer {"error": 0} in place. */
int ipc_msg(void *msg, uint64_t option, uint32_t send_size, uint32_t rcv_size,
            mach_port_name_t rcv_name, uint32_t timeout, mach_port_name_t notify,
            void *scatter, uint32_t scatter_size) {
    (void)option; (void)send_size; (void)rcv_size; (void)rcv_name; (void)timeout;
    (void)notify; (void)scatter; (void)scatter_size;
    mach_msg_header_t *hdr = (mach_msg_header_t *)msg;
    uint8_t body[64];
    xw_builder b;
    if (xw_builder_init(&b, body, sizeof(body)) != XW_OK || xw_dict_begin(&b) != XW_OK ||
        xw_dict_add_int64(&b, "error", 0) != XW_OK || xw_dict_end(&b) != XW_OK)
        return MACH_SEND_INVALID_DEST;
    uint32_t blen = xw_builder_len(&b);
    hdr->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    hdr->msgh_remote_port = hdr->msgh_local_port;
    hdr->msgh_local_port = MACH_PORT_NULL;
    hdr->msgh_size = (uint32_t)sizeof(mach_msg_header_t) + blen;
    hdr->msgh_id = 0x20000000u;
    memcpy((uint8_t *)msg + sizeof(mach_msg_header_t), body, blen);
    return MACH_MSG_SUCCESS;
}

int main(void) {
    CHECK(svchost_init() == KERN_SUCCESS);
    CHECK(svchost_register_sbusernotification() == KERN_SUCCESS);
    mach_port_name_t port = svchost_lookup_port("com.apple.SBUserNotification");
    CHECK(port != MACH_PORT_NULL);

    /* A CFUserNotification request: raw header + XML plist, not XPC. */
    uint8_t req[256];
    memset(req, 0, sizeof(req));
    mach_msg_header_t *h = (mach_msg_header_t *)req;
    const char *plist = "<?xml version=\"1.0\"?><plist><dict/></plist>";
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND);
    h->msgh_remote_port = port;
    h->msgh_local_port = 0x7777;
    h->msgh_id = 0x1234; /* token */
    memcpy(req + sizeof(*h), plist, strlen(plist));
    h->msgh_size = (uint32_t)(sizeof(*h) + strlen(plist));

    uint8_t rep[1024];
    uint32_t rep_size = 0;
    CHECK(svchost_process_msg(h, h->msgh_size, rep, sizeof(rep), &rep_size) == 1);
    const mach_msg_header_t *r = (const mach_msg_header_t *)rep;
    CHECK(rep_size == sizeof(mach_msg_header_t));
    CHECK(r->msgh_size == sizeof(mach_msg_header_t));
    CHECK(r->msgh_remote_port == 0x7777 && r->msgh_local_port == MACH_PORT_NULL);
    CHECK(r->msgh_id == 3 /* kCFUserNotificationCancelResponse */);
    CHECK(MACH_MSGH_BITS_REMOTE(r->msgh_bits) == MACH_MSG_TYPE_MOVE_SEND);

    /* Send-once reply port keeps send-once disposition. */
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    CHECK(svchost_process_msg(h, h->msgh_size, rep, sizeof(rep), &rep_size) == 1);
    CHECK(MACH_MSGH_BITS_REMOTE(r->msgh_bits) == MACH_MSG_TYPE_MOVE_SEND_ONCE && r->msgh_id == 3);

    /* One-way (no reply port): consumed, nothing sent. */
    h->msgh_local_port = MACH_PORT_NULL;
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    rep_size = 99;
    CHECK(svchost_process_msg(h, h->msgh_size, rep, sizeof(rep), &rep_size) == 1 && rep_size == 0);

    /* An XPC message to the same port still gets the {"error": N} reply. */
    memcpy(req + sizeof(*h), "!CPX", 4);
    h->msgh_local_port = 0x7777;
    h->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    CHECK(svchost_process_msg(h, h->msgh_size, rep, sizeof(rep), &rep_size) == 1);
    CHECK(r->msgh_id == 0x20000000u && rep_size > sizeof(mach_msg_header_t));

    /* Re-registering is idempotent and keeps the port. */
    CHECK(svchost_register_sbusernotification() == KERN_SUCCESS);
    CHECK(svchost_lookup_port("com.apple.SBUserNotification") == port);
    printf("final9_stubs_wave14 svchost: all checks passed\n");
    return 0;
}
#elif defined(FINAL9_TIME)
/* time.c is linked separately with -DTIME_HOST_TEST; the hooks use real
 * host clocks, with a 24 MHz counter derived from CLOCK_MONOTONIC. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern uint64_t lsk_mach_absolute_time(void);
extern uint64_t lsk_mach_continuous_time(void);
extern uint64_t lsk_mach_continuous_approximate_time(void);
extern int lsk_mach_get_times(uint64_t *abs, uint64_t *cont, struct timespec *tp);
extern int lsk_clock_gettime(int clk_id, struct timespec *tp);
extern uint64_t lsk_clock_gettime_nsec_np(int clk_id);

static int g_bad_boottime;
void set_errno(int e) { (void)e; }
int linux_to_darwin_errno(long r) { return (int)-r; }
uint64_t time_test_cntfrq(void) { return 24000000ULL; }
uint64_t time_test_cntvct(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 24000000ULL + (uint64_t)t.tv_nsec * 24 / 1000;
}
uint64_t time_test_boottime_usec(void) { return 1; }
long time_test_sys_clock_gettime(int clk, struct timespec *tp) {
    if (g_bad_boottime && clk == 7) {
        /* Fresh container: BOOTTIME behind MONOTONIC must not underflow. */
        clock_gettime(CLOCK_MONOTONIC, tp);
        tp->tv_sec -= 5;
        return 0;
    }
    return clock_gettime(clk, tp) == 0 ? 0 : -errno;
}
long time_test_sys_gettimeofday(void *tv, void *tz) { return syscall(SYS_gettimeofday, tv, tz); }
long time_test_sys_nanosleep(const struct timespec *req, struct timespec *rem) {
    return nanosleep(req, rem) == 0 ? 0 : -errno;
}
long time_test_sys_clock_nanosleep(int clk, int flags, const struct timespec *req, struct timespec *rem) {
    return -clock_nanosleep(clk, flags, req, rem);
}

static void gemini_pair(void) {
    /* Gemini 0x100040e94: c then a, c - a must not borrow and must stay
     * below c (total sleep never exceeds continuous time). */
    uint64_t c = lsk_mach_continuous_time();
    uint64_t a = lsk_mach_absolute_time();
    assert(c >= a && (c - a) < c);
    assert(c - a >= 24000000ULL - 24000000ULL / 10); /* >= ~1 s minus 100 ms of scheduling slack */
}

/* Apple Libc: Darwin 4/5 are continuous Mach time, 8/9 absolute Mach time,
 * both in ns through the timebase (24 MHz: ticks * 125 / 3). Bracket each
 * clock between two Mach reads; clock_gettime and the _nsec_np form agree. */
static uint64_t ticks_ns(uint64_t t) { return t / 3 * 125 + t % 3 * 125 / 3; }
static void clock_ids_follow_mach_time(void) {
    static const int ids[] = {4, 5, 8, 9};
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        int cont = ids[i] < 8;
        for (int round = 0; round < 1000; round++) {
            uint64_t lo = ticks_ns(cont ? lsk_mach_continuous_time() : lsk_mach_absolute_time());
            uint64_t ns = lsk_clock_gettime_nsec_np(ids[i]);
            struct timespec ts;
            assert(lsk_clock_gettime(ids[i], &ts) == 0 && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000);
            uint64_t ts_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            uint64_t hi = ticks_ns(cont ? lsk_mach_continuous_time() : lsk_mach_absolute_time());
            assert(lo <= ns && ns <= ts_ns && ts_ns <= hi);
        }
    }
    /* Continuous clocks include the sleep offset; uptime clocks do not. */
    uint64_t up = lsk_clock_gettime_nsec_np(8), raw = lsk_clock_gettime_nsec_np(4);
    assert(raw > up + 900000000ULL);
    struct timespec ts;
    assert(lsk_clock_gettime(4, NULL) == -1 && lsk_clock_gettime(7, &ts) == -1);
    printf("final9_stubs_wave14 time: Darwin clock ids 4/5/8/9 match Mach time\n");
}

int main(void) {
    uint64_t last = 0;
    for (int i = 0; i < 100000; i++) {
        gemini_pair();
        uint64_t c = lsk_mach_continuous_approximate_time();
        assert(c >= last);
        last = c;
    }
    uint64_t abs = 0, cont = 0;
    assert(lsk_mach_get_times(&abs, &cont, NULL) == 0 && cont > abs);
    g_bad_boottime = 1;
    for (int i = 0; i < 1000; i++) {
        gemini_pair();
        uint64_t c = lsk_mach_continuous_time();
        assert(c >= last);
        last = c;
    }
    printf("final9_stubs_wave14 time: all checks passed\n");
    clock_ids_follow_mach_time();
    return 0;
}
#else
#error "build with -DFINAL9_BSD, -DFINAL9_MACH, -DFINAL9_SVCHOST or -DFINAL9_TIME"
#endif
