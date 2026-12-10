/* Linux host: Darwin file semantics of bsd.c that depend on privilege, plus
 * the O_EXLOCK/fcntl command fixes found by the non-root review.
 *
 *   nonroot_fs_test            asserted checks (any uid)
 *   nonroot_fs_test --probe    one "probe <name> rc=<r> errno=<E> ios=<x>" line
 *                              per operation; tools/nonroot_fs_probe.sh runs it
 *                              as the current user and under `unshare -r`
 *                              (root with DAC override on the caller's files) and
 *                              prints the rows whose result depends on privilege.
 *
 * cc -O1 -flto -DPATHMAP_HOST_TEST tests/host/nonroot_fs_test.c \
 *     libsystem_kernel/src/pathmap.c -o build/nonroot_fs_test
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
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#undef st_atime
#undef st_mtime
#undef st_ctime
#undef AT_FDCWD
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR

#define __asm__(label)
#include "../../libsystem_kernel/src/linux.h"
static long host_fs_call(long n, long a, long b, long c, long d, long e);
#define sys6(n,a,b,c,d,e,f) host_fs_call(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e))
#include "../../libsystem_kernel/src/bsd.c"
#undef __asm__

static int guest_errno;
void set_errno(int e) { guest_errno = e; }
int linux_to_darwin_errno(long r) {
    if (r == -EAGAIN) return 35;
    if (r == -ENAMETOOLONG) return 63;
    if (r == -ENOTSUP) return 45;
    if (r == -ENODATA) return 96;
    return (int)-r;
}
const char *lsk_getenv(const char *key) { return getenv(key); }
const char *container_home(void) { return NULL; }
uint64_t lsk_mach_boottime_usec(void) { return 0; }
int lsk_net_sysctl(const int *n, uint32_t count, void *out, size_t *len,
                   const void *input, size_t input_len) { abort(); }
int webkit_relay_control(void *out, size_t *len, const void *input, size_t input_len) { abort(); }
long lsk_copy_bytes(void *dst, const void *src, size_t n) {
    if (!dst || !src) return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}
void lsk_sock_fd_invalidate(int fd) { (void)fd; }
void lsk_sock_fd_mark_nonsock(int fd) { (void)fd; }

/* Darwin open(2) flags (arm64 Linux flags differ from this x86_64 host only
 * in O_DIRECTORY/O_NOFOLLOW, translated below). */
#define D_O_RDONLY   0x0000
#define D_O_RDWR     0x0002
#define D_O_NONBLOCK 0x0004
#define D_O_SHLOCK   0x0010
#define D_O_EXLOCK   0x0020
#define D_O_CREAT    0x0200

static int host_open_flags(long f) {
    int out = (int)(f & ~(040000L | 0100000L));
    if (f & 040000) out |= O_DIRECTORY;
    if (f & 0100000) out |= O_NOFOLLOW;
    return out;
}

static long host_fs_call(long n, long a, long b, long c, long d, long e) {
    long r;
    switch (n) {
    case SYS_openat: r = openat((int)a, (const char *)b, host_open_flags(c), (mode_t)d); break;
    case SYS_close: r = close((int)a); break;
    case SYS_flock: r = flock((int)a, (int)b); break;
    case SYS_fcntl: {
        int cmd = (int)b;
        /* arm64 and x86_64 share these numbers; refuse anything else so a
         * Darwin command leaking through untranslated is visible. */
        if (cmd != F_GETOWN && cmd != F_SETOWN && cmd != F_GETFD && cmd != F_SETFD &&
            cmd != F_GETFL && cmd != F_SETFL && cmd != F_GETLK && cmd != F_SETLK &&
            cmd != F_SETLKW && cmd != F_DUPFD && cmd != F_DUPFD_CLOEXEC) return -EINVAL;
        r = fcntl((int)a, cmd, c);
        break;
    }
    case SYS_fstat:
    case SYS_newfstatat: {
        struct stat st;
        struct linux_stat64 *out = (void *)(n == SYS_fstat ? b : c);
        r = n == SYS_fstat ? fstat((int)a, &st) : fstatat((int)a, (const char *)b, &st, (int)d);
        if (!r) {
            memset(out, 0, sizeof(*out));
            out->st_mode = st.st_mode;
            out->st_ino = st.st_ino;
            out->st_size = st.st_size;
            out->st_uid = st.st_uid;
            out->st_mtime = st.st_mtim.tv_sec;
        }
        break;
    }
    case SYS_fchownat: r = fchownat((int)a, (const char *)b, (uid_t)c, (gid_t)d, (int)e); break;
    case SYS_fchown: r = fchown((int)a, (uid_t)b, (gid_t)c); break;
    case SYS_geteuid: return geteuid();
    case SYS_getegid: return getegid();
    case SYS_getxattr:  r = getxattr((const char *)a, (const char *)b, (void *)c, (size_t)d); break;
    case SYS_lgetxattr: r = lgetxattr((const char *)a, (const char *)b, (void *)c, (size_t)d); break;
    case SYS_fgetxattr: r = fgetxattr((int)a, (const char *)b, (void *)c, (size_t)d); break;
    case SYS_setxattr:  r = setxattr((const char *)a, (const char *)b, (const void *)c, (size_t)d, (int)e); break;
    case SYS_lsetxattr: r = lsetxattr((const char *)a, (const char *)b, (const void *)c, (size_t)d, (int)e); break;
    case SYS_fsetxattr: r = fsetxattr((int)a, (const char *)b, (const void *)c, (size_t)d, (int)e); break;
    default: fprintf(stderr, "unexpected syscall %ld\n", n); abort();
    }
    return r < 0 ? -errno : r;
}

