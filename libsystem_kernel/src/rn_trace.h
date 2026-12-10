/*
 * rn_trace.h - opt-in React Native Bridgeless / RCTDisplayLink / error tracer.
 *
 * Activated strictly when IOSWINE_RN_TRACE=1 is set in the environment.
 * When unset (or any value other than "1"), installation is an immediate
 * no-op with zero runtime lookups, zero ObjC hooks, and zero overhead.
 *
 * When enabled, lazily swizzles React Native ObjC lifecycle, display-link,
 * run-loop, and error methods (watching image loads via objc_addLoadImageFunc)
 * and logs each call with Linux thread ID, CFRunLoop identity, NSThread name,
 * and error/URL descriptions to stderr.
 */
#ifndef IOSWINE_RN_TRACE_H
#define IOSWINE_RN_TRACE_H

#include <stddef.h>
#include <stdint.h>

#define RN_TRACE_HOOK_INST_START        (1u << 0)
#define RN_TRACE_HOOK_INST_LOAD_BUNDLE  (1u << 1)
#define RN_TRACE_HOOK_INST_HANDLE_ERR   (1u << 2)
#define RN_TRACE_HOOK_INST_BUNDLE_ERR   (1u << 3)
#define RN_TRACE_HOOK_INST_JS_ERR       (1u << 4)
#define RN_TRACE_HOOK_INST_INVALIDATE   (1u << 5)
#define RN_TRACE_HOOK_INST_DEALLOC      (1u << 6)
#define RN_TRACE_HOOK_JST_RUN_RUNLOOP   (1u << 7)
#define RN_TRACE_HOOK_JST_START         (1u << 8)
#define RN_TRACE_HOOK_JST_DISPATCH      (1u << 9)
#define RN_TRACE_HOOK_JST_HANDLE_ERR    (1u << 10)
#define RN_TRACE_HOOK_TMM_INSTALL       (1u << 11)
#define RN_TRACE_HOOK_DL_INIT           (1u << 12)
#define RN_TRACE_HOOK_DL_ADD_RUNLOOP    (1u << 13)
#define RN_TRACE_HOOK_DL_REGISTER       (1u << 14)
#define RN_TRACE_HOOK_DL_JS_UPDATE      (1u << 15)
#define RN_TRACE_HOOK_DL_INVALIDATE     (1u << 16)
#define RN_TRACE_HOOK_HOST_START        (1u << 17)
#define RN_TRACE_HOOK_HOST_DID_INIT_RT  (1u << 18)
#define RN_TRACE_HOOK_HOST_DEALLOC      (1u << 19)
#define RN_TRACE_HOOK_EXC_FATAL         (1u << 20)
#define RN_TRACE_HOOK_EXC_FATAL_EX      (1u << 21)
#define RN_TRACE_HOOK_EXC_JS            (1u << 22)
#define RN_TRACE_HOOK_ALL               ((1u << 23) - 1u)
/* Optional (w32): -[RCTJSThreadManager _tryAndHandleError:], the block
 * runner for performSelector:onThread: work (the RCTMessageThread capture
 * in -init). Outside RN_TRACE_HOOK_ALL because older RN builds lack it. */
#define RN_TRACE_HOOK_JST_TRY           (1u << 23)

/* Attempt to install React Native trace hooks when IOSWINE_RN_TRACE=1.
 * Registers an objc_addLoadImageFunc watcher if target classes are not yet
 * loaded. Idempotent and non-blocking. Returns 0 when at least one hook is
 * installed, -1 otherwise (including whenever IOSWINE_RN_TRACE != "1"). */
int rn_trace_install_hooks(void);

/* Bitmask of currently installed RN_TRACE_HOOK_* hooks. */
uint32_t rn_trace_installed_mask(void);

/* Total number of traced React Native hook invocations logged so far. */
uint32_t rn_trace_event_count(void);

#ifdef RN_TRACE_HOST_TEST
typedef struct {
    void *(*dlsym_fn)(const char *name);
    const char *(*getenv_fn)(const char *name);
    void (*log_fn)(const char *s, size_t n);
    uint64_t (*gettid_fn)(void);
} rn_trace_ops_t;

/* Reset all state and route platform calls through ops. */
void rn_trace_test_configure(const rn_trace_ops_t *ops);
#endif

#endif
