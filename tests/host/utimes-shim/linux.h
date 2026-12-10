/* Raw arm64 syscall adapter for the focused Linux host test. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

static inline long host_file_syscall(long number, long a, long b, long c, long d) {
    long ret = syscall(number, a, b, c, d);
    return ret < 0 ? -errno : ret;
}
#define sys4(n, a, b, c, d) host_file_syscall(n, (long)(a), (long)(b), (long)(c), (long)(d))
