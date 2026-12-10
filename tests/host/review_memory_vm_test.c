/* review_memory_vm_test.c - RED test for the anywhere-allocator in
 * libsystem_kernel/src/vm.c.
 *
 * iOS user VA ends at MACH_VM_MAX_ADDRESS 0xFC0000000; libmalloc xzone
 * traps on segments at or above 1<<36 and other iOS code (objc isa
 * shiftcls, WTF Packed pointers) assumes the 36-bit user range.
 * alloc_aligned_anywhere() keeps every placement in [0x500000000,
 * 0xFC0000000) only while its marching hint finds a free candidate within
 * 512 tries. The hint advances by size + 2 MiB on EVERY allocation and is
 * never moved back by deallocation, so after ~21k small allocations it
 * wraps to 0x500000000; if the first 512 candidates there are occupied
 * (long-lived early mappings), the fallback mmap()s with a plain hint and
 * Linux places the mapping top-down near the mmap base (0x7f.. on arm64
 * 39-bit VA): outside the iOS range, silently.
 *
 * Live evidence that the hint really crosses the whole range within one
 * session: build/092-live/all/run-1796661204-LMMMxTzI.log line 5300 shows a
 * malloc'd ObjC object at 0xf4553cc30 after 63 s (aidoku), followed by
 * objects back at 0xd3488fcf0.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

extern int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("_mach_vm_allocate");
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");

static int guest_errno;
void set_errno(int err) { guest_errno = err; }
int linux_to_darwin_errno(long e) { return e < 0 ? (int)-e : 0; }

#define VM_USER_TOP 0xFC0000000ULL
#define HINT_BASE   0x500000000ULL

extern int lsk_mincore_fn(void *addr, size_t len, char *vec) __asm__("_mincore");

/* V3: Darwin mincore() writes one status byte per 16 KiB page; Linux writes
 * one per 4 KiB page. Passing the guest vec straight to Linux overruns it 4x. */
