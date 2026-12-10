#include "linux.h"
#include "lsk_klock.h"
#include "errno.h"
#include "ipc.h"
#include "bsd_io.h"
#include <stdint.h>
#include <stddef.h>

#define VM_FLAGS_FIXED        0x0000
#define VM_FLAGS_ANYWHERE     0x0001
#define VM_FLAGS_PURGABLE     0x0002
#define VM_FLAGS_OVERWRITE    0x4000
#define MAP_MEM_NAMED_CREATE  0x20
#define MAP_MEM_PURGABLE      0x00040000
#define MAP_MEM_LEDGER_TAGGED 0x00100000
#define MAP_MEM_VM_SHARE      0x00400000
#define MAP_MEM_VM_COPY       0x00200000
#define VM_FLAGS_RETURN_DATA_ADDR 0x00100000
#define MAP_MEM_USE_DATA_ADDR 0x00100000 /* same bit as WebKit 0x00500041 */

#define VM_PROT_NONE          0x00
#define VM_PROT_READ          0x01
#define VM_PROT_WRITE         0x02
#define VM_PROT_EXECUTE       0x04
#define VM_PROT_COPY          0x10
#define VM_PROT_TRUSTED       0x20
#define VM_PROT_STRIP_READ    0x80
#define VM_PROT_ALL           (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)

/* Size invariant (021 lane 01): the iOS page is 16 KiB, so every VM
 * size in this file is rounded up to a multiple of 16 KiB, on both
 * the allocate and the free side. A free must unmap exactly what its
 * allocate mapped: the old code rounded allocate to 16 KiB but
 * deallocate/munmap to 4 KiB, so every alloc/free cycle whose size
 * was not a multiple of 16 KiB leaked the tail (up to 12 KiB) of the
 * mapping forever, and the hint below marched on so the leaked range
 * was never reused. That leak is what kills the process: the guest
 * malloc (xzone, 4 MiB segments + 512 KiB metadata slabs) and the
 * IPC out-of-line path allocate and free constantly, and once enough
 * address space / RSS has leaked away, the next segment allocation
 * fails and libmalloc traps in __xzm_segment_group_alloc_segment. */

#define HOST_PAGE_MASK        4095ULL
#define VM_PAGE_MASK          16383ULL
#define VM_PAGE_ROUND_UP(x)   (((x) + VM_PAGE_MASK) & ~VM_PAGE_MASK)

static int vm_prot_to_linux(int prot) {
    int lp = 0;
    if (prot & VM_PROT_READ) lp |= PROT_READ;
    if (prot & VM_PROT_WRITE) lp |= PROT_WRITE;
    if (prot & VM_PROT_EXECUTE) lp |= PROT_EXEC;
    return lp;
}

/* Anywhere-allocations live in the guest window [VM_WIN_LO, VM_USER_TOP), well
 * away from the shared cache (0x180000000..0x2C2544000), our dylib
 * (0x300000000) and the loader (0x7000000000). iOS user VA ends at
 * 0xFC0000000 (MACH_VM_MAX_ADDRESS); libmalloc xzone traps on segments at or
 * above 1<<36 and indexes its segment table by address bits, so nothing is
 * ever placed above it: a full window fails with KERN_NO_SPACE, like XNU.
 *
 * Placement is first-fit over a bitmap of 16 KiB guest pages. The bitmap is
 * a cache of what this file mapped and unmapped; the kernel stays the
 * source of truth: every placement uses MAP_FIXED_NOREPLACE, a collision
 * with a mapping made behind our back marks those pages used, and when the
 * search finds no hole the bitmap is rebuilt from /proc/self/maps once
 * before giving up. Freed ranges are reused at once, and first-fit keeps
 * neighbours adjacent so Linux merges their VMAs. */
#define VM_USER_TOP  0xFC0000000ULL
#if !defined(__APPLE__) && defined(__has_feature)
#if __has_feature(address_sanitizer)
#define VM_WIN_ASAN 1
#endif
#endif
#if defined(VM_WIN_ASAN) || (!defined(__APPLE__) && defined(__SANITIZE_ADDRESS__))
/* ASan host tests: the iOS window lies in the shadow; use a same-sized
 * window in high memory instead. */
#define VM_WIN_LO    0x500000000000ULL
#define VM_WIN_HI    (VM_WIN_LO + (VM_USER_TOP - 0x500000000ULL))
#else
#define VM_WIN_LO    0x500000000ULL
#define VM_WIN_HI    VM_USER_TOP
#endif
#define VM_WIN_PAGES ((VM_WIN_HI - VM_WIN_LO) >> 14)
#define VM_WIN_WORDS (VM_WIN_PAGES / 64)
_Static_assert(VM_WIN_PAGES % 64 == 0, "window is a whole number of bitmap words");
static uint64_t g_vm_used[VM_WIN_WORDS];
static uint64_t g_vm_low;      /* every word below is full */
static uint32_t g_vm_range_lock;
static uint64_t g_vm_resyncs;  /* host tests read this */

