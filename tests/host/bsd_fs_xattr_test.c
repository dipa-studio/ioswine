/* Linux host: Darwin getfsstat/getfsstat64 and path xattrs from bsd.c.
 * cc -O1 -flto -DPATHMAP_HOST_TEST tests/host/bsd_fs_xattr_test.c \
 *     libsystem_kernel/src/pathmap.c -o build/bsd_fs_xattr_test && build/bsd_fs_xattr_test
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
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
int linux_to_darwin_errno(long r) { return r == -ENAMETOOLONG ? 63 : r == -ERANGE ? 34 : (int)-r; }
const char *lsk_getenv(const char *key) { return getenv(key); }
static const char *g_home;
const char *container_home(void) { return g_home; }
static int g_force_eopnotsupp;
static int deny_chown;

/* Fixed loader commpage value (microseconds since the Unix epoch). */
uint64_t lsk_mach_boottime_usec(void) { return UINT64_C(1787654321987654); }
int lsk_net_sysctl(const int *n, uint32_t count, void *out, size_t *len,
                   const void *input, size_t input_len) { abort(); }
int webkit_relay_control(void *out, size_t *len, const void *input, size_t input_len) { abort(); }

long lsk_copy_bytes(void *dst, const void *src, size_t n) {
    if (!dst || !src) return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}

static long host_fs_call(long n, long a, long b, long c, long d, long e) {
    long r;
    if (g_force_eopnotsupp && n != SYS_statfs) return -EOPNOTSUPP;
    switch (n) {
    case SYS_fstat:
    case SYS_newfstatat: {
        struct stat st;
        struct linux_stat64 *out = (void *)(n == SYS_fstat ? b : c);
        r = n == SYS_fstat ? fstat(a, &st) : fstatat(a, (const char *)b, &st, d);
        if (!r) {
            memset(out, 0, sizeof(*out));
            out->st_mode = st.st_mode;
            out->st_ino = st.st_ino;
            out->st_size = st.st_size;
        }
        break;
    }
    case SYS_fchownat:
        if (deny_chown) return -EPERM;
        r = fchownat(a, (const char *)b, c, d, e);
        break;
    case SYS_fchown:
        if (deny_chown) return -EPERM;
        r = fchown(a, b, c);
        break;
    case SYS_geteuid: case SYS_getegid: return 2000;
    case SYS_statfs: {
        struct statfs st;
        r = statfs((const char *)a, &st);
        if (!r) {
            uint64_t *ls = (uint64_t *)b;
            memset(ls, 0, 15 * sizeof(uint64_t));
            ls[0] = (uint64_t)st.f_type; ls[1] = (uint64_t)st.f_bsize; ls[2] = st.f_blocks;
            ls[3] = st.f_bfree; ls[4] = st.f_bavail; ls[5] = st.f_files; ls[6] = st.f_ffree;
            memcpy(&ls[7], &st.f_fsid, 8);
        }
        break;
    }
    case SYS_getxattr:  r = getxattr((const char *)a, (const char *)b, (void *)c, (size_t)d); break;
    case SYS_lgetxattr: r = lgetxattr((const char *)a, (const char *)b, (void *)c, (size_t)d); break;
    case SYS_fgetxattr: r = fgetxattr((int)a, (const char *)b, (void *)c, (size_t)d); break;
    case SYS_setxattr:  r = setxattr((const char *)a, (const char *)b, (const void *)c, (size_t)d, (int)e); break;
    case SYS_lsetxattr: r = lsetxattr((const char *)a, (const char *)b, (const void *)c, (size_t)d, (int)e); break;
    case SYS_fsetxattr: r = fsetxattr((int)a, (const char *)b, (const void *)c, (size_t)d, (int)e); break;
    case SYS_listxattr: r = listxattr((const char *)a, (char *)b, (size_t)c); break;
    case SYS_llistxattr: r = llistxattr((const char *)a, (char *)b, (size_t)c); break;
    case SYS_flistxattr: r = flistxattr((int)a, (char *)b, (size_t)c); break;
    case SYS_removexattr: r = removexattr((const char *)a, (const char *)b); break;
    case SYS_lremovexattr: r = lremovexattr((const char *)a, (const char *)b); break;
    case SYS_fremovexattr: r = fremovexattr((int)a, (const char *)b); break;
    default: fprintf(stderr, "unexpected syscall %ld\n", n); abort();
    }
    return r < 0 ? -errno : r;
}

