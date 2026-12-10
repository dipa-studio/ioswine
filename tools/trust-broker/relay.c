#define _GNU_SOURCE
#include "relay.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <poll.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { FRAME_LIMIT = 32 + 512 * 1024 };

int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int remaining(int64_t deadline) {
    int64_t now = monotonic_ms();
    if (now < 0) return -1;
    if (now >= deadline) { errno = ETIMEDOUT; return -1; }
    return (int)(deadline - now);
}

static int await_io(int fd, short events, int64_t deadline) {
    struct pollfd p = { .fd = fd, .events = events };
    for (;;) {
        int ms = remaining(deadline);
        if (ms < 0) return -1;
        int n = poll(&p, 1, ms);
        if (n > 0) return 0;  /* recv/send reports EOF or the actual error */
        if (n < 0 && errno != EINTR) return -1;
    }
}

int unix_socket_at(const char *path, int listener, int64_t deadline) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    memcpy(addr.sun_path, path, len + 1);
    socklen_t size = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (listener) {
        if (bind(fd, (struct sockaddr *)&addr, size) == 0) return fd;
    } else {
        while (remaining(deadline) > 0) {
            if (connect(fd, (struct sockaddr *)&addr, size) == 0) return fd;
            if (errno == EINTR) continue;
            /* Linux AF_UNIX returns EAGAIN (not EINPROGRESS) on a full
             * listen queue. No connect is pending; retry within this budget. */
            if (errno != EAGAIN) break;
            poll(NULL, 0, 5);
        }
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int authenticate(int fd, const struct peer *expected) {
    struct ucred cred;
    socklen_t len = sizeof(cred);
    struct stat st;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0) return -1;
    if (len != sizeof(cred) || cred.uid != expected->uid || cred.pid != expected->pid ||
        fstatat(expected->procfd, "stat", &st, 0) < 0) {
        errno = EACCES;
        return -1;
    }
    return cred.pid;
}

static int send_all(int fd, const void *data, size_t n, int64_t end) {
    const unsigned char *p = data;
    while (n) {
        if (await_io(fd, POLLOUT, end) < 0) return -1;
        ssize_t sent = send(fd, p, n, MSG_NOSIGNAL);
        if (sent < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (sent <= 0) return -1;
        p += sent;
        n -= (size_t)sent;
    }
    return 0;
}

static int copy_frame(int src, int dst, pid_t pid, unsigned char *frame, int64_t end) {
    uint32_t prelude[] = { htonl(0x54504931), htonl((uint32_t)pid) }; /* TPI1 */
    if (send_all(dst, prelude, sizeof(prelude), end) < 0) return -1;
    /* Hold the body until EOF. Closing after forwarding a valid 512 KiB
     * prefix of an oversized frame could look like a successful half-close. */
    size_t used = 0;
    for (;;) {
        if (await_io(src, POLLIN, end) < 0) return -1;
        ssize_t n = recv(src, frame + used, FRAME_LIMIT + 1 - used, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n < 0) return -1;
        if (n == 0) break;
        used += (size_t)n;
        if (used > FRAME_LIMIT) { errno = EMSGSIZE; return -1; }
    }
    if (send_all(dst, frame, used, end) < 0) return -1;
    return shutdown(dst, SHUT_WR);
}

static int connect_daemon(const char *path, const struct peer *daemon,
                          int64_t deadline, int wait_startup) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    size_t len = strlen(path);
    if (len >= sizeof(addr.sun_path)) { errno = ENAMETOOLONG; return -1; }
    memcpy(addr.sun_path, path, len + 1);
    socklen_t size = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1);
    int64_t start_limit = wait_startup ? monotonic_ms() + 15000 : 0;
    if (start_limit > deadline) start_limit = deadline;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    while (remaining(deadline) > 0) {
        if (connect(fd, (struct sockaddr *)&addr, size) == 0) return fd;
        if (errno == EINTR) continue;
        if (errno == EAGAIN) {
            poll(NULL, 0, 5);
            continue;
        }
        if (wait_startup && (errno == ENOENT || errno == ECONNREFUSED)) {
            int err = errno;
            struct stat st;
            int64_t now = monotonic_ms();
            if (now >= 0 && now < start_limit && daemon &&
                fstatat(daemon->procfd, "stat", &st, 0) == 0) {
                if (err == ECONNREFUSED) {
                    close(fd);
                    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                    if (fd < 0) return -1;
                }
                poll(NULL, 0, 20);
                continue;
            }
            errno = err;
        }
        break;
    }
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