static void vm_range_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_vm_range_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, (long)&g_vm_range_lock, FUTEX_WAIT_PRIVATE, 1, 0);
}
static void vm_range_unlock(void) {
    __atomic_store_n(&g_vm_range_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&g_vm_range_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

static void vm_bits(uint64_t pg, uint64_t n, int set) {
    while (n) {
        uint64_t w = pg >> 6, b = pg & 63, k = 64 - b < n ? 64 - b : n;
        uint64_t m = (k == 64 ? ~0ULL : ((1ULL << k) - 1)) << b;
        if (set) g_vm_used[w] |= m;
        else g_vm_used[w] &= ~m;
        pg += k;
        n -= k;
    }
}

/* One past the highest used page in [pg, pg + n), or 0 when all are free. */
static uint64_t vm_last_used(uint64_t pg, uint64_t n) {
    uint64_t end = pg + n;
    while (end > pg) {
        uint64_t w = (end - 1) >> 6, lo = w << 6 < pg ? pg : w << 6;
        uint64_t b = lo & 63, k = end - lo;
        uint64_t m = (k == 64 ? ~0ULL : ((1ULL << k) - 1)) << b;
        uint64_t hit = g_vm_used[w] & m;
        if (hit) return (w << 6) + 64 - (uint64_t)__builtin_clzll(hit);
        end = lo;
    }
    return 0;
}

/* Mark [lo, hi) used or free, clipped to the window and widened to whole
 * guest pages when marking used (a 4 KiB host mapping still owns its page). */
static void vm_range_mark(uint64_t lo, uint64_t hi, int used) {
    if (hi <= VM_WIN_LO || lo >= VM_WIN_HI || hi <= lo) return;
    if (lo < VM_WIN_LO) lo = VM_WIN_LO;
    if (hi > VM_WIN_HI) hi = VM_WIN_HI;
    uint64_t a = used ? lo & ~VM_PAGE_MASK : VM_PAGE_ROUND_UP(lo);
    uint64_t b = used ? VM_PAGE_ROUND_UP(hi) : hi & ~VM_PAGE_MASK;
    if (b <= a) return;
    uint64_t pg = (a - VM_WIN_LO) >> 14;
    vm_range_lock();
    vm_bits(pg, (b - a) >> 14, used);
    if (!used && (pg >> 6) < g_vm_low) g_vm_low = pg >> 6;
    vm_range_unlock();
}

static void purgable_shm_drop_overlap(uint64_t lo, uint64_t hi);

static void vm_note_mapped(const void *p, uint64_t len) {
    if ((uintptr_t)p >= (uintptr_t)-4095) return;
    vm_range_mark((uintptr_t)p, (uintptr_t)p + len, 1);
    purgable_shm_drop_overlap((uintptr_t)p, (uintptr_t)p + len);
}

/* munmap that returns the range to the allocator once it is really gone. */
static long vm_unmap(void *p, uint64_t len) {
    long r = sys_munmap(p, (size_t)len);
    if (r == 0) vm_range_mark((uintptr_t)p, (uintptr_t)p + len, 0);
    return r;
}

/* Call with the range lock held: first aligned run of n free pages. */
static int64_t vm_find_locked(uint64_t n, uint64_t apg) {
    while (g_vm_low < VM_WIN_WORDS && g_vm_used[g_vm_low] == ~0ULL) g_vm_low++;
    uint64_t pg = ((g_vm_low << 6) + apg - 1) & ~(apg - 1);
    while (pg + n <= VM_WIN_PAGES) {
        if (g_vm_used[pg >> 6] == ~0ULL) {
            pg = ((((pg >> 6) + 1) << 6) + apg - 1) & ~(apg - 1);
            continue;
        }
        uint64_t last = vm_last_used(pg, n);
        if (!last) return (int64_t)pg;
        pg = (last + apg - 1) & ~(apg - 1);
    }
    return -1;
}

static void vm_range_resync(void);

static void *alloc_aligned_anywhere(size_t size, size_t align, int lprot) {
    if (align < 16384) align = 16384;
    if (align & (align - 1)) return 0;
    /* Round size up to multiple of 16 KiB (see the invariant above). */
    size = (size_t)VM_PAGE_ROUND_UP(size);
    if (!size || size > VM_WIN_HI - VM_WIN_LO || align > VM_WIN_HI - VM_WIN_LO) return 0;
    uint64_t n = size >> 14, apg = align >> 14;
    int resynced = 0, collisions = 0;
    for (;;) {
        vm_range_lock();
        int64_t pg = vm_find_locked(n, apg);
        if (pg >= 0) vm_bits((uint64_t)pg, n, 1);
        vm_range_unlock();
        if (pg < 0) {
            if (resynced) return 0;
            vm_range_resync();
            resynced = 1;
            continue;
        }
        uintptr_t cand = VM_WIN_LO + ((uint64_t)pg << 14);
        void *p = sys_mmap((void *)cand, size, lprot,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == (void *)cand) {
            /* Freed VA is reused now: a purgable record still describing
             * this range belongs to a mapping that is gone. */
            purgable_shm_drop_overlap(cand, cand + size);
            return p;
        }
        if ((uintptr_t)p < (uintptr_t)-4095) {
            /* A kernel that treats NOREPLACE as a hint placed it elsewhere. */
            sys_munmap(p, size);
            p = (void *)-17L;
        }
        if ((long)p != -17 /* EEXIST */) {
            vm_range_mark(cand, cand + size, 0);
            return 0;
        }
        /* Somebody mapped there behind our back: keep the pages marked
         * (a resync corrects any over-marking) and look again. */
        if (++collisions == 64 && !resynced) {
            vm_range_resync();
            resynced = 1;
        }
    }
}

#if defined(__aarch64__) && defined(__APPLE__)
extern const char *lsk_getenv(const char *name);
#define LSK_GETENV(n) lsk_getenv(n)
#else
extern const char *lsk_getenv(const char *name) __attribute__((weak));
#define LSK_GETENV(n) (lsk_getenv ? lsk_getenv(n) : 0)
#endif
static void mm_hex(char *b, int *n, uint64_t v) {
    for (int i = 60; i >= 0; i -= 4) b[(*n)++] = "0123456789abcdef"[(v >> i) & 15];
}
/* IOSWINE_MMAP_TRACE=1: log every file mapping with its path. */
/* Fixed-address mapping that honours the Mach contract: VM_FLAGS_FIXED
 * without VM_FLAGS_OVERWRITE must fail (KERN_NO_SPACE) when the range
 * is already occupied, instead of silently replacing whatever lives
 * there (the old code used plain MAP_FIXED, which would have clobbered
 * the shared cache, our dylib, or a live xzone segment if a guest
 * caller ever asked for an occupied fixed address). Returns NULL on
 * failure and sets *err to the kern_return_t to report. */
static void *map_fixed_checked(uint64_t address, uint64_t size, int lprot,
                               int flags, int *err) {
    if ((address & 16383ULL) != 0) {
        *err = KERN_INVALID_ADDRESS;
        return NULL;
    }
    uint64_t rsize = VM_PAGE_ROUND_UP(size);
    void *p = sys_mmap((void *)address, (size_t)rsize, lprot,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                       -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095) {
        if ((long)p == -17 /* EEXIST */ && (flags & VM_FLAGS_OVERWRITE)) {
            {
                static int on = -1;
                if (on < 0) { const char *e = LSK_GETENV("IOSWINE_MMAP_TRACE"); on = (e && e[0] == '1'); }
                if (on) {
                    char b[96]; int n = 0; const char *h = "[mmap] OVERWRITE 0x";
                    while (*h) b[n++] = *h++;
                    mm_hex(b, &n, address); h = " len=0x"; while (*h) b[n++] = *h++;
                    mm_hex(b, &n, rsize); b[n++] = '\n';
                    sys3(SYS_write, 2, (long)b, n);
                }
            }
            p = sys_mmap((void *)address, (size_t)rsize, lprot,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if ((uintptr_t)p >= (uintptr_t)-4095) {
                *err = KERN_NO_SPACE;
                return NULL;
            }
        } else {
            *err = KERN_NO_SPACE;
            return NULL;
        }
    }
    vm_note_mapped(p, rsize);
    *err = KERN_SUCCESS;
    return p;
}

/* Track live MAP_SHARED memfd-backed purgable allocations (e.g. WebCore::SharedMemory::allocate)
 * so mach_make_memory_entry_64 can export a live cross-process Mach memory entry
 * without copying bytes or severing existing aliases. */
#define PURGABLE_SHM_MAX 128
struct purgable_shm_entry {
    uint64_t start;
    uint64_t size;
    int fd;
};
static struct purgable_shm_entry g_purgable_shm[PURGABLE_SHM_MAX];
static uint32_t g_purgable_shm_lock;
static uint32_t g_purgable_shm_live;

static void purgable_shm_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_purgable_shm_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, (long)&g_purgable_shm_lock, FUTEX_WAIT_PRIVATE, 1, 0);
}
static void purgable_shm_unlock(void) {
    __atomic_store_n(&g_purgable_shm_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&g_purgable_shm_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

static int purgable_shm_record(uint64_t start, uint64_t size, int fd) {
    int ok = 0;
    purgable_shm_lock();
    for (int i = 0; i < PURGABLE_SHM_MAX; i++) {
        if (!g_purgable_shm[i].size) {
            g_purgable_shm[i].start = start;
            g_purgable_shm[i].size = size;
            g_purgable_shm[i].fd = fd;
            __atomic_add_fetch(&g_purgable_shm_live, 1, __ATOMIC_RELAXED);
            ok = 1;
            break;
        }
    }
    purgable_shm_unlock();
    return ok;
}

static void purgable_shm_forget(uint64_t lo, uint64_t hi) {
    int to_close[8];
    int nclose = 0;
    purgable_shm_lock();
    for (int i = 0; i < PURGABLE_SHM_MAX; i++) {
        if (!g_purgable_shm[i].size) continue;
        uint64_t s = g_purgable_shm[i].start;
        uint64_t e = s + g_purgable_shm[i].size;
        if (lo <= s && hi >= e) {
            int fd = g_purgable_shm[i].fd;
            g_purgable_shm[i].start = 0;
            g_purgable_shm[i].size = 0;
            g_purgable_shm[i].fd = -1;
            __atomic_sub_fetch(&g_purgable_shm_live, 1, __ATOMIC_RELAXED);
            if (fd >= 0 && nclose < 8) to_close[nclose++] = fd;
            else if (fd >= 0) sys1(SYS_close, fd);
        }
    }
    purgable_shm_unlock();
    for (int i = 0; i < nclose; i++) sys1(SYS_close, to_close[i]);
}

/* Records overlapping a range that was just mapped afresh are stale (their
 * mapping was unmapped or replaced behind purgable_shm_forget). */
static void purgable_shm_drop_overlap(uint64_t lo, uint64_t hi) {
    if (!__atomic_load_n(&g_purgable_shm_live, __ATOMIC_RELAXED)) return;
    int to_close[8];
    int nclose = 0;
    purgable_shm_lock();
    for (int i = 0; i < PURGABLE_SHM_MAX; i++) {
        if (!g_purgable_shm[i].size) continue;
        uint64_t s = g_purgable_shm[i].start, e = s + g_purgable_shm[i].size;
        if (s >= hi || e <= lo) continue;
        int fd = g_purgable_shm[i].fd;
        g_purgable_shm[i].start = 0;
        g_purgable_shm[i].size = 0;
        g_purgable_shm[i].fd = -1;
        __atomic_sub_fetch(&g_purgable_shm_live, 1, __ATOMIC_RELAXED);
        if (fd >= 0 && nclose < 8) to_close[nclose++] = fd;
        else if (fd >= 0) sys1(SYS_close, fd);
    }
    purgable_shm_unlock();
    for (int i = 0; i < nclose; i++) sys1(SYS_close, to_close[i]);
}

static int purgable_shm_dup(uint64_t addr, uint64_t length, int *fd_out, uint64_t *off_out) {
    int dup_fd = -1;
    uint64_t off = 0;
    purgable_shm_lock();
    for (int i = 0; i < PURGABLE_SHM_MAX; i++) {
        if (!g_purgable_shm[i].size) continue;
        uint64_t s = g_purgable_shm[i].start;
        uint64_t sz = g_purgable_shm[i].size;
        if (addr >= s && addr - s <= sz && length <= sz - (addr - s)) {
            long d = sys3(SYS_fcntl, g_purgable_shm[i].fd, 1030 /* F_DUPFD_CLOEXEC */, 0);
            if (d >= 0) {
                dup_fd = (int)d;
                off = addr - s;
            }
            break;
        }
    }
    purgable_shm_unlock();
    if (dup_fd < 0) return 0;
    *fd_out = dup_fd;
    *off_out = off;
    return 1;
}

static void *alloc_purgable_shared_anywhere(uint64_t size) {
    uint64_t rsize = VM_PAGE_ROUND_UP(size);
    if (!rsize || rsize > INT64_MAX - 16383) return NULL;
    int fd = (int)sys2(SYS_memfd_create, (long)"ioswine-purgable", 1 /* MFD_CLOEXEC */);
    if (fd < 0) return NULL;
    if (sys2(SYS_ftruncate, fd, (long)rsize) < 0) {
        sys1(SYS_close, fd);
        return NULL;
    }
    void *slot = alloc_aligned_anywhere((size_t)rsize, 16384, PROT_NONE);
    if (!slot) {
        sys1(SYS_close, fd);
        return NULL;
    }
    void *p = sys_mmap(slot, (size_t)rsize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    if (p != slot) {
        vm_unmap(slot, (size_t)rsize);
        sys1(SYS_close, fd);
        return NULL;
    }
    if (!purgable_shm_record((uint64_t)p, rsize, fd)) {
        /* Table full: mapping stays valid, just cannot be shared later. */
        sys1(SYS_close, fd);
    }
    return p;
}

/* mach_vm_allocate */
int lsk_mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("_mach_vm_allocate");
int lsk_mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    (void)target;
    if (!address || size == 0) return KERN_INVALID_ARGUMENT;

    int lprot = PROT_READ | PROT_WRITE;
    if (flags & VM_FLAGS_ANYWHERE || *address == 0) {
        if ((flags & VM_FLAGS_PURGABLE) && (flags & VM_FLAGS_ANYWHERE)) {
            void *sp = alloc_purgable_shared_anywhere(size);
            if (sp) {
                *address = (uint64_t)sp;
                return KERN_SUCCESS;
            }
        }
        void *p = alloc_aligned_anywhere(size, 16384, lprot);
        if (!p) return KERN_NO_SPACE;
        *address = (uint64_t)p;
        return KERN_SUCCESS;
    } else {
        int err = KERN_SUCCESS;
        void *p = map_fixed_checked(*address, size, lprot, flags, &err);
        if (!p) return err;
        *address = (uint64_t)p;
        return KERN_SUCCESS;
    }
}

int lsk_krpc_mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("__kernelrpc_mach_vm_allocate");
int lsk_krpc_mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    return lsk_mach_vm_allocate(target, address, size, flags);
}

int lsk_krpc_mach_vm_allocate_trap(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("__kernelrpc_mach_vm_allocate_trap");
int lsk_krpc_mach_vm_allocate_trap(uint32_t target, uint64_t *address, uint64_t size, int flags) {
    return lsk_mach_vm_allocate(target, address, size, flags);
}

struct vm_vma {
    uint64_t start, end, offset;
    uint64_t device, inode;
    char path[256]; /* complete file path only; empty for unnamed/truncated records */
    int prot, max_prot, shared, inheritance, behavior, locked;
};

static const char *vm_parse_hex(const char *p, uint64_t *value) {
    *value = 0;
    for (;;) {
        unsigned digit;
        if (*p >= '0' && *p <= '9') digit = (unsigned)(*p - '0');
        else if (*p >= 'a' && *p <= 'f') digit = (unsigned)(*p - 'a' + 10);
        else return p;
        *value = *value * 16 + digit;
        p++;
    }
}

static int vm_parse_mapping(const char *line, int truncated, uint64_t address, struct vm_vma *v) {
    uint64_t start, end;
    const char *p = vm_parse_hex(line, &start);
    if (p == line || *p != '-') return 0;
    p = vm_parse_hex(p + 1, &end);
    if (end <= start || end <= address || *p++ != ' ') return 0;
    if (p[3] != 'p' && p[3] != 's') return 0;
    v->start = start;
    v->end = end;
    v->prot = (p[0] == 'r' ? VM_PROT_READ : 0) |
              (p[1] == 'w' ? VM_PROT_WRITE : 0) |
              (p[2] == 'x' ? VM_PROT_EXECUTE : 0);
    v->shared = p[3] == 's';
    v->inheritance = v->shared ? 0 : 1; /* VM_INHERIT_SHARE / COPY */
    p = vm_parse_hex(p + 5, &v->offset);
    uint64_t major, minor;
    while (*p == ' ') p++;
    p = vm_parse_hex(p, &major);
    if (*p++ != ':') return 0;
    p = vm_parse_hex(p, &minor);
    v->device = major << 32 | minor;
    while (*p == ' ') p++;
    v->inode = 0;
    while (*p >= '0' && *p <= '9') v->inode = v->inode * 10 + (*p++ - '0');
    while (*p == ' ') p++;
    size_t n = 0;
    if (!truncated && *p == '/') while (*p) v->path[n++] = *p++;
    v->path[n] = 0;
    return 1;
}

/* smaps' mr/mw/me are Linux's may-read/write/execute bits. The access
 * bits in the mapping header change on mprotect and are not a maximum. */
static int vm_parse_flags(const char *p, struct vm_vma *v) {
    for (const char *tag = "VmFlags:"; *tag; tag++, p++) {
        if (*p != *tag) return 0;
    }
    v->max_prot = VM_PROT_NONE;
    v->behavior = 0;
    v->locked = 0;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        if (p[0] == 'm') {
            if (p[1] == 'r') v->max_prot |= VM_PROT_READ;
            if (p[1] == 'w') v->max_prot |= VM_PROT_WRITE;
            if (p[1] == 'e') v->max_prot |= VM_PROT_EXECUTE;
        } else if (p[0] == 'd' && p[1] == 'c') v->inheritance = 2; /* NONE */
        else if (p[0] == 'l' && p[1] == 'o') v->locked = 1;
        else if (p[0] == 'r' && p[1] == 'r') v->behavior = 1; /* RANDOM */
        else if (p[0] == 's' && p[1] == 'r') v->behavior = 2; /* SEQUENTIAL */
        while (*p && *p != ' ') p++;
    }
    return 1;
}

/* One procfs stream per query or range check. Never retain a VMA across
 * guest operations: native mmap/mprotect can change it behind our back. */
struct vm_maps_reader {
    long fd;
    size_t pos, len;
    int want_flags;
    char buf[4096];
};

static int vm_open_maps(struct vm_maps_reader *r, int want_flags) {
    const char *path = want_flags ? "/proc/self/smaps" : "/proc/self/maps";
    r->fd = sys4(SYS_openat, AT_FDCWD, (long)path, 02000000 /* O_CLOEXEC */, 0);
    r->pos = r->len = 0;
    r->want_flags = want_flags;
    return r->fd < 0 ? KERN_FAILURE : KERN_SUCCESS;
}

/* Bounded memchr for the freestanding LSK: test eight bytes at a time for
 * a zero byte after XOR with '\n'. Never read past a short procfs read. */
static size_t vm_line_bytes(const char *p, size_t n) {
    size_t i = 0;
    for (; n - i >= sizeof(uint64_t); i += sizeof(uint64_t)) {
        uint64_t word;
        __builtin_memcpy(&word, p + i, sizeof word);
        word ^= UINT64_C(0x0a0a0a0a0a0a0a0a);
        if ((word - UINT64_C(0x0101010101010101)) & ~word & UINT64_C(0x8080808080808080)) break;
    }
    while (i < n && p[i] != '\n') i++;
    return i;
}

/* First VMA containing or following address. Stop after the header (maps)
 * or that same record's VmFlags (smaps), retaining unread bytes for the
 * next VMA in a range check. Paths may be truncated or span reads. */
static int vm_next_vma(struct vm_maps_reader *r, uint64_t address, struct vm_vma *v) {
    char line[256];
    size_t used = 0;
    int found = 0, truncated = 0, skip = 0;
    for (;;) {
        if (r->pos == r->len) {
            long n = sys3(SYS_read, r->fd, (long)r->buf, sizeof(r->buf));
            if (n == -4 /* EINTR */) continue;
            if (n <= 0) return n == 0 && !found ? KERN_INVALID_ADDRESS : KERN_FAILURE;
            r->pos = 0;
            r->len = (size_t)n;
        }
        while (r->pos < r->len) {
            char *p = r->buf + r->pos;
            size_t avail = r->len - r->pos;
            size_t len = vm_line_bytes(p, avail);
            if (!used && !skip && len) {
                char c = *p;
                skip = !(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f') && !(found && c == 'V');
            }
            r->pos += len + (len < avail);
            if (skip) {
                if (len < avail) skip = 0;
                continue;
            }
            /* Most headers and flags fit in one read. Parse those in place;
             * only a line spanning a refill needs to be assembled. */
            if (used || len == avail) {
                size_t room = sizeof(line) - 1 - used;
                size_t take = len < room ? len : room;
                __builtin_memcpy(line + used, p, take);
                used += take;
                truncated |= take != len;
                if (len == avail) continue;
                p = line;
                len = used;
            } else if (len >= sizeof(line)) {
                len = sizeof(line) - 1;
                truncated = 1;
            }
            p[len] = 0;
            if (found && vm_parse_flags(p, v)) return KERN_SUCCESS;
            if (vm_parse_mapping(p, truncated, address, v)) {
                if (found) return KERN_FAILURE; /* missing VmFlags in previous record */
                if (!r->want_flags) return KERN_SUCCESS;
                found = 1;
            }
            used = 0;
            truncated = 0;
        }
    }
}

static int vm_find_vma(uint64_t address, int want_flags, struct vm_vma *v) {
    struct vm_maps_reader r;
    int kr = vm_open_maps(&r, want_flags);
    if (kr != KERN_SUCCESS) return kr;
    kr = vm_next_vma(&r, address, v);
    sys1(SYS_close, r.fd);
    return kr;
}

/* Rebuild the placement bitmap from the kernel's view of the window. Pages
 * reserved by allocations still in flight stay marked: their mmap either
 * already shows up here or fails with EEXIST against the new owner. */
static void vm_range_resync(void) {
    struct vm_maps_reader r;
    if (vm_open_maps(&r, 0) != KERN_SUCCESS) return;
    vm_range_lock();
    for (uint64_t w = 0; w < VM_WIN_WORDS; w++) g_vm_used[w] = 0;
    g_vm_low = 0;
    g_vm_resyncs++;
    uint64_t addr = VM_WIN_LO;
    struct vm_vma v;
    while (addr < VM_WIN_HI && vm_next_vma(&r, addr, &v) == KERN_SUCCESS && v.start < VM_WIN_HI) {
        uint64_t lo = v.start < VM_WIN_LO ? VM_WIN_LO : v.start & ~VM_PAGE_MASK;
        uint64_t hi = v.end > VM_WIN_HI ? VM_WIN_HI : VM_PAGE_ROUND_UP(v.end);
        if (hi > lo) vm_bits((lo - VM_WIN_LO) >> 14, (hi - lo) >> 14, 1);
        if (v.end <= addr) break;
        addr = v.end;
    }
    vm_range_unlock();
    sys1(SYS_close, r.fd);
}

/* IOSWINE_VM_BACKING_TRACE=1. Keep separate budgets so startup entry
 * requests and copy remaps cannot hide a later shared overwrite. */
#define BACKING_TRACE_LIMIT 128
static unsigned backing_trace_claim(unsigned *count) {
    unsigned used = __atomic_load_n(count, __ATOMIC_RELAXED);
    if (used >= BACKING_TRACE_LIMIT) return 0;
    const char *env = LSK_GETENV("IOSWINE_VM_BACKING_TRACE");
    if (!env || env[0] != '1' || env[1]) return 0;
    while (used < BACKING_TRACE_LIMIT) {
        if (__atomic_compare_exchange_n(count, &used, used + 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return used + 1;
    }
    return 0;
}

/* Only the mapping containing the first source byte, never its pathname
 * or contents. An inode is also present for memfd-backed shared memory. */
static const char *backing_kind(int kr, uint64_t src, const struct vm_vma *v) {
    if (kr == KERN_INVALID_ADDRESS) return "unmapped";
    if (kr != KERN_SUCCESS) return "unknown";
    if (src < v->start) return "unmapped";
    if (v->shared) return v->inode ? "shared-inode" : "shared-anon";
    return v->inode ? "private-inode" : "private-anon";
}

static void backing_text(char *b, int *n, const char *s) {
    while (*s) b[(*n)++] = *s++;
}

static void backing_hex(char *b, int *n, const char *label, uint64_t value) {
    backing_text(b, n, label);
    mm_hex(b, n, value);
}

static void backing_uint(char *b, int *n, const char *label, uint64_t value) {
    char digits[20];
    size_t i = sizeof(digits);
    do {
        digits[--i] = '0' + value % 10;
        value /= 10;
    } while (value);
    backing_text(b, n, label);
    while (i < sizeof(digits)) b[(*n)++] = digits[i++];
}

struct backing_remap {
    uint64_t dst, mapped, mask;
    int dst_known, copy, inheritance, reserve_kr;
    const char *src_map;
};

static void backing_trace(unsigned ticket, const char *op, uintptr_t caller, uint64_t src,
                          const uint64_t *size, int flags, const char *src_map,
                          const struct backing_remap *remap, int kr) {
    /* All strings are shim literals. Even with full-width numbers the
     * complete record is under 512 bytes (the POSIX minimum PIPE_BUF). */
    char b[512];
    int n = 0;
    struct { long sec, nsec; } ts;
    backing_text(b, &n, "[vm-backing] op=");
    backing_text(b, &n, op);
    if (sys2(SYS_clock_gettime, 1 /* CLOCK_MONOTONIC */, &ts) == 0)
        backing_uint(b, &n, " mono_ms=", (uint64_t)ts.sec * 1000 + ts.nsec / 1000000);
#ifdef SYS_gettid
    backing_uint(b, &n, " tid=", sys0(SYS_gettid));
#endif
    backing_hex(b, &n, " caller=0x", caller);
    backing_hex(b, &n, " src=0x", src);
    backing_text(b, &n, " src_first=");
    backing_text(b, &n, src_map);
    if (size) backing_hex(b, &n, " size=0x", *size);
    else backing_text(b, &n, " size=?");
    if (remap) {
        if (remap->dst_known) backing_hex(b, &n, " dst_req=0x", remap->dst);
        else backing_text(b, &n, " dst_req=?");
        if (kr == KERN_SUCCESS) backing_hex(b, &n, " dst_out=0x", remap->mapped);
        backing_hex(b, &n, " mask=0x", remap->mask);
        backing_hex(b, &n, " flags=0x", (unsigned)flags);
        backing_uint(b, &n, " copy=", remap->copy != 0);
        backing_uint(b, &n, " overwrite=", (flags & VM_FLAGS_OVERWRITE) != 0);
        backing_uint(b, &n, " inherit=", (unsigned)remap->inheritance);
        if (remap->reserve_kr >= 0) backing_uint(b, &n, " dst_reserve_kr=", remap->reserve_kr);
    } else {
        backing_hex(b, &n, " permission=0x", (unsigned)flags);
        backing_uint(b, &n, " vm_share=", (flags & MAP_MEM_VM_SHARE) != 0);
    }
    backing_uint(b, &n, " kr=", kr);
    if (ticket == BACKING_TRACE_LIMIT) backing_text(b, &n, " limit=1");
    b[n++] = '\n';
    sys_write(2, b, n);
}

static int vm_check_access(uint64_t address, uint64_t end, int prot, int for_mprotect) {
    if (address >= end) return KERN_SUCCESS;
    struct vm_maps_reader r;
    struct vm_vma v;
    int kr = vm_open_maps(&r, 0);
    if (kr != KERN_SUCCESS) return kr;
    if (for_mprotect) {
        /* For a single VMA the syscall checks may-access itself. Across
         * VMAs Linux may change the prefix before discovering a hole or
         * a read-only shared file; check all maxima before the syscall. */
        kr = vm_next_vma(&r, address, &v);
        sys1(SYS_close, r.fd);
        if (kr != KERN_SUCCESS) return kr;
        if (v.start > address) return KERN_INVALID_ADDRESS;
        if (v.end >= end) return KERN_SUCCESS;
        kr = vm_open_maps(&r, 1);
        if (kr != KERN_SUCCESS) return kr;
    }
    while (address < end) {
        kr = vm_next_vma(&r, address, &v);
        if (kr != KERN_SUCCESS) break;
        if (v.start > address) {
            kr = KERN_INVALID_ADDRESS;
            break;
        }
        int access = for_mprotect ? v.max_prot : v.prot;
        if ((access & prot) != prot) {
            kr = KERN_PROTECTION_FAILURE;
            break;
        }
        address = v.end;
    }
    sys1(SYS_close, r.fd);
    return kr;
}

/* Darwin covers the pages intersecting [address, address+size). If a
 * guest page contains separate host VMAs (e.g. a 4 KiB stack guard),
 * don't extend either end past the VMA containing the requested byte. */
static int vm_page_range(uint64_t address, uint64_t size, uint64_t *lo, uint64_t *hi) {
    uint64_t end;
    if (__builtin_add_overflow(address, size, &end) || end > UINT64_MAX - VM_PAGE_MASK)
        return KERN_INVALID_ARGUMENT;
    *lo = address & ~VM_PAGE_MASK;
    *hi = VM_PAGE_ROUND_UP(end);
    struct vm_vma v;
    if (*lo != address) {
        int kr = vm_find_vma(address, 0, &v);
        if (kr == KERN_INVALID_ADDRESS || (kr == KERN_SUCCESS && v.start >= end)) {
            *lo = *hi; /* no mapping intersects the requested bytes */
            return KERN_SUCCESS;
        }
        if (kr != KERN_SUCCESS) return kr;
        if (*lo < v.start) *lo = v.start;
        if (end <= v.end) {
            /* The first lookup already covers the last requested byte. */
            if (*hi > v.end) *hi = v.end;
            return KERN_SUCCESS;
        }
    }
    if (*hi != end) {
        int kr = vm_find_vma(end - 1, 0, &v);
        if (kr == KERN_INVALID_ADDRESS) return KERN_SUCCESS;
        if (kr != KERN_SUCCESS) return kr;
        uint64_t limit = v.start >= end ? v.start : v.end;
        if (*hi > limit) *hi = limit;
    }
    return KERN_SUCCESS;
}

#if defined(__aarch64__) && defined(__APPLE__)
void lsk_thread_wait_struct_free(uint64_t lo, uint64_t hi);
#define VM_THREAD_WAIT_STRUCT_FREE(lo, hi) lsk_thread_wait_struct_free(lo, hi)
#else
void lsk_thread_wait_struct_free(uint64_t lo, uint64_t hi) __attribute__((weak));
#define VM_THREAD_WAIT_STRUCT_FREE(lo, hi) do { if (lsk_thread_wait_struct_free) lsk_thread_wait_struct_free(lo, hi); } while (0)
#endif

/* mach_vm_deallocate */
int lsk_mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");
int lsk_mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) {
    (void)target;
    if (size == 0) return KERN_SUCCESS;
    uint64_t lo, hi;
    int kr = vm_page_range(address, size, &lo, &hi);
    if (kr != KERN_SUCCESS || lo == hi) return kr;
    purgable_shm_forget(lo, hi);
    VM_THREAD_WAIT_STRUCT_FREE(lo, hi);
    return vm_unmap((void *)lo, hi - lo) == 0 ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
}

int lsk_krpc_mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("__kernelrpc_mach_vm_deallocate");
int lsk_krpc_mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) {
    return lsk_mach_vm_deallocate(target, address, size);
}

int lsk_krpc_mach_vm_deallocate_trap(uint32_t target, uint64_t address, uint64_t size) __asm__("__kernelrpc_mach_vm_deallocate_trap");
int lsk_krpc_mach_vm_deallocate_trap(uint32_t target, uint64_t address, uint64_t size) {
    return lsk_mach_vm_deallocate(target, address, size);
}

/* mach_vm_protect */
#define CACHE_START 0x180000000ULL
#define CACHE_END   0x2c2544000ULL /* pinned, unslid iPhone17,3 23G90 */
#define GUEST_PAGE_BYTES (VM_PAGE_MASK + 1)

/* Only whole, single cache pages have a supported permanent lifetime.
 * Binding the cap to file + offset avoids applying it to a different
 * mapping reusing the VA. No modifications to remap or the allocator. */
struct vm_cache_limit {
    uint64_t page, device, inode, offset;
    int maximum;
};
static struct vm_cache_limit cache_limits[64];
static size_t cache_limit_count;
static uint32_t cache_limit_lock;

static void cache_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&cache_limit_lock, 1, __ATOMIC_ACQUIRE))
        sys4(SYS_futex, (long)&cache_limit_lock, FUTEX_WAIT_PRIVATE, 1, 0);
}

