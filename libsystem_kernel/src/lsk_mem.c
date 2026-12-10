/* Private memcpy/memset/memcmp for libsystem_kernel code that uses the standard names (present.c, the
 * shared presenter protocol). Hidden so they never shadow libsystem_platform's exports for Apple code. */
#include <stddef.h>
#include <stdint.h>
#include "linux.h"
#include "bsd_io.h"
#include "errno.h"
#include "gap_log.h"
__attribute__((visibility("hidden"))) void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *dp = d; const unsigned char *sp = s;
    while (n--) *dp++ = *sp++;
    return d;
}
__attribute__((visibility("hidden"))) void *memset(void *d, int c, size_t n) {
    unsigned char *dp = d;
    while (n--) *dp++ = (unsigned char)c;
    return d;
}
__attribute__((visibility("hidden"))) void bzero(void *d, size_t n) {
    unsigned char *dp = d;
    while (n--) *dp++ = 0;
}
__attribute__((visibility("hidden"))) int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = a, *y = b;
    /* A cached CA raster can have megabytes of identical leading pixels.
     * Fixed-size copies permit unaligned loads without reading past n. */
    while (n >= sizeof(uint64_t)) {
        uint64_t left, right;
        __builtin_memcpy(&left, x, sizeof(left));
        __builtin_memcpy(&right, y, sizeof(right));
        if (left != right) break;
        x += sizeof(left);
        y += sizeof(right);
        n -= sizeof(left);
    }
    for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
    return 0;
}

/* Linux has no memorystatus jetsam limit. Bound system headroom by the
 * remaining resident budget of the emulated foreground process. */
static size_t proc_kib_bytes(const char *path, const char *field, size_t fallback) {
    char buf[4096];
    long fd = sys4(SYS_openat, AT_FDCWD, path, 0x80000 /* O_CLOEXEC */, 0);
    if (fd < 0) return fallback;
    long n = sys3(SYS_read, fd, buf, sizeof(buf));
    sys1(SYS_close, fd);
    for (long i = 0; i < n;) {
        long j = i;
        const char *key = field;
        while (*key && j < n && buf[j] == *key) { j++; key++; }
        if (!*key) {
            while (j < n && (buf[j] == ' ' || buf[j] == '\t')) j++;
            size_t kib = 0;
            if (j == n || buf[j] < '0' || buf[j] > '9') return fallback;
            while (j < n && buf[j] >= '0' && buf[j] <= '9') {
                unsigned digit = buf[j++] - '0';
                if (kib > (SIZE_MAX / 1024 - digit) / 10) return fallback;
                kib = kib * 10 + digit;
            }
            while (j < n && buf[j] == ' ') j++;
            return j + 2 < n && buf[j] == 'k' && buf[j+1] == 'B' && buf[j+2] == '\n'
                ? kib * 1024 : fallback;
        }
        while (i < n && buf[i++] != '\n') {}
    }
    return fallback;
}

#define LSK_JETSAM_BUDGET ((size_t)2 << 30) /* emulated foreground limit */

size_t lsk_os_proc_available_memory(void) __asm__("_os_proc_available_memory");
size_t lsk_os_proc_available_memory(void) {
    size_t available = proc_kib_bytes("/proc/meminfo", "MemAvailable:", (size_t)512 << 20);
    size_t resident = proc_kib_bytes("/proc/self/status", "VmRSS:", 0);
    size_t remaining = resident < LSK_JETSAM_BUDGET ? LSK_JETSAM_BUDGET - resident : 0;
    return available < remaining ? available : remaining;
}

uint64_t lsk_memorystatus_available_memory(void) __asm__("___memorystatus_available_memory");
uint64_t lsk_memorystatus_available_memory(void) {
    return lsk_os_proc_available_memory();
}

/* The process limit in MB that matches os_proc_available_memory and
 * TASK_VM_INFO limit_bytes_remaining: the 2 GiB budget, or less when the
 * system cannot hold more than what is resident now plus MemAvailable. */
static int32_t memstat_limit_mb(void) {
    size_t resident = proc_kib_bytes("/proc/self/status", "VmRSS:", 0);
    size_t limit = resident + lsk_os_proc_available_memory();
    if (limit > LSK_JETSAM_BUDGET) limit = LSK_JETSAM_BUDGET;
    limit >>= 20;
    return limit ? (int32_t)limit : 1;
}

static int g_memstat_freeze_disabled;

/* XNU bsd/kern/kern_memorystatus.c. bmalloc::availableMemory (and with it
 * WTF::ramSize, JSC heap sizing and WebKit's memory/back-forward cache
 * model) reads GET_MEMLIMIT_PROPERTIES; a success without output left it
 * at 128 MB. Only queries about this process are answered; the jetsam
 * daemon commands fail like they do for an app without the memorystatus
 * entitlement. */
int lsk_memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize) __asm__("_memorystatus_control");
int lsk_memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize) {
    int err = 0, ret = 0;
    int self = pid == (int32_t)sys0(SYS_getpid);
    switch (command) {
    case 8: { /* GET_MEMLIMIT_PROPERTIES: v1 (16 bytes) or properties2 (24) */
        if (!pid || !buffer || (buffersize != 16 && buffersize != 24)) { err = 22; break; }
        if (!self) { err = 1 /* EPERM */; break; }
        int32_t mb = memstat_limit_mb();
        uint32_t props[6] = { (uint32_t)mb, 1 /* ATTR_FATAL */, (uint32_t)mb, 1, 0, 0 };
        if (lsk_copy_bytes(buffer, props, buffersize) < 0) err = 14;
        break;
    }
    case 13: { /* GET_MEMLIMIT_EXCESS: footprint above the inactive limit */
        if (!pid || !buffer || buffersize != 8 || flags) { err = 22; break; }
        if (!self) { err = 1; break; }
        uint64_t limit = (uint64_t)memstat_limit_mb() << 20;
        uint64_t resident = proc_kib_bytes("/proc/self/status", "VmRSS:", 0);
        uint64_t excess = resident > limit ? resident - limit : 0;
        if (lsk_copy_bytes(buffer, &excess, 8) < 0) err = 14;
        break;
    }
    case 18: /* SET_PROCESS_IS_FREEZABLE */
        if (!pid) { err = 22; break; }
        if (!self) { err = 1; break; }
        __atomic_store_n(&g_memstat_freeze_disabled, !flags, __ATOMIC_RELAXED);
        break;
    case 19: /* GET_PROCESS_IS_FREEZABLE (syscall return value) */
        if (!pid) { err = 22; break; }
        if (!self) { err = 1; break; }
        ret = !__atomic_load_n(&g_memstat_freeze_disabled, __ATOMIC_RELAXED);
        break;
    case 24: /* GET_PROCESS_IS_FROZEN: never frozen while running */
        if (!pid) { err = 22; break; }
        if (!self) { err = 1; break; }
        break;
    default:
        /* Privileged (priority lists, snapshots, limits, freezer):
         * EPERM before dispatch; unknown commands EINVAL. */
        err = command >= 1 && command <= 38 ? 1 : 22;
        {
            char detail[24];
            iosw_gap("syscall", "memorystatus_control",
                     iosw_gap_num(detail, sizeof(detail), "cmd:", command, 0),
                     IOSW_GAP_CALLER());
        }
        break;
    }
    if (err) {
        set_errno(err);
        return -1;
    }
    return ret;
}
