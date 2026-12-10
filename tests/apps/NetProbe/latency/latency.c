/* One outstanding, verified echo. The Mach-O and Android clients execute this same loop. */
#include <stdint.h>
#include <stddef.h>
#ifdef __APPLE__
/* Public Darwin arm64 ABI, for the SDK-free Mach-O build. */
struct sockaddr_in { uint8_t sin_len, sin_family; uint16_t sin_port; uint32_t sin_addr; char padding[8]; };
struct sockaddr;
struct timespec { long tv_sec, tv_nsec; };
struct timeval { long tv_sec; int tv_usec; int pad; };
int socket(int, int, int), connect(int, const struct sockaddr *, unsigned), close(int);
int setsockopt(int, int, int, const void *, unsigned), getsockopt(int, int, int, void *, unsigned *);
long sendto(int, const void *, size_t, int, const struct sockaddr *, unsigned);
long recvfrom(int, void *, size_t, int, struct sockaddr *, unsigned *);
int inet_pton(int, const char *, void *), clock_gettime(int, struct timespec *), usleep(unsigned), *__error(void);
struct __sFILE;
int fflush(struct __sFILE *);
size_t strlen(const char *);
int strcmp(const char *, const char *), memcmp(const void *, const void *, size_t);
long strtol(const char *, char **, int);
int printf(const char *, ...) __attribute__((format(printf, 1, 2)));
#define errno (*__error())
enum { AF_INET=2, SOCK_STREAM=1, IPPROTO_TCP=6, TCP_NODELAY=1, SOL_SOCKET=0xffff,
       SO_SNDTIMEO=0x1005, SO_RCVTIMEO=0x1006, CLOCK_MONOTONIC_RAW=4, EINTR=4, EAGAIN=35, ETIMEDOUT=60 };
#define BUILD "guest-macho"
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#define BUILD "android-elf"
#else
#define BUILD "host-elf"
#endif
#endif

enum { WARM = 16, SAMPLES = 256, WIDTH = 16, PERIOD_NS = 10000000 };

static int options(int fd) {
    int one = 1, actual = 0;
    unsigned size = sizeof(actual);
    struct timeval limit = {.tv_sec = 2};
    return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0 &&
           getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &actual, &size) == 0 && actual != 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0;
}

static void payload(unsigned char out[WIDTH], const char *tag, unsigned seq) {
    out[0] = 'I'; out[1] = 'W'; out[2] = 0; out[3] = 0xff;
    for (int i = 0; i < 8; ++i) out[4+i] = (unsigned char)tag[i];
    for (int i = 0; i < 4; ++i) out[12+i] = (unsigned char)(seq >> (24-8*i));
}

/* 1 complete, 0 clean/partial EOF, -1 socket error. Never treat a short read as an echo. */
static int transfer(int fd, unsigned char buf[WIDTH], int writing) {
    size_t off = 0;
    while (off < WIDTH) {
        long n = writing ? sendto(fd, buf+off, WIDTH-off, 0, NULL, 0)
                         : recvfrom(fd, buf+off, WIDTH-off, 0, NULL, NULL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return (int)n;
        off += (size_t)n;
    }
    return 1;
}

static int64_t nanos(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t) < 0) return -1;
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int client(struct sockaddr_in *dest, const char *ip, int port, const char *tag, int preflight) {
    int64_t samples[SAMPLES];
    int measured = 0, warmed = 0, error = 0;
    const char *status = "setup";
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    printf("IWRT begin %s %s %d %s %d %d %d\n", BUILD, ip, port, tag, WARM, SAMPLES, PERIOD_NS);
    fflush(NULL);
    if (fd < 0 || !options(fd) || connect(fd, (const struct sockaddr *)dest, sizeof(*dest)) < 0) {
        error = errno;
        if (error == EAGAIN || error == ETIMEDOUT) status = "timeout";
    } else {
        status = "ok";
        for (int i = 0; i < (preflight ? 1 : WARM + SAMPLES); ++i) {
            unsigned char sent[WIDTH], reply[WIDTH];
            payload(sent, tag, (unsigned)i);
            int64_t start = nanos();
            int rc = transfer(fd, sent, 1);
            if (rc == 1) rc = transfer(fd, reply, 0);
            error = rc < 0 ? errno : 0;
            int64_t end = nanos();
            if (rc != 1) {
                status = (error == EAGAIN || error == ETIMEDOUT) ? "timeout" : rc == 0 ? "eof" : "io";
                break;
            }
            if (memcmp(sent, reply, WIDTH)) { status = "mismatch"; break; }
            if (start < 0 || end < start) { status = "clock"; break; }
            if (i < WARM) ++warmed;
            else samples[measured++] = end - start;
            /* Same offered cadence, never burst to catch up. Waiting is outside the RTT. */
            if (!preflight && i+1 < WARM+SAMPLES && end-start < PERIOD_NS) {
                if (usleep((unsigned)((PERIOD_NS-(end-start)+999)/1000)) < 0 && errno != EINTR) {
                    status = "pacing"; error = errno; break;
                }
            }
        }
    }
    if (fd >= 0) close(fd);
    /* No stdout writes during any measured exchange. */
    for (int i = 0; i < measured; ++i) printf("IWRT sample %d %lld\n", i, (long long)samples[i]);
    printf("IWRT end %s %d %d %d\n", status, warmed, measured, error);
    fflush(NULL); /* the Mach-O loader may exit_group when main returns */
    return strcmp(status, "ok") != 0;
}

