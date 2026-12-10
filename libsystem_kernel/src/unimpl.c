#include "linux.h"
#include "errno.h"
#include "gap_log.h"
extern const char *lsk_getenv(const char *name);
#include <stddef.h>
#include <stdint.h>

static size_t mystrlen(const char *s) {
    size_t len = 0;
    if (!s) return 0;
    while (s[len]) {
        len++;
    }
    return len;
}

/* Seen (name, caller) pairs; once full, further new pairs are still printed. */
#define UNIMPL_SEEN 64
static uint64_t g_seen[UNIMPL_SEEN];

static int first_occurrence(const char *name, uint64_t lr) {
    uint64_t key = lr * 0x9e3779b97f4a7c15ull ^ (uint64_t)(uintptr_t)name;
    if (!key) key = 1;
    for (unsigned i = 0, h = (unsigned)(key >> 58); i < UNIMPL_SEEN; i++, h = (h + 1) & (UNIMPL_SEEN - 1)) {
        uint64_t cur = __atomic_load_n(&g_seen[h], __ATOMIC_ACQUIRE);
        if (cur == key) return 0;
        if (!cur) {
            uint64_t expected = 0;
            if (__atomic_compare_exchange_n(&g_seen[h], &expected, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 1;
            if (expected == key) return 0;
        }
    }
    return 1;
}

__attribute__((visibility("hidden")))
long __iosw_unimplemented(long x0, const char *name) {
    (void)x0;
    uint64_t lr = (uint64_t)__builtin_return_address(0);
    /* Stubs tail-branch here, so lr is the guest call site. */
    iosw_gap("stub", name, NULL, lr);
    const char *f = lsk_getenv("IOSWINE_UNIMPL_FATAL");
    int fatal = f && f[0] == '1';
    const char *all = lsk_getenv("IOSWINE_UNIMPL_ALL");
    if (fatal || (all && all[0] == '1') || first_occurrence(name, lr)) {
        char line[256];
        size_t n = 0;
        static const char prefix[] = "[lsk] unimplemented: ";
        static const char from[] = " (caller: 0x";
        const char *nm = name ? name : "(unknown)";
        size_t nl = mystrlen(nm);
        if (nl > 160) nl = 160;
        for (size_t i = 0; i < sizeof(prefix) - 1; i++) line[n++] = prefix[i];
        for (size_t i = 0; i < nl; i++) line[n++] = nm[i];
        for (size_t i = 0; i < sizeof(from) - 1; i++) line[n++] = from[i];
        for (int i = 15; i >= 0; i--) {
            int nib = (lr >> (i * 4)) & 0xf;
            line[n++] = (char)((nib < 10) ? ('0' + nib) : ('a' + nib - 10));
        }
        line[n++] = ')';
        line[n++] = '\n';
        sys_write(2, line, n);
    }
    /* Soft by default: return -1 / ENOSYS to the caller (stubs tail-branch here). */
    if (fatal) { sys_exit_group(134); __builtin_unreachable(); }
    set_errno(78 /* Darwin ENOSYS */);
    return -1;
}
