#include "bridge.h"
#include "linux.h"

/* Native host builds exercise these same loops with the Linux x86-64 shim. */
struct tb_ts { long sec, nsec; };
struct tb_pollfd { int fd; short events, revents; };
int tb_equal(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
int64_t tb_now(void) {
    struct tb_ts ts;
    if (sys2(SYS_clock_gettime, 1, &ts)) return -1;
    return ts.sec * 1000LL + ts.nsec / 1000000;
}
static long transfer(int fd, uint8_t *p, uint32_t n, int send, int64_t end) {
    struct tb_pollfd pollfd = {fd, send ? 4 : 1, 0};
    int64_t now;
    while ((now = tb_now()) >= 0 && now < end) {
        int64_t ms = end - now;
        struct tb_ts ts = {ms / 1000, ms % 1000 * 1000000};
        long r = sys5(SYS_ppoll, &pollfd, 1, &ts, 0, 0);
        if (r == -4) continue;
        if (r <= 0) return -1;
        r = sys6(send ? SYS_sendto : SYS_recvfrom, fd, (long)p, n,
                 0x40 | (send ? 0x4000 : 0), 0, 0); /* DONTWAIT, NOSIGNAL */
        if (r != -4 && r != -11) return r;
    }
    return -1;
}
static int exact(int fd, uint8_t *p, uint32_t n, int send, int64_t end) {
    while (n) {
        long r = transfer(fd, p, n, send, end);
        if (r <= 0) return 0;
        p += r;
        n -= (uint32_t)r;
    }
    return 1;
}
static uint32_t get32(const uint8_t *p) {
    return ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) | ((uint32_t)p[2]<<8) | p[3];
}
static void put32(uint8_t *p, uint32_t n) {
    p[0] = n>>24; p[1] = n>>16; p[2] = n>>8; p[3] = n;
}
enum { TAG = 0x54423831, AUTH = 0x54504931 }; /* TB81, TPI1 */
int tb_credential(int fd, uint32_t *pid, int64_t end) {
    uint8_t h[8];
    if (!exact(fd,h,sizeof(h),0,end) || get32(h) != AUTH) return 0;
    *pid = get32(h+4);
    return *pid > 1 && *pid <= 0x7fffffff && *pid != (uint32_t)sys0(SYS_getpid);
}
int tb_write_frame(int fd, struct tb_frame *f, int64_t end) {
    uint8_t h[32];
    put32(h,TAG); put32(h+4,f->id>>32); put32(h+8,f->id);
    put32(h+12,f->msgid); put32(h+16,f->ool); put32(h+20,f->count);
    put32(h+24,f->cpx); put32(h+28,f->total);
    return f->id && f->total <= TB_MAX && exact(fd,h,sizeof(h),1,end) &&
           exact(fd,f->bytes,f->total,1,end) && sys2(SYS_shutdown,fd,1) == 0;
}
int tb_read_frame(int fd, struct tb_frame *f, int request, int64_t end) {
    uint8_t h[32];
    if (!exact(fd,h,sizeof(h),0,end) || get32(h) != TAG) return 0;
    f->id = ((uint64_t)get32(h+4)<<32) | get32(h+8);
    f->msgid = get32(h+12); f->ool = get32(h+16); f->count = get32(h+20); f->cpx = get32(h+24);
    uint32_t total = get32(h+28);
    return f->id && f->cpx <= total && total <= TB_MAX && exact(fd,f->bytes,total,0,end) &&
           transfer(fd,h,1,0,end) == 0 && tb_inspect(f,request) && f->total == total;
}
void tb_close(int fd) { if (fd >= 0) sys1(SYS_close,fd); }
int tb_socket(const char *path, int server) {
    struct { uint16_t family; char path[108]; } addr = {.family=1};
    if (!path || *path != '/') return -1;
    unsigned n = 0;
    while (path[n]) {
        if (n == sizeof(addr.path)-1) return -1;
        addr.path[n] = path[n];
        n++;
    }
    if (server) (void)sys3(SYS_unlinkat, -100, (long)path, 0);
    int fd = (int)sys3(SYS_socket,1,1|0x80000|(server ? 0 : 0x800),0);
    if (fd < 0) return -1;
    if (sys3(server ? SYS_bind : SYS_connect,fd,&addr,n+3) || (server && sys2(SYS_listen,fd,TB_JOBS))) {
        tb_close(fd);
        return -1;
    }
    return fd;
}
int tb_accept(int fd) { return (int)sys3(SYS_accept,fd,0,0); }