static int test_mincore_vec_size(void) {
    void *p = mmap(NULL, 4 * 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *q = (char *)(((uintptr_t)p + 16383) & ~(uintptr_t)16383);
    if (p == MAP_FAILED) return 0;
    munmap(p, 4 * 16384);
    p = mmap(q, 3 * 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != q) return 0;
    memset(q, 1, 3 * 16384);
    struct { char vec[3]; char canary[13]; } buf;
    memset(&buf, 0x5a, sizeof(buf));
    int r = lsk_mincore_fn(q, 3 * 16384, buf.vec);
    int clobbered = 0;
    for (int i = 0; i < 13; i++) clobbered += buf.canary[i] != 0x5a;
    munmap(q, 3 * 16384);
    if (r != 0 || clobbered || !(buf.vec[0] & 1) || !(buf.vec[2] & 1)) {
        printf("FAIL: mincore(3 Darwin pages) rc=%d wrote %d bytes past the 3-byte vec "
               "(Linux 4 KiB granularity); vec=%02x %02x %02x\n", r, clobbered,
               (unsigned char)buf.vec[0], (unsigned char)buf.vec[1], (unsigned char)buf.vec[2]);
        return 1;
    }
    return 0;
}

/* Allocator contract after the P1-2 fix: freed ranges are reused and
 * coalesce, mask alignment holds, concurrent users never overlap, and a
 * full window fails instead of escaping above VM_USER_TOP. */
#include <pthread.h>
#include <errno.h>
extern int mach_vm_map(uint32_t, uint64_t *, uint64_t, uint64_t, int, uint32_t, uint64_t, int, int, int, int)
    __asm__("_mach_vm_map");
static int in_window(uint64_t a, uint64_t sz) { return a >= HINT_BASE && a + sz <= VM_USER_TOP; }

static void *churn(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    long bad = 0;
    for (int i = 0; i < 20000; i++) {
        uint64_t a = 0, sz = 0x4000ull << (i % 3);
        if (mach_vm_allocate(0x103, &a, sz, 1) != 0) { bad++; continue; }
        if (!in_window(a, sz)) bad++;
        uint64_t *w = (uint64_t *)(uintptr_t)a;
        for (uint64_t k = 0; k < sz / 8; k += 512) w[k] = id;
        for (volatile int y = 0; y < 50; y++) {}
        for (uint64_t k = 0; k < sz / 8; k += 512) if (w[k] != id) bad++;
        mach_vm_deallocate(0x103, a, sz);
    }
    return (void *)bad;
}

static int test_allocator_window(void *blk) {
    int failures = 0;
    /* Reuse: a freed range is handed out again. */
    uint64_t a = 0, b = 0, c = 0;
    mach_vm_allocate(0x103, &a, 0x4000, 1);
    mach_vm_deallocate(0x103, a, 0x4000);
    mach_vm_allocate(0x103, &b, 0x4000, 1);
    if (a != b) { printf("FAIL: freed 16 KiB at 0x%llx not reused (got 0x%llx)\n", (unsigned long long)a, (unsigned long long)b); failures++; }
    /* Coalescing: two adjacent frees make room for one 32 KiB block. */
    mach_vm_allocate(0x103, &c, 0x4000, 1);
    if (c != b + 0x4000) { printf("FAIL: first-fit neighbour 0x%llx not adjacent to 0x%llx\n", (unsigned long long)c, (unsigned long long)b); failures++; }
    uint64_t guard = 0;
    mach_vm_allocate(0x103, &guard, 0x4000, 1);
    mach_vm_deallocate(0x103, b, 0x4000);
    mach_vm_deallocate(0x103, c, 0x4000);
    uint64_t d = 0;
    mach_vm_allocate(0x103, &d, 0x8000, 1);
    if (d != b) { printf("FAIL: 32 KiB did not reuse the coalesced hole 0x%llx (got 0x%llx)\n", (unsigned long long)b, (unsigned long long)d); failures++; }
    mach_vm_deallocate(0x103, d, 0x8000);
    mach_vm_deallocate(0x103, guard, 0x4000);
    /* Alignment: a 4 MiB xzone-style segment with a 4 MiB mask. */
    uint64_t seg = 0;
    if (mach_vm_map(0x103, &seg, 4u << 20, (4u << 20) - 1, 1, 0, 0, 0, 3, 7, 1) != 0 ||
        (seg & ((4u << 20) - 1)) || !in_window(seg, 4u << 20)) {
        printf("FAIL: mach_vm_map(4 MiB, mask 4 MiB-1) -> 0x%llx\n", (unsigned long long)seg); failures++;
    }
    if (seg) mach_vm_deallocate(0x103, seg, 4u << 20);
    /* Concurrency: 8 threads, distinct live blocks never overlap. */
    pthread_t t[8];
    long bad = 0;
    for (uintptr_t i = 0; i < 8; i++) pthread_create(&t[i], NULL, churn, (void *)(i + 1));
    for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); bad += (long)r; }
    if (bad) { printf("FAIL: concurrent alloc/free saw %ld overlaps or out-of-window blocks\n", bad); failures++; }
    /* Exhaustion: fill every hole of the window behind the allocator's back. */
    enum { MAXR = 4096 };
    static uint64_t res[MAXR], ressz[MAXR];
    int nres = 0;
    for (uint64_t p = HINT_BASE; p < VM_USER_TOP && nres < MAXR;) {
        uint64_t sz = VM_USER_TOP - p;
        while (sz >= 0x4000) {
            void *q = mmap((void *)p, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
            if (q == (void *)p) { res[nres] = p; ressz[nres++] = sz; break; }
            if (q != MAP_FAILED) munmap(q, sz);
            sz = (sz / 2) & ~0x3fffull;
        }
        p += sz >= 0x4000 ? sz : 0x4000;
    }
    uint64_t x = 0;
    int kr = mach_vm_allocate(0x103, &x, 0x4000, 1);
    if (kr == 0) { printf("FAIL: full window still returned 0x%llx (kr 0)\n", (unsigned long long)x); failures++; mach_vm_deallocate(0x103, x, 0x4000); }
    else if (kr != 3 /* KERN_NO_SPACE */) { printf("FAIL: full window kr=%d, want KERN_NO_SPACE\n", kr); failures++; }
    /* A hole opened behind the allocator's back is found by the resync. */
    uint64_t hole = res[0] + 0x40000;
    munmap((void *)hole, 0x4000);
    x = 0;
    kr = mach_vm_allocate(0x103, &x, 0x4000, 1);
    if (kr != 0 || x != hole) { printf("FAIL: external hole 0x%llx not found after resync (kr %d, 0x%llx)\n", (unsigned long long)hole, kr, (unsigned long long)x); failures++; }
    if (kr == 0) mach_vm_deallocate(0x103, x, 0x4000);
    for (int i = 0; i < nres; i++) munmap((void *)res[i], ressz[i]);
    (void)blk;
    printf("allocator window: %d failures (%d reservations filled the window)\n", failures, nres);
    return failures;
}

