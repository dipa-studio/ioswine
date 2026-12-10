#pragma once
/* Safe-point thread suspension. XNU applies thread_suspend at the AST on the
 * return to user mode, so a suspended thread never owns a kernel lock. Here
 * the park signal can land anywhere, so every lsk-internal lock that guest
 * threads take is bracketed: lsk_kenter() before the acquisition attempt,
 * lsk_kexit() after the release. While the count is non-zero the park
 * handler only records LSK_KPARK_PENDING; the outermost lsk_kexit() then
 * parks the thread (lsk_thread_deferred_park in thread.c).
 *
 * The count lives in Darwin TSD slot 6, which libpthread reserves for Wine
 * compatibility and iOS never touches: no syscall, one load and one store per
 * lock. Word 0 is the depth (only the owning thread writes it, the handler
 * reads it); word 1 holds the flags (handler and owner use atomic RMW). */
#include <stdint.h>

#define LSK_TSD_KSLOT     6
#define LSK_KPARK_PENDING 1u

#if defined(__aarch64__) && defined(__APPLE__)
static inline uint32_t *lsk_kslot(void) {
    uint64_t tsd;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tsd));
    return tsd ? (uint32_t *)(uintptr_t)(tsd + 8 * LSK_TSD_KSLOT) : (uint32_t *)0;
}
#else
/* Host tests: one weak TLS definition shared by every translation unit. */
__attribute__((weak)) __thread uint32_t lsk_host_kslot[2];
static inline uint32_t *lsk_kslot(void) { return lsk_host_kslot; }
#endif

#if defined(__aarch64__) && defined(__APPLE__)
void lsk_thread_deferred_park(void) __attribute__((visibility("hidden")));
#define LSK_KPARK_LINKED 1
#else
/* Host fixtures that do not link thread.c. */
void lsk_thread_deferred_park(void) __attribute__((weak));
#define LSK_KPARK_LINKED (lsk_thread_deferred_park != 0)
#endif

static inline void lsk_kenter(void) {
    uint32_t *s = lsk_kslot();
    if (s) __atomic_store_n(&s[0], __atomic_load_n(&s[0], __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

static inline void lsk_kexit(void) {
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    uint32_t *s = lsk_kslot();
    if (!s) return;
    uint32_t d = __atomic_load_n(&s[0], __ATOMIC_RELAXED);
    /* An exit without a matching enter (lock taken before the TSD existed)
     * must not wrap the count and block every later suspension. */
    d = d ? d - 1 : 0;
    __atomic_store_n(&s[0], d, __ATOMIC_RELAXED);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    /* s[1]: LSK_KPARK_PENDING, and guest signals deferred by
     * guest_signal.c in bits 1..31 (Darwin numbers). */
    if (__builtin_expect(d == 0 && __atomic_load_n(&s[1], __ATOMIC_RELAXED) != 0, 0) &&
        LSK_KPARK_LINKED)
        lsk_thread_deferred_park();
}

/* Depth of the calling thread (0 outside lsk critical sections). */
static inline uint32_t lsk_kdepth(void) {
    uint32_t *s = lsk_kslot();
    return s ? __atomic_load_n(&s[0], __ATOMIC_RELAXED) : 0;
}
