/* volume_space.c: "available capacity for important/opportunistic usage".
 *
 * NSURLVolumeAvailableCapacityForImportantUsageKey and ...Opportunistic...
 * (23G90 CoreServicesInternal volumePropertyProviderPrepareValues,
 * 0x196d89454 / 0x196d894b8) find the URL's mount with getmntinfo, then call
 * CacheDeleteCopyAvailableSpaceForVolume(mountpoint, class, &error) through
 * the auth GOT slot 0x1ee5934f8 (braa x16, x17 = slot; IA key, address
 * diversity, no extra discriminator). CacheDelete asks com.apple.cache_delete
 * over XPC; ioswine has no such daemon, the call returns NULL and the key
 * stays nil (AIDA64 Storage: "Not available"; apps that check free space
 * before a download refuse to start).
 *
 * The slot is pointed at a local answer: the volume's free bytes for an
 * unprivileged writer (statfs f_bavail * f_bsize). Android has no purgeable
 * caches to add on top, so important and opportunistic usage get the same
 * value. The slot is patched only when it still holds CacheDelete's export.
 * IOSWINE_NO_VOLUME_SPACE=1 leaves it alone. No em dashes in this file. */
#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__) && !defined(__linux__)
#include "linux.h"

extern const char *lsk_getenv(const char *name);
extern int lsk_statfs(const char *path, void *buf) __asm__("_statfs");

#define VS_GAPIS_ADDR     0x1ec954040ULL
#define VS_GAPIS_OBJ_DISC 0x63faULL
#define VS_SLOT_DLSYM     16ULL
#define VS_DIV_DLSYM      0x839dULL
#define VS_CSI_CACHEDELETE_GOT 0x1ee5934f8ULL
#define VS_CACHEDELETE_EXPORT  0x1bd13fc00ULL /* CacheDelete _CacheDeleteCopyAvailableSpaceForVolume */

static int (*vs_get_fsrep)(void *str, char *buf, long len);
static void *(*vs_number_create)(void *alloc, long type, const void *value);
static int g_vs_state;

static uint64_t vs_strip(uint64_t v) {
    __asm__ volatile("xpaci %0" : "+r"(v));
    return v;
}

static void *vs_sign_fn(void *p) {
    if (!p) return 0;
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
}

static __attribute__((noinline)) void *vs_dlsym(const char *name) {
    uint64_t obj = *(volatile uint64_t *)VS_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return 0;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (VS_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + VS_SLOT_DLSYM * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (VS_DIV_DLSYM << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = (uint64_t)(intptr_t)-2; /* RTLD_DEFAULT */
    register uint64_t x2 __asm__("x2") = (uint64_t)name;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory");
    return (void *)x0;
}

/* CFNumberRef CacheDeleteCopyAvailableSpaceForVolume(CFStringRef volume,
 *     CacheDeleteAvailableSpaceClass klass, CFErrorRef *error) */
static void *vs_available_space(void *volume, int klass, void **error) {
    char path[1024];
    uint8_t st[2168];
    (void)klass;
    if (error) *error = 0;
    if (!volume || !vs_get_fsrep || !vs_number_create || !vs_get_fsrep(volume, path, sizeof(path)) ||
        lsk_statfs(path, st) != 0)
        return 0;
    uint64_t bsize = *(const uint32_t *)(st + 0), avail = *(const uint64_t *)(st + 24);
    int64_t bytes = (int64_t)(avail * bsize);
    return vs_number_create(0, 4 /* kCFNumberSInt64Type */, &bytes);
}

__attribute__((visibility("hidden"))) int volume_space_install(void) {
    if (g_vs_state) return g_vs_state > 0 ? 0 : -1;
    const char *off = lsk_getenv("IOSWINE_NO_VOLUME_SPACE");
    if (off && off[0] == '1' && !off[1]) {
        g_vs_state = -1;
        return -1;
    }
    vs_get_fsrep = (int (*)(void *, char *, long))vs_sign_fn(vs_dlsym("CFStringGetFileSystemRepresentation"));
    vs_number_create = (void *(*)(void *, long, const void *))vs_sign_fn(vs_dlsym("CFNumberCreate"));
    if (!vs_get_fsrep || !vs_number_create) return 1; /* CoreFoundation not bound yet: retried */
    /* The cache's auth GOT is bound when the cache is mapped, before the
     * lazily loaded CacheDelete image runs: compare with its fixed export. */
    volatile uint64_t *slot = (volatile uint64_t *)VS_CSI_CACHEDELETE_GOT;
    if (vs_strip(*slot) != VS_CACHEDELETE_EXPORT) {
        static const char line[] = "[volume-space] CoreServicesInternal CacheDelete slot not recognized, left alone\n";
        (void)sys_write(2, line, sizeof(line) - 1);
        g_vs_state = -1;
        return -1;
    }
    uint64_t page = VS_CSI_CACHEDELETE_GOT & ~0xfffULL;
    if (sys3(SYS_mprotect, (long)page, 0x1000, 1 | 2 /* PROT_READ | PROT_WRITE */) != 0) {
        g_vs_state = -1;
        return -1;
    }
    uint64_t fn = vs_strip((uint64_t)(uintptr_t)vs_available_space), mod = VS_CSI_CACHEDELETE_GOT;
    __asm__ volatile("pacia %0, %1" : "+r"(fn) : "r"(mod));
    *slot = fn;
    g_vs_state = 1;
    static const char line[] = "[volume-space] important/opportunistic capacity answered from statfs\n";
    (void)sys_write(2, line, sizeof(line) - 1);
    return 0;
}

#else

__attribute__((visibility("hidden"))) int volume_space_install(void) { return -1; }

#endif
