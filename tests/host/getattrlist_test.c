/* Linux host: exercise the same three Darwin entry points used by Foundation.
 * cc -O1 -flto -DPATHMAP_HOST_TEST tests/host/getattrlist_test.c \
 *     libsystem_kernel/src/pathmap.c -o build/getattrlist_test && build/getattrlist_test
 * Append -fsanitize=address,undefined -fno-sanitize-recover=all for sanitizers.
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
#include <unistd.h>

#undef st_atime
#undef st_mtime
#undef st_ctime
#undef AT_FDCWD
#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR

/* Keep bsd.c intact; wrap its Linux arm64 syscall boundary. LTO discards
 * unrelated Mach-O entries (and their target-specific inline assembly). */
#define __asm__(label)
#include "../../libsystem_kernel/src/linux.h"
static long host_fs_call(long n, long a, long b, long c, long d);
#define sys6(n,a,b,c,d,e,f) host_fs_call(n,(long)(a),(long)(b),(long)(c),(long)(d))
#include "../../libsystem_kernel/src/bsd.c"
#undef __asm__

static int guest_errno;
void set_errno(int e) { guest_errno = e; }
int linux_to_darwin_errno(long r) { return r == -ENAMETOOLONG ? 63 : (int)-r; }
const char *lsk_getenv(const char *key) { return getenv(key); }

static long host_fs_call(long n, long a, long b, long c, long d) {
    long r;
    if (n == SYS_openat) {
        assert(c == (010000000 | 02000000) || c == (010000000 | 02000000 | 0100000));
        int flags = O_PATH | O_CLOEXEC;
        if (c & 0100000) flags |= O_NOFOLLOW;
        r = openat((int)a, (const char *)b, flags);
    } else if (n == SYS_readlinkat) {
        r = readlinkat((int)a, (const char *)b, (char *)c, (size_t)d);
    } else if (n == SYS_close) {
        r = close((int)a);
    } else {
        struct stat st;
        struct linux_stat64 *out;
        if (n == SYS_fstat) {
            r = fstat((int)a, &st);
            out = (void *)b;
        } else {
            assert(n == SYS_newfstatat);
            r = fstatat((int)a, (const char *)b, &st, d == 0x100 ? AT_SYMLINK_NOFOLLOW : 0);
            out = (void *)c;
        }
        if (!r) {
            *out = (struct linux_stat64){.st_dev=st.st_dev, .st_ino=st.st_ino,
                .st_mode=st.st_mode, .st_nlink=st.st_nlink, .st_uid=st.st_uid,
                .st_gid=st.st_gid, .st_size=st.st_size, .st_blocks=st.st_blocks,
                .st_blksize=st.st_blksize, .st_mtime=st.st_mtim.tv_sec,
                .st_mtimensec=st.st_mtim.tv_nsec};
        }
    }
    return r < 0 ? -errno : r;
}

static uint32_t word(const uint8_t *p) {
    uint32_t u;
    memcpy(&u, p, sizeof(u));
    return u;
}

static void check_ref(const uint8_t *p, size_t size, size_t slot, const char *value) {
    size_t len = strlen(value) + 1;
    assert(slot + 8 <= size && word(p + slot + 4) == len);
    size_t pos = slot + word(p + slot);
    assert(pos <= size && len <= size - pos && !memcmp(p + pos, value, len));
}

static void check_preflight(int parent, const char *path) {
    struct darwin_attrlist a = {.bitmapcount=5, .commonattr=0x8800000a};
    uint8_t record[2048];
    assert(lsk_getattrlist(path, &a, record, sizeof(record), 0x29) == 0);
    size_t len = 40 + ((strlen(path) + 1 + 3) & ~(size_t)3);
    assert(word(record) == len && word(record + 4) == 0x8800000a);
    assert(word(record + 28) == 2 && word(record + 32) == 8); /* VDIR */
    check_ref(record, len, 32, path);

    uint8_t followed[2048];
    assert(lsk_getattrlistat(parent, "alias", &a, followed, sizeof(followed), 0) == 0);
    assert(!memcmp(record, followed, len));
    assert(lsk_getattrlistat(parent, "alias", &a, followed, sizeof(followed), 1) == 0);
    assert(word(followed + 28) == 5); /* VLNK and the link's path, not its target */
    size_t prefix = (size_t)(strrchr(path, '/') - path);
    char expected[1024];
    snprintf(expected, sizeof(expected), "%.*s/alias", (int)prefix, path);
    check_ref(followed, word(followed), 32, expected);
    assert(lsk_getattrlistat(parent, "missing", &a, followed, sizeof(followed), 0) == -1 && guest_errno == ENOENT);
    assert(lsk_fgetattrlist(-1, &a, followed, sizeof(followed), 0) == -1 && guest_errno == EBADF);
}