int main(void) {
    int failures = test_mincore_vec_size();
    {
        /* Informational: Foundation's NSCopyMemoryPages (23G90 0x18117251c)
         * calls vm_copy for large NSData/NSMutableData copies. lsk_vm_copy
         * parses /proc/self/maps twice and round-trips through a memfd. */
        extern int lsk_vm_copy_fn(uint32_t, uint64_t, uint64_t, uint64_t) __asm__("_vm_copy");
        enum { VMAS = 2000, SZ = 256 << 10, REPS = 100 };
        static void *extra[VMAS];
        for (int i = 0; i < VMAS; i++) {
            uint64_t a = 0;
            mach_vm_allocate(0x103, &a, 0x4000, 1);
            extra[i] = (void *)(uintptr_t)a;
        }
        char *s = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char *d = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memset(s, 3, SZ);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < REPS; i++) lsk_vm_copy_fn(0x103, (uint64_t)(uintptr_t)s, SZ, (uint64_t)(uintptr_t)d);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double vm_us = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 1e3 / REPS;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int i = 0; i < REPS; i++) { memcpy(d, s, SZ); __asm__ volatile("" ::: "memory"); }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double mc_us = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / 1e3 / REPS;
        printf("INFO vm_copy(256 KiB) with %d extra VMAs: %.1f us/call vs memcpy %.1f us (%.0fx)\n",
               VMAS, vm_us, mc_us, mc_us > 0 ? vm_us / mc_us : 0);
        for (int i = 0; i < VMAS; i++) mach_vm_deallocate(0x103, (uint64_t)(uintptr_t)extra[i], 0x4000);
        munmap(s, SZ);
        munmap(d, SZ);
    }
    /* Long-lived early mappings at the bottom of the range (xzone segments,
     * dylib data, JSC/WebKit reservations made at launch). 16 MiB is enough
     * to exhaust the 512 x 16 KiB candidate scan after the wrap. */
    void *blk = mmap((void *)HINT_BASE, 16u << 20, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (blk != (void *)HINT_BASE) {
        printf("SKIP: cannot reserve 0x%llx on this host\n", (unsigned long long)HINT_BASE);
        return failures;
    }
    uint64_t prev = 0, first_out = 0;
    long wraps = 0, n = 0, out = 0;
    for (n = 0; n < 60000 && !out; n++) {
        uint64_t a = 0;
        if (mach_vm_allocate(0x103, &a, 0x4000, 1 /* ANYWHERE */) != 0) break;
        if (a < prev) wraps++;
        if (a < HINT_BASE || a + 0x4000 > VM_USER_TOP) { out++; first_out = a; }
        prev = a;
        mach_vm_deallocate(0x103, a, 0x4000);
    }
    printf("allocations=%ld wraps=%ld first_out_of_range=0x%llx\n", n, wraps,
           (unsigned long long)first_out);
    if (out) {
        printf("FAIL: mach_vm_allocate(ANYWHERE) returned 0x%llx outside the iOS user range "
               "[0x%llx, 0x%llx) after %ld alloc/free cycles of 16 KiB (live set never above 16 KiB)\n",
               (unsigned long long)first_out, (unsigned long long)HINT_BASE,
               (unsigned long long)VM_USER_TOP, n);
        failures++;
    }
    failures += test_allocator_window(blk);
    printf("review_memory_vm: %d failures\n", failures);
    return failures;
}