#ifndef __APPLE__
static int tailnet(uint32_t addr) { return (ntohl(addr) >> 22) == 0x191; } /* RFC 6598 shared prefix */

/* Serve exactly a native preflight, then four persistent ABBA streams. No wildcard or public bind. */
static int serve(struct sockaddr_in *local, const char *allow, const char *tag) {
    struct in_addr peer;
    if (inet_pton(AF_INET, allow, &peer) != 1) return 2;
    int loop = local->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && peer.s_addr == local->sin_addr.s_addr;
    if (!loop && !(tailnet(local->sin_addr.s_addr) && tailnet(peer.s_addr))) return 2;
    signal(SIGPIPE, SIG_IGN);
    alarm(600);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t len = sizeof(*local);
    if (listener < 0 || bind(listener, (struct sockaddr *)local, len) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)local, &len)) return 1;
    printf("IWRT port %u\n", ntohs(local->sin_port)); fflush(stdout);
    for (int leg = 0; leg < 5; ++leg) {
        struct sockaddr_in who;
        len = sizeof(who);
        int fd = accept(listener, (struct sockaddr *)&who, &len);
        if (fd < 0 || who.sin_addr.s_addr != peer.s_addr || !options(fd)) return 1;
        for (int i = 0; i < (leg ? WARM + SAMPLES : 1); ++i) {
            unsigned char expected[WIDTH], got[WIDTH];
            payload(expected, tag, (unsigned)i);
            if (transfer(fd, got, 0) != 1 || memcmp(expected, got, WIDTH) || transfer(fd, got, 1) != 1) return 1;
        }
        close(fd);
    }
    close(listener);
    puts("IWRT peer ok 5");
    return 0;
}
#endif

int main(int argc, char **argv) {
    if (argc != 5 || strlen(argv[4]) != 8) return 2;
    struct sockaddr_in addr = {.sin_family = AF_INET};
#ifdef __APPLE__
    addr.sin_len = sizeof(addr);
#endif
    if (inet_pton(AF_INET, argv[2], &addr.sin_addr) != 1) return 2;
#ifndef __APPLE__
    if (!strcmp(argv[1], "serve")) return serve(&addr, argv[3], argv[4]);
#endif
    char *end;
    long port = strtol(argv[3], &end, 10);
    if (*end || port < 1 || port > 65535) return 2;
    unsigned char *net_port = (unsigned char *)&addr.sin_port;
    net_port[0] = (unsigned char)(port >> 8);
    net_port[1] = (unsigned char)port;
    int preflight = !strcmp(argv[1], "preflight");
    if (!preflight && strcmp(argv[1], "client")) return 2;
    return client(&addr, argv[2], (int)port, argv[4], preflight);
}
