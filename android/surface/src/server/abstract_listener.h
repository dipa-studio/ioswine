/* SPDX-License-Identifier: MIT */
#pragma once

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct listener_status {
    const char *stage;
    int error;
    unsigned attempts;
};

/* Caller holds its state lock until it has published the returned fd. */
static inline int start_abstract_listener(const char *name, int type, int backlog,
                                          pthread_t *thread, void *(*serve)(void *),
                                          struct listener_status *status) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t n = strlen(name);
    ++status->attempts;
    if (n >= sizeof(addr.sun_path)) {
        status->stage = "address";
        status->error = ENAMETOOLONG;
        return -1;
    }
    memcpy(addr.sun_path + 1, name, n);
    socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
    status->stage = "socket";
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        status->error = errno;
        return -1;
    }
    status->stage = "bind";
    if (bind(fd, (struct sockaddr *)&addr, len) < 0) goto syscall_failed;
    status->stage = "listen";
    if (listen(fd, backlog) < 0) goto syscall_failed;
    status->stage = "pthread_create";
    status->error = pthread_create(thread, NULL, serve, (void *)(intptr_t)fd);
    if (status->error == 0) {
        status->stage = "listening";
        return fd;
    }
    close(fd);
    return -1;

syscall_failed:
    status->error = errno;
    close(fd);
    return -1;
}
