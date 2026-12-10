/* Linux host: WebKit ContentRuleListStore compile/map sequence through bsd.c
 * (DuckDuckGo 7.249.0). open_dprotected_np placeholder header, append,
 * lseek(0) + header rewrite, setattrlist(NSFileProtectionKey), rename,
 * fstat and mmap must see the full file on a sysroot-remapped path.
 * cc -O1 -DPATHMAP_HOST_TEST tests/host/duckduckgo_content_rulelist_test.c \
 *     libsystem_kernel/src/pathmap.c -lpthread
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
static long host_call(long n, long a, long b, long c, long d, long e);
#define sys6(n,a,b,c,d,e,f) host_call(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e))
#include "../../libsystem_kernel/src/bsd.c"
#undef __asm__

static int guest_errno;
void set_errno(int e) { guest_errno = e; }
int linux_to_darwin_errno(long r) { return (int)-r; }
const char *lsk_getenv(const char *key) { return getenv(key); }
const char *container_home(void) { return NULL; }
uint64_t lsk_mach_boottime_usec(void) { return 0; }
int lsk_net_sysctl(const int *n, uint32_t count, void *out, size_t *len,
                   const void *input, size_t input_len) { abort(); }
int webkit_relay_control(void *out, size_t *len, const void *input, size_t input_len) { abort(); }
void lsk_sock_fd_mark_nonsock(int fd) { (void)fd; }
long lsk_socket_write(int fd, const void *buf, size_t count, int vectored) {
    (void)vectored;
    return host_call(SYS_write, fd, (long)buf, (long)count, 0, 0);
}
long lsk_copy_bytes(void *dst, const void *src, size_t n) {
    if (!dst || !src) return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}

static long host_call(long n, long a, long b, long c, long d, long e) {
    long r;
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
            out->st_nlink = st.st_nlink;
        }
        break;
    }
    default:
        r = syscall(n == SYS_openat ? __NR_openat : n == SYS_write ? __NR_write :
                    n == SYS_lseek ? __NR_lseek : n == SYS_close ? __NR_close :
                    n == SYS_renameat ? __NR_renameat : n == SYS_renameat2 ? __NR_renameat2 :
                    n == SYS_flock ? __NR_flock : n == SYS_setxattr ? __NR_setxattr :
                    n == SYS_lsetxattr ? __NR_lsetxattr : n == SYS_fsetxattr ? __NR_fsetxattr :
                    n == SYS_fgetxattr ? __NR_fgetxattr : n == SYS_unlinkat ? __NR_unlinkat :
                    (fprintf(stderr, "unexpected syscall %ld\n", n), abort(), 0L),
                    a, b, c, d, e);
        break;
    }
    return r < 0 ? -errno : r;
}

#define DARWIN_O_RDWR 0x0002
#define DARWIN_O_CREAT 0x0200
#define DARWIN_O_TRUNC 0x0400
#define DARWIN_O_EXCL 0x0800
#define CLASS_D 4
#define BODY 8192

static int checks;
#define CHECK(x) do { assert(x); checks++; } while (0)

int main(void) {
    char tmpl[] = "/tmp/ddg-crl-XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root && !setenv("IOSWINE_SYSROOT", root, 1));
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/System", root);
    assert(!mkdir(dir, 0700));

    /* WebKit writes under the container HOME, a host path that is not remapped. */
    char tmp[600], fin[600];
    snprintf(tmp, sizeof(tmp), "%s/ContentRuleList-tmp", dir);
    snprintf(fin, sizeof(fin), "%s/ContentRuleList-com.duckduckgo.tracker", dir);
    int fd = lsk_open_dprotected_np(tmp, DARWIN_O_RDWR | DARWIN_O_CREAT | DARWIN_O_EXCL | DARWIN_O_TRUNC,
                                    CLASS_D, 0, 0600);
    CHECK(fd >= 0);
    uint8_t header[64], body[BODY];
    memset(header, 0xff, sizeof(header));
    for (size_t i = 0; i < sizeof(body); i++) body[i] = (uint8_t)(i * 7 + 3);
    CHECK(lsk_write(fd, header, sizeof(header)) == (ssize_t)sizeof(header));
    CHECK(lsk_write(fd, body, sizeof(body)) == (ssize_t)sizeof(body));
    CHECK(lsk_lseek(fd, 0, 0) == 0);
    for (size_t i = 0; i < sizeof(header); i++) header[i] = (uint8_t)i;
    CHECK(lsk_write(fd, header, sizeof(header)) == (ssize_t)sizeof(header));

    /* NSFileManager setAttributes:@{NSFileProtectionKey: ...} */
    struct darwin_attrlist al = {5, 0, 0x40000000, 0, 0, 0, 0};
    uint32_t cls = CLASS_D;
    guest_errno = 0;
    CHECK(lsk_setattrlist(tmp, &al, &cls, sizeof(cls), 0) == 0);
    CHECK(lsk_setattrlistat(-2 /* Darwin AT_FDCWD */, tmp, &al, &cls, sizeof(cls), 0) == 0);
    /* Guest paths resolve through the same sysroot remap as open(). */
    CHECK(lsk_setattrlist("/System", &al, &cls, sizeof(cls), 0) == 0);
    al.commonattr = 0;
    CHECK(lsk_setattrlist("/System", &al, NULL, 0, 0) == 0);
    CHECK(lsk_setattrlist("/System/ContentRuleList-missing", &al, NULL, 0, 0) == -1 &&
          guest_errno == ENOENT);
    al.commonattr = 0x40000000;
    cls = 9;
    CHECK(lsk_setattrlist(tmp, &al, &cls, sizeof(cls), 0) == -1 && guest_errno == EINVAL);

    CHECK(lsk_rename(tmp, fin) == 0);
    struct darwin_stat64 st;
    CHECK(lsk_fstat64(fd, &st) == 0 && st.st_size == (int64_t)(sizeof(header) + sizeof(body)));
    CHECK(close(fd) == 0);

    int rfd = lsk_open(fin, 0);
    CHECK(rfd >= 0);
    CHECK(lsk_fstat64(rfd, &st) == 0 && st.st_size == (int64_t)(sizeof(header) + sizeof(body)));
    uint8_t *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, rfd, 0);
    CHECK(map != MAP_FAILED);
    CHECK(!memcmp(map, header, sizeof(header)) && !memcmp(map + sizeof(header), body, sizeof(body)));
    CHECK(file_protection_class(rfd, 63 /* F_GETPROTECTIONCLASS */, 0) == CLASS_D);
    munmap(map, (size_t)st.st_size);
    CHECK(close(rfd) == 0);

    char host[600];
    snprintf(host, sizeof(host), "%s/ContentRuleList-com.duckduckgo.tracker", dir);
    assert(!unlink(host) && !rmdir(dir) && !rmdir(root));
    printf("PASS duckduckgo_content_rulelist: %d checks\n", checks);
    return 0;
}
