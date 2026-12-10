/* Wave 13A CTS host test: sigaction(SIGPIPE) + protected signals + posix_spawn +
 * Top-25 BSD stubs (fclonefileat, mkfifo, sendfile, renamex_np, futimens,
 * pselect$DARWIN_EXTSN, proc_pidoriginatorinfo, chflags, getdtablesize,
 * setuid/setgid/setgroups/setpgid/setsid/getpgrp/chroot/execve) +
 * Google Gemini KERN_PROC_PID p_starttime fix.
 */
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
void lsk_sock_fd_invalidate(int fd) { (void)fd; }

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
    default:
        fprintf(stderr, "unhandled host_call syscall=%ld\n", n);
        abort();
    }
    return r < 0 ? -(long)errno : r;
}

static void test_sigaction_and_sigpending(void) {
    /* 1. Reject invalid signal numbers and SIGKILL/SIGSTOP. */
    struct darwin_sigaction act = {0}, oact = {0};
    act.__sigaction_u.__sa_handler = (void (*)(int))1; /* SIG_IGN */
    assert(lsk_sigaction(0, &act, NULL) == -1 && guest_errno == 22);
    assert(lsk_sigaction(32, &act, NULL) == -1 && guest_errno == 22);
    assert(lsk_sigaction(-1, &act, NULL) == -1 && guest_errno == 22);
    assert(lsk_sigaction(9 /* SIGKILL */, &act, NULL) == -1 && guest_errno == 22);
    assert(lsk_sigaction(17 /* Darwin SIGSTOP */, &act, NULL) == -1 && guest_errno == 22);
    /* Querying SIGKILL/SIGSTOP with act == NULL is allowed. */
    assert(lsk_sigaction(9, NULL, &oact) == 0);

    /* 2. Protected LSK/loader signals must NEVER call Linux SYS_rt_sigaction. */
    int protected_sigs[] = {3, 4, 5, 10, 11, 12, 31};
    g_rt_sigaction_calls = 0;
    for (size_t i = 0; i < sizeof(protected_sigs) / sizeof(protected_sigs[0]); i++) {
        assert(lsk_sigaction(protected_sigs[i], &act, &oact) == 0);
        assert(g_rt_sigaction_calls == 0);
    }

    /* 3. SIGPIPE -> SIG_IGN forwards to Linux and survives broken-pipe write! */
    act.__sigaction_u.__sa_handler = (void (*)(int))1; /* SIG_IGN */
    act.sa_mask = 0x10;
    act.sa_flags = 0x2;
    assert(lsk_sigaction(13 /* SIGPIPE */, &act, &oact) == 0);
    assert(g_rt_sigaction_calls == 1 && g_last_rt_sigaction_sig == 13);
    assert(g_last_rt_sigaction_handler == (void *)1);

    int pfd[2];
    assert(pipe(pfd) == 0);
    close(pfd[0]);
    ssize_t wr = write(pfd[1], "x", 1);
    assert(wr == -1 && errno == EPIPE);
    close(pfd[1]);

    /* 4. ___sigaction 24-byte kernel struct with sa_tramp at +8, sa_mask at +16, sa_flags at +20. */
    struct darwin_kern_sigaction kact = {0};
    kact.__sigaction_u.__sa_handler = (void (*)(int))0x12345678ULL; /* custom handler */
    kact.sa_tramp = (void (*)(void *, int, int, void *, void *))0xdeadbeefULL;
    kact.sa_mask = 0x44;
    kact.sa_flags = 0x40;
    memset(&oact, 0, sizeof(oact));
    assert(lsk_sigaction_c(13, &kact, &oact) == 0);
    /* oact (16 bytes) returns previous SIG_IGN action. */
    assert(oact.__sigaction_u.__sa_handler == (void (*)(int))1);
    assert(oact.sa_mask == 0x10 && oact.sa_flags == 0x2);
    /* Custom guest handler on SIGPIPE maps to Linux SIG_IGN (never raw guest pointer!). */
    assert(g_last_rt_sigaction_handler == (void *)1);

    /* 5. Restore SIG_DFL and verify oact readback of custom handler + offsets 16/20. */
    act.__sigaction_u.__sa_handler = (void (*)(int))0; /* SIG_DFL */
    act.sa_mask = 0;
    act.sa_flags = 0;
    assert(lsk_sigaction(13, &act, &oact) == 0);
    assert(oact.__sigaction_u.__sa_handler == (void (*)(int))0x12345678ULL);
    assert(oact.sa_mask == 0x44 && oact.sa_flags == 0x40);
    assert(g_last_rt_sigaction_handler == (void *)0);

    /* 6. sigpending. */
    uint32_t pend = 0xffffffffu;
    assert(lsk_sigpending(&pend) == 0);
    assert(lsk_sigpending(NULL) == -1 && guest_errno == 14);
}

