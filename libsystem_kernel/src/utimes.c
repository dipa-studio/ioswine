#include "bsd_io.h"
#include "errno.h"
#include "pathmap.h"
#ifndef BSD_WAVE13_HOST_TEST
#include <linux.h>
#endif

/* Darwin arm64 timeval has a 32-bit suseconds_t and four padding bytes.
 * The Linux arm64 utimensat syscall expects two signed 64-bit fields. */
struct darwin_file_timeval { int64_t sec; int32_t usec, pad; };
struct linux_file_timespec { int64_t sec, nsec; };

static int time_result(long ret) {
    if (ret >= 0) return 0;
    set_errno(linux_to_darwin_errno(ret));
    return -1;
}

static int timeval_update(int fd, const char *path, const struct darwin_file_timeval *times) {
    struct linux_file_timespec ts[2];
    if (times) {
        struct darwin_file_timeval tv[2];
        long ret = lsk_copy_bytes(tv, times, sizeof(tv));
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        for (int i = 0; i < 2; i++) {
            if (tv[i].usec < 0 || tv[i].usec >= 1000000) {
                set_errno(22 /* EINVAL */);
                return -1;
            }
            ts[i].sec = tv[i].sec;
            ts[i].nsec = (int64_t)tv[i].usec * 1000;
        }
    }

    char buf[LSK_PATH_MAX];
    path = lsk_path_remap(path, buf, sizeof(buf));
    /* Pass NULL through: setting both times to now also has different
     * permission checks from setting explicit timestamps. Follow symlinks. */
    return time_result(sys4(SYS_utimensat, fd, path, times ? ts : NULL, 0));
}

int lsk_utimes(const char *path, const struct darwin_file_timeval *times) __asm__("_utimes");
int lsk_utimes(const char *path, const struct darwin_file_timeval *times) {
    if (!path) return time_result(-14);
    return timeval_update(AT_FDCWD, path, times);
}

int lsk_futimes(int fd, const struct darwin_file_timeval *times) __asm__("_futimes");
int lsk_futimes(int fd, const struct darwin_file_timeval *times) {
    if (fd < 0) return time_result(-9);
    return timeval_update(fd, NULL, times);
}

extern long lsk_copy_path(char *, const char *, size_t);
int lsk_utimensat(int fd, const char *path, const struct linux_file_timespec *times, int flags) __asm__("_utimensat");
int lsk_utimensat(int fd, const char *path, const struct linux_file_timespec *times, int flags) {
    if (flags & ~0x20 /* Darwin AT_SYMLINK_NOFOLLOW */) return time_result(-22);
    struct linux_file_timespec ts[2];
    if (times) {
        long ret = lsk_copy_bytes(ts, times, sizeof(ts));
        if (ret < 0) return time_result(ret);
        for (int i = 0; i < 2; i++) {
            if (ts[i].nsec == -1) ts[i].nsec = (1L << 30) - 1; /* UTIME_NOW */
            else if (ts[i].nsec == -2) ts[i].nsec = (1L << 30) - 2; /* UTIME_OMIT */
            else if (ts[i].nsec < 0 || ts[i].nsec >= 1000000000) return time_result(-22);
        }
    }
    char guest[LSK_PATH_MAX], mapped[LSK_PATH_MAX];
    long ret = lsk_copy_path(guest, path, sizeof(guest));
    if (ret < 0) return time_result(ret);
    path = lsk_path_remap(guest, mapped, sizeof(mapped));
    if (fd == AT_FDCWD) fd = -1; /* not a valid Darwin descriptor/sentinel */
    /* A relative IOSWINE_SYSROOT is relative to cwd, never to fd. */
    if (fd == -2 || guest[0] == '/') fd = AT_FDCWD;
    return time_result(sys4(SYS_utimensat, fd, path,
                            times ? ts : NULL, flags ? 0x100 : 0));
}

int lsk_futimens(int fd, const struct linux_file_timespec *times) __asm__("_futimens");
int lsk_futimens(int fd, const struct linux_file_timespec *times) {
    if (fd < 0) return time_result(-9 /* EBADF */);
    struct linux_file_timespec ts[2];
    if (times) {
        long ret = lsk_copy_bytes(ts, times, sizeof(ts));
        if (ret < 0) return time_result(ret);
        for (int i = 0; i < 2; i++) {
            if (ts[i].nsec == -1) ts[i].nsec = (1L << 30) - 1; /* UTIME_NOW */
            else if (ts[i].nsec == -2) ts[i].nsec = (1L << 30) - 2; /* UTIME_OMIT */
            else if (ts[i].nsec < 0 || ts[i].nsec >= 1000000000) return time_result(-22);
        }
    }
    return time_result(sys4(SYS_utimensat, fd, 0, times ? ts : NULL, 0));
}

int lsk_utimes_m(const char *path, const struct darwin_file_timeval *times) __asm__("___utimes");
int lsk_utimes_m(const char *path, const struct darwin_file_timeval *times) {
    return lsk_utimes(path, times);
}