static void cache_unlock(void) {
    __atomic_store_n(&cache_limit_lock, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, (long)&cache_limit_lock, FUTEX_WAKE_PRIVATE, 1);
    lsk_kexit();
}

static int vm_read_exact(long fd, char *p, size_t size) {
    while (size) {
        long n = sys3(SYS_read, fd, (long)p, size);
        if (n == -4 /* EINTR */) continue;
        if (n <= 0) return 0;
        p += n;
        size -= (size_t)n;
    }
    return 1;
}

/* dsc_load maps each cache file MAP_PRIVATE at its preferred address,
 * using this mapping_with_slide table (loader/dsc.c). A pathname or a
 * numeric VA alone does not establish that the VMA is a cache page. */
static int cache_file_maximum(const struct vm_vma *v, uint64_t page) {
    /* On 23G90 WTF/JSC config pages (0x1ed060000, 0x2b0dfc000) are private
     * anonymous replacements of cache data by the time Config::finalize and
     * permanentlyFreezePages run. Any such non-executable replacement inside
     * the cache range qualifies; its cap never exceeds its current rights. */
    if (!v->shared && !v->inode && !(v->prot & VM_PROT_EXECUTE) &&
        v->start >= CACHE_START && v->end <= CACHE_END)
        return v->prot;
    if (v->shared || !v->inode || !v->path[0]) return -1;
    const char *name = v->path;
    for (const char *p = name; *p; p++) if (*p == '/') name = p + 1;
    for (const char *s = "dyld_shared_cache_arm64e"; *s; s++, name++)
        if (*s != *name) return -1;
    if (*name && (*name != '.' || name[1] < '0' || name[1] > '9')) return -1;
    long fd = sys4(SYS_openat, AT_FDCWD, (long)v->path, 02000000 /* O_CLOEXEC */, 0);
    if (fd < 0) return -1;
    char header[0x140];
    int maximum = -1;
    /* The file may have been renamed/replaced since the loader opened it.
     * Compare kernel VMA identities before trusting the reopened header. */
    void *view = sys_mmap(0, GUEST_PAGE_BYTES, PROT_NONE, MAP_PRIVATE, fd, 0);
    if ((uintptr_t)view >= (uintptr_t)-4095) goto out;
    struct vm_vma reopened;
    int kr = vm_find_vma((uintptr_t)view, 0, &reopened);
    sys_munmap(view, GUEST_PAGE_BYTES);
    if (kr != KERN_SUCCESS || reopened.start > (uintptr_t)view ||
        reopened.device != v->device || reopened.inode != v->inode) goto out;
    if (!vm_read_exact(fd, header, sizeof(header)) ||
        __builtin_memcmp(header, "dyld_v1  arm64e", 16) != 0) goto out;
    uint32_t offset, count;
    __builtin_memcpy(&offset, header + 0x138, sizeof(offset));
    __builtin_memcpy(&count, header + 0x13c, sizeof(count));
    if (offset < sizeof(header) || offset > 65536 || count > 64) goto out;
    size_t skip = offset - sizeof(header);
    while (skip) {
        size_t n = skip < sizeof(header) ? skip : sizeof(header);
        if (!vm_read_exact(fd, header, n)) goto out;
        skip -= n;
    }
    for (uint32_t i = 0; i < count; i++) {
        struct {
            uint64_t address, size, file_offset, slide_offset, slide_size, flags;
            uint32_t maxprot, initprot;
        } m;
        if (!vm_read_exact(fd, (char *)&m, sizeof(m))) break;
        if (m.address > page || m.size < GUEST_PAGE_BYTES) continue;
        uint64_t delta = page - m.address;
        if (delta <= m.size - GUEST_PAGE_BYTES && delta <= UINT64_MAX - m.file_offset &&
            m.file_offset + delta == v->offset + (page - v->start)) {
            maximum = (int)(m.maxprot & VM_PROT_ALL);
            break;
        }
    }
out:
    sys1(SYS_close, fd);
    return maximum;
}

static int cache_limit_matches(const struct vm_cache_limit *l, const struct vm_vma *v) {
    uint64_t at = l->page > v->start ? l->page : v->start;
    return at < v->end && at < l->page + GUEST_PAGE_BYTES && !v->shared &&
           l->inode == v->inode && l->device == v->device &&
           l->offset + (at - l->page) == v->offset + (at - v->start);
}

static int lower_cache_maximum(uint64_t lo, uint64_t hi, int prot) {
    if (lo < CACHE_START || hi > CACHE_END || (lo & VM_PAGE_MASK) || hi - lo != GUEST_PAGE_BYTES)
        return KERN_NOT_SUPPORTED;
    struct vm_vma v;
    int kr = vm_find_vma(lo, 1, &v);
    if (kr != KERN_SUCCESS) return kr;
    if (lo < v.start) return KERN_INVALID_ADDRESS;
    if (hi > v.end) return KERN_NOT_SUPPORTED;
    size_t slot = 0;
    while (slot < cache_limit_count && cache_limits[slot].page != lo) slot++;
    int maximum;
    if (slot < cache_limit_count && cache_limit_matches(&cache_limits[slot], &v)) {
        maximum = cache_limits[slot].maximum;
    } else {
        maximum = cache_file_maximum(&v, lo);
        if (maximum < 0) return KERN_NOT_SUPPORTED;
    }
    if (prot & ~(maximum & v.max_prot)) return KERN_PROTECTION_FAILURE;
    if (slot == sizeof(cache_limits) / sizeof(cache_limits[0])) return KERN_RESOURCE_SHORTAGE;
    int current = v.prot & prot;
    if (v.prot != current && sys_mprotect((void *)lo, hi - lo, vm_prot_to_linux(current)) != 0)
        return KERN_PROTECTION_FAILURE;
    cache_limits[slot] = (struct vm_cache_limit){lo, v.device, v.inode, v.offset + (lo - v.start), prot};
    if (slot == cache_limit_count) cache_limit_count++;
    return KERN_SUCCESS;
}

static int check_cache_limits(uint64_t lo, uint64_t hi, int prot) {
    for (size_t i = 0; i < cache_limit_count; i++) {
        const struct vm_cache_limit *l = &cache_limits[i];
        if (hi <= l->page || lo >= l->page + GUEST_PAGE_BYTES || !(prot & ~l->maximum)) continue;
        uint64_t at = lo > l->page ? lo : l->page;
        uint64_t stop = hi < l->page + GUEST_PAGE_BYTES ? hi : l->page + GUEST_PAGE_BYTES;
        while (at < stop) {
            struct vm_vma v;
            int kr = vm_find_vma(at, 0, &v);
            if (kr != KERN_SUCCESS) return kr;
            if (v.start > at) return KERN_INVALID_ADDRESS;
            if (cache_limit_matches(l, &v)) return KERN_PROTECTION_FAILURE;
            at = v.end;
        }
    }
    return KERN_SUCCESS;
}

static int vm_change_protection(uint64_t lo, uint64_t hi, int prot) {
    int kr = vm_check_access(lo, hi, prot, 1);
    if (kr != KERN_SUCCESS) return kr;
    long ret = sys_mprotect((void *)lo, hi - lo, vm_prot_to_linux(prot));
    if (ret == -12 /* ENOMEM */) return KERN_INVALID_ADDRESS;
    return ret == 0 ? KERN_SUCCESS : KERN_PROTECTION_FAILURE;
}

int lsk_mach_vm_protect(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) __asm__("_mach_vm_protect");
int lsk_mach_vm_protect(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) {
    (void)target;
    if (!size) return KERN_SUCCESS;
    if (new_protection & ~(VM_PROT_ALL | VM_PROT_COPY | VM_PROT_STRIP_READ)) return KERN_INVALID_ARGUMENT;
    if (new_protection & (VM_PROT_COPY | VM_PROT_STRIP_READ)) return KERN_NOT_SUPPORTED;
    uint64_t lo, hi;
    int kr = vm_page_range(address, size, &lo, &hi);
    if (kr != KERN_SUCCESS) return kr;
    if (lo > address || hi < address + size) return KERN_INVALID_ADDRESS;
    if (lo >= CACHE_END || hi <= CACHE_START)
        return set_maximum ? KERN_NOT_SUPPORTED : vm_change_protection(lo, hi, new_protection);
    cache_lock();
    if (set_maximum) kr = lower_cache_maximum(lo, hi, new_protection);
    else {
        kr = check_cache_limits(lo, hi, new_protection);
        if (kr == KERN_SUCCESS) kr = vm_change_protection(lo, hi, new_protection);
    }
    cache_unlock();
    return kr;
}