/* /proc/<pid>/status of the spawned, jailed trustd: exactly uid:uid with no
 * supplementary groups, no effective capabilities, no_new_privs, a seccomp
 * filter, and the broker as parent. Same checks as launch.sh trust_daemon_ready. */
int daemon_status_ok(const char *status, uid_t uid, pid_t broker) {
    unsigned ok = 0;
    for (const char *line = status; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        unsigned long a, b, c, d;
        if (sscanf(line, "Uid: %lu %lu %lu %lu", &a, &b, &c, &d) == 4 ||
            sscanf(line, "Gid: %lu %lu %lu %lu", &a, &b, &c, &d) == 4) {
            if (a != uid || b != uid || c != uid || d != uid) return 0;
            ok |= line[0] == 'U' ? 1 : 2;
        } else if (!strncmp(line, "CapEff:", 7)) {
            const char *v = line + 7;
            while (*v == ' ' || *v == '\t') v++;
            if (!*v || *v == '\n') return 0;
            for (; *v && *v != '\n'; v++) if (*v != '0') return 0;
            ok |= 4;
        } else if (!strncmp(line, "Groups:", 7)) {
            for (const char *v = line + 7; *v && *v != '\n'; v++) if (*v != ' ' && *v != '\t') return 0;
            ok |= 8;
        } else if (sscanf(line, "NoNewPrivs: %lu", &a) == 1) {
            if (a != 1) return 0;
            ok |= 16;
        } else if (sscanf(line, "Seccomp: %lu", &a) == 1) {
            if (a != 2) return 0;
            ok |= 32;
        } else if (sscanf(line, "PPid: %lu", &a) == 1) {
            if ((pid_t)a != broker) return 0;
            ok |= 64;
        }
    }
    return ok == 127;
}

/* The daemon's jail, read through the pinned /proc directory, and its own
 * network namespace (never the broker's, which is the launcher's). */
int daemon_jailed(const struct peer *daemon, pid_t broker) {
#ifdef TRUST_BROKER_HOST_TEST
    /* Host tests cannot build a real jail: "verify-result" stands in for it. */
    char want[8] = "";
    int vf = open("verify-result", O_RDONLY | O_CLOEXEC);
    if (vf >= 0) {
        ssize_t n = read(vf, want, sizeof(want) - 1);
        close(vf);
        if (n > 0) want[n] = 0;
        return !strncmp(want, "ok", 2) ? 0 : (errno = EACCES, -1);
    }
#endif
    char status[4096], self_ns[64], ns[64];
    int fd = openat(daemon->procfd, "status", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, status, sizeof(status) - 1);
    close(fd);
    if (n <= 0) return -1;
    status[n] = 0;
    ssize_t a = readlinkat(daemon->procfd, "ns/net", ns, sizeof(ns) - 1);
    ssize_t b = readlink("/proc/self/ns/net", self_ns, sizeof(self_ns) - 1);
    if (a <= 0 || b <= 0) return -1;
    ns[a] = 0;
    self_ns[b] = 0;
    if (!daemon_status_ok(status, daemon->uid, broker) || !strcmp(ns, self_ns)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

int relay(int app, const struct peer *client, const char *path,
          const struct peer *daemon, int64_t deadline, int wait_startup, int jailed) {
    int client_pid = authenticate(app, client);
    if (client_pid < 0) return -1;
    int service = wait_startup ? connect_daemon(path, daemon, deadline, 1)
                               : unix_socket_at(path, 0, deadline);
    if (service < 0) return -1;
    int daemon_pid = authenticate(service, daemon);
    /* verified-relay-v1: no byte of a request reaches a spawned jailed daemon,
     * and no reply comes back, until its jail checks pass; a failed check or
     * the deadline closes the app connection without a reply. */
    if (daemon_pid >= 0 && jailed && daemon_jailed(daemon, getppid()) < 0) {
        fprintf(stderr, "trust-broker: verified-relay-v1 refused daemon pid=%d (jail checks failed)\n",
                daemon->pid);
        daemon_pid = -1;
        errno = EACCES;
    }
    int rc = -1;
    if (daemon_pid >= 0) {
        unsigned char *frame = malloc(FRAME_LIMIT + 1);
        if (frame && copy_frame(app, service, client_pid, frame, deadline) == 0)
            rc = copy_frame(service, app, daemon_pid, frame, deadline);
        free(frame);
    }
    int saved = errno;
    close(service);
    errno = saved;
    return rc;
}