static void test_extended_stat_and_ownership(const char *dir) {
    char file[1024], link[1024];
    snprintf(file, sizeof(file), "%s/stat-file", dir);
    snprintf(link, sizeof(link), "%s/stat-link", dir);
    int fd = open(file, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && write(fd, "abc", 3) == 3 && symlink(file, link) == 0);
    struct darwin_stat64 st, fst;
    size_t size = 123;
    unsigned char acl = 0xff;
    assert(!lsk_stat64_extended(link, &st, &acl, &size));
    assert(!size && acl == 0xff && S_ISREG(st.st_mode) && st.st_size == 3);
    assert(!lsk_fstat64_extended(fd, &fst, NULL, NULL) && fst.st_ino == st.st_ino);
    char system_dir[1024];
    snprintf(system_dir, sizeof(system_dir), "%s/System", dir);
    assert(!mkdir(system_dir, 0700) && !setenv("IOSWINE_SYSROOT", dir, 1));
    assert(!lsk_chown("/System", UINT32_MAX, UINT32_MAX));
    assert(!rmdir(system_dir));
    size = 321;
    assert(!lsk_lstat64_extended(link, &st, NULL, &size) && !size && S_ISLNK(st.st_mode));
    assert(lsk_fstat64_extended(-1, &fst, NULL, NULL) == -1 && guest_errno == EBADF);
    assert(lsk_fstat64_extended(fd, NULL, NULL, NULL) == -1 && guest_errno == EFAULT);
    assert(!lsk_fchown(fd, -1, -1));
    assert(!unlink(file));
    assert(lsk_chown(link, -1, -1) == -1 && guest_errno == ENOENT);
    assert(!lsk_lchown(link, -1, -1));
    assert(lsk_stat64_extended(link, &st, NULL, NULL) == -1 && guest_errno == ENOENT);
    deny_chown = 1;
    assert(!lsk_fchown(fd, 2000, -1));
    assert(!lsk_lchown_m(link, -1, 2000));
    assert(lsk_fchown(fd, 501, -1) == -1 && guest_errno == EPERM);
    assert(lsk_lchown(link, -1, 501) == -1 && guest_errno == EPERM);
    deny_chown = 0;
    assert(!lsk_csr_check(0));
    assert(lsk_csr_check(1) == -1 && guest_errno == EPERM);
    assert(!close(fd) && !unlink(link));
}

static void test_boottime(void) {
    int oid[] = {1, 21}, name2oid[] = {0, 3}, resolved[2];
    char name[] = "kern.boottime!"; /* raw syscall name need not end in NUL */
    size_t namesize = sizeof(name) - 2, size = 0;
    struct { int64_t sec; int32_t usec, pad; } tv, named;
    assert(!lsk_sysctl(oid, 2, NULL, &size, NULL, 0) && size == 16);
    memset(&tv, 0xff, sizeof(tv));
    assert(!lsk_sysctl(oid, 2, &tv, &size, NULL, 0) && size == sizeof(tv));
    assert(tv.sec == 1787654321 && tv.usec == 987654 && tv.pad == 0);
    memset(&named, 0xff, sizeof(named));
    assert(!lsk_sysctlbyname(name, namesize, &named, &size, NULL, 0));
    assert(!memcmp(&tv, &named, sizeof(tv)));
    size = sizeof(resolved);
    assert(!lsk_sysctl(name2oid, 2, resolved, &size, name, namesize));
    assert(size == sizeof(oid) && !memcmp(oid, resolved, size));
    uint8_t shortbuf[16] = {0};
    size = 8;
    assert(lsk_sysctl(oid, 2, shortbuf, &size, NULL, 0) == -1 && guest_errno == ENOMEM);
    assert(size == 8 && !memcmp(shortbuf, &tv.sec, 8) && shortbuf[8] == 0);
    assert(lsk_sysctlbyname(name, namesize, NULL, NULL, &tv, sizeof(tv)) == -1 && guest_errno == EPERM);
}