int lsk_krpc_mach_vm_protect(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) __asm__("__kernelrpc_mach_vm_protect");
int lsk_krpc_mach_vm_protect(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) {
    return lsk_mach_vm_protect(target, address, size, set_maximum, new_protection);
}

int lsk_krpc_mach_vm_protect_trap(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) __asm__("__kernelrpc_mach_vm_protect_trap");
int lsk_krpc_mach_vm_protect_trap(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) {
    return lsk_mach_vm_protect(target, address, size, set_maximum, new_protection);
}

#define VM_PROT_IS_MASK      0x40

/* Some host VM tests link vm.c without the port namespace. */
#if !defined(__APPLE__)
#pragma weak ipc_mem_entry_create
#pragma weak ipc_mem_entry_lookup
#endif

static int mem_entry_new_fd(uint64_t size) {
    int fd = (int)sys2(SYS_memfd_create, (long)"ioswine-mem-entry", 1 /* MFD_CLOEXEC */);
    if (fd >= 0 && sys2(SYS_ftruncate, fd, size) < 0) {
        sys1(SYS_close, fd);
        return -1;
    }
    return fd;
}

/* Both entry creation and mapping expose whole guest pages. Never round
 * across a sub-entry boundary into its parent's adjacent pages. */
static int mem_entry_slice(struct ipc_mem_entry *entry, uint64_t offset, uint64_t length) {
    if ((offset & 16383) || offset > entry->size || length > entry->size - offset)
        return KERN_INVALID_ARGUMENT;
    entry->offset += offset;
    entry->size = length;
    return KERN_SUCCESS;
}

/* pwrite copies through the kernel's checked user access. A stale or
 * unreadable source gives an error instead of faulting inside the guest. */
static int vm_snapshot_fd(uint64_t src, uint64_t size, uint64_t extent, int readonly, int *fd) {
    long file = sys2(SYS_memfd_create, "ioswine-vm-copy", 3 /* CLOEXEC | ALLOW_SEALING */);
    if (file < 0) return KERN_RESOURCE_SHORTAGE;
    for (uint64_t off = 0; off < size;) {
        long n = sys4(SYS_pwrite64, file, src + off, size - off, off);
        if (n == -4 /* EINTR */) continue;
        if (n <= 0) {
            sys1(SYS_close, file);
            return n == -14 /* EFAULT */ ? KERN_INVALID_ADDRESS : KERN_FAILURE;
        }
        off += (uint64_t)n;
    }
    if ((extent > size && sys2(SYS_ftruncate, file, extent)) ||
        (readonly && sys3(SYS_fcntl, file, 1033 /* F_ADD_SEALS */, 15))) {
        sys1(SYS_close, file);
        return KERN_FAILURE;
    }
    *fd = (int)file;
    return KERN_SUCCESS;
}

/* Copy only requested bytes. In particular the last guest page can
 * extend past EOF, or into an unrelated Linux mapping. ftruncate supplies
 * zero padding without accessing that memory. */
static int mem_entry_snapshot(uint64_t address, uint64_t *size, int permission,
                              uint32_t *handle) {
    int prot = permission & VM_PROT_ALL;
    int copy = permission & MAP_MEM_VM_COPY;
    int allowed = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_IS_MASK | MAP_MEM_USE_DATA_ADDR |
                  (copy ? MAP_MEM_VM_COPY : MAP_MEM_VM_SHARE);
    if ((permission & ~allowed) || !(prot & VM_PROT_READ) ||
        (!(permission & MAP_MEM_USE_DATA_ADDR) && (address & VM_PAGE_MASK)))
        return KERN_NOT_SUPPORTED;
    if (!copy) {
        /* WebCore::wrapMap exports immutable file data with createVMShare,
         * not createVMCopy. Never snapshot a writable or anonymous share:
         * those callers need subsequent writes to propagate. */
        if (prot != VM_PROT_READ) return KERN_NOT_SUPPORTED;
        struct vm_vma v;
        int kr = vm_find_vma(address, 0, &v);
        if (kr != KERN_SUCCESS) return kr;
        if (address < v.start || *size > v.end - address) return KERN_INVALID_ADDRESS;
        if (!v.inode || v.prot != VM_PROT_READ || v.shared) return KERN_NOT_SUPPORTED;
    }
#if !defined(__APPLE__)
    if (!ipc_mem_entry_create) return KERN_NOT_SUPPORTED;
#endif
    struct ipc_mem_entry entry = { .prot = prot, .size = VM_PAGE_ROUND_UP(*size) };
    int kr = vm_snapshot_fd(address, *size, entry.size, prot == VM_PROT_READ, &entry.fd);
    if (kr != KERN_SUCCESS) return kr;
    uint32_t name = ipc_mem_entry_create(&entry);
    if (!name) {
        sys1(SYS_close, entry.fd);
        return KERN_RESOURCE_SHORTAGE;
    }
    *size = entry.size;
    *handle = name;
    return KERN_SUCCESS;
}

int lsk_mach_make_memory_entry_64(uint32_t target, uint64_t *size, uint64_t offset, int permission,
                                  uint32_t *object_handle, uint32_t parent) __asm__("_mach_make_memory_entry_64");
int lsk_mach_make_memory_entry_64(uint32_t target, uint64_t *size, uint64_t offset, int permission,
                                  uint32_t *object_handle, uint32_t parent) {
    uint64_t length = size && object_handle ? *size : 0;
    int kr = KERN_SUCCESS;
    if (!length || length > INT64_MAX - 16383) kr = KERN_INVALID_ARGUMENT;
    else if (target && target != 0x103) kr = KERN_INVALID_TASK;
    if (!parent && !(permission & MAP_MEM_NAMED_CREATE)) {
        /* If offset/length falls inside a live MAP_SHARED memfd-backed purgable
         * allocation (e.g. WebCore::SharedMemory::allocate), we can expose the
         * exact underlying backing object without copying or severing aliases. */
        if (kr == KERN_SUCCESS && offset && offset <= UINT64_MAX - length && !(offset & 16383)) {
            const int allowed_share_flags = VM_PROT_ALL | VM_PROT_IS_MASK |
                MAP_MEM_VM_SHARE | MAP_MEM_PURGABLE | MAP_MEM_LEDGER_TAGGED |
                0x08 /* MAP_MEM_ONLY */ | 0x10 /* MAP_MEM_NAMED_REUSE */;
            uint64_t rlen = VM_PAGE_ROUND_UP(length);
            int dup_fd = -1;
            uint64_t shm_off = 0;
            if (!(permission & ~allowed_share_flags) && purgable_shm_dup(offset, rlen, &dup_fd, &shm_off)) {
#if !defined(__APPLE__)
                if (!ipc_mem_entry_create) {
                    sys1(SYS_close, dup_fd);
                    return KERN_NOT_SUPPORTED;
                }
#endif
                struct ipc_mem_entry entry = {
                    .fd = dup_fd,
                    .offset = shm_off,
                    .size = rlen,
                    .prot = permission & VM_PROT_ALL,
                };
                uint32_t name = ipc_mem_entry_create(&entry);
                if (name == MACH_PORT_NULL) {
                    sys1(SYS_close, dup_fd);
                    return KERN_RESOURCE_SHORTAGE;
                }
                *size = rlen;
                *object_handle = name;
                return KERN_SUCCESS;
            }
        }
        if (kr == KERN_SUCCESS) {
            if (!offset || offset > UINT64_MAX - length) kr = KERN_INVALID_ADDRESS;
            else kr = mem_entry_snapshot(offset, &length, permission, object_handle);
            if (kr == KERN_SUCCESS) {
                *size = length;
                return kr;
            }
        }
        static unsigned count;
        unsigned ticket = backing_trace_claim(&count);
        if (ticket) {
            const char *kind = "unknown";
            if (kr == KERN_NOT_SUPPORTED) {
                struct vm_vma v;
                int lookup = vm_find_vma(offset, 0, &v);
                kind = backing_kind(lookup, offset, &v);
            }
            backing_trace(ticket, "make_memory_entry_existing", (uintptr_t)__builtin_return_address(0),
                          offset, size && object_handle ? &length : NULL, permission, kind, NULL, kr);
        }
        return kr;
    }
    if (kr != KERN_SUCCESS) return kr;
    if (permission & ~(MAP_MEM_NAMED_CREATE | VM_PROT_ALL)) return KERN_NOT_SUPPORTED;
#if !defined(__APPLE__)
    if (!ipc_mem_entry_create || !ipc_mem_entry_lookup) return KERN_NOT_SUPPORTED;
#endif
    length = VM_PAGE_ROUND_UP(length);
    int prot = permission & VM_PROT_ALL;
    struct ipc_mem_entry entry = { .prot = prot, .size = length };
    if (parent) {
        if (permission & MAP_MEM_NAMED_CREATE) return KERN_INVALID_ARGUMENT;
        kr = ipc_mem_entry_lookup(parent, &entry);
        if (kr != KERN_SUCCESS) return kr;
        kr = mem_entry_slice(&entry, offset, length);
        if (kr == KERN_SUCCESS && (prot & ~entry.prot)) kr = KERN_PROTECTION_FAILURE;
        if (kr != KERN_SUCCESS) {
            sys1(SYS_close, entry.fd);
            return kr;
        }
        entry.prot = prot;
    } else {
        if (offset) return KERN_INVALID_ARGUMENT;
        entry.fd = mem_entry_new_fd(length);
        if (entry.fd < 0) return KERN_RESOURCE_SHORTAGE;
    }
    uint32_t name = ipc_mem_entry_create(&entry);
    if (name == MACH_PORT_NULL) {
        sys1(SYS_close, entry.fd);
        return KERN_RESOURCE_SHORTAGE;
    }
    *size = length;
    *object_handle = name;
    return KERN_SUCCESS;
}

int lsk_mach_make_memory_entry(uint32_t target, uintptr_t *size, uintptr_t offset, int permission,
                               uint32_t *object_handle, uint32_t parent) __asm__("_mach_make_memory_entry");
int lsk_mach_make_memory_entry(uint32_t target, uintptr_t *size, uintptr_t offset, int permission,
                               uint32_t *object_handle, uint32_t parent) {
    if (!size) return KERN_INVALID_ARGUMENT;
    uint64_t length = *size;
    int kr = lsk_mach_make_memory_entry_64(target, &length, offset, permission, object_handle, parent);
    if (kr == KERN_SUCCESS) *size = length;
    return kr;
}

/* A MAP_PRIVATE view of a live memfd still sees subsequent writes to clean
 * pages. For copy=1, isolate the contents before publishing the address. */
static int mem_entry_copy(struct ipc_mem_entry *entry) {
    const char *src = sys_mmap(NULL, entry->size, PROT_READ, MAP_SHARED, entry->fd, entry->offset);
    if ((uintptr_t)src >= (uintptr_t)-4095) return KERN_NO_SPACE;
    int fd = mem_entry_new_fd(entry->size);
    int kr = KERN_RESOURCE_SHORTAGE;
    if (fd >= 0) {
        uint64_t done = 0;
        while (done < entry->size) {
            long n = sys_write(fd, src + done, entry->size - done);
            if (n == -4 /* EINTR */) continue;
            if (n <= 0) break;
            done += (uint64_t)n;
        }
        if (done == entry->size) {
            sys1(SYS_close, entry->fd);
            entry->fd = fd;
            entry->offset = 0;
            kr = KERN_SUCCESS;
        } else {
            sys1(SYS_close, fd);
        }
    }
    sys_munmap((void *)src, entry->size);
    return kr;
}

static int mem_entry_map(struct ipc_mem_entry *entry, uint64_t *address, uint64_t mask, int flags,
                         int copy, int cur_prot, int max_prot) {
    if ((cur_prot | max_prot) & ~(VM_PROT_ALL | VM_PROT_IS_MASK)) return KERN_INVALID_ARGUMENT;
    if (cur_prot & VM_PROT_IS_MASK) cur_prot &= entry->prot;
    if (max_prot & VM_PROT_IS_MASK) max_prot &= entry->prot;
    if ((cur_prot & ~max_prot) || (max_prot & ~entry->prot)) return KERN_PROTECTION_FAILURE;
    if ((mask & (mask + 1)) || mask >= VM_USER_TOP || entry->size > VM_USER_TOP) return KERN_INVALID_ARGUMENT;
    mask |= 16383;
    int anywhere = flags & VM_FLAGS_ANYWHERE;
    void *slot = (void *)*address;
    if (!anywhere && (!slot || (*address & mask) || *address > UINT64_MAX - entry->size))
        return KERN_INVALID_ADDRESS;
    if (copy) {
        int kr = mem_entry_copy(entry);
        if (kr != KERN_SUCCESS) return kr;
    }
    if (anywhere) {
        slot = alloc_aligned_anywhere(entry->size, mask + 1, PROT_NONE);
        if (!slot) return KERN_NO_SPACE;
        if ((uintptr_t)slot & mask) {
            vm_unmap(slot, entry->size);
            return KERN_NO_SPACE;
        }
    }
    int placement = anywhere || (flags & VM_FLAGS_OVERWRITE) ? MAP_FIXED : MAP_FIXED_NOREPLACE;
    int mode = copy ? MAP_PRIVATE : MAP_SHARED;
    void *p = sys_mmap(slot, entry->size, vm_prot_to_linux(cur_prot), mode | placement, entry->fd, entry->offset);
    if (p != slot) {
        /* Older kernels can ignore MAP_FIXED_NOREPLACE and return a hint. */
        if ((uintptr_t)p < (uintptr_t)-4095) vm_unmap(p, entry->size);
        if (anywhere) vm_unmap(slot, entry->size);
        if ((long)p == -13 || (long)p == -1) return KERN_PROTECTION_FAILURE;
        return KERN_NO_SPACE;
    }
    if (!anywhere) vm_note_mapped(p, entry->size);
    *address = (uintptr_t)p;
    return KERN_SUCCESS;
}

/* mach_vm_map */
int lsk_mach_vm_map(uint32_t target, uint64_t *address, uint64_t size, uint64_t mask, int flags,
                    uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) __asm__("_mach_vm_map");
