/* hangwd: opt-in main-thread hang watchdog (diagnostics only).
 *
 * IOSWINE_HANG_WD=<ms> (e.g. 150) arms it; unset or 0 leaves every hook a
 * single predicted-not-taken load. The main thread is idle while it waits in
 * a pure Mach receive with a non-zero timeout (CFRunLoop's
 * __CFRunLoopServiceMachPort) and busy from the return of that receive until
 * the next one. A raw-clone watchdog thread (all signals blocked, never
 * touches guest locks or allocators) samples every threshold/4 and, while a
 * busy episode exceeds the threshold, prints at threshold, 2x, 4x, ...:
 *
 *   [hang] main busy=<ms> state=<R|S|D|..> cpu=<ms> sys=<nr|running> a0=.. a1=.. a2=.. pc=..
 *          [rpc=<remote port>/<msgh_id> age=<ms>] [ulock=<op>@<addr>] n=<episode>
 *
 * cpu is the main thread's user+system time during the episode: cpu ~ busy
 * means it spins (layout loop, busy poll), cpu ~ 0 means it is blocked
 * (sys/rpc/ulock say on what). With IOSWINE_HANG_WD_STACK=1 (default) the
 * first report of an episode also sends SIGUSR2 to the main thread, whose
 * handler prints its [lsk DUMP] pc/lr frame chain. When the main thread gets
 * back to its run loop after a reported episode it prints
 * "[hang] main recovered busy=<ms> n=<episode>". At most HANGWD_MAX_REPORTS
 * report lines per process. A per-second "[hang-sum]" line (busy ms in the
 * last second, longest episode) is printed only for seconds where the main
 * thread was busy for more than half of the time. */
#pragma once
#include <stdint.h>

#define HANGWD_MAX_REPORTS 200

/* Hook classification of one mach_msg call. */
enum { HANGWD_MSG_OTHER = 0, HANGWD_MSG_IDLE = 1, HANGWD_MSG_RPC = 2 };

/* Like gap_log.h: libsystem_kernel always links hangwd.o; host tests that
 * link a subset of libsystem_kernel/src (ELF) see weak symbols instead, so
 * mach.c builds without hangwd.c and the hooks stay off. */
#if defined(HANGWD_IMPL) || defined(__APPLE__)
#define HANGWD_DECL __attribute__((visibility("hidden")))
#define HANGWD_ON() g_hangwd_armed
#else
#define HANGWD_DECL __attribute__((weak, visibility("hidden")))
#define HANGWD_ON() (&g_hangwd_armed != 0 && g_hangwd_armed)
#endif

HANGWD_DECL extern volatile int g_hangwd_armed;

/* Hooks for the mach_msg entry points (mach.c). option is the legacy 32-bit
 * option word (the low 32 bits of the mach_msg2 options mirror it). */
HANGWD_DECL void hangwd_msg_begin(uint32_t option, uint32_t timeout, uint32_t remote, uint32_t msgh_id);
HANGWD_DECL void hangwd_msg_end(void);

static inline void hangwd_msg_end_hook(void) {
    if (__builtin_expect(HANGWD_ON(), 0)) hangwd_msg_end();
}

/* mach_msg / mach_msg_overwrite / mach_msg_trap: header fields only read
 * for a send. */
static inline void hangwd_mach_msg_begin(const void *msg, uint32_t option, uint32_t timeout) {
    if (__builtin_expect(HANGWD_ON(), 0)) {
        uint32_t remote = 0, id = 0;
        if ((option & 1) && msg) {
            remote = ((const uint32_t *)msg)[2];
            id = ((const uint32_t *)msg)[5];
        }
        hangwd_msg_begin(option, timeout, remote, id);
    }
}
/* mach_msg2: header fields travel in registers (remote low 32, id high 32). */
static inline void hangwd_mach_msg2_begin(uint64_t options, uint64_t remote_and_local, uint64_t voucher_and_id,
                                          uint64_t timeout) {
    if (__builtin_expect(HANGWD_ON(), 0))
        hangwd_msg_begin((uint32_t)options, timeout != 0, (uint32_t)remote_and_local, (uint32_t)(voucher_and_id >> 32));
}

/* Arm from the main thread (init late). spec = IOSWINE_HANG_WD value. */
HANGWD_DECL void hangwd_init(const char *spec, const char *stack_spec);

/* ---- pure helpers, exposed for the host test ---- */
int hangwd_classify(uint32_t option, uint32_t timeout);
/* /proc/<pid>/task/<tid>/stat: state char and utime+stime ticks. 0 on success. */
int hangwd_parse_stat(const char *buf, long len, char *state, uint64_t *ticks);
/* /proc/.../syscall: "running" -> *nr = -1; else nr, a0..a2 and pc. 0 on success. */
int hangwd_parse_syscall(const char *buf, long len, long *nr, uint64_t args[3], uint64_t *pc);
/* Next report threshold after one at `cur` ms (exponential backoff). */
static inline uint64_t hangwd_next_report(uint64_t cur) { return cur * 2; }
