/* Darwin arm64 libSystem ABI. Only one connection, to a port this process
 * holds bound (never listening) on 127.0.0.1. No DNS, services or fixtures. */
#include <stdint.h>
#include <stddef.h>

struct inet_addr4 {
    uint8_t length, family;
    uint16_t port;
    uint8_t address[4], pad[8];
};
struct poll_fd { int fd; short events, revents; };
struct socket_timeval { int64_t sec; int32_t usec; uint32_t padding; };

int socket(int, int, int);
int bind(int, const void *, unsigned int);
int getsockname(int, void *, unsigned int *);
int connect(int, const void *, unsigned int);
int fcntl(int, int, ...);
int poll(struct poll_fd *, unsigned int, int);
int setsockopt(int, int, int, const void *, unsigned int);
int getsockopt(int, int, int, void *, unsigned int *);
int close(int);
int printf(const char *, ...);
int *__error(void);

enum { SOL_SOCKET = 0xffff, REUSEADDR = 4, KEEPALIVE = 8, SNDTIMEO = 0x1005,
       RCVTIMEO = 0x1006, SO_ERROR = 0x1007, SO_TYPE = 0x1008,
       TCP = 6, NODELAY = 1, MAXSEG = 2, NOPUSH = 4 };

#define CHECK(expr) do { if (!(expr)) { \
    printf("socket_options_test:%d: %s (errno=%d)\n", __LINE__, #expr, *__error()); \
    return 1; \
} } while (0)

static int get_int(int fd, int level, int name) {
    int value = -1;
    unsigned int len = sizeof(value);
    if (getsockopt(fd, level, name, &value, &len) < 0 || len != sizeof(value)) return -1;
    return value;
}