static void check_resource_attrs(int fd, int is_dir) {
    /* Second call observed on 23G90, including extended REALDEVID (fork 0x40). */
    struct darwin_attrlist a = {5, 0, 0xf01fde0d, 0, 5, 1, 0x40};
    uint8_t buf[1024];
    assert(lsk_fgetattrlist(fd, &a, buf, sizeof(buf), 0x25) == 0);
    assert(word(buf + 4) == 0x8007de0d && word(buf + 8) == 0);
    assert(word(buf + 12) == (unsigned)is_dir && word(buf + 16) == (unsigned)!is_dir && word(buf + 20) == 0);
    assert(word(buf + 40) == (is_dir ? 2u : 1u));
    assert((word(buf + 148) & S_IFMT) == (unsigned)(is_dir ? S_IFDIR : S_IFREG));
    assert(word(buf + 24) == 160 - 24); /* no ERROR, GEN_COUNT, ADDEDTIME or MOUNTSTATUS slot */
    check_ref(buf, word(buf), 24, is_dir ? "SignalBook" : "Chapter-01.cbz");

    assert(lsk_fgetattrlist(fd, &a, buf, sizeof(buf), 0x2d) == 0);
    assert(word(buf + 4) == 0xa007de0d && word(buf + 24) == 0); /* success ERROR before NAME */
    assert(word(buf + 44) == (is_dir ? 2u : 1u));
    assert(word(buf + 28) == (is_dir ? 200u : 196u) - 28);
    check_ref(buf, word(buf), 28, is_dir ? "SignalBook" : "Chapter-01.cbz");

    a = (struct darwin_attrlist){5, 0, 0x80000001, 0, 0, 0, 0x80000000};
    for (unsigned opts = 0x20; opts <= 0x28; opts += 8) {
        assert(lsk_fgetattrlist(fd, &a, buf, sizeof(buf), opts) == -1 && guest_errno == EINVAL);
    }
    a.forkattr = 0;
    a.commonattr = 8;
    assert(lsk_fgetattrlist(fd, &a, buf, sizeof(buf), 8) == -1 && guest_errno == EINVAL);
    a.commonattr = 0x10000008; /* ADDEDTIME unavailable; no returned bitmap to say so */
    assert(lsk_fgetattrlist(fd, &a, buf, sizeof(buf), 0) == -1 && guest_errno == EINVAL);
    a.commonattr |= 0x80000000;
    assert(!lsk_fgetattrlist(fd, &a, buf, sizeof(buf), 0));
    assert(word(buf) == 28 && word(buf + 4) == 0x80000008);
    assert(!lsk_fgetattrlist(fd, &a, buf, sizeof(buf), 8));
    const uint8_t zeros[16] = {0};
    assert(word(buf) == 44 && word(buf + 4) == 0x80000008 && !memcmp(buf + 28, zeros, sizeof(zeros)));
}

