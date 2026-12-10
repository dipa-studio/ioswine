/* SPDX-License-Identifier: MIT
 * Opt-in per-socket network trace (IOSWINE_NET_TRACE=1, launch.sh: root-owned
 * $DIR/debug-net). One write(2) per "[net] ..." line, rate limited. t= is
 * CLOCK_BOOTTIME ms, the same clock as [ca-prof-sum] t_ms.
 *
 * Every entry point is weak so translation units built into host tests
 * without net_trace.c compile and link; there the trace is simply off. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Weak only for host tests (built without net_trace.c). In the lsk a weak
 * declaration makes the dylib bind to itself, and the loader has no resolver
 * for the lsk's own binds: "[loader] FATAL ... binds _lsk_net_trace". */
#ifdef __APPLE__
#define NT_WEAK
#else
#define NT_WEAK __attribute__((weak))
#endif

extern int lsk_net_trace NT_WEAK;

static inline int nt_on(void) {
#ifdef __APPLE__
    return __builtin_expect(__atomic_load_n(&lsk_net_trace, __ATOMIC_RELAXED) > 0, 0);
#else
    return &lsk_net_trace && __builtin_expect(__atomic_load_n(&lsk_net_trace, __ATOMIC_RELAXED) > 0, 0);
#endif
}

/* Linux socket domain/type/protocol as created. */
void nt_socket(int fd, int ldomain, int ltype, int proto) NT_WEAK;
/* An accepted connection on listener lfd. */
void nt_accept(int lfd, int fd) NT_WEAK;
/* Linux sockaddr as passed to connect(2); ret is the Linux result. */
void nt_connect(int fd, const void *laddr, unsigned len, long ret, uint64_t us) NT_WEAK;
/* connectx arguments the shim rejects or narrows. */
void nt_note(int fd, const char *what, long a, long b) NT_WEAK;
/* dir 0 = receive, 1 = send; ret is the Linux result (bytes or -errno).
 * to/tolen: optional Linux destination of an unconnected datagram. */
void nt_io(int fd, int dir, long ret, const void *to, unsigned tolen) NT_WEAK;
/* getsockopt(SO_ERROR) as the application sees it (Linux errno, 0 = none). */
void nt_soerror(int fd, int err) NT_WEAK;
/* A readiness event delivered for fd (EVFILT_READ -1, EVFILT_WRITE -2). */
void nt_wake(int fd, int filter, int eof, uint32_t fflags) NT_WEAK;
void nt_close(int fd) NT_WEAK;
/* A finished resolver lookup: type 1 (A) / 28 (AAAA) / 0 (both). addrs holds
 * n records of 4 or 16 bytes (len per record in alen). */
void nt_dns(const char *via, const char *name, unsigned qtype, unsigned n, const uint8_t (*addrs)[16],
            const uint8_t *alen, int err, uint64_t ms) NT_WEAK;
/* Periodic stall scan; cheap when nothing is due. */
void nt_tick(void) NT_WEAK;

#ifdef NET_TRACE_HOST
void nt_host_init(int on, int (*write_fn)(const char *, size_t), uint64_t (*now_ms)(void));
#endif
