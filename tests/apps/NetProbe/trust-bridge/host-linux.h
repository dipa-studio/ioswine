/* Missing calls in the project's x86-64 host-shim/linux.h. */
#include "base-linux.h"
static inline void sys_exit_group(int status) { _exit(status); }
#define SYS_unlinkat 35
#define SYS_ppoll 73
#define SYS_shutdown 210
#define SYS_accept 202
#define SYS_bind 200
#define SYS_listen 201
#define SYS_nanosleep 101
static inline long tb_host_call(long n,long a,long b,long c,long d,long e,long f) {
    long host;
    switch (n) {
    case SYS_unlinkat: host=263; break;
    case SYS_ppoll: host=271; break;
    case SYS_shutdown: host=48; break;
    case SYS_accept: host=43; break;
    case SYS_bind: host=49; break;
    case SYS_listen: host=50; break;
    case SYS_nanosleep: host=35; break;
    default: return host_sys6(n,a,b,c,d,e,f);
    }
    long r=syscall(host,a,b,c,d,e,f);
    return r<0 ? -errno : r;
}
#undef sys6
#define sys6(n,a,b,c,d,e,f) tb_host_call(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