int main(void) {
    int fd = socket(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
    CHECK(fd >= 0);
    int on = 1, off = 0;
    CHECK(get_int(fd, SOL_SOCKET, SO_TYPE) == 1);
    CHECK(setsockopt(fd, SOL_SOCKET, REUSEADDR, &on, UINT32_MAX) == 0);
    CHECK(get_int(fd, SOL_SOCKET, REUSEADDR) == REUSEADDR);
    CHECK(setsockopt(fd, SOL_SOCKET, KEEPALIVE, &on, sizeof(on)) == 0);
    CHECK(get_int(fd, SOL_SOCKET, KEEPALIVE) == KEEPALIVE);
    CHECK(setsockopt(fd, TCP, NODELAY, &on, sizeof(on)) == 0);
    CHECK(get_int(fd, TCP, NODELAY) == 4); /* XNU TF_NODELAY */
    CHECK(setsockopt(fd, TCP, NODELAY, &off, sizeof(off)) == 0);
    CHECK(get_int(fd, TCP, NODELAY) == 0);
    CHECK(get_int(fd, TCP, MAXSEG) > 0);
    int mss = 512;
    CHECK(setsockopt(fd, TCP, MAXSEG, &mss, sizeof(mss)) == 0);
    CHECK(get_int(fd, TCP, MAXSEG) == mss);

    /* The guest's padding is not the high half of Linux's tv_usec. Use
     * tick-aligned values so host kernel timeout rounding is immaterial. */
    struct socket_timeval in = { 2, 500000, 0xdeadbeef }, out;
    unsigned int len = sizeof(out);
    CHECK(setsockopt(fd, SOL_SOCKET, RCVTIMEO, &in, sizeof(in)) == 0);
    CHECK(getsockopt(fd, SOL_SOCKET, RCVTIMEO, &out, &len) == 0);
    CHECK(len == sizeof(out) && out.sec == 2 && out.usec == 500000 && out.padding == 0);
    CHECK(getsockopt(fd, SOL_SOCKET, SNDTIMEO, &out, &len) == 0 && !out.sec && !out.usec);
    CHECK(setsockopt(fd, SOL_SOCKET, SNDTIMEO, &in, sizeof(in)) == 0);
    in.usec = 1000000;
    CHECK(setsockopt(fd, SOL_SOCKET, SNDTIMEO, &in, sizeof(in)) == -1 && *__error() == 33);
    in.sec = -1; in.usec = 0;
    CHECK(setsockopt(fd, SOL_SOCKET, SNDTIMEO, &in, sizeof(in)) == -1 && *__error() == 33);
    CHECK(setsockopt(fd, SOL_SOCKET, SNDTIMEO, &in, 12) == -1 && *__error() == 22);
    CHECK(getsockopt(fd, SOL_SOCKET, SNDTIMEO, &out, &len) == 0 && out.sec == 2 && out.usec == 500000);

    uint8_t bytes[2] = { 0xa5, 0xa5 };
    len = 1;
    CHECK(getsockopt(fd, SOL_SOCKET, REUSEADDR, bytes, &len) == 0);
    CHECK(len == 1 && bytes[0] == REUSEADDR && bytes[1] == 0xa5);
    CHECK(getsockopt(fd, SOL_SOCKET, REUSEADDR, NULL, &len) == 0 && !len);
    CHECK(getsockopt(fd, SOL_SOCKET, REUSEADDR, bytes, &len) == 0 && !len);
    len = sizeof(on);
    CHECK(getsockopt(fd, SOL_SOCKET, REUSEADDR, (void *)(uintptr_t)1, &len) == -1 && *__error() == 14);
    CHECK(len == sizeof(on));
    CHECK(setsockopt(fd, SOL_SOCKET, REUSEADDR, &off, 3) == -1 && *__error() == 22);
    CHECK(setsockopt(fd, SOL_SOCKET, REUSEADDR, NULL, sizeof(on)) == -1 && *__error() == 14);
    CHECK(setsockopt(fd, SOL_SOCKET, SO_ERROR, &off, sizeof(off)) == -1 && *__error() == 42);
    CHECK(getsockopt(-1, SOL_SOCKET, SO_ERROR, &on, &len) == -1 && *__error() == 9);

    /* These would otherwise select the native SO_REUSEADDR and TCP_KEEPIDLE. */
    CHECK(setsockopt(fd, 1, 2, &off, sizeof(off)) == -1 && *__error() == 42);
    CHECK(setsockopt(fd, TCP, NOPUSH, &on, sizeof(on)) == -1 && *__error() == 42);
    len = sizeof(on);
    CHECK(getsockopt(fd, TCP, NOPUSH, &off, &len) == -1 && *__error() == 42);
    CHECK(len == sizeof(on) && off == 0 && get_int(fd, SOL_SOCKET, REUSEADDR) == REUSEADDR);

    struct inet_addr4 local = { sizeof(local), 2, 0, {127, 0, 0, 1}, {0} };
    int bound = socket(2, 1, 0);
    CHECK(bound >= 0 && bind(bound, &local, sizeof(local)) == 0);
    len = sizeof(local);
    CHECK(getsockname(bound, &local, &len) == 0 && len == sizeof(local) && local.port);
    CHECK(fcntl(fd, 4 /* F_SETFL */, 4 /* O_NONBLOCK */) == 0);
    CHECK(connect(fd, &local, sizeof(local)) == -1 && *__error() == 36 /* EINPROGRESS */);
    struct poll_fd pfd = { fd, 4 /* POLLOUT */, 0 };
    CHECK(poll(&pfd, 1, 1000) == 1);
    /* An unreadable input length fails before the pending error is read. */
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &on, NULL) == -1 && *__error() == 14);
    *__error() = 17;
    CHECK(get_int(fd, SOL_SOCKET, SO_ERROR) == 61 /* Darwin ECONNREFUSED, Linux 111 */);
    CHECK(*__error() == 17 && get_int(fd, SOL_SOCKET, SO_ERROR) == 0);
    CHECK(close(bound) == 0 && close(fd) == 0);
    printf("socket_options_test: OK (127.0.0.1, SO_ERROR=61 then 0)\n");
    return 0;
}
