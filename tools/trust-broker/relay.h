#pragma once
#include <stdint.h>
#include <sys/types.h>

struct peer {
    uid_t uid;
    pid_t pid;
    int procfd;
};

int64_t monotonic_ms(void);
int unix_socket_at(const char *path, int listener, int64_t deadline);
int authenticate(int fd, const struct peer *expected);
int relay(int app, const struct peer *client, const char *path,
          const struct peer *daemon, int64_t deadline, int wait_startup, int jailed);
int daemon_status_ok(const char *status, uid_t uid, pid_t broker);
int daemon_jailed(const struct peer *daemon, pid_t broker);
