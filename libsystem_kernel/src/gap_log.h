/* gap_log: one uniform, grep-able line for "the app expected something
 * ioswine does not provide".
 *
 *   [gap] kind=<kind> name=<name> [detail=<short>] [caller=0x<lr>]
 *   [gap] kind=<kind> name=<name> [detail=<short>] count=<n>
 *
 * The first line is printed once per distinct (kind, name, detail) per
 * process; the count line is printed when the hit count reaches 256, 512,
 * 1024, ... and once more for every repeated entry by iosw_gap_flush()
 * (process exit / fatal signal). Lock-free, no allocation, one write(2)
 * per line: callable from signal handlers. IOSWINE_GAP_LOG=0 silences it.
 *
 * On ELF builds (host tests, the loader) callers see the entry points as
 * weak symbols, so a host test that links a subset of libsystem_kernel/src
 * need not link gap_log.c; iosw_gap() is then a no-op. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define IOSW_GAP_NOLEN ((size_t)-1)

#if defined(IOSW_GAP_IMPL) || defined(__APPLE__)
/* libsystem_kernel always links gap_log.o; a weak arm64e reference would
 * need a signed __auth_ptr GOT slot that ld64.lld cannot relocate. */
#define IOSW_GAP_DECL __attribute__((visibility("hidden")))
#define IOSW_GAP_LINKED(fn) 1
#else
#define IOSW_GAP_DECL __attribute__((weak, visibility("hidden")))
#define IOSW_GAP_LINKED(fn) (&(fn) != 0)
#endif

/* name/detail lengths may be IOSW_GAP_NOLEN for NUL-terminated strings.
 * detail may be NULL; caller 0 omits the caller field. */
IOSW_GAP_DECL void iosw_gap_emit(const char *kind, const char *name, size_t name_len,
                                 const char *detail, size_t detail_len, uint64_t caller);
/* Print the count line of every entry hit more than once (idempotent). */
IOSW_GAP_DECL void iosw_gap_flush(void);
/* Loader only: the guest environment for IOSWINE_GAP_LOG. */
IOSW_GAP_DECL void iosw_gap_set_env(char **envp);

static inline void iosw_gap(const char *kind, const char *name, const char *detail, uint64_t caller) {
    if (IOSW_GAP_LINKED(iosw_gap_emit)) iosw_gap_emit(kind, name, IOSW_GAP_NOLEN, detail, IOSW_GAP_NOLEN, caller);
}

static inline void iosw_gap_exit_flush(void) {
    if (IOSW_GAP_LINKED(iosw_gap_flush)) iosw_gap_flush();
}

/* "<prefix><value>" in decimal (hex == 0) or 0x-hex into buf (NUL-terminated). */
static inline const char *iosw_gap_num(char *buf, size_t cap, const char *prefix, uint64_t v, int hex) {
    size_t n = 0;
    if (!cap) return buf;
    while (prefix && *prefix && n + 1 < cap) buf[n++] = *prefix++;
    char tmp[24];
    int t = 0;
    if (hex) {
        do { tmp[t++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v && t < 16);
        if (n + 3 < cap) { buf[n++] = '0'; buf[n++] = 'x'; }
    } else {
        do { tmp[t++] = (char)('0' + v % 10); v /= 10; } while (v && t < 20);
    }
    while (t && n + 1 < cap) buf[n++] = tmp[--t];
    buf[n] = '\0';
    return buf;
}

/* Signed decimal variant (Mach trap numbers are negative). */
static inline const char *iosw_gap_snum(char *buf, size_t cap, const char *prefix, int64_t v) {
    char p[32];
    size_t n = 0;
    while (prefix && *prefix && n + 2 < sizeof(p)) p[n++] = *prefix++;
    if (v < 0) p[n++] = '-';
    p[n] = '\0';
    return iosw_gap_num(buf, cap, p, v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v, 0);
}

#define IOSW_GAP_CALLER() ((uint64_t)(uintptr_t)__builtin_return_address(0))
