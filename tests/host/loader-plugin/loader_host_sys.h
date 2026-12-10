/* Native Linux syscall and stat ABI for host-only tests of the real loader. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAP_FAILED_P(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define sys_mmap mmap
static inline long sys6(long n, long a, long b, long c, long d, long e, long f) {
    if (n == SYS_fstat) {
        struct stat st;
        if (fstat(a, &st)) return -errno;
        uint32_t mode = st.st_mode;
        uint64_t size = st.st_size;
        memcpy((char *)b + 16, &mode, 4);
        memcpy((char *)b + 48, &size, 8);
        return 0;
    }
    long r = syscall(n, a, b, c, d, e, f);
    return r == -1 ? -errno : r;
}
#define sys0(n) sys6(n,0,0,0,0,0,0)
#define sys1(n,a) sys6(n,(long)(a),0,0,0,0,0)
#define sys2(n,a,b) sys6(n,(long)(a),(long)(b),0,0,0,0)
#define sys3(n,a,b,c) sys6(n,(long)(a),(long)(b),(long)(c),0,0,0)
#define sys4(n,a,b,c,d) sys6(n,(long)(a),(long)(b),(long)(c),(long)(d),0,0)
#define sys5(n,a,b,c,d,e) sys6(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),0)