static void check_sizes(int fd, int directory) {
    /* Exercise every slot, both strings, every copy boundary, and unaligned
     * user buffers. Unknown attributes in the other vnode group are ignored. */
    struct darwin_attrlist a = {5, 0, UINT32_MAX, 0, directory ? 0x3f : UINT32_MAX,
                                directory ? UINT32_MAX : 0x363f, 0x1ffc};
    uint8_t expected[2048], guarded[2048];
    assert(lsk_fgetattrlist(fd, &a, expected, SIZE_MAX, 0x2c) == 0);
    size_t full = word(expected);
    assert(full > 380 && full < sizeof(guarded) - 2);
    for (unsigned opts = 0x28; opts <= 0x2c; opts += 4) {
        for (size_t cap = 0; cap <= full; cap++) {
            memset(guarded, 0xaf, sizeof(guarded));
            int r = lsk_fgetattrlist(fd, &a, guarded + 1, cap, opts);
            if (cap < 4) assert(r == -1 && guest_errno == ERANGE);
            else {
                assert(r == 0 && word(guarded + 1) == (opts & 4 ? full : cap));
                assert(!memcmp(guarded + 5, expected + 4, cap - 4));
            }
            assert(guarded[0] == 0xaf && guarded[cap + 1] == 0xaf);
        }
    }
    /* Keep the baseline ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES wire layout. */
    a = (struct darwin_attrlist){5, 0, 0, 0x80020000, 0, 0, 0};
    assert(!lsk_fgetattrlist(fd, &a, expected, 36, 0));
    assert(word(expected) == 36 && word(expected + 4) == 1 && word(expected + 20) == 1);
    a.forkattr = 0x40; /* FSOPT_ATTR_CMN_EXTENDED: ignored by the volume record packer */
    assert(!lsk_fgetattrlist(fd, &a, guarded, 36, 0x20) && !memcmp(expected, guarded, 36));
    assert(lsk_fgetattrlist(fd, &a, guarded, 36, 0) == -1 && guest_errno == EINVAL);
}

static void check_long_path(int rootfd) {
    int dirs[7] = {rootfd};
    char name[201];
    memset(name, 'x', sizeof(name)-1);
    name[sizeof(name)-1] = 0;
    for (int i = 1; i <= 6; i++) {
        assert(!mkdirat(dirs[i-1], name, 0700));
        dirs[i] = openat(dirs[i-1], name, O_RDONLY | O_DIRECTORY);
        assert(dirs[i] >= 0);
    }
    struct darwin_attrlist a = {5, 0, 0x88000001, 0, 0, 0, 0};
    uint8_t buf[1024];
    assert(lsk_fgetattrlist(dirs[6], &a, buf, sizeof(buf), 0) == -1 && guest_errno == 63);
    a.commonattr = 0x80000001; /* NAME alone still fits */
    assert(!lsk_fgetattrlist(dirs[6], &a, buf, sizeof(buf), 0));
    check_ref(buf, word(buf), 24, name);
    for (int i = 6; i; i--) {
        assert(!close(dirs[i]) && !unlinkat(dirs[i-1], name, AT_REMOVEDIR));
    }
}

int main(void) {
    char fixture[] = "build/getattrlist-XXXXXX";
    assert(mkdtemp(fixture));
    int parent = open(fixture, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0 && !mkdirat(parent, "SignalBook", 0700));
    int dir = openat(parent, "SignalBook", O_RDONLY | O_DIRECTORY);
    assert(dir >= 0 && !symlinkat("SignalBook", parent, "alias"));
    int file = openat(dir, "Chapter-01.cbz", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(file >= 0);
    char *root = realpath(fixture, NULL);
    char *path;
    assert(root && asprintf(&path, "%s/SignalBook", root) > 0);
    check_preflight(parent, path);
    check_resource_attrs(dir, 1);
    check_resource_attrs(file, 0);
    check_sizes(dir, 1);
    check_sizes(file, 0);
    check_long_path(parent);

    assert(!mkdirat(parent, "System", 0700) && !setenv("IOSWINE_SYSROOT", root, 1));
    struct darwin_attrlist a = {5, 0, 0x88000001, 0, 0, 0, 0};
    uint8_t buf[128];
    assert(!lsk_getattrlist("/System", &a, buf, sizeof(buf), 0));
    check_ref(buf, word(buf), 24, "System");
    check_ref(buf, word(buf), 32, "/System");
    assert(!close(file) && !unlinkat(dir, "Chapter-01.cbz", 0) && !close(dir));
    assert(!unlinkat(parent, "alias", 0) && !unlinkat(parent, "SignalBook", AT_REMOVEDIR));
    assert(!unlinkat(parent, "System", AT_REMOVEDIR) && !close(parent) && !rmdir(fixture));
    free(path);
    free(root);
    puts("PASS getattrlist: Foundation masks, path/at/fd, symlinks, truncation and invalid attributes");
    return 0;
}