int lsk_mach_vm_map(uint32_t target, uint64_t *address, uint64_t size, uint64_t mask, int flags,
                    uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) {
    (void)inherit;

    if (!address || size == 0) return KERN_INVALID_ARGUMENT;
    if (object != MACH_PORT_NULL) {
        if (target != 0x103) return KERN_INVALID_TASK;
        if (size > INT64_MAX - 16383) return KERN_INVALID_ARGUMENT;
        /* WebCore::SharedMemory::map (23G90 0x1a0f217e4) passes
         * VM_FLAGS_ANYWHERE | VM_FLAGS_RETURN_DATA_ADDR (0x100001) for every
         * mapped handle, including WebKit's IPC stream buffers. */
        if ((unsigned)flags & ~(0xff000000U | VM_FLAGS_ANYWHERE | VM_FLAGS_OVERWRITE | VM_FLAGS_RETURN_DATA_ADDR))
            return KERN_NOT_SUPPORTED;
#if !defined(__APPLE__)
        if (!ipc_mem_entry_lookup) return KERN_NOT_SUPPORTED;
#endif
        struct ipc_mem_entry entry;
        int kr = ipc_mem_entry_lookup(object, &entry);
        if (kr != KERN_SUCCESS) return kr;
        uint64_t data = (flags & VM_FLAGS_RETURN_DATA_ADDR) ? (offset & 16383) : 0;
        if (data && (flags & VM_FLAGS_ANYWHERE) == 0) { sys1(SYS_close, entry.fd); return KERN_INVALID_ARGUMENT; }
        kr = mem_entry_slice(&entry, offset - data, VM_PAGE_ROUND_UP(size + data));
        if (kr == KERN_SUCCESS) kr = mem_entry_map(&entry, address, mask, flags & ~VM_FLAGS_RETURN_DATA_ADDR,
                                                   copy, cur_prot, max_prot);
        if (kr == KERN_SUCCESS) *address += data;
        sys1(SYS_close, entry.fd);
        return kr;
    }

    int lp = vm_prot_to_linux(cur_prot);
    if (lp == 0) lp = PROT_READ | PROT_WRITE;

    size_t align = 16384;
    if (mask > 0x3fff) {
        align = (size_t)(mask + 1);
    }

    if ((flags & VM_FLAGS_ANYWHERE) || *address == 0) {
        void *p = alloc_aligned_anywhere(size, align, lp);
        if (!p) return KERN_NO_SPACE;
        *address = (uint64_t)p;
        return KERN_SUCCESS;
    } else {
        int err = KERN_SUCCESS;
        void *p = map_fixed_checked(*address, size, lp, flags, &err);
        if (!p) return err;
        *address = (uint64_t)p;
        return KERN_SUCCESS;
    }
}

int lsk_krpc_mach_vm_map(uint32_t target, uint64_t *address, uint64_t size, uint64_t mask, int flags,
                         uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) __asm__("__kernelrpc_mach_vm_map");
int lsk_krpc_mach_vm_map(uint32_t target, uint64_t *address, uint64_t size, uint64_t mask, int flags,
                         uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) {
    return lsk_mach_vm_map(target, address, size, mask, flags, object, offset, copy, cur_prot, max_prot, inherit);
}

int lsk_krpc_mach_vm_map_trap(uint32_t target, uint64_t *address, uint64_t size, uint64_t mask, int flags,
                              uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) __asm__("__kernelrpc_mach_vm_map_trap");
int lsk_krpc_mach_vm_map_trap(uint32_t target, uint64_t *address, uint64_t size, uint64_t mask, int flags,
                              uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) {
    return lsk_mach_vm_map(target, address, size, mask, flags, object, offset, copy, cur_prot, max_prot, inherit);
}

/* vm_allocate */
int lsk_vm_allocate(uint32_t target, uintptr_t *address, size_t size, int flags) __asm__("_vm_allocate");
int lsk_vm_allocate(uint32_t target, uintptr_t *address, size_t size, int flags) {
    uint64_t a = address ? (uint64_t)*address : 0;
    int ret = lsk_mach_vm_allocate(target, &a, size, flags);
    if (address) *address = (uintptr_t)a;
    return ret;
}

/* vm_deallocate */
int lsk_vm_deallocate(uint32_t target, uintptr_t address, size_t size) __asm__("_vm_deallocate");
int lsk_vm_deallocate(uint32_t target, uintptr_t address, size_t size) {
    return lsk_mach_vm_deallocate(target, address, size);
}

/* mig_deallocate: MIG stubs free out-of-line reply data in the caller's task. */
void lsk_mig_deallocate(uintptr_t address, size_t size) __asm__("_mig_deallocate");
void lsk_mig_deallocate(uintptr_t address, size_t size) {
    (void)lsk_mach_vm_deallocate(0x103 /* mach_task_self() */, address, size);
}

/* vm_protect */
int lsk_vm_protect(uint32_t target, uintptr_t address, size_t size, int set_maximum, int new_protection) __asm__("_vm_protect");
int lsk_vm_protect(uint32_t target, uintptr_t address, size_t size, int set_maximum, int new_protection) {
    return lsk_mach_vm_protect(target, address, size, set_maximum, new_protection);
}

/* vm_map */
int lsk_vm_map(uint32_t target, uintptr_t *address, size_t size, uintptr_t mask, int flags,
               uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) __asm__("_vm_map");
int lsk_vm_map(uint32_t target, uintptr_t *address, size_t size, uintptr_t mask, int flags,
               uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) {
    if (object && !address) return KERN_INVALID_ARGUMENT;
    uint64_t a = address ? (uint64_t)*address : 0;
    int ret = lsk_mach_vm_map(target, &a, size, mask, flags, object, offset, copy, cur_prot, max_prot, inherit);
    if (address) *address = (uintptr_t)a;
    return ret;
}

int lsk_krpc_vm_map(uint32_t target, uintptr_t *address, size_t size, uintptr_t mask, int flags,
                    uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) __asm__("__kernelrpc_vm_map");
int lsk_krpc_vm_map(uint32_t target, uintptr_t *address, size_t size, uintptr_t mask, int flags,
                    uint32_t object, uint64_t offset, int copy, int cur_prot, int max_prot, int inherit) {
    return lsk_vm_map(target, address, size, mask, flags, object, offset, copy, cur_prot, max_prot, inherit);
}

/* mach_vm_region */
/* mprotect need not split a Linux VMA when only its Mach maximum changed.
 * Report the logical entry containing the query (or beginning at the next
 * VMA in a gap), including its adjusted offset within the backing file. */
static void clip_cache_region(uint64_t query, struct vm_vma *v) {
    uint64_t start = v->start, end = v->end;
    if (query < start) query = start;
    for (size_t i = 0; i < cache_limit_count; i++) {
        const struct vm_cache_limit *l = &cache_limits[i];
        if (!cache_limit_matches(l, v)) continue;
        uint64_t page_end = l->page + GUEST_PAGE_BYTES;
        if (query < l->page) {
            if (l->page < end) end = l->page;
        } else if (query >= page_end) {
            if (page_end > start) start = page_end;
        } else {
            if (l->page > start) start = l->page;
            if (page_end < end) end = page_end;
            v->max_prot &= l->maximum;
            break;
        }
    }
    v->offset += start - v->start;
    v->start = start;
    v->end = end;
}

#define VM_REGION_BASIC_INFO_64 9
#define VM_REGION_BASIC_INFO   10
#pragma pack(push, 4) /* XNU mach/vm_region.h, including on LP64 */
struct vm_region_basic_info_64 {
    int32_t  protection;
    int32_t  max_protection;
    int32_t  inheritance;
    uint32_t shared;
    uint32_t reserved;
    uint64_t offset;
    int32_t  behavior;
    uint16_t user_wired_count;
    uint16_t pad;
};
#pragma pack(pop)
_Static_assert(sizeof(struct vm_region_basic_info_64) == 9 * sizeof(int), "Mach basic info ABI");

int lsk_mach_vm_region(uint32_t target, uint64_t *address, uint64_t *size, int flavor,
                       int *info, uint32_t *infoCnt, uint32_t *object_name) __asm__("_mach_vm_region");
int lsk_mach_vm_region(uint32_t target, uint64_t *address, uint64_t *size, int flavor,
                       int *info, uint32_t *infoCnt, uint32_t *object_name) {
    (void)target;
    if (!address || !size || !info || !infoCnt) return KERN_INVALID_ARGUMENT;
    if (flavor != VM_REGION_BASIC_INFO_64 && flavor != VM_REGION_BASIC_INFO) {
        /* XNU's extended and top-info flavors require VM object accounting. */
        return flavor >= 11 && flavor <= 13 ? KERN_NOT_SUPPORTED : KERN_INVALID_ARGUMENT;
    }
    const uint32_t count = sizeof(struct vm_region_basic_info_64) / sizeof(int);
    if (*infoCnt < count) return KERN_INVALID_ARGUMENT;
    struct vm_vma v;
    /* A query in a gap can land at a recorded page. Take the same lock
     * as protect so the Linux current and Mach maximum are one snapshot. */
    cache_lock();
    int kr = vm_find_vma(*address, 1, &v);
    if (kr == KERN_SUCCESS && v.start < CACHE_END && v.end > CACHE_START) clip_cache_region(*address, &v);
    cache_unlock();
    if (kr != KERN_SUCCESS) return kr;
    const struct vm_region_basic_info_64 basic = {
        .protection = v.prot, .max_protection = v.max_prot,
        .inheritance = v.inheritance, .shared = v.shared,
        .offset = v.offset, .behavior = v.behavior, .user_wired_count = (uint16_t)v.locked,
    };
    __builtin_memcpy(info, &basic, sizeof(basic));
    *address = v.start;
    *size = v.end - v.start;
    *infoCnt = count;
    if (object_name) *object_name = 0;
    return KERN_SUCCESS;
}

/* XNU mach/vm_region.h. The short form is chosen by a count below V0. */
#define VM_REGION_SUBMAP_SHORT_INFO_COUNT_64 12u
#define VM_REGION_SUBMAP_INFO_V0_COUNT_64    16u
#define VM_REGION_SUBMAP_INFO_V1_COUNT_64    17u
#define VM_REGION_SUBMAP_INFO_V2_COUNT_64    19u
#define SM_COW     1
#define SM_PRIVATE 2
#define SM_SHARED  4
#pragma pack(push, 4)
struct vm_region_submap_info_64 {
    int32_t  protection, max_protection, inheritance;
    uint64_t offset;
    uint32_t user_tag, pages_resident, pages_shared_now_private, pages_swapped_out, pages_dirtied, ref_count;
    uint16_t shadow_depth;
    uint8_t  external_pager, share_mode;
    uint32_t is_submap;
    int32_t  behavior;
    uint32_t object_id;
    uint16_t user_wired_count;
    uint32_t pages_reusable;
    uint64_t object_id_full;
};
struct vm_region_submap_short_info_64 {
    int32_t  protection, max_protection, inheritance;
    uint64_t offset;
    uint32_t user_tag, ref_count;
    uint16_t shadow_depth;
    uint8_t  external_pager, share_mode;
    uint32_t is_submap;
    int32_t  behavior;
    uint32_t object_id;
    uint16_t user_wired_count;
};
#pragma pack(pop)
_Static_assert(sizeof(struct vm_region_submap_info_64) == VM_REGION_SUBMAP_INFO_V2_COUNT_64 * 4 &&
               __builtin_offsetof(struct vm_region_submap_info_64, pages_reusable) == VM_REGION_SUBMAP_INFO_V0_COUNT_64 * 4 &&
               __builtin_offsetof(struct vm_region_submap_info_64, is_submap) == 48,
               "vm_region_submap_info_64 ABI");
_Static_assert(sizeof(struct vm_region_submap_short_info_64) == VM_REGION_SUBMAP_SHORT_INFO_COUNT_64 * 4 &&
               __builtin_offsetof(struct vm_region_submap_short_info_64, is_submap) == 32,
               "vm_region_submap_short_info_64 ABI");

int lsk_mach_vm_region_recurse(uint32_t target, uint64_t *address, uint64_t *size, uint32_t *nesting_depth,
                              int *info, uint32_t *infoCnt) __asm__("_mach_vm_region_recurse");
int lsk_mach_vm_region_recurse(uint32_t target, uint64_t *address, uint64_t *size, uint32_t *nesting_depth,
                              int *info, uint32_t *infoCnt) {
    (void)target;
    if (!address || !size || !nesting_depth || !info || !infoCnt ||
        *infoCnt < VM_REGION_SUBMAP_SHORT_INFO_COUNT_64)
        return KERN_INVALID_ARGUMENT;
    struct vm_vma v;
    cache_lock();
    int kr = vm_find_vma(*address, 1, &v);
    if (kr == KERN_SUCCESS && v.start < CACHE_END && v.end > CACHE_START) clip_cache_region(*address, &v);
    cache_unlock();
    if (kr != KERN_SUCCESS) return kr;
    /* Linux has no submaps: every entry is a leaf at depth 0 (the shared
     * cache's nested pmap is flattened). No VM object identity or user tag
     * is tracked, so those report 0, and page counts are not accounted. */
    uint8_t share_mode = v.shared ? SM_SHARED : (v.inode ? SM_COW : SM_PRIVATE);
    uint32_t want = *infoCnt;
    if (want < VM_REGION_SUBMAP_INFO_V0_COUNT_64) {
        struct vm_region_submap_short_info_64 si = {
            .protection = v.prot, .max_protection = v.max_prot, .inheritance = v.inheritance,
            .offset = v.offset, .ref_count = 1, .share_mode = share_mode,
            .external_pager = (uint8_t)(v.inode != 0), .behavior = v.behavior,
            .user_wired_count = (uint16_t)v.locked,
        };
        __builtin_memcpy(info, &si, sizeof(si));
        *infoCnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    } else {
        struct vm_region_submap_info_64 li = {
            .protection = v.prot, .max_protection = v.max_prot, .inheritance = v.inheritance,
            .offset = v.offset, .ref_count = 1, .share_mode = share_mode,
            .external_pager = (uint8_t)(v.inode != 0), .behavior = v.behavior,
            .user_wired_count = (uint16_t)v.locked,
        };
        uint32_t out = want >= VM_REGION_SUBMAP_INFO_V2_COUNT_64 ? VM_REGION_SUBMAP_INFO_V2_COUNT_64
                     : want >= VM_REGION_SUBMAP_INFO_V1_COUNT_64 ? VM_REGION_SUBMAP_INFO_V1_COUNT_64
                     : VM_REGION_SUBMAP_INFO_V0_COUNT_64;
        __builtin_memcpy(info, &li, out * sizeof(int));
        *infoCnt = out;
    }
    *address = v.start;
    *size = v.end - v.start;
    *nesting_depth = 0;
    return KERN_SUCCESS;
}

int lsk_vm_region_64(uint32_t target, uintptr_t *address, size_t *size, int flavor,
                     int *info, uint32_t *infoCnt, uint32_t *object_name) __asm__("_vm_region_64");
int lsk_vm_region_64(uint32_t target, uintptr_t *address, size_t *size, int flavor,
                     int *info, uint32_t *infoCnt, uint32_t *object_name) {
    if (!address || !size) return KERN_INVALID_ARGUMENT;
    uint64_t a = *address, s = 0;
    int ret = lsk_mach_vm_region(target, &a, &s, flavor, info, infoCnt, object_name);
    if (ret == KERN_SUCCESS) {
        *address = (uintptr_t)a;
        *size = (size_t)s;
    }
    return ret;
}

int lsk_vm_region_recurse_64(uint32_t target, uintptr_t *address, size_t *size, uint32_t *nesting_depth,
                            int *info, uint32_t *infoCnt) __asm__("_vm_region_recurse_64");
int lsk_vm_region_recurse_64(uint32_t target, uintptr_t *address, size_t *size, uint32_t *nesting_depth,
                            int *info, uint32_t *infoCnt) {
    if (!address || !size) return KERN_INVALID_ARGUMENT;
    uint64_t a = *address, s = 0;
    int ret = lsk_mach_vm_region_recurse(target, &a, &s, nesting_depth, info, infoCnt);
    if (ret == KERN_SUCCESS) {
        *address = (uintptr_t)a;
        *size = (size_t)s;
    }
    return ret;
}

