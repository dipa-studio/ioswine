/* HOSTTEST_ONLY=utimes_test bash tools/host_tests.sh (plain + ASan/UBSan).
 * Uses the production bsd_io.c fault-safe copy implementation. */
#include <assert.h>
#include <sys/types.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <errno.h>
#include "pathmap.h"

struct darwin_file_timeval { int64_t sec; int32_t usec, pad; };
int guest_utimes(const char *, const struct darwin_file_timeval *) __asm__("_utimes");
int guest_raw_utimes(const char *, const struct darwin_file_timeval *) __asm__("___utimes");
int guest_futimes(int, const struct darwin_file_timeval *) __asm__("_futimes");
int guest_utimensat(int, const char *, const struct timespec *, int) __asm__("_utimensat");

static int guest_errno;
void set_errno(int err) { guest_errno = err; }
int linux_to_darwin_errno(long ret) { return (int)-ret; } /* EFAULT, ENOENT, EINVAL agree. */
const char *lsk_getenv(const char *key) { return getenv(key); }

static void check_times(int fd, long atime, long ansec, long mtime, long mnsec) {
    struct stat st;
    assert(fstat(fd, &st) == 0);
    assert(st.st_atim.tv_sec == atime && st.st_atim.tv_nsec == ansec);
    assert(st.st_mtim.tv_sec == mtime && st.st_mtim.tv_nsec == mnsec);
}

int main(void) {
    char dir[] = "utimes-test-XXXXXX";
    assert(mkdtemp(dir) && chdir(dir) == 0);
    assert(setenv("IOSWINE_SYSROOT", ".", 1) == 0);
    assert(mkdir("Library", 0700) == 0);
    int fd = open("Library/page.png", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && symlink("Library/page.png", "page-link") == 0);

    struct darwin_file_timeval tv[2] = {{123456789, 999999, -1}, {315532800, 0, -1}};
    assert(guest_utimes("/Library/page.png", tv) == 0);
    check_times(fd, 123456789, 999999000, 315532800, 0);
    tv[0].usec = 17;
    tv[1].usec = 123456;
    assert(guest_raw_utimes("page-link", tv) == 0);
    check_times(fd, 123456789, 17000, 315532800, 123456000);

    tv[0].sec = 7;
    tv[1].usec = 1000000;
    assert(guest_utimes("page-link", tv) == -1 && guest_errno == EINVAL);
    tv[0].usec = -1;
    tv[1].usec = 0;
    assert(guest_utimes("page-link", tv) == -1 && guest_errno == EINVAL);
    assert(guest_utimes("page-link", (const void *)1) == -1 && guest_errno == EFAULT);
    check_times(fd, 123456789, 17000, 315532800, 123456000);

    time_t before = time(NULL);
    assert(guest_utimes("page-link", NULL) == 0);
    struct stat st;
    assert(fstat(fd, &st) == 0);
    assert(st.st_atim.tv_sec >= before - 1 && st.st_atim.tv_sec <= time(NULL));
    assert(st.st_atim.tv_sec == st.st_mtim.tv_sec && st.st_atim.tv_nsec == st.st_mtim.tv_nsec);
    assert(guest_futimes(fd, NULL) == 0);
    assert(guest_futimes(-1, NULL) == -1 && guest_errno == EBADF);
    assert(guest_futimes(fd, tv) == -1 && guest_errno == EINVAL);
    tv[0].usec = 200;
    assert(guest_futimes(fd, tv) == 0);
    check_times(fd, 7, 200000, 315532800, 0);
    int parent = open("Library", O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    struct timespec ts[2] = {{0, -2}, {42, 123456789}};
    assert(guest_utimensat(parent, "page.png", ts, 0) == 0);
    check_times(fd, 7, 200000, 42, 123456789);
    ts[0].tv_nsec = -1;
    assert(guest_utimensat(-2, "page-link", ts, 0x20) == 0);
    assert(!lstat("page-link", &st) && st.st_mtim.tv_sec == 42 && st.st_atim.tv_sec >= before-1);
    check_times(fd, 7, 200000, 42, 123456789);
    assert(guest_utimensat(parent, "/Library/page.png", NULL, 0) == 0);
    assert(guest_utimensat(parent, NULL, NULL, 0) == -1 && guest_errno == EFAULT);
    assert(guest_utimensat(parent, "page.png", (void *)1, 0) == -1 && guest_errno == EFAULT);
    assert(guest_utimensat(parent, "page.png", ts, 0x100) == -1 && guest_errno == EINVAL);
    ts[1].tv_nsec = UTIME_NOW; /* Linux sentinel is not valid Darwin nanoseconds */
    assert(guest_utimensat(parent, "page.png", ts, 0) == -1 && guest_errno == EINVAL);
    assert(!close(parent));
    assert(unlink("Library/page.png") == 0);
    assert(guest_utimes("page-link", NULL) == -1 && guest_errno == ENOENT);
    assert(close(fd) == 0 && unlink("page-link") == 0 && rmdir("Library") == 0);
    assert(chdir("..") == 0 && rmdir(dir) == 0);
    puts("utimes: archive epoch, microseconds, remap, symlink, no-effect errors and NULL passed");
    return 0;
}