/* Libc uname() reads these five OIDs and fails if any is missing. */
static void test_uname_oids(void) {
    static const struct { int top, sub; const char *want; } oids[] = {
        { 1, 1, "Darwin" }, { 1, 10, "localhost" }, { 1, 2, "23.6.0" },
        { 1, 4, "Darwin Kernel Version 23.6.0" }, { 6, 1, "iPhone17,3" },
        { 6, 2, "D47AP" },
    };
    for (size_t i = 0; i < sizeof(oids) / sizeof(oids[0]); i++) {
        int oid[2] = { oids[i].top, oids[i].sub };
        char buf[256];
        size_t size = sizeof(buf);
        assert(!lsk_sysctl(oid, 2, buf, &size, NULL, 0));
        assert(size == strlen(oids[i].want) + 1 && !strcmp(buf, oids[i].want));
    }
    char buf[64];
    size_t size = sizeof(buf);
    assert(!lsk_sysctlbyname("kern.ostype", 0, buf, &size, NULL, 0) && !strcmp(buf, "Darwin"));
    size = sizeof(buf);
    assert(!lsk_sysctlbyname("hw.machine", 0, buf, &size, NULL, 0) && !strcmp(buf, "iPhone17,3"));
    size = sizeof(buf);
    assert(!lsk_sysctlbyname("hw.model", 0, buf, &size, NULL, 0) && !strcmp(buf, "D47AP"));
}

static void test_getfsstat(const char *dir) {
    static uint8_t buf[2 * LSK_DARWIN_STATFS_SIZE];
    g_home = dir;
    assert(lsk_getfsstat(NULL, 0, 0) == 1);
    assert(lsk_getfsstat64(NULL, 0, 2) == 1);
    guest_errno = 0;
    assert(lsk_getfsstat(buf, -1, 0) == -1 && guest_errno == 22);
    assert(lsk_getfsstat(buf, 100, 0) == 0);
    memset(buf, 0xaa, sizeof(buf));
    assert(lsk_getfsstat(buf, (int)sizeof(buf), 0) == 1);
    assert(*(uint32_t *)buf != 0);                         /* f_bsize */
    assert(strcmp((char *)buf + 72, "apfs") == 0);
    assert(strcmp((char *)buf + 88, "/") == 0);
    assert(buf[LSK_DARWIN_STATFS_SIZE] == 0xaa);            /* only one entry written */
    /* CoreServicesInternal finds a URL's volume by matching statfs(url).f_fsid
     * against the getmntinfo entries (volume capacity keys, 23G90
     * 0x196d93d1c): a path inside the container must match the entry. */
    static uint8_t one[LSK_DARWIN_STATFS_SIZE];
    assert(lsk_statfs(dir, one) == 0);
    assert(!memcmp(one + 48, buf + 48, 8));                /* f_fsid */
    assert(*(uint64_t *)(one + 8) == *(uint64_t *)(buf + 8));        /* f_blocks */
    g_home = NULL;
    assert(lsk_getfsstat64(buf, LSK_DARWIN_STATFS_SIZE, 0) == 1);
    puts("ok getfsstat");
}