/* POSIX mmap */
/* The unslid 23G90 AttributeGraph singleton has two mmap call sites. Its
 * constructor requests 1 MiB; grow_region requests four times the current
 * size, keeps the result on its stack and immediately vm_remaps the old
 * table over its prefix. No byte of the new prefix is observed in between.
 * Give this sequence one sparse backing object from the first store. Each
 * new view then already aliases the old pages, including earlier growths.
 * No live private pages are copied or replaced. Only these two call sites
 * use shared memory; ordinary anonymous mmap retains Linux fork COW. */
#define AG_TABLE_CTOR_MMAP_RETURN 0x1b6ce19a0ULL
#define AG_TABLE_GROW_MMAP_RETURN 0x1b6cf4a34ULL
#define AG_TABLE_VM_REMAP_RETURN  0x1b6cf4a88ULL
#define AG_TABLE_INITIAL_SIZE     0x100000U
#define AG_TABLE_MAX_SIZE         0x40000000U /* largest non-overflowing 4x size in uint32_t */
static int ag_table_fd = -1; /* owned by the process-lifetime AG singleton */

static int ag_table_cache_matches(void) {
#if defined(AG_VM_HOST_TEST)
    return 1; /* The regression supplies the pinned framework's call sites. */
#elif defined(__APPLE__) && defined(__aarch64__)
    /* Same mapped main-cache UUID field that the loader checks for TLS sites.
     * A different cache at the same address must keep normal mmap behavior. */
    static const uint8_t pinned_uuid[16] = {
        0xf2, 0x16, 0xd3, 0xf4, 0x70, 0x64, 0x33, 0x59,
        0x88, 0x40, 0x41, 0xc1, 0xd1, 0xa2, 0xa7, 0x2e,
    };
    return __builtin_memcmp((const void *)(CACHE_START + 0x58), pinned_uuid, sizeof(pinned_uuid)) == 0;
#else
    return 0;
#endif
}

