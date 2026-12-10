/* File descriptors here are private Linux descriptors, not guest BSD fds.
 * Lock the directory, not the database inode which changes on rename. */
#include "secitem_store.h"
#include "container.h"

#ifdef __linux__ /* native host test */
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <errno.h>
static long checked(long r) { return r < 0 ? -errno : r; }
#define sys1(n,a) checked(syscall(n,a))
#define sys2(n,a,b) checked(syscall(n,a,b))
#define sys3(n,a,b,c) checked(syscall(n,a,b,c))
#define sys4(n,a,b,c,d) checked(syscall(n,a,b,c,d))
#else
#include "linux.h"
/* Linux asm-generic/arm64 struct stat (128 bytes); never include host x86_64 <asm/stat.h>. */
struct stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime;
    uint64_t st_atime_nsec;
    int64_t  st_mtime;
    uint64_t st_mtime_nsec;
    int64_t  st_ctime;
    uint64_t st_ctime_nsec;
    uint32_t __unused4;
    uint32_t __unused5;
};
_Static_assert(sizeof(struct stat) == 128, "arm64 Linux struct stat size");
#define SYS_flock 32
#define O_DIRECTORY 040000
#define O_NOFOLLOW 0100000
#define O_CLOEXEC 02000000
#define O_CREAT 0100
#define O_EXCL 0200
#define O_NONBLOCK 04000
#endif

static const char file[] = "ioswine-keychain.bin";
static const char temp[] = "ioswine-keychain.tmp";

void *secitem_alloc(size_t len) {
#ifdef __linux__
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#else
    void *p = sys_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    return (uintptr_t)p >= (uintptr_t)-4095 ? NULL : p;
}

void secitem_free(void *p, size_t len) {
    if (p) (void)sys2(SYS_munmap, p, len);
}

static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

void secitem_store_close(int fd) { (void)sys1(SYS_close, fd); }

static int subdir(int parent, const char *name) {
    long rc = sys3(SYS_mkdirat, parent, name, 0700);
    if (rc < 0 && rc != -17 /* EEXIST */) return -1;
    if (!rc && sys1(SYS_fsync, parent) < 0) return -1;
    return sys4(SYS_openat, parent, name, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
}

static int keychain_directory(void) {
    const char *home = container_home();
    if (!home || home[0] != '/' || !home[1] || equal(home, CONTAINER_HOME_MOBILE) ||
        equal(home, CONTAINER_HOME_ROOT)) return -1;
    /* Home itself is chosen once by the launcher (on Android /data/local/tmp
     * may have system-managed ancestors). Never accept it from a message. */
    int root = sys4(SYS_openat, AT_FDCWD, home, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (root < 0) return -1;
    int lib = subdir(root, CONTAINER_REL_LIBRARY);
    secitem_store_close(root);
    if (lib < 0) return -1;
    int dir = subdir(lib, "Keychain");
    secitem_store_close(lib);
    return dir;
}

static int load(int dir, uint8_t **snapshot, size_t cap, size_t *len) {
    *snapshot = NULL;
    int fd = sys4(SYS_openat, dir, file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0);
    if (fd == -2 /* ENOENT */) { *len = 0; return 0; }
    if (fd < 0) return KC_IO;
    struct stat st;
    int rc = KC_IO;
    if (sys2(SYS_fstat, fd, &st) < 0) goto done;
    rc = KC_DECODE;
    if ((st.st_mode & 0170777) != 0100600 || st.st_nlink != 1 ||
        st.st_size <= 0 || (uint64_t)st.st_size > cap) goto done;
    size_t off = 0, end = (size_t)st.st_size;
    uint8_t *bytes = secitem_alloc(end);
    if (!bytes) { rc = KC_ALLOCATE; goto done; }
    while (off < end) {
        long n = sys3(SYS_read, fd, bytes + off, end - off);
        if (n == -4 /* EINTR */) continue;
        if (n <= 0) { secitem_free(bytes, end); goto done; }
        off += (size_t)n;
    }
    *len = end;
    *snapshot = bytes;
    rc = 0;
done:
    secitem_store_close(fd);
    return rc;
}

int secitem_store_open(int *out, uint8_t **bytes, size_t cap, size_t *len) {
    int dir = keychain_directory();
    if (dir < 0) return KC_UNAVAILABLE;
    long lock;
    do { lock = sys2(SYS_flock, dir, 2 /* LOCK_EX */); } while (lock == -4);
    int rc = lock < 0 ? KC_IO : load(dir, bytes, cap, len);
    if (rc) secitem_store_close(dir);
    else *out = dir;
    return rc;
}

int secitem_store_save(int dir, const uint8_t *bytes, size_t len) {
    /* Only the holder of this directory lock can own a live temp. Remove a
     * previous writer's abandoned name, never truncate or follow it. */
    long rc = sys3(SYS_unlinkat, dir, temp, 0);
    if (rc < 0 && rc != -2) return KC_IO;
    int fd = sys4(SYS_openat, dir, temp, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return KC_IO;
    rc = sys2(SYS_fchmod, fd, 0600);
    size_t off = 0;
    while (!rc && off < len) {
        long n = sys3(SYS_write, fd, bytes + off, len - off);
        if (n == -4) continue;
        if (n <= 0) rc = -1;
        else off += (size_t)n;
    }
    if (!rc) rc = sys1(SYS_fsync, fd);
    if (sys1(SYS_close, fd) < 0) rc = -1;
    if (!rc) rc = sys4(SYS_renameat, dir, temp, dir, file);
    if (rc < 0) {
        (void)sys3(SYS_unlinkat, dir, temp, 0);
        return KC_IO;
    }
    return sys1(SYS_fsync, dir) < 0 ? KC_IO : 0;
}