static void test_xattr(const char *dir) {
    char path[512], link[512], names[256];
    snprintf(path, sizeof(path), "%s/file", dir);
    snprintf(link, sizeof(link), "%s/link", dir);
    int fd = open(path, O_CREAT | 01 /* O_WRONLY */, 0600);
    assert(fd >= 0);
    close(fd);
    assert(symlink(path, link) == 0);

    guest_errno = 0;
    assert(lsk_getxattr(path, "com.apple.test", NULL, 0, 0, 0) == -1);
    if (guest_errno == 45) { puts("skip xattr (filesystem has no user xattrs)"); return; }
    assert(guest_errno == 93);

    assert(lsk_setxattr(path, "com.apple.test", "hello", 5, 0, 0) == 0);
    assert(lsk_getxattr(path, "com.apple.test", NULL, 0, 0, 0) == 5);
    char v[16] = {0};
    assert(lsk_getxattr(path, "com.apple.test", v, sizeof(v), 0, 0) == 5 && memcmp(v, "hello", 5) == 0);
    assert(lsk_getxattr(link, "com.apple.test", v, sizeof(v), 0, 0) == 5);
    guest_errno = 0;
    assert(lsk_getxattr(link, "com.apple.test", v, sizeof(v), 0, LSK_XATTR_NOFOLLOW) == -1);
    assert(guest_errno == 93 || guest_errno == 1 || guest_errno == 45);
    guest_errno = 0;
    assert(lsk_getxattr(path, "com.apple.test", v, 2, 0, 0) == -1 && guest_errno == 34);
    guest_errno = 0;
    assert(lsk_getxattr(path, "com.apple.test", v, sizeof(v), 4, 0) == -1 && guest_errno == 22);

    guest_errno = 0;
    assert(lsk_setxattr(path, "com.apple.test", "x", 1, 0, LSK_XATTR_CREATE) == -1 && guest_errno == 17);
    guest_errno = 0;
    assert(lsk_setxattr(path, "other", "x", 1, 0, LSK_XATTR_REPLACE) == -1 && guest_errno == 93);
    assert(lsk_setxattr(path, "other", "xy", 2, 0, LSK_XATTR_CREATE) == 0);

    long n = lsk_listxattr(path, NULL, 0, 0);
    assert(n == (long)(sizeof("com.apple.test") + sizeof("other")));
    memset(names, 0, sizeof(names));
    assert(lsk_listxattr(path, names, sizeof(names), 0) == n);
    int seen_a = 0, seen_b = 0;
    for (long i = 0; i < n; i += (long)strlen(names + i) + 1) {
        seen_a |= strcmp(names + i, "com.apple.test") == 0;
        seen_b |= strcmp(names + i, "other") == 0;
    }
    assert(seen_a && seen_b);
    guest_errno = 0;
    assert(lsk_listxattr(path, names, 3, 0) == -1 && guest_errno == 34);

    assert(lsk_removexattr(path, "other", 0) == 0);
    guest_errno = 0;
    assert(lsk_removexattr(path, "other", 0) == -1 && guest_errno == 93);
    assert(lsk_listxattr(path, names, sizeof(names), 0) == (long)sizeof("com.apple.test"));
    guest_errno = 0;
    assert(lsk_getxattr(path, "", v, sizeof(v), 0, 0) == -1 && guest_errno == 22);

    /* fd-based fsetxattr / fgetxattr / flistxattr / fremovexattr (Foundation writeExtendedAttributes) */
    int xfd = open(path, 02 /* O_RDWR */);
    assert(xfd >= 0);
    assert(lsk_fsetxattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", "1", 1, 0, 0) == 0);
    memset(v, 0, sizeof(v));
    assert(lsk_fgetxattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", v, sizeof(v), 0, 0) == 1 && v[0] == '1');
    guest_errno = 0;
    assert(lsk_fsetxattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", "2", 1, 0, LSK_XATTR_CREATE) == -1 && guest_errno == 17);
    assert(lsk_fsetxattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", "2", 1, 0, LSK_XATTR_REPLACE) == 0);
    assert(lsk_fgetxattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", v, sizeof(v), 0, 0) == 1 && v[0] == '2');
    guest_errno = 0;
    assert(lsk_fsetxattr(xfd, "com.apple.test", "x", 1, 4, 0) == -1 && guest_errno == 22);
    assert(lsk_flistxattr(xfd, names, sizeof(names), 0) ==
           (long)(sizeof("com.apple.test") + sizeof("com.apple.metadata:com_apple_backup_excludeItem")));
    assert(lsk_fremovexattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", 0) == 0);
    guest_errno = 0;
    assert(lsk_fgetxattr(xfd, "com.apple.metadata:com_apple_backup_excludeItem", v, sizeof(v), 0, 0) == -1 && guest_errno == 93);
    close(xfd);

    g_force_eopnotsupp = 1;
    guest_errno = 0;
    assert(lsk_getxattr(path, "com.apple.test", v, sizeof(v), 0, 0) == -1 && guest_errno == 45);
    guest_errno = 0;
    assert(lsk_setxattr(path, "a", "b", 1, 0, 0) == -1 && guest_errno == 45);
    assert(lsk_listxattr(path, names, sizeof(names), 0) == 0);
    guest_errno = 0;
    assert(lsk_fsetxattr(0, "a", "b", 1, 0, 0) == -1 && guest_errno == 45);
    assert(lsk_flistxattr(0, names, sizeof(names), 0) == 0);
    g_force_eopnotsupp = 0;
    unlink(link);
    unlink(path);
    puts("ok xattr");
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char tmpl[512];
    snprintf(tmpl, sizeof(tmpl), "%s/bsd_fs_xattr_XXXXXX", tmp);
    char *dir = mkdtemp(tmpl);
    assert(dir);
    char abs[1024];
    assert(realpath(dir, abs));
    test_getfsstat(abs);
    test_boottime();
    test_uname_oids();
    test_extended_stat_and_ownership(abs);
    test_xattr(abs);
    rmdir(abs);
    puts("bsd_fs_xattr_test: all passed");
    return 0;
}