static void test_posix_spawn(void) {
    lsk_posix_spawnattr_t attr = NULL;
    lsk_posix_spawn_file_actions_t fa = NULL;

    /* Invalid NULL / uninitialized handles return positive EINVAL (22), never -1. */
    assert(lsk_posix_spawnattr_init(NULL) == 22);
    assert(lsk_posix_spawnattr_destroy(&attr) == 22);
    assert(lsk_posix_spawnattr_setflags(&attr, 1) == 22);
    assert(lsk_posix_spawn_file_actions_init(NULL) == 22);
    assert(lsk_posix_spawn_file_actions_destroy(&fa) == 22);

    /* Attr round-trip. */
    assert(lsk_posix_spawnattr_init(&attr) == 0 && attr != NULL);
    short flags = 0;
    uint32_t sdef = 0x1234u, sdef_out = 0;
    uint32_t smask = 0x5678u, smask_out = 0;
    int32_t pg = 0;
    int32_t pref[2] = {0x0100000c, 0x01000007}, pref_out[2] = {0, 0};
    size_t ocount = 0;

    assert(lsk_posix_spawnattr_setflags(&attr, 0x42) == 0);
    assert(lsk_posix_spawnattr_getflags(&attr, &flags) == 0 && flags == 0x42);
    assert(lsk_posix_spawnattr_setsigdefault(&attr, &sdef) == 0);
    assert(lsk_posix_spawnattr_getsigdefault(&attr, &sdef_out) == 0 && sdef_out == 0x1234u);
    assert(lsk_posix_spawnattr_setsigmask(&attr, &smask) == 0);
    assert(lsk_posix_spawnattr_getsigmask(&attr, &smask_out) == 0 && smask_out == 0x5678u);
    assert(lsk_posix_spawnattr_setpgroup(&attr, -1) == 22);
    assert(lsk_posix_spawnattr_setpgroup(&attr, 123) == 0);
    assert(lsk_posix_spawnattr_getpgroup(&attr, &pg) == 0 && pg == 123);
    assert(lsk_posix_spawnattr_setbinpref_np(&attr, 2, pref, &ocount) == 0 && ocount == 2);
    assert(lsk_posix_spawnattr_getbinpref_np(&attr, 2, pref_out, &ocount) == 0 &&
           ocount == 2 && pref_out[0] == 0x0100000c && pref_out[1] == 0x01000007);
    assert(lsk_posix_spawnattr_setmacpolicyinfo_np(&attr, "Sandbox", NULL, 0) == 0);

    /* File actions round-trip + negative fd -> positive EBADF (9). */
    assert(lsk_posix_spawn_file_actions_init(&fa) == 0 && fa != NULL);
    assert(lsk_posix_spawn_file_actions_adddup2(&fa, -1, 1) == 9);
    assert(lsk_posix_spawn_file_actions_adddup2(&fa, 1, -1) == 9);
    assert(lsk_posix_spawn_file_actions_adddup2(&fa, 3, 1) == 0);
    assert(lsk_posix_spawn_file_actions_addclose(&fa, -1) == 9);
    assert(lsk_posix_spawn_file_actions_addclose(&fa, 3) == 0);
    assert(lsk_posix_spawn_file_actions_addopen(&fa, -1, "/dev/null", 0, 0600) == 9);
    assert(lsk_posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", 0, 0600) == 0);
    assert(lsk_posix_spawn_file_actions_addchdir_np(&fa, "/tmp") == 0);
    assert(lsk_posix_spawn_file_actions_addfchdir_np(&fa, 4) == 0);
    assert(lsk_posix_spawn_file_actions_addinherit_np(&fa, 2) == 0);

    /* posix_spawn / posix_spawnp return positive Darwin errno directly (never -1). */
    int child = -1;
    assert(lsk_posix_spawn(&child, "/bin/sh", &fa, &attr, NULL, NULL) == 1 /* EPERM */);
    assert(lsk_posix_spawnp(&child, "sh", &fa, &attr, NULL, NULL) == 1 /* EPERM */);
    assert(lsk_posix_spawn(&child, "", &fa, &attr, NULL, NULL) == 2 /* ENOENT */);
    assert(lsk_posix_spawn(&child, NULL, &fa, &attr, NULL, NULL) == 14 /* EFAULT */);
    assert(lsk_posix_spawn_raw(&child, "/bin/sh", NULL, NULL, NULL) == 1 /* EPERM */);

    /* Destroy cleans up mappings without leaks. */
    assert(lsk_posix_spawn_file_actions_destroy(&fa) == 0 && fa == NULL);
    assert(lsk_posix_spawnattr_destroy(&attr) == 0 && attr == NULL);
}

static void test_clonefile_mkfifo_renamex_chflags(const char *dir) {
    char src[256], dst1[256], dst2[256], fifo[256], rn1[256], rn2[256];
    snprintf(src, sizeof(src), "%s/src.bin", dir);
    snprintf(dst1, sizeof(dst1), "%s/dst1.bin", dir);
    snprintf(dst2, sizeof(dst2), "%s/dst2.bin", dir);
    snprintf(fifo, sizeof(fifo), "%s/pipe.fifo", dir);
    snprintf(rn1, sizeof(rn1), "%s/rn1.txt", dir);
    snprintf(rn2, sizeof(rn2), "%s/rn2.txt", dir);

    const char payload[] = "0123456789ABCDEF_wave13_clonefile";
    int sfd = open(src, O_CREAT | O_EXCL | O_RDWR, 0640);
    assert(sfd >= 0);
    assert(write(sfd, payload, sizeof(payload) - 1) == (ssize_t)(sizeof(payload) - 1));
    /* Seek srcfd to offset 5 and verify fclonefileat preserves the offset! */
    assert(lseek(sfd, 5, SEEK_SET) == 5);

    assert(lsk_fclonefileat(sfd, -2, dst1, 0) == 0);
    assert(lseek(sfd, 0, SEEK_CUR) == 5);

    char readbuf[64] = {0};
    int dfd = open(dst1, O_RDONLY);
    assert(dfd >= 0);
    assert(read(dfd, readbuf, sizeof(readbuf)) == (ssize_t)(sizeof(payload) - 1));
    assert(strcmp(readbuf, payload) == 0);
    close(dfd);

    /* Existing dst -> EEXIST (17); bad flags -> EINVAL (22); dir src -> ENOTSUP (45). */
    assert(lsk_fclonefileat(sfd, -2, dst1, 0) == -1 && guest_errno == 17);
    assert(lsk_fclonefileat(sfd, -2, dst2, 0x100) == -1 && guest_errno == 22);
    close(sfd);

    int dirfd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(dirfd >= 0);
    assert(lsk_fclonefileat(dirfd, -2, dst2, 0) == -1 && guest_errno == 45);
    close(dirfd);

    /* clonefile wrapper. */
    assert(lsk_clonefile(src, dst2, 0) == 0);

    /* mkfifo. */
    assert(lsk_mkfifo(fifo, 0600) == 0);
    struct stat st;
    assert(stat(fifo, &st) == 0 && S_ISFIFO(st.st_mode));
    assert(lsk_mkfifo(fifo, 0600) == -1 && guest_errno == 17);

    /* renamex_np: RENAME_EXCL (4) and RENAME_SWAP (2). */
    int f1 = open(rn1, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(f1 >= 0 && write(f1, "AAA", 3) == 3);
    close(f1);
    int f2 = open(rn2, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(f2 >= 0 && write(f2, "BBB", 3) == 3);
    close(f2);

    assert(lsk_renamex_np(rn1, rn2, 4 /* RENAME_EXCL */) == -1 && guest_errno == 17);
    assert(lsk_renamex_np(rn1, rn2, 2 /* RENAME_SWAP */) == 0);
    char b1[4] = {0}, b2[4] = {0};
    f1 = open(rn1, O_RDONLY); assert(read(f1, b1, 3) == 3); close(f1);
    f2 = open(rn2, O_RDONLY); assert(read(f2, b2, 3) == 3); close(f2);
    assert(strcmp(b1, "BBB") == 0 && strcmp(b2, "AAA") == 0);

    /* chflags / fchflags. */
    assert(lsk_chflags(rn1, 0x2 /* UF_IMMUTABLE */) == 0);
    assert(lsk_chflags(rn1, 0x00020000u /* SF_IMMUTABLE */) == -1 && guest_errno == 1);
    assert(lsk_chflags("/nonexistent/wave13/path", 0) == -1 && guest_errno == 2);
    f1 = open(rn1, O_RDONLY);
    assert(lsk_fchflags(f1, 0x2) == 0);
    assert(lsk_fchflags(f1, 0x00020000u) == -1 && guest_errno == 1);
    close(f1);
    assert(lsk_fchflags(-1, 0) == -1 && guest_errno == 9);
}

static void test_sendfile(const char *dir) {
    char fpath[256];
    snprintf(fpath, sizeof(fpath), "%s/sendfile.txt", dir);
    int fd = open(fpath, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    const char body[] = "01234BODY_PAYLOAD_123456";
    assert(write(fd, body, sizeof(body) - 1) == (ssize_t)(sizeof(body) - 1));

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    /* Invalid args. */
    int64_t len = 0;
    assert(lsk_sendfile(fd, sv[0], -1, &len, NULL, 0) == -1 && guest_errno == 22);
    assert(lsk_sendfile(fd, sv[0], 0, NULL, NULL, 0) == -1 && guest_errno == 22);
    assert(lsk_sendfile(fd, fd, 0, &len, NULL, 0) == -1 && guest_errno == 38 /* ENOTSOCK */);

    /* Stream headers + file from offset 5 + trailers with *len = 0 (to EOF). */
    char hdr_data[] = "HDR:";
    char trl_data[] = ":TRL";
    struct darwin_sf_iovec hdr = { hdr_data, 4 };
    struct darwin_sf_iovec trl = { trl_data, 4 };
    struct darwin_sf_hdtr hdtr = { &hdr, 1, &trl, 1 };
    len = 0;
    assert(lsk_sendfile(fd, sv[0], 5, &len, &hdtr, 0) == 0);
    assert(len == 4 + 19 + 4);

    char out[64] = {0};
    ssize_t n = read(sv[1], out, sizeof(out));
    assert(n == len && strcmp(out, "HDR:BODY_PAYLOAD_123456:TRL") == 0);

    close(sv[0]);
    close(sv[1]);
    close(fd);
}

static void test_futimens_pselect_misc(const char *dir) {
    /* futimens. */
    char fpath[256];
    snprintf(fpath, sizeof(fpath), "%s/utime.txt", dir);
    int fd = open(fpath, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    struct linux_file_timespec ts[2] = { {1000000000, 123456}, {1000000100, 654321} };
    assert(lsk_futimens(fd, ts) == 0);
    struct stat st;
    assert(fstat(fd, &st) == 0 && st.st_atim.tv_sec == 1000000000 && st.st_mtim.tv_sec == 1000000100);

    /* UTIME_OMIT (-2) on atime, explicit mtime. */
    struct linux_file_timespec ts2[2] = { {0, -2}, {1000000200, 999} };
    assert(lsk_futimens(fd, ts2) == 0);
    assert(fstat(fd, &st) == 0 && st.st_atim.tv_sec == 1000000000 &&
           st.st_mtim.tv_sec == 1000000200 && st.st_mtim.tv_nsec == 999);

    /* UTIME_NOW (-1) on atime, UTIME_OMIT (-2) on mtime. */
    time_t before = time(NULL);
    struct linux_file_timespec ts3[2] = { {0, -1}, {0, -2} };
    assert(lsk_futimens(fd, ts3) == 0);
    assert(fstat(fd, &st) == 0 && st.st_atim.tv_sec >= before - 1 && st.st_mtim.tv_sec == 1000000200);
    assert(lsk_futimens(-1, NULL) == -1 && guest_errno == 9);
    struct linux_file_timespec bad[2] = { {0, 1000000000}, {0, 0} };
    assert(lsk_futimens(fd, bad) == -1 && guest_errno == 22);
    close(fd);

    /* pselect vs pselect$DARWIN_EXTSN. */
    struct linux_select_timespec pto = {0, 0};
    assert(lsk_pselect(1025, NULL, NULL, NULL, &pto, NULL) == -1 && guest_errno == 22);

    int pfd[2];
    assert(pipe(pfd) == 0);
    assert(write(pfd[1], "!", 1) == 1);
    uint32_t rfds[40] = {0};
    rfds[pfd[0] / 32] |= 1u << (pfd[0] % 32);
    /* Request blocking SIGUSR1 (Darwin 30 -> Linux 10) + SIGSEGV (Darwin 11 -> protected!). */
    uint32_t dmask = (1u << (30 - 1)) | (1u << (11 - 1));
    g_pselect_seen_sigmask = 0;
    g_pselect_last_lmask = 0;
    int pr = lsk_pselect_ext(1100, rfds, NULL, NULL, &pto, &dmask);
    assert(pr == 1);
    assert(rfds[pfd[0] / 32] & (1u << (pfd[0] % 32)));
    assert(g_pselect_seen_sigmask == 1);
    assert((g_pselect_last_lmask & (1ULL << (10 - 1))) != 0); /* Linux SIGUSR1 set */
    assert((g_pselect_last_lmask & (1ULL << (11 - 1))) == 0); /* Linux SIGSEGV stripped */
    close(pfd[0]);
    close(pfd[1]);

    /* proc_pidoriginatorinfo. */
    uint8_t orig[20] = {0};
    assert(lsk_proc_pidoriginatorinfo(1, orig, 16) == 16);
    assert(lsk_proc_pidoriginatorinfo(2, orig, 20) == 20);
    int32_t opid = 0;
    memcpy(&opid, orig + 16, sizeof(opid));
    assert(opid == getpid());
    assert(lsk_proc_pidoriginatorinfo(2, orig, 16) == -1 && guest_errno == 12);
    assert(lsk_proc_pidoriginatorinfo(99, orig, 20) == -1 && guest_errno == 22);

    /* Process / credential / limit calls. */
    assert(lsk_getdtablesize() > 0);
    assert(lsk_getpgrp() == getpgrp());
    assert(lsk_setuid(getuid()) == 0);
    assert(lsk_setgid(getgid()) == 0);
    assert(lsk_setgroups(-1, NULL) == -1 && guest_errno == 22);
    assert(lsk_chroot("/") == -1 && guest_errno == 1);
    assert(lsk_execve("/bin/sh", NULL, NULL) == -1 && guest_errno == 1);
    assert(lsk_execve_m("/bin/sh", NULL, NULL) == -1 && guest_errno == 1);

    /* Google Gemini KERN_PROC_PID p_starttime fix (offset 0 = tv_sec, offset 8 = tv_usec). */
    int oid[] = {1, 14, 1, getpid()};
    unsigned char kinfo[648];
    size_t klen = sizeof(kinfo);
    assert(lsk_sysctl(oid, 4, kinfo, &klen, NULL, 0) == 0 && klen == 648);
    int64_t start_sec = 0;
    int32_t start_usec = 0;
    memcpy(&start_sec, kinfo + 0, sizeof(start_sec));
    memcpy(&start_usec, kinfo + 8, sizeof(start_usec));
    struct timespec now_ts;
    assert(clock_gettime(CLOCK_REALTIME, &now_ts) == 0);
    assert(start_sec > 1700000000LL);
    assert(start_usec >= 0 && start_usec < 1000000);
    uint64_t start_ns = (uint64_t)start_sec * 1000000000ULL + (uint64_t)start_usec * 1000ULL;
    uint64_t now_ns = (uint64_t)now_ts.tv_sec * 1000000000ULL + (uint64_t)now_ts.tv_nsec;
    assert(start_ns <= now_ns + 1000000ULL);
    uint64_t diff_ns = now_ns > start_ns ? (now_ns - start_ns) : 0;
    assert(diff_ns < 60ULL * 1000000000ULL);
    /* Verify Swift's (now - start) * 12 cannot overflow uint64_t. */
    assert(diff_ns <= UINT64_MAX / 12ULL);
}

/* Darwin-only fcntl commands never reach Linux raw: 76 F_SINGLE_WRITER,
 * 95 F_SETCONFINED and 96 F_GETCONFINED succeed on a valid fd, EBADF otherwise. */
static void test_fcntl_darwin_only(void) {
    int fd = open("/dev/null", O_RDONLY);
    assert(fd >= 0);
    assert(lsk_fcntl_m(fd, 76, 1) == 0);
    assert(lsk_fcntl_m(fd, 95, 1) == 0);
    assert(lsk_fcntl_m(fd, 96, 0) == 0);
    assert(lsk_fcntl(fd, 95, 1) == 0);
    close(fd);
    guest_errno = 0;
    assert(lsk_fcntl_m(fd, 95, 1) == -1 && guest_errno == 9 /* EBADF */);
    guest_errno = 0;
    assert(lsk_fcntl_m(-1, 76, 1) == -1 && guest_errno == 9);
}

static void test_sysctl_identity_and_zero_state(void) {
    char buf[32];
    size_t len = sizeof(buf);
    assert(lsk_sysctlbyname("hw.product", 0, buf, &len, NULL, 0) == 0 && !strcmp(buf, "iPhone17,3"));
    len = sizeof(buf);
    assert(lsk_sysctlbyname("hw.target", 0, buf, &len, NULL, 0) == 0 && !strcmp(buf, "D47AP"));
    static const char *const zero[] = { "kern.hv_vmm_present", "security.mac.lockdown_mode_state",
        "hw.ephemeral_storage", "hw.features.allows_security_research", "kern.willshutdown",
        "kern.willuserspacereboot" };
    for (unsigned i = 0; i < sizeof(zero) / sizeof(zero[0]); i++) {
        int v = 7;
        len = sizeof(v);
        assert(lsk_sysctlbyname(zero[i], 0, &v, &len, NULL, 0) == 0 && v == 0 && len == sizeof(v));
    }
}

int main(void) {
    char dir[] = "/tmp/opencode/wave13a-XXXXXX";
    assert(mkdtemp(dir) != NULL);

    test_sigaction_and_sigpending();
    test_posix_spawn();
    test_clonefile_mkfifo_renamex_chflags(dir);
    test_sendfile(dir);
    test_futimens_pselect_misc(dir);
    test_fcntl_darwin_only();
    test_sysctl_identity_and_zero_state();

    printf("bsd_top25_wave13_test: all checks passed\n");
    return 0;
}