static char g_dir[1024];

static void path(char *out, size_t cap, const char *leaf) { snprintf(out, cap, "%s/%s", g_dir, leaf); }

/* Darwin open(O_EXLOCK|O_NONBLOCK) on a file another description holds
 * LOCK_EX must fail at once with EAGAIN; it used to block forever. */
static void test_exlock_nonblock(void) {
    char p[1100];
    path(p, sizeof(p), "locked");
    int holder = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(holder >= 0 && flock(holder, LOCK_EX) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        alarm(3);
        guest_errno = 0;
        int fd = lsk_open(p, D_O_RDWR | D_O_NONBLOCK | D_O_EXLOCK);
        _exit(fd == -1 && guest_errno == 35 ? 0 : 1);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "O_EXLOCK|O_NONBLOCK blocked on a held lock (signal %d)\n", WTERMSIG(status));
        abort();
    }
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* O_SHLOCK|O_NONBLOCK conflicts with the exclusive holder too. */
    guest_errno = 0;
    assert(lsk_open(p, D_O_RDONLY | D_O_NONBLOCK | D_O_SHLOCK) == -1 && guest_errno == 35);
    assert(!close(holder));
    /* Unheld: the lock is taken and kept on the returned description. */
    int fd = lsk_open(p, D_O_RDWR | D_O_NONBLOCK | D_O_EXLOCK);
    assert(fd >= 0);
    int other = open(p, O_RDONLY | O_CLOEXEC);
    assert(other >= 0 && flock(other, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    assert(!close(other) && !close(fd));
    assert(!unlink(p));
}

/* Darwin F_GETOWN(5)/F_SETOWN(6) must reach Linux F_GETOWN/F_SETOWN, not
 * F_GETLK/F_SETLK; F_SETCONFINED/F_GETCONFINED (95/96) are accepted. */
static void test_fcntl_owner_and_confined(void) {
    char p[1100];
    path(p, sizeof(p), "owner");
    int fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(fd >= 0);
    int self = (int)getpid();
    assert(lsk_fcntl_m(fd, 6, self) == 0);
    assert(lsk_fcntl_m(fd, 5, 0) == self);
    assert(lsk_fcntl_m(fd, 95, 1) == 0);
    assert(lsk_fcntl_m(fd, 96, 0) == 0);
    assert(!close(fd) && !unlink(p));
}

/* ---------------- privilege probe ---------------- */

static const char *ename(int e) {
    switch (e) {
    case 0: return "0"; case 1: return "EPERM"; case 2: return "ENOENT"; case 9: return "EBADF";
    case 13: return "EACCES"; case 22: return "EINVAL"; case 28: return "ENOSPC"; case 7: return "E2BIG";
    case 30: return "EROFS"; case 35: return "EAGAIN"; case 45: return "ENOTSUP"; case 34: return "ERANGE";
    default: { static char b[16]; snprintf(b, sizeof(b), "E%d", e); return b; }
    }
}

static void row(const char *name, long rc, const char *ios) {
    printf("probe %-34s rc=%-3ld errno=%-7s ios=%s\n", name, rc < 0 ? -1L : rc, rc < 0 ? ename(guest_errno) : "0", ios);
}

static void probe(void) {
    char ro[1100], rodir[1100], inner[1100], big[1100], lnk[1100];
    path(ro, sizeof(ro), "ro-file");
    path(rodir, sizeof(rodir), "ro-dir");
    path(inner, sizeof(inner), "ro-dir/child");
    path(big, sizeof(big), "big-xattr");
    path(lnk, sizeof(lnk), "link");
    int fd = open(ro, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(fd >= 0 && !close(fd) && !chmod(ro, 0400));
    assert(!mkdir(rodir, 0700) && (fd = open(inner, O_CREAT | O_RDWR | O_CLOEXEC, 0600)) >= 0 && !close(fd));
    assert(!chmod(rodir, 0500));
    assert(!symlink(ro, lnk));

    long rc;
    guest_errno = 0; rc = lsk_open(ro, D_O_RDWR);
    row("open-rdwr-own-0400-file", rc, "EACCES");
    if (rc >= 0) close((int)rc);

    guest_errno = 0; rc = lsk_setxattr(ro, "com.apple.metadata:com_apple_backup_excludeItem", "com.apple.backupd", 17, 0, 0);
    row("setxattr-own-0400-file", rc, "0 (owner may write EAs; unverified)");

    fd = open(ro, O_RDONLY | O_CLOEXEC);
    guest_errno = 0; rc = lsk_fcntl_m(fd, 64 /* F_SETPROTECTIONCLASS */, 3);
    row("F_SETPROTECTIONCLASS-own-0400-file", rc, "needs write access (EACCES/EPERM)");
    guest_errno = 0; rc = lsk_fcntl_m(fd, 63 /* F_GETPROTECTIONCLASS */, 0);
    printf("probe %-34s rc=%-3ld errno=%-7s ios=%s\n", "F_GETPROTECTIONCLASS-after-set", rc,
           rc < 0 ? ename(guest_errno) : "0", "3 when the set succeeded");
    close(fd);

    guest_errno = 0; rc = lsk_setxattr(lnk, "k", "v", 1, 0, LSK_XATTR_NOFOLLOW);
    row("setxattr-nofollow-on-symlink", rc, "0 (EAs on links are allowed)");

    static char blob[65536];
    memset(blob, 'x', sizeof(blob));
    fd = open(big, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    assert(fd >= 0 && !close(fd));
    guest_errno = 0; rc = lsk_setxattr(big, "blob8k", blob, 8192, 0, 0);
    row("setxattr-8KiB-value", rc, "0");
    guest_errno = 0; rc = lsk_setxattr(big, "blob64k", blob, sizeof(blob), 0, 0);
    row("setxattr-64KiB-value", rc, "0 (APFS stores large EAs as streams)");

    guest_errno = 0; rc = lsk_chown(ro, 0, 0);
    row("chown-own-file-to-root", rc, "EPERM");

    guest_errno = 0; rc = lsk_open(inner, D_O_RDWR);
    row("open-rdwr-file-in-own-0500-dir", rc, "0");
    if (rc >= 0) close((int)rc);

    assert(!unlink(lnk) && !unlink(big));
    assert(!chmod(rodir, 0700) && !unlink(inner) && !rmdir(rodir));
    assert(!chmod(ro, 0600) && !unlink(ro));
}

int main(int argc, char **argv) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char tmpl[512];
    snprintf(tmpl, sizeof(tmpl), "%s/nonroot_fs_XXXXXX", tmp);
    char *dir = mkdtemp(tmpl);
    assert(dir && realpath(dir, g_dir));
    if (argc > 1 && !strcmp(argv[1], "--probe")) {
        printf("probe-identity euid=%u\n", (unsigned)geteuid());
        probe();
    } else if (argc > 1 && !strcmp(argv[1], "--fcntl")) {
        test_fcntl_owner_and_confined();
        puts("nonroot_fs_test: fcntl passed");
    } else {
        test_exlock_nonblock();
        test_fcntl_owner_and_confined();
        puts("nonroot_fs_test: all passed");
    }
    rmdir(g_dir);
    return 0;
}
