/* Native Android probe: concurrent getaddrinfo requests to netd's dnsproxyd,
 * exactly the framing libsystem_kernel dnssd.c uses (one stream per query).
 * usage: dnsprobe [-t timeout_ms] [-n netid] name... ; prints one line per
 * (name, family) with result code and latency, then a summary. */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int timeout_ms = 15000;
static unsigned netid;

struct job {
    const char *name;
    int family;
    long ms;
    char code[4];
    int gai, addrs, err;
    char first[64];
    pthread_t t;
};

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static int read_all(int fd, void *buf, size_t n, long deadline) {
    uint8_t *p = buf;
    while (n) {
        long left = deadline - now_ms();
        if (left <= 0) return -ETIMEDOUT;
        struct pollfd pf = {fd, POLLIN, 0};
        int r = poll(&pf, 1, (int)left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return r ? -errno : -ETIMEDOUT;
        ssize_t k = read(fd, p, n);
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (k <= 0) return k ? -errno : -EPIPE;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static void *run(void *arg) {
    struct job *j = arg;
    long t0 = now_ms(), deadline = t0 + timeout_ms;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    strcpy(sa.sun_path, "/dev/socket/dnsproxyd");
    if (fd < 0 || connect(fd, (void *)&sa, sizeof(sa)) < 0) {
        j->err = errno;
        j->ms = now_ms() - t0;
        if (fd >= 0) close(fd);
        return 0;
    }
    char cmd[320];
    int len = snprintf(cmd, sizeof(cmd), "getaddrinfo %s ^ 0 %d 1 6 %u", j->name, j->family, netid) + 1;
    if (write(fd, cmd, (size_t)len) != len) j->err = errno;
    int e = j->err ? -j->err : read_all(fd, j->code, 4, deadline);
    if (!e && !memcmp(j->code, "401", 4)) {
        uint32_t l;
        if (!(e = read_all(fd, &l, 4, deadline))) e = read_all(fd, &j->gai, 4, deadline);
    } else if (!e && !memcmp(j->code, "222", 4)) {
        for (;;) {
            uint32_t more, f[5];
            if ((e = read_all(fd, &more, 4, deadline)) || !more) break;
            for (int i = 0; i < 5 && !e; i++) e = read_all(fd, &f[i], 4, deadline);
            if (e) break;
            uint32_t alen = ntohl(f[4]);
            uint8_t addr[128];
            if (alen > sizeof(addr) || (e = read_all(fd, addr, alen, deadline))) break;
            if (!j->addrs) {
                if (addr[0] == AF_INET) inet_ntop(AF_INET, addr + 4, j->first, sizeof(j->first));
                else if (addr[0] == AF_INET6) inet_ntop(AF_INET6, addr + 8, j->first, sizeof(j->first));
            }
            j->addrs++;
            uint32_t clen;
            if ((e = read_all(fd, &clen, 4, deadline))) break;
            clen = ntohl(clen);
            if (clen) {
                char c[512];
                if (clen > sizeof(c) || (e = read_all(fd, c, clen, deadline))) break;
            }
        }
    }
    if (e) j->err = -e;
    j->ms = now_ms() - t0;
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    int i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (!strcmp(argv[i], "-t")) timeout_ms = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-n")) netid = (unsigned)atoi(argv[i + 1]);
    }
    int names = argc - i, n = names * 3;
    static const int fams[3] = {AF_INET, AF_INET6, AF_UNSPEC};
    struct job *jobs = calloc((size_t)n, sizeof(*jobs));
    for (int k = 0; k < n; k++) {
        jobs[k].name = argv[i + k / 3];
        jobs[k].family = fams[k % 3];
        pthread_create(&jobs[k].t, 0, run, &jobs[k]);
    }
    int slow = 0, fail = 0;
    long worst = 0;
    for (int k = 0; k < n; k++) {
        struct job *j = &jobs[k];
        pthread_join(j->t, 0);
        const char *fam = j->family == AF_INET ? "A" : j->family == AF_INET6 ? "AAAA" : "any";
        printf("dnsprobe uid=%d name=%s type=%s code=%.3s gai=%d n=%d err=%d ms=%ld first=%s\n", (int)getuid(),
               j->name, fam, j->code[0] ? j->code : "---", j->gai, j->addrs, j->err, j->ms, j->first);
        if (j->ms > 1000) slow++;
        if (j->err || memcmp(j->code, "222", 4)) fail++;
        if (j->ms > worst) worst = j->ms;
    }
    printf("dnsprobe summary uid=%d queries=%d slow_over_1s=%d failed=%d worst_ms=%ld\n", (int)getuid(), n, slow,
           fail, worst);
    return 0;
}