static void *ag_table_mmap(size_t len, int initial) {
    int fd = initial ? mem_entry_new_fd(AG_TABLE_MAX_SIZE) :
                       __atomic_load_n(&ag_table_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) goto failed;
    void *slot = alloc_aligned_anywhere(len, GUEST_PAGE_BYTES, PROT_NONE);
    if (!slot) goto close_initial;
    if (sys_mmap(slot, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != slot)
        goto unmap;
    if (initial) {
        int empty = -1;
        if (!__atomic_compare_exchange_n(&ag_table_fd, &empty, fd, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            goto unmap;
    }
    return slot;
unmap:
    vm_unmap(slot, len);
close_initial:
    if (initial) sys1(SYS_close, fd);
failed:
    set_errno(12); /* ENOMEM */
    return (void *)-1;
}

static void mmap_trace(int fd, uint64_t len, int64_t off, int flags, int prot, void *r) {
    static int on = -1;
    if (on < 0) { const char *e = LSK_GETENV("IOSWINE_MMAP_TRACE"); on = (e && e[0] == '1'); }
    if (!on || fd < 0) return;
    char b[512]; int n = 0;
    const char *h = "[mmap] fd ";
    while (*h) b[n++] = *h++;
    char pth[32] = "/proc/self/fd/"; int k = 14;
    if (fd >= 100) pth[k++] = '0' + fd / 100;
    if (fd >= 10) pth[k++] = '0' + (fd / 10) % 10;
    pth[k++] = '0' + fd % 10; pth[k] = 0;
#ifdef SYS_readlinkat
    long l = sys4(SYS_readlinkat, -100, (long)pth, (long)(b + n), 300);
    if (l > 0) n += (int)l;
#endif
    h = " len=0x"; while (*h) b[n++] = *h++; mm_hex(b, &n, len);
    h = " off=0x"; while (*h) b[n++] = *h++; mm_hex(b, &n, (uint64_t)off);
    h = " fl=0x"; while (*h) b[n++] = *h++; mm_hex(b, &n, (uint64_t)flags);
    h = " pr=0x"; while (*h) b[n++] = *h++; mm_hex(b, &n, (uint64_t)prot);
    h = " -> 0x"; while (*h) b[n++] = *h++; mm_hex(b, &n, (uint64_t)r);
    b[n++] = '\n';
    sys3(SYS_write, 2, (long)b, n);
}

void *lsk_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) __asm__("_mmap");
void *lsk_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
#ifdef AG_VM_HOST_TEST
    extern uintptr_t ag_vm_test_mmap_caller(void);
    caller = ag_vm_test_mmap_caller();
#endif
    if (!addr && prot == (PROT_READ | PROT_WRITE) && flags == 0x1002 && fd == -1 && !offset) {
        if (caller == AG_TABLE_CTOR_MMAP_RETURN && len == AG_TABLE_INITIAL_SIZE && ag_table_cache_matches())
            return ag_table_mmap(len, 1);
        if (caller == AG_TABLE_GROW_MMAP_RETURN && len >= 4 * AG_TABLE_INITIAL_SIZE &&
            len <= AG_TABLE_MAX_SIZE && !(len & VM_PAGE_MASK) && ag_table_cache_matches())
            return ag_table_mmap(len, 0);
    }
    int lflags = 0;
    if (flags & 0x01) lflags |= MAP_SHARED;
    if (flags & 0x02) lflags |= MAP_PRIVATE;
    if (flags & 0x10) lflags |= MAP_FIXED;
    if (flags & 0x1000) lflags |= MAP_ANONYMOUS;

    if (addr == 0 && (lflags & MAP_ANONYMOUS)) {
        void *p = alloc_aligned_anywhere(len, 16384, prot);
        if (!p) {
            set_errno(12); /* ENOMEM */
            return (void *)-1;
        }
        return p;
    }

    /* Same 16 KiB rounding as the allocate side, so munmap below
     * unmaps exactly what was mapped here. */
    uint64_t rlen = VM_PAGE_ROUND_UP(len);
    if (!(lflags & MAP_FIXED)) {
        /* Linux would place a hint-less file mapping near 0x7f..., far above
         * the iOS user VA top. Reserve a slot inside the iOS range and map
         * the file over it. */
        void *slot = alloc_aligned_anywhere(rlen, 16384, PROT_NONE);
        if (slot) {
            void *r = sys_mmap(slot, rlen, prot, lflags | MAP_FIXED, fd, offset);
            mmap_trace(fd, len, offset, flags, prot, r);
            if ((uintptr_t)r < (uintptr_t)-4095) return r;
            vm_unmap(slot, rlen);
            set_errno(linux_to_darwin_errno((long)r));
            return (void *)-1;
        }
    }
    void *ret = sys_mmap(addr, rlen, prot, lflags, fd, offset);
    mmap_trace(fd, len, offset, flags, prot, ret);
    if ((uintptr_t)ret >= (uintptr_t)-4095) {
        set_errno(linux_to_darwin_errno((long)ret));
        return (void *)-1;
    }
    vm_note_mapped(ret, rlen);
    return ret;
}

void *lsk_mmap_m(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) __asm__("___mmap");
void *lsk_mmap_m(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    return lsk_mmap(addr, len, prot, flags, fd, offset);
}

/* POSIX munmap */
int lsk_munmap(void *addr, size_t len) __asm__("_munmap");
int lsk_munmap(void *addr, size_t len) {
    if (((uintptr_t)addr & VM_PAGE_MASK) || !len ||
        lsk_mach_vm_deallocate(0x103, (uintptr_t)addr, len) != KERN_SUCCESS) {
        set_errno(22); /* Darwin EINVAL */
        return -1;
    }
    return 0;
}

int lsk_munmap_m(void *addr, size_t len) __asm__("___munmap");
int lsk_munmap_m(void *addr, size_t len) {
    return lsk_munmap(addr, len);
}

/* POSIX mprotect */
int lsk_mprotect(void *addr, size_t len, int prot) __asm__("_mprotect");
int lsk_mprotect(void *addr, size_t len, int prot) {
    if ((uintptr_t)addr & VM_PAGE_MASK) {
        set_errno(22); /* Darwin EINVAL: unlike mach_vm_protect, start must be aligned */
        return -1;
    }
    if (prot & (VM_PROT_TRUSTED | VM_PROT_STRIP_READ)) {
        set_errno(45); /* Darwin ENOTSUP */
        return -1;
    }
    int kr = lsk_mach_vm_protect(0x103, (uintptr_t)addr, len, 0, prot & VM_PROT_ALL);
    if (kr == KERN_SUCCESS) return 0;
    if (kr == KERN_INVALID_ADDRESS) set_errno(12); /* ENOMEM */
    else if (kr == KERN_PROTECTION_FAILURE) set_errno(13); /* EACCES */
    else set_errno(22); /* EINVAL */
    return -1;
}

int lsk_mprotect_m(void *addr, size_t len, int prot) __asm__("___mprotect");
int lsk_mprotect_m(void *addr, size_t len, int prot) {
    return lsk_mprotect(addr, len, prot);
}

/* POSIX madvise */
int lsk_madvise(void *addr, size_t len, int advice) __asm__("_madvise");
int lsk_madvise(void *addr, size_t len, int advice) {
    uint64_t rlen = (len + 4095) & ~4095;
    /* Darwin and Linux advice numbers differ from 4 up: Darwin 8 (FREE_REUSE)
     * is Linux MADV_FREE and 9 (CAN_REUSE) is MADV_REMOVE. Translate. */
    int ladv;
    switch (advice) {
    case 0: case 1: case 2: case 3: ladv = advice; break;
    case 4:  /* Darwin MADV_DONTNEED keeps contents; Linux DONTNEED zeroes them. */
        return 0;
    case 5:  /* MADV_FREE */
    case 7:  /* MADV_FREE_REUSABLE */ ladv = 8; /* Linux MADV_FREE */ break;
    case 6: case 8: case 9: case 10: /* ZERO_WIRED, FREE_REUSE, CAN_REUSE, PAGEOUT */
        return 0;
    case 11: /* Darwin MADV_ZERO */
        if (len == 0) return 0;
        /* xzone skips bzero on success. Linux DONTNEED can expose file
         * contents instead of zeroes, and FREE can leave old bytes in place.
         * Report the unsupported operation so the caller clears the range. */
        set_errno(45); /* Darwin ENOTSUP */
        return -1;
    default:
        set_errno(22); /* EINVAL */
        return -1;
    }
    long ret = sys3(SYS_madvise, (long)addr, rlen, ladv);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

/* Both names export the same syscall entry in the pinned cache. */
int lsk_posix_madvise(void *addr, size_t len, int advice) __asm__("_posix_madvise");
int lsk_posix_madvise(void *addr, size_t len, int advice) {
    return lsk_madvise(addr, len, advice);
}

/* POSIX msync */
int lsk_msync(void *addr, size_t len, int flags) __asm__("_msync");
int lsk_msync(void *addr, size_t len, int flags) {
    /* Darwin MS_ASYNC 0x1, MS_INVALIDATE 0x2, MS_KILLPAGES 0x4, MS_DEACTIVATE 0x8,
     * MS_SYNC 0x10; Linux MS_SYNC is 4 (Darwin's 0x10 made every MS_SYNC call
     * EINVAL: MMKV in Discord). XNU syncs unless MS_ASYNC is set and rejects
     * MS_ASYNC|MS_SYNC and unknown bits; KILLPAGES/DEACTIVATE are only hints here. */
    if ((flags & ~0x1f) || (flags & 0x11) == 0x11) {
        set_errno(22 /* EINVAL */);
        return -1;
    }
    int lflags = ((flags & 0x1) ? 1 /* MS_ASYNC */ : 4 /* MS_SYNC */) | ((flags & 0x2) ? 2 : 0);
    uint64_t rlen = (len + 4095) & ~4095;
    long ret = sys3(SYS_msync, (long)addr, rlen, lflags);
    if (ret < 0) {
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_msync_m(void *addr, size_t len, int flags) __asm__("___msync");
int lsk_msync_m(void *addr, size_t len, int flags) {
    return lsk_msync(addr, len, flags);
}

/* POSIX mlock / munlock / mlockall / munlockall.
 * Secure text fields and crypto code call mlock/munlock frequently. Under
 * unprivileged Android RLIMIT_MEMLOCK, mlock can hit EPERM/ENOMEM; treat
 * permission/limit denials softly while still reporting EINVAL. */
int lsk_mlock(const void *addr, size_t len) __asm__("_mlock");
int lsk_mlock(const void *addr, size_t len) {
    if (len == 0) return 0;
    long ret = sys2(SYS_mlock, (long)addr, (long)len);
    if (ret < 0) {
        if (ret == -1 /* EPERM */ || ret == -12 /* ENOMEM */) return 0;
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_munlock(const void *addr, size_t len) __asm__("_munlock");
int lsk_munlock(const void *addr, size_t len) {
    if (len == 0) return 0;
    long ret = sys2(SYS_munlock, (long)addr, (long)len);
    if (ret < 0) {
        if (ret == -1 /* EPERM */) return 0;
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_mlockall(int flags) __asm__("_mlockall");
int lsk_mlockall(int flags) {
    long ret = sys1(SYS_mlockall, (long)flags);
    if (ret < 0) {
        if (ret == -1 /* EPERM */ || ret == -12 /* ENOMEM */) return 0;
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

int lsk_munlockall(void) __asm__("_munlockall");
int lsk_munlockall(void) {
    long ret = sys0(SYS_munlockall);
    if (ret < 0) {
        if (ret == -1 /* EPERM */) return 0;
        set_errno(linux_to_darwin_errno(ret));
        return -1;
    }
    return 0;
}

/* mach_vm_reclaim_* */
uint32_t lsk_mach_vm_reclaim_round_capacity(uint32_t num_entries) __asm__("_mach_vm_reclaim_round_capacity");
uint32_t lsk_mach_vm_reclaim_round_capacity(uint32_t num_entries) {
    if (num_entries > 0x7ffff8) return 0x7ffff8;
    uint64_t bytes = ((uint64_t)num_entries << 4) + 0x80;
    uint64_t mask = 0x3fff;
    bytes = (bytes + mask) & ~mask;
    bytes -= 0x80;
    uint64_t rounded = bytes >> 4;
    if ((bytes >> 36) != 0) return 0xffffffff;
    return (uint32_t)rounded;
}

int lsk_mach_vm_reclaim_ring_allocate(void *ring, uint32_t num_entries) __asm__("_mach_vm_reclaim_ring_allocate");
int lsk_mach_vm_reclaim_ring_allocate(void *ring, uint32_t num_entries) {
    (void)ring; (void)num_entries;
    return 46; /* KERN_NOT_SUPPORTED */
}

int lsk_mach_vm_reclaim_ring_resize(void *ring, uint32_t num_entries) __asm__("_mach_vm_reclaim_ring_resize");
int lsk_mach_vm_reclaim_ring_resize(void *ring, uint32_t num_entries) {
    (void)ring; (void)num_entries;
    return 46; /* KERN_NOT_SUPPORTED */
}

int lsk_mach_vm_reclaim_update_kernel_accounting(void *ring) __asm__("_mach_vm_reclaim_update_kernel_accounting");
int lsk_mach_vm_reclaim_update_kernel_accounting(void *ring) {
    (void)ring;
    return KERN_SUCCESS;
}

int lsk_mach_vm_reclaim_update_kernel_accounting_trap(void *ring) __asm__("_mach_vm_reclaim_update_kernel_accounting_trap");
int lsk_mach_vm_reclaim_update_kernel_accounting_trap(void *ring) {
    (void)ring;
    return KERN_SUCCESS;
}

/* POSIX mincore. Darwin reports one byte per 16 KiB page; Linux one per
 * 4 KiB host page, so the guest vec must never be handed to Linux (it would
 * be overrun 4x). Reduce each guest page's four host bytes into one. */
int lsk_mincore(void *addr, size_t len, char *vec) __asm__("_mincore");
int lsk_mincore(void *addr, size_t len, char *vec) {
    uint64_t lo = (uintptr_t)addr & ~VM_PAGE_MASK, end;
    if (__builtin_add_overflow((uintptr_t)addr, len, &end) || end > UINT64_MAX - VM_PAGE_MASK) {
        set_errno(12); /* ENOMEM */
        return -1;
    }
    uint64_t hi = VM_PAGE_ROUND_UP(end);
    unsigned char host[256];
    size_t out = 0;
    for (uint64_t p = lo; p < hi;) {
        uint64_t chunk = hi - p;
        if (chunk > sizeof(host) * 4096) chunk = sizeof(host) * 4096;
        long ret = sys3(SYS_mincore, (long)p, (long)chunk, (long)host);
        if (ret < 0) {
            set_errno(linux_to_darwin_errno(ret));
            return -1;
        }
        for (uint64_t off = 0; off < chunk; off += GUEST_PAGE_BYTES) {
            const unsigned char *h = host + off / 4096;
            vec[out++] = (char)((h[0] | h[1] | h[2] | h[3]) & 1); /* MINCORE_INCORE */
        }
        p += chunk;
    }
    return 0;
}

/* mach_vm_purgable_control */
int lsk_mach_vm_purgable_control(uint32_t target, uint64_t address, int control, int *state) __asm__("_mach_vm_purgable_control");
int lsk_mach_vm_purgable_control(uint32_t target, uint64_t address, int control, int *state) {
    (void)target;
    (void)address;
    (void)control;
    if (state) *state = 0;
    return KERN_SUCCESS;
}

int lsk_vm_purgable_control(uint32_t target, uintptr_t address, int control, int *state) __asm__("_vm_purgable_control");
int lsk_vm_purgable_control(uint32_t target, uintptr_t address, int control, int *state) {
    return lsk_mach_vm_purgable_control(target, address, control, state);
}

static int vm_copy_bytes(void *dst, const void *src, uint64_t size) {
#if defined(__aarch64__) && defined(__APPLE__)
    return lsk_copy_bytes(dst, src, (size_t)size) == 0;
#elif defined(SYS_process_vm_readv)
    struct { const void *base; size_t len; } local = { dst, (size_t)size }, remote = { src, (size_t)size };
    return sys6(SYS_process_vm_readv, sys0(SYS_getpid), (long)&local, 1, (long)&remote, 1, 0) == (long)size;
#else
    (void)dst; (void)src; (void)size;
    return 0;
#endif
}

/* XNU copies the whole source in before touching the destination, so a
 * fault leaves the destination unchanged. Touch one byte of every host page
 * first (rewriting a destination byte with its own value); only a racing
 * unmap can still fail the copy itself. */
static int vm_copy_probe(uint64_t a, uint64_t end, int write) {
    for (uint64_t p = a; p < end; p = (p | HOST_PAGE_MASK) + 1) {
        uint8_t b;
        if (!vm_copy_bytes(&b, (const void *)(uintptr_t)p, 1)) return 0;
        if (write && !vm_copy_bytes((void *)(uintptr_t)p, &b, 1)) return 0;
    }
    return 1;
}

static int vm_copy_fast(void *dst, const void *src, uint64_t size) {
    uint64_t s = (uintptr_t)src, d = (uintptr_t)dst;
    return vm_copy_probe(s, s + size, 0) && vm_copy_probe(d, d + size, 1) &&
           vm_copy_bytes(dst, src, size);
}

int lsk_vm_copy(uint32_t target_task, uint64_t source_address, uint64_t size, uint64_t dest_address) __asm__("_vm_copy");
int lsk_vm_copy(uint32_t target_task, uint64_t source_address, uint64_t size, uint64_t dest_address) {
    (void)target_task;
    if (!size) return KERN_SUCCESS;
    uint64_t src_end, dst_end;
    if (__builtin_add_overflow(source_address, size, &src_end) ||
        __builtin_add_overflow(dest_address, size, &dst_end)) return KERN_INVALID_ADDRESS;
    /* Common case (NSCopyMemoryPages): one fault-tolerant copy, no procfs
     * walk and no memfd. Overlapping ranges need the snapshot below, and any
     * fault falls through to it so XNU's error codes stay exact. */
    if ((src_end <= dest_address || dst_end <= source_address) &&
        vm_copy_fast((void *)(uintptr_t)dest_address, (const void *)(uintptr_t)source_address, size))
        return KERN_SUCCESS;
    int kr = vm_check_access(source_address, src_end, VM_PROT_READ, 0);
    if (kr == KERN_SUCCESS) kr = vm_check_access(dest_address, dst_end, VM_PROT_WRITE, 0);
    /* arm64 XNU's vm_map_copyin_select_strategy uses a kernel buffer up
     * through msg_ool_size_small (KHEAP_MAX_SIZE, 32 KiB). Its copyinmap
     * and copyout report EFAULT as INVALID_ADDRESS; the VM entry walk for
     * a larger copy distinguishes missing pages from disallowed access. */
    if (size <= 32768 && kr == KERN_PROTECTION_FAILURE) return KERN_INVALID_ADDRESS;
    if (kr != KERN_SUCCESS) return kr;

    /* Snapshot before overwrite, including when different VAs alias the
     * same object. Kernel uaccess also handles a racing unmap or a file
     * truncated past EOF: no guest pointer is dereferenced by the shim. */
    long fd = sys2(SYS_memfd_create, (long)"vm_copy", 1 /* MFD_CLOEXEC */);
    if (fd < 0) return fd == -38 /* ENOSYS */ ? KERN_NOT_SUPPORTED : KERN_RESOURCE_SHORTAGE;
    for (uint64_t off = 0; off < size;) {
        long n = sys4(SYS_pwrite64, fd, source_address + off, size - off, off);
        if (n == -4 /* EINTR */) continue;
        if (n <= 0) {
            kr = n == -14 /* EFAULT */ ? KERN_INVALID_ADDRESS : KERN_RESOURCE_SHORTAGE;
            break;
        }
        off += (uint64_t)n;
    }
    for (uint64_t off = 0; kr == KERN_SUCCESS && off < size;) {
        long n = sys3(SYS_read, fd, dest_address + off, size - off);
        if (n == -4 /* EINTR */) continue;
        if (n <= 0) {
            kr = n == -14 /* EFAULT */ ? KERN_INVALID_ADDRESS : KERN_FAILURE;
            break;
        }
        off += (uint64_t)n;
    }
    sys1(SYS_close, fd);
    return kr;
}

int lsk_mach_vm_copy(uint32_t target_task, uint64_t source_address, uint64_t size, uint64_t dest_address) __asm__("_mach_vm_copy");
int lsk_mach_vm_copy(uint32_t target_task, uint64_t source_address, uint64_t size, uint64_t dest_address) {
    return lsk_vm_copy(target_task, source_address, size, dest_address);
}

/* Standalone host fixtures which never read guest memory omit bsd_io.c. */
#ifdef __linux__
#pragma weak lsk_copy_bytes
#endif
int lsk_mach_vm_read_overwrite(uint32_t task, uint64_t address, uint64_t size,
                               uint64_t data, uint64_t *outsize) __asm__("_mach_vm_read_overwrite");
int lsk_mach_vm_read_overwrite(uint32_t task, uint64_t address, uint64_t size,
                               uint64_t data, uint64_t *outsize) {
    if (task != 0x103 || !outsize) return KERN_INVALID_ARGUMENT;
#ifdef __linux__
    if (!lsk_copy_bytes) return KERN_NOT_SUPPORTED;
#endif
    long rc = lsk_copy_bytes((void *)(uintptr_t)data, (const void *)(uintptr_t)address, size);
    uint64_t copied = rc ? 0 : size;
    if (lsk_copy_bytes(outsize, &copied, sizeof(copied)) || rc) return KERN_INVALID_ADDRESS;
    return KERN_SUCCESS;
}

int lsk_vm_read_overwrite(uint32_t task, uint64_t address, uint64_t size,
                          uint64_t data, uint64_t *outsize) __asm__("_vm_read_overwrite");
int lsk_vm_read_overwrite(uint32_t task, uint64_t address, uint64_t size,
                          uint64_t data, uint64_t *outsize) {
    return lsk_mach_vm_read_overwrite(task, address, size, data, outsize);
}

/* vm_read copies whole guest pages (Crashpad's ScopedVMRead truncates to
 * 16 KiB). Linux maps ELF segments and native allocations at 4 KiB, so a
 * guest page the process does own can contain unmapped host pages: the
 * loader's .data (dyld_all_image_infos) begins mid-page, and Crashpad
 * failed with "Unable to dyld_info.all_image_info_addr". Within a guest
 * page that has readable host pages, an unmapped host page reads as zeros,
 * as the rest of a partially used XNU page would. A mapped but unreadable
 * page (a guard) or a guest page with nothing readable still fails. dst is
 * a fresh zeroed allocation. */
static int vm_host_page_mapped(uint64_t page) {
    struct vm_vma v;
    int kr = vm_find_vma(page, 0, &v);
    if (kr == KERN_INVALID_ADDRESS) return 0; /* nothing at or above */
    return kr != KERN_SUCCESS || v.start <= page;
}

static int vm_read_sparse(uint64_t dst, uint64_t src, uint64_t size) {
    uint64_t end = src + size;
    for (uint64_t g = src & ~VM_PAGE_MASK; g < end; g += GUEST_PAGE_BYTES) {
        int readable = 0;
        for (uint64_t h = g; h < g + GUEST_PAGE_BYTES && h < end; h += HOST_PAGE_MASK + 1) {
            uint64_t lo = h < src ? src : h, hi = h + HOST_PAGE_MASK + 1 < end ? h + HOST_PAGE_MASK + 1 : end;
            if (lo >= hi) continue;
            if (!lsk_copy_bytes((void *)(uintptr_t)(dst + (lo - src)), (const void *)(uintptr_t)lo, hi - lo)) {
                readable = 1;
            } else {
                if (vm_host_page_mapped(h)) return 0;
                __builtin_memset((void *)(uintptr_t)(dst + (lo - src)), 0, hi - lo);
            }
        }
        if (!readable) return 0;
    }
    return 1;
}

int lsk_mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                     uint64_t *data, uint32_t *dataCnt) __asm__("_mach_vm_read");
int lsk_mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                     uint64_t *data, uint32_t *dataCnt) {
    if (task != 0x103 || !data || !dataCnt) return KERN_INVALID_ARGUMENT;
    if (size == 0) {
        uint64_t zero_addr = 0;
        uint32_t zero_cnt = 0;
#ifdef __linux__
        if (!lsk_copy_bytes) {
            *data = 0;
            *dataCnt = 0;
            return KERN_SUCCESS;
        }
#endif
        if (lsk_copy_bytes(data, &zero_addr, sizeof(zero_addr)) ||
            lsk_copy_bytes(dataCnt, &zero_cnt, sizeof(zero_cnt))) {
            return KERN_INVALID_ADDRESS;
        }
        return KERN_SUCCESS;
    }
    if (size > 0xffffffffULL) return KERN_INVALID_ARGUMENT;
#ifdef __linux__
    if (!lsk_copy_bytes) return KERN_NOT_SUPPORTED;
#endif
    uint64_t buf = 0;
    int kr = lsk_mach_vm_allocate(task, &buf, size, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS) return kr;
    long rc = lsk_copy_bytes((void *)(uintptr_t)buf, (const void *)(uintptr_t)address, (size_t)size);
    if (rc != 0 && vm_read_sparse(buf, address, size)) rc = 0;
    if (rc != 0) {
        lsk_mach_vm_deallocate(task, buf, size);
        return KERN_INVALID_ADDRESS;
    }
    uint32_t cnt = (uint32_t)size;
    if (lsk_copy_bytes(data, &buf, sizeof(buf)) ||
        lsk_copy_bytes(dataCnt, &cnt, sizeof(cnt))) {
        lsk_mach_vm_deallocate(task, buf, size);
        return KERN_INVALID_ADDRESS;
    }
    return KERN_SUCCESS;
}

int lsk_vm_read(uint32_t task, uint64_t address, uint64_t size,
                uint64_t *data, uint32_t *dataCnt) __asm__("_vm_read");
int lsk_vm_read(uint32_t task, uint64_t address, uint64_t size,
                uint64_t *data, uint32_t *dataCnt) {
    return lsk_mach_vm_read(task, address, size, data, dataCnt);
}

int lsk_kernelrpc_mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                               uint64_t *data, uint32_t *dataCnt) __asm__("__kernelrpc_mach_vm_read");
int lsk_kernelrpc_mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                               uint64_t *data, uint32_t *dataCnt) {
    return lsk_mach_vm_read(task, address, size, data, dataCnt);
}

int lsk_kernelrpc_vm_read(uint32_t task, uint64_t address, uint64_t size,
                          uint64_t *data, uint32_t *dataCnt) __asm__("__kernelrpc_vm_read");
int lsk_kernelrpc_vm_read(uint32_t task, uint64_t address, uint64_t size,
                          uint64_t *data, uint32_t *dataCnt) {
    return lsk_mach_vm_read(task, address, size, data, dataCnt);
}

/* Inspect the entire source before placing a destination. On a 4 KiB host,
 * copy=TRUE remaps can span contiguous VMAs with uniform protection; holes
 * always report KERN_INVALID_ADDRESS. copy=FALSE requires one shared VMA. */
static int remap_source(uint64_t addr, uint64_t end, int copy, int *prot, int *shared,
                        struct backing_remap *trace) {
    struct vm_maps_reader r;
    int kr = vm_open_maps(&r, 0);
    if (kr != KERN_SUCCESS) {
        if (trace) trace->src_map = "unknown";
        return kr;
    }
    struct vm_vma v;
    kr = vm_next_vma(&r, addr, &v);
    if (trace) trace->src_map = backing_kind(kr, addr, &v);
    if (kr != KERN_SUCCESS) {
        sys1(SYS_close, r.fd);
        return kr;
    }
    if (addr < v.start) {
        sys1(SYS_close, r.fd);
        return KERN_INVALID_ADDRESS;
    }
    int first_prot = v.prot;
    int first_shared = v.shared;
    uint64_t cur = v.end;
    while (cur < end) {
        kr = vm_next_vma(&r, cur, &v);
        if (kr != KERN_SUCCESS) {
            sys1(SYS_close, r.fd);
            return kr;
        }
        if (cur < v.start) {
            sys1(SYS_close, r.fd);
            return KERN_INVALID_ADDRESS;
        }
        if (!copy || v.prot != first_prot) {
            sys1(SYS_close, r.fd);
            return KERN_NOT_SUPPORTED;
        }
        cur = v.end;
    }
    sys1(SYS_close, r.fd);
    *prot = first_prot;
    *shared = first_shared;
    return KERN_SUCCESS;
}

/* grow_region has not published dst. Its new mapping is a single RW view
 * of the table memfd. Earlier MADV_DONTFORK calls may split the source;
 * verify the backing and byte offsets over the entire requested prefix.
 * The only change still needed is inheritance, on one destination VMA. */
static int remap_ag_table(uint64_t src, uint64_t dst, uint64_t length, struct backing_remap *trace) {
    struct vm_vma target;
    int kr = vm_find_vma(dst, 0, &target);
    if (kr != KERN_SUCCESS) return kr;
    if (target.start != dst || target.end - dst < length || target.offset ||
        !target.shared || !target.inode || target.prot != (VM_PROT_READ | VM_PROT_WRITE))
        return KERN_NOT_SUPPORTED;
    uint64_t off = 0;
    while (off < length) {
        struct vm_vma v;
        kr = vm_find_vma(src + off, 0, &v);
        if (!off && trace) trace->src_map = backing_kind(kr, src, &v);
        if (kr != KERN_SUCCESS) return kr;
        if (src + off < v.start) return KERN_INVALID_ADDRESS;
        if (!v.shared || v.device != target.device || v.inode != target.inode ||
            v.prot != target.prot || v.offset + (src + off - v.start) != off)
            return KERN_NOT_SUPPORTED;
        off = v.end - src;
    }
    return sys3(SYS_madvise, dst, length, 10 /* MADV_DONTFORK */) == 0 ? KERN_SUCCESS : KERN_FAILURE;
}

/* Linux's zero-old-size form duplicates a shareable VMA without moving
 * the source. FIXED is used only over a reservation owned by this call. */
static void *remap_shared_alias(uint64_t src, uint64_t size, void *slot) {
    int flags = 1 | 2; /* MREMAP_MAYMOVE | MREMAP_FIXED */
#ifdef SYS_mremap
    return (void *)sys5(SYS_mremap, src, 0, size, flags, slot);
#else
    /* The host-test shim has no mremap dispatch. */
    extern void *mremap(void *, size_t, size_t, int, ...);
    return mremap((void *)src, 0, size, flags, slot);
#endif
}

static int remap_mmap_at(void *slot, uint64_t size, int prot, int flags, int fd, int occupied) {
    void *p = sys_mmap(slot, size, prot, flags, fd, 0);
    if (p == slot) return KERN_SUCCESS;
    if ((uintptr_t)p < (uintptr_t)-4095) {
        /* Older kernels can treat NOREPLACE as a hint. */
        vm_unmap(p, size);
        return occupied;
    }
    if ((long)p == -17 /* EEXIST */) return occupied;
    if ((long)p == -1 || (long)p == -13 /* EPERM/EACCES */) return KERN_PROTECTION_FAILURE;
    return KERN_NO_SPACE;
}

static void vm_flush_icache(uint64_t start, uint64_t end) {
#if defined(__aarch64__)
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t dline = 4ULL << ((ctr >> 16) & 0xf);
    uint64_t iline = 4ULL << (ctr & 0xf);
    for (uint64_t a = start & ~(dline - 1); a < end; a += dline)
        __asm__ volatile("dc cvau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uint64_t a = start & ~(iline - 1); a < end; a += iline)
        __asm__ volatile("ic ivau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
#else
    (void)start;
    (void)end;
#endif
}

static int remap_local_impl(uint32_t target_task, uint64_t *target_address, uint64_t size,
                            uint64_t mask, int flags, uint32_t src_task, uint64_t src_address,
                            int copy, int *cur_protection, int *max_protection, int inheritance,
                            int requested_protections, uintptr_t caller, struct backing_remap *trace) {
    if (!target_address || !size || size > VM_USER_TOP || !src_address ||
        mask >= VM_USER_TOP || (mask & (mask + 1)) || inheritance < 0 || inheritance > 2)
        return KERN_INVALID_ARGUMENT;
    if (src_task != 0x103 || target_task != 0x103) return KERN_INVALID_ARGUMENT;
    if ((unsigned)flags & ~(0xff000000U | VM_FLAGS_ANYWHERE | VM_FLAGS_OVERWRITE)) return KERN_NOT_SUPPORTED;

    uint64_t rsize = VM_PAGE_ROUND_UP(size);
    uint64_t addr = *target_address;
    if (trace) {
        trace->dst = addr;
        trace->dst_known = 1;
    }
    int anywhere = flags & VM_FLAGS_ANYWHERE;
    /* On a 4 KiB Linux host, loader/DSC/mmap-backed source regions (such as
     * synthesized libobjc-trampolines.dylib when its preferred VA is occupied
     * by embedded app frameworks) can start on any 4 KiB host page boundary.
     * Destinations stay 16 KiB-aligned to preserve the guest-page invariant. */
    if ((src_address & HOST_PAGE_MASK) || src_address > UINT64_MAX - rsize) return KERN_INVALID_ADDRESS;
    if (!anywhere && (!addr || (addr & (mask | VM_PAGE_MASK)) || addr > UINT64_MAX - rsize))
        return KERN_INVALID_ADDRESS;
    if (!anywhere && addr < src_address + rsize && src_address < addr + rsize)
        return (flags & VM_FLAGS_OVERWRITE) ? KERN_NOT_SUPPORTED : KERN_NO_SPACE;

    if (caller == AG_TABLE_VM_REMAP_RETURN && flags == VM_FLAGS_OVERWRITE && !requested_protections &&
        !copy && !mask && inheritance == 2 && size == rsize &&
        __atomic_load_n(&ag_table_fd, __ATOMIC_ACQUIRE) >= 0) {
        int kr = remap_ag_table(src_address, addr, size, trace);
        if (kr != KERN_SUCCESS) return kr;
        if (trace) trace->mapped = addr;
        if (cur_protection) *cur_protection = VM_PROT_READ | VM_PROT_WRITE;
        if (max_protection) *max_protection = VM_PROT_READ | VM_PROT_WRITE;
        return KERN_SUCCESS;
    }

    int prot, shared;
    int kr = remap_source(src_address, src_address + rsize, copy, &prot, &shared, trace);
    if (kr != KERN_SUCCESS) return kr;
    /* The _new APIs take input protections. Never silently grant a higher
     * protection; changing the maximum needs Mach mapping metadata. */
    if (requested_protections && (!cur_protection || !max_protection ||
        *cur_protection != prot || *max_protection != prot)) return KERN_NOT_SUPPORTED;

    /* Only the one-step file mmap may replace an occupied target. Linux
     * MREMAP_FIXED can unmap its target even when the clone later fails.
     * MADV_DONTFORK likewise needs a second, fallible operation. */
    int overwrite = flags & VM_FLAGS_OVERWRITE;
    int occupied = overwrite ? KERN_NOT_SUPPORTED : KERN_NO_SPACE;
    void *slot = (void *)addr;
    int reserved = 0;
    if (anywhere) {
        slot = alloc_aligned_anywhere(rsize, mask + 1, PROT_NONE);
        if (!slot) return KERN_NO_SPACE;
        if ((uintptr_t)slot & (mask | VM_PAGE_MASK)) {
            vm_unmap(slot, rsize);
            return KERN_NO_SPACE;
        }
        reserved = 1;
    } else if (!copy) {
        kr = remap_mmap_at(slot, rsize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                           -1, occupied);
        if (trace) trace->reserve_kr = kr;
        if (kr != KERN_SUCCESS) return kr;
        reserved = 1;
    }

    if (copy) {
        int fd;
        kr = (prot & VM_PROT_READ) ? vm_snapshot_fd(src_address, rsize, rsize, 0, &fd) : KERN_PROTECTION_FAILURE;
        if (kr == KERN_SUCCESS) {
            int map_flags = inheritance == 0 ? MAP_SHARED : MAP_PRIVATE;
            map_flags |= reserved || (overwrite && inheritance != 2) ? MAP_FIXED : MAP_FIXED_NOREPLACE;
            kr = remap_mmap_at(slot, rsize, vm_prot_to_linux(prot), map_flags, fd, occupied);
            sys1(SYS_close, fd);
        }
    } else if (!shared || inheritance == 1 /* VM_INHERIT_COPY */) {
        /* A private source cannot be promoted by copying and replacing it:
         * that would lose racing stores and change its backing object. */
        kr = KERN_NOT_SUPPORTED;
    } else if (remap_shared_alias(src_address, rsize, slot) != slot) {
        kr = KERN_FAILURE;
    }
    if (kr != KERN_SUCCESS) {
        if (reserved) vm_unmap(slot, rsize);
        return kr;
    }
    if (inheritance == 2 || !copy) {
        int advice = inheritance == 2 ? 10 /* MADV_DONTFORK */ : 11 /* MADV_DOFORK */;
        if (sys3(SYS_madvise, slot, rsize, advice) < 0) {
            vm_unmap(slot, rsize);
            return KERN_FAILURE;
        }
    }
    if ((prot & (VM_PROT_READ | VM_PROT_EXECUTE)) == (VM_PROT_READ | VM_PROT_EXECUTE))
        vm_flush_icache((uint64_t)slot, (uint64_t)slot + rsize);
    if (trace) trace->mapped = (uint64_t)slot;
    if (!anywhere) vm_note_mapped(slot, rsize);
    *target_address = (uint64_t)slot;
    if (cur_protection) *cur_protection = prot;
    if (max_protection) *max_protection = prot;
    return KERN_SUCCESS;
}

static int remap_local(uint32_t target_task, uint64_t *target_address, uint64_t size,
                       uint64_t mask, int flags, uint32_t src_task, uint64_t src_address,
                       int copy, int *cur_protection, int *max_protection, int inheritance,
                       int requested_protections, uintptr_t caller) {
    static unsigned counts[2];
    unsigned ticket = backing_trace_claim(&counts[!copy && (flags & VM_FLAGS_OVERWRITE)]);
    struct backing_remap trace = {
        .mask = mask, .copy = copy, .inheritance = inheritance, .reserve_kr = -1, .src_map = "unknown",
    };
    int kr = remap_local_impl(target_task, target_address, size, mask, flags, src_task, src_address,
                              copy, cur_protection, max_protection, inheritance, requested_protections, caller,
                              ticket ? &trace : NULL);
    if (ticket)
        backing_trace(ticket, requested_protections ? "mach_vm_remap_new" : "mach_vm_remap", caller,
                      src_address, &size, flags, trace.src_map, &trace, kr);
    return kr;
}

int lsk_mach_vm_remap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask,
                      int flags, uint32_t src_task, uint64_t src_address, int copy, int *cur_protection,
                      int *max_protection, int inheritance) __asm__("_mach_vm_remap");
int lsk_mach_vm_remap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask,
                      int flags, uint32_t src_task, uint64_t src_address, int copy, int *cur_protection,
                      int *max_protection, int inheritance) {
    return remap_local(target_task, target_address, size, mask, flags, src_task, src_address,
                       copy, cur_protection, max_protection, inheritance, 0, (uintptr_t)__builtin_return_address(0));
}

int lsk_vm_remap(uint32_t target_task,
                 uintptr_t *target_address,
                 size_t size,
                 uintptr_t mask,
                 int flags,
                 uint32_t src_task,
                 uintptr_t src_address,
                 int copy,
                 int *cur_protection,
                 int *max_protection,
                 int inheritance) __asm__("_vm_remap");
int lsk_vm_remap(uint32_t target_task,
                 uintptr_t *target_address,
                 size_t size,
                 uintptr_t mask,
                 int flags,
                 uint32_t src_task,
                 uintptr_t src_address,
                 int copy,
                 int *cur_protection,
                 int *max_protection,
                 int inheritance) {
    if (!target_address) return KERN_INVALID_ARGUMENT;
    uint64_t a = *target_address;
    uintptr_t caller = (uintptr_t)__builtin_return_address(0);
#ifdef AG_VM_HOST_TEST
    extern uintptr_t ag_vm_test_remap_caller(void);
    caller = ag_vm_test_remap_caller();
#endif
    int ret = remap_local(target_task, &a, size, mask, flags, src_task, (uint64_t)src_address,
                          copy, cur_protection, max_protection, inheritance, 0, caller);
    if (ret == KERN_SUCCESS) *target_address = (uintptr_t)a;
    return ret;
}

int lsk_krpc_mach_vm_remap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask, int flags,
                           uint32_t src_task, uint64_t src_address, int copy, int *cur_protection, int *max_protection,
                           int inheritance) __asm__("__kernelrpc_mach_vm_remap");
int lsk_krpc_mach_vm_remap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask, int flags,
                           uint32_t src_task, uint64_t src_address, int copy, int *cur_protection, int *max_protection,
                           int inheritance) {
    return lsk_mach_vm_remap(target_task, target_address, size, mask, flags, src_task, src_address, copy, cur_protection, max_protection, inheritance);
}

int lsk_krpc_mach_vm_remap_trap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask, int flags,
                                uint32_t src_task, uint64_t src_address, int copy, int *cur_protection, int *max_protection,
                                int inheritance) __asm__("__kernelrpc_mach_vm_remap_trap");
int lsk_krpc_mach_vm_remap_trap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask, int flags,
                                uint32_t src_task, uint64_t src_address, int copy, int *cur_protection, int *max_protection,
                                int inheritance) {
    return lsk_mach_vm_remap(target_task, target_address, size, mask, flags, src_task, src_address, copy, cur_protection, max_protection, inheritance);
}

int lsk_krpc_vm_remap(uint32_t target_task, uintptr_t *target_address, size_t size, uintptr_t mask, int flags,
                      uint32_t src_task, uintptr_t src_address, int copy, int *cur_protection, int *max_protection,
                      int inheritance) __asm__("__kernelrpc_vm_remap");
int lsk_krpc_vm_remap(uint32_t target_task, uintptr_t *target_address, size_t size, uintptr_t mask, int flags,
                      uint32_t src_task, uintptr_t src_address, int copy, int *cur_protection, int *max_protection,
                      int inheritance) {
    return lsk_vm_remap(target_task, target_address, size, mask, flags, src_task, src_address, copy, cur_protection, max_protection, inheritance);
}

int lsk_vm_remap_new(uint32_t target_task, uintptr_t *target_address, size_t size, uintptr_t mask, int flags,
                     uint32_t src_task, uintptr_t src_address, int copy, int *cur_protection, int *max_protection,
                     int inheritance) __asm__("_vm_remap_new");
int lsk_vm_remap_new(uint32_t target_task, uintptr_t *target_address, size_t size, uintptr_t mask, int flags,
                     uint32_t src_task, uintptr_t src_address, int copy, int *cur_protection, int *max_protection,
                     int inheritance) {
    if (!target_address) return KERN_INVALID_ARGUMENT;
    uint64_t addr = *target_address;
    int kr = remap_local(target_task, &addr, size, mask, flags, src_task, src_address,
                         copy, cur_protection, max_protection, inheritance, 1, (uintptr_t)__builtin_return_address(0));
    if (kr == KERN_SUCCESS) *target_address = addr;
    return kr;
}

int lsk_mach_vm_remap_new(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask, int flags,
                          uint32_t src_task, uint64_t src_address, int copy, int *cur_protection, int *max_protection,
                          int inheritance) __asm__("_mach_vm_remap_new");
int lsk_mach_vm_remap_new(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask, int flags,
                          uint32_t src_task, uint64_t src_address, int copy, int *cur_protection, int *max_protection,
                          int inheritance) {
    return remap_local(target_task, target_address, size, mask, flags, src_task, src_address,
                       copy, cur_protection, max_protection, inheritance, 1, (uintptr_t)__builtin_return_address(0));
}
