/* Linux transport boundary. No guest names, pointers or Mach rights here. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __APPLE__
#pragma GCC visibility push(hidden)
#endif

enum { RELAY_MAX_PACKET = 128 * 1024, RELAY_MAX_FDS = 64 };
struct relay_fds { unsigned count; int fd[RELAY_MAX_FDS]; };
int relay_pair(int fds[2]);
int relay_bootstrap_pair(int fds[2]);
int relay_bootstrap_identity(int fd);
int relay_wait_send(int fd, int64_t deadline_ns);
int64_t relay_now_ns(void);
int relay_identity(void);
uint64_t relay_cookie(int fd);
int relay_backing_info(int fd, uint64_t *dev, uint64_t *ino, uint64_t *size);
int relay_is_endpoint(int fd);
int relay_watch(int fd, uint64_t tag, int input);
void relay_unwatch(int fd);
void ipc_relay_ready(uint64_t tag);
long relay_send(int fd, const void *header, size_t hsize, const void *body, size_t size,
                const void *extra, size_t esize, const struct relay_fds *fds);
long relay_recv(int fd, void *data, size_t size, struct relay_fds *fds, uint32_t *pid);
#ifdef __APPLE__
#pragma GCC visibility pop
#endif
