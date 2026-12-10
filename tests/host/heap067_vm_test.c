/*
 * heap067_vm_test.c -- host test for the libsystem_kernel VM layer
 * (libsystem_kernel/src/vm.c), ioswine 067 lane 02 (VM aliasing /
 * early-free / zeroing audit).
 *
 * Question: does the VM layer alias, early-free, or zero live
 * memory? Four defects, all in vm.c, each with a RED gate below
 * (the check FAILS on the unpatched tree and PASSES with the fix):
 *
 *  D1. mach_vm_region fabricated bounds. Any address below
 *      0x100000000 got size 0x10000, anything else got 0x1000000
 *      (16 MiB), regardless of the actual mapping. A guest that
 *      sizes a deallocate from that answer unmaps up to 16 MiB,
 *      and an oversized munmap destroys neighbouring live mappings
 *      (a 16 KiB neighbour was unmapped by a 32 KiB munmap in the
 *      host probe). The basic-info query now uses the VMA containing
 *      or following the requested address. (test_vm_region_truthful)
 *  D2. mach_vm_remap must create a shared alias for copy=FALSE. A
 *      private snapshot is observable when either mapping is written.
 *      Fixed placement without OVERWRITE must preserve occupied pages.
 *  D3. vm_copy / mach_vm_copy copied blindly with no range
 *      validation, so a stale destination faulted inside our own
 *      loop. The fix checks access across both ranges and takes a
 *      snapshot before overwriting. (test_vm_copy_unmapped_dest)
 *  D4. Rounding inconsistency: allocate / deallocate / mmap /
 *      munmap rounded to the 16 KiB guest page, but mach_vm_protect
 *      / mprotect rounded to 4 KiB. Mach accepts byte ranges;
 *      BSD mprotect/munmap require a guest-page-aligned start.
 *      A host VMA boundary can split a guest page at a stack guard.
 *      (test_protect_rounding_16k, test_dealloc_round_down)
 *
 *  D5 (investigated, no defect). Base commit 0 maps Darwin
 *      MADV_FREE (5) and MADV_FREE_REUSABLE (7) to Linux MADV_FREE
 *      (8), so those pages are now really freed instead of failing
 *      EINVAL. No in-tree caller madvises a live region with 5/7,
 *      and Apple callers (libmalloc, AttributeGraph) use
 *      FREE_REUSABLE only for logically-dead pages, so the
 *      translation is correct in principle; a discard under phone
 *      memory pressure reads back as zero, which is the documented
 *      contract. test_madvise_free pins it: the range stays mapped
 *      and readable after the call. It also gates the host-shim
 *      dispatch (patch 02): on the base shim msync / mincore /
 *      madvise fall through to sim_sys6 and return -1, so the call
 *      fails there.
 *
 * RED check: the D1/D2/D3/D4 gates FAIL on the unpatched tree
 * (vm_region returns 0x1000000, remap writes do not propagate,
 * the fixed-target remap and the unmapped-dest vm_copy crash the
 * child, the mprotect leaves the second guest page writable, the
 * round-down deallocate leaves 0x4000 bytes mapped, madvise
 * returns -1). The vm_copy valid-dest check and the perms-at-base
 * check pass on the unpatched tree too; they pin the contract.
 *
 * The live-bytes probe reads /proc/self/maps and measures the
 * mapped bytes overlapping a specific [lo, hi) range
 * (mapped_bytes_in_range). It never assumes where the kernel
 * placed a mapping: under ASan the vm.c hint range is occupied by
 * ASan's own reservation, so the fallback path places mappings far
 * outside it, and a hint-range sum would read 0 vacuously. Every
 * check is range-targeted, so it is meaningful in both variants.
 * The two crash probes run in a forked child (run_in_child); a
 * child that dies by signal or exits non-zero reports the hole.
 */

#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "bsd_io.c" /* Exercise the same fault-safe copy entry as arm64e. */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* vm.c entry points, by their assembler symbols (vm.c defines them
 * with __asm__ labels, e.g. _mach_vm_allocate). */
extern int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("_mach_vm_allocate");
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");
extern int mach_vm_protect(uint32_t target, uint64_t address, uint64_t size, int set_maximum, int new_protection) __asm__("_mach_vm_protect");
extern int mach_vm_region(uint32_t target, uint64_t *address, uint64_t *size, int flavor,
                          int *info, uint32_t *infoCnt, uint32_t *object_name) __asm__("_mach_vm_region");
extern int mach_vm_remap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask,
                         int flags, uint32_t src_task, uint64_t src_address, int copy,
                         int *cur_protection, int *max_protection, int inheritance) __asm__("_mach_vm_remap");
extern int vm_copy_fn(uint32_t target_task, uint64_t source_address, uint64_t size, uint64_t dest_address) __asm__("_vm_copy");
typedef int read_overwrite_fn(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t *);
extern read_overwrite_fn vm_read_overwrite __asm__("_vm_read_overwrite");
extern read_overwrite_fn mach_vm_read_overwrite __asm__("_mach_vm_read_overwrite");
extern int mach_vm_read(uint32_t task, uint64_t address, uint64_t size,
                        uint64_t *data, uint32_t *dataCnt) __asm__("_mach_vm_read");
extern int vm_region_recurse_64(uint32_t target, uintptr_t *address, size_t *size, uint32_t *nesting_depth,
                                int *info, uint32_t *infoCnt) __asm__("_vm_region_recurse_64");
extern void *lsk_mmap_fn(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) __asm__("_mmap");
extern int lsk_munmap_fn(void *addr, size_t len) __asm__("_munmap");
extern int lsk_mprotect_fn(void *addr, size_t len, int prot) __asm__("_mprotect");
extern int lsk_madvise_fn(void *addr, size_t len, int advice) __asm__("_madvise");

/* errno.c is aarch64-only (tpidr_el0) and is not linked here; vm.c
 * only needs these two names for the mmap error path. */
static int guest_errno;
void set_errno(int err) { guest_errno = err; }
int linux_to_darwin_errno(long linux_err) {
    return linux_err < 0 ? (int)(-linux_err) : 0;
}

#define KERN_SUCCESS          0
#define KERN_INVALID_ADDRESS  1
#define KERN_PROTECTION_FAILURE 2
#define KERN_NO_SPACE         3
#define KERN_INVALID_ARGUMENT 4

#define VM_FLAGS_FIXED        0x0000
#define VM_FLAGS_ANYWHERE     0x0001
#define VM_FLAGS_OVERWRITE    0x4000

#define VM_PROT_READ          0x01
#define VM_PROT_WRITE         0x02
#define VM_PROT_EXECUTE       0x04

/* Darwin mmap flags, as translated by lsk_mmap. */
#define DARWIN_MAP_SHARED     0x01
#define DARWIN_MAP_PRIVATE    0x02
#define DARWIN_MAP_ANONYMOUS  0x1000

#define VM_REGION_BASIC_INFO_64       9
#define VM_REGION_BASIC_INFO_COUNT_64 9

/* Mapped bytes overlapping [lo, hi), from /proc/self/maps. */
static uint64_t mapped_bytes_in_range(uint64_t lo, uint64_t hi) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uint64_t total = 0;
    while (fgets(line, sizeof(line), f)) {
        uint64_t start = 0, end = 0;
        if (sscanf(line, "%llx-%llx", (unsigned long long *)&start,
                   (unsigned long long *)&end) != 2) {
            continue;
        }
        uint64_t olo = start > lo ? start : lo;
        uint64_t ohi = end < hi ? end : hi;
        if (ohi > olo) total += (ohi - olo);
    }
    fclose(f);
    return total;
}

/* Protection string (e.g. "rw-p") of the VMA containing addr, or 0
 * when addr is not in any mapping. */
static int perms_at(uint64_t addr, char *out, size_t outsz) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        uint64_t start = 0, end = 0;
        char perms[8] = { 0 };
        if (sscanf(line, "%llx-%llx %7s", (unsigned long long *)&start,
                   (unsigned long long *)&end, perms) != 3) {
            continue;
        }
        if (addr >= start && addr < end) {
            strncpy(out, perms, outsz - 1);
            out[outsz - 1] = '\0';
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

/* Run fn in a forked child. Returns 1 when the child exits 0, 0
 * when it dies by signal, exits non-zero, or fork/wait fails. The
 * child redirects stderr to /dev/null so a crash report does not
 * pollute the test output. */
static int run_in_child(int (*fn)(void)) {
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        freopen("/dev/null", "w", stderr);
        _exit(fn());
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 0;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 1 : 0;
}

static void test_vm_region_truthful(void) {
    uint64_t a = 0;
    int kr = mach_vm_allocate(0x103, &a, 0x10000, VM_FLAGS_ANYWHERE);
    CHECK(kr == KERN_SUCCESS);
    if (!a) return;
    /* Give the middle VMA unambiguous boundaries, even when adjacent
     * allocations happened to be merged by Linux. */
    CHECK(mprotect((void *)(a + 0x4000), 0x8000, PROT_READ) == 0);
    int info[VM_REGION_BASIC_INFO_COUNT_64 + 1] = {0};
    info[9] = 0x12345678;
    uint32_t count = 10, obj = 123;
    uint64_t query = a + 0x8001, size = 0;
    CHECK(mach_vm_region(0x103, &query, &size, VM_REGION_BASIC_INFO_64, info, &count, &obj) == KERN_SUCCESS);
    CHECK(query == a + 0x4000 && size == 0x8000);
    CHECK(info[0] == VM_PROT_READ && (info[1] & VM_PROT_WRITE));
    CHECK(count == VM_REGION_BASIC_INFO_COUNT_64 && info[9] == 0x12345678 && obj == 0);

    CHECK(mach_vm_deallocate(0x103, a + 0x4000, 0x4000) == KERN_SUCCESS);
    query = a + 0x4000;
    CHECK(mach_vm_region(0x103, &query, &size, VM_REGION_BASIC_INFO_64, info, &count, &obj) == KERN_SUCCESS);
    CHECK(query == a + 0x8000 && size == 0x4000);
    query = UINT64_MAX;
    CHECK(mach_vm_region(0x103, &query, &size, VM_REGION_BASIC_INFO_64, info, &count, &obj) == KERN_INVALID_ADDRESS);
    query = a;
    CHECK(mach_vm_region(0x103, &query, &size, 0, info, &count, &obj) == KERN_INVALID_ARGUMENT);
    count = 8;
    info[8] = 0x76543210;
    CHECK(mach_vm_region(0x103, &query, &size, VM_REGION_BASIC_INFO_64, info, &count, &obj) == KERN_INVALID_ARGUMENT);
    CHECK(info[8] == 0x76543210);
    mach_vm_deallocate(0x103, a, 0x10000);

    /* Native file VMA never allocated by vm.c. In Darwin's packed
     * basic-info ABI the 64-bit file offset starts at word 5. */
    int fd = open("/proc/self/exe", O_RDONLY);
    CHECK(fd >= 0);
    if (fd < 0) return;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    void *file = mmap(NULL, page, PROT_READ, MAP_SHARED, fd, (off_t)page);
    close(fd);
    CHECK(file != MAP_FAILED);
    if (file == MAP_FAILED) return;
    count = VM_REGION_BASIC_INFO_COUNT_64;
    query = (uintptr_t)file + 1;
    CHECK(mach_vm_region(0x103, &query, &size, 10 /* legacy converts to 64 */, info, &count, &obj) == KERN_SUCCESS);
    uint64_t offset;
    memcpy(&offset, &info[5], sizeof(offset));
    CHECK(query == (uintptr_t)file && size == page && offset == page);
    CHECK(info[0] == VM_PROT_READ && !(info[1] & VM_PROT_WRITE) && info[3] == 1);
    munmap(file, page);
}

static void test_remap_copy_false_aliases(void) {
    int fd = memfd_create("shared-remap-test", MFD_CLOEXEC);
    CHECK(fd >= 0);
    if (fd < 0) return;
    int rc = ftruncate(fd, 0x8000);
    CHECK(rc == 0);
    if (rc != 0) { close(fd); return; }
    volatile uint8_t *src = lsk_mmap_fn(NULL, 0x8000, VM_PROT_READ | VM_PROT_WRITE,
                                        DARWIN_MAP_SHARED, fd, 0);
    close(fd);
    CHECK(src != (void *)-1);
    if (src == (void *)-1) return;
    src[0] = 0x5a;
    src[0x7fff] = 0xa5;

    /* Duplicate the second guest page. The mapping retains the file
     * offset and both writes propagate even after the fd was closed. */
    uint64_t tgt = 0;
    int cur = -1, max = -1;
    int kr = mach_vm_remap(0x103, &tgt, 0x4000, 0, VM_FLAGS_ANYWHERE,
                           0x103, (uint64_t)src + 0x4000, 0, &cur, &max, 0);
    CHECK(kr == KERN_SUCCESS);
    if (kr == KERN_SUCCESS) {
        volatile uint8_t *alias = (volatile uint8_t *)tgt;
        CHECK(cur == (VM_PROT_READ | VM_PROT_WRITE) && max == cur);
        CHECK(tgt != (uint64_t)src + 0x4000);
        CHECK(alias[0x3fff] == 0xa5);
        alias[0] = 0x3c;
        CHECK(src[0x4000] == 0x3c && src[0] == 0x5a);
        src[0x7fff] = 0xb6;
        CHECK(alias[0x3fff] == 0xb6);
        mach_vm_deallocate(0x103, tgt, 0x4000);
        CHECK(src[0x7fff] == 0xb6);

        /* The same free address can hold a fixed, read-only alias. */
        uint64_t fixed = tgt;
        CHECK(mach_vm_protect(0x103, (uint64_t)src + 0x4000, 0x4000, 0, VM_PROT_READ) == KERN_SUCCESS);
        kr = mach_vm_remap(0x103, &tgt, 0x4000, 0, VM_FLAGS_FIXED,
                           0x103, (uint64_t)src + 0x4000, 0, &cur, &max, 2);
        CHECK(kr == KERN_SUCCESS);
        if (kr == KERN_SUCCESS) {
            char perms[8];
            CHECK(tgt == fixed && cur == VM_PROT_READ && max == cur);
            CHECK(perms_at(tgt, perms, sizeof(perms)) && strcmp(perms, "r--s") == 0);
            CHECK(*(volatile uint8_t *)(tgt + 0x3fff) == 0xb6);
            mach_vm_deallocate(0x103, tgt, 0x4000);
        }
    }
    lsk_munmap_fn((void *)src, 0x8000);
}

/* Child probe: remap onto a free FIXED address. On the unpatched
 * tree the target is unmapped, so the copy loop faults inside our
 * own code and the child dies by signal. */
static int probe_remap_fixed_unmapped(void) {
    uint64_t src = 0;
    int kr = mach_vm_allocate(0x103, &src, 0x4000, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS || !src) return 1;
    *(volatile uint8_t *)src = 0x5a;
    *(volatile uint8_t *)(src + 0x3fff) = 0xa5;

    /* A free address: allocate then free a scratch region. */
    uint64_t scratch = 0;
    kr = mach_vm_allocate(0x103, &scratch, 0x4000, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS || !scratch) return 1;
    *(volatile uint8_t *)scratch = 0xbb;
    uint64_t tgt = scratch;
    int cur = -1, max = -1;
    kr = mach_vm_remap(0x103, &tgt, 0x4000, 0, VM_FLAGS_FIXED,
                       0x103, src, 1, &cur, &max, 1);
    if (kr != KERN_NO_SPACE || tgt != scratch || *(volatile uint8_t *)scratch != 0xbb ||
        cur != -1 || max != -1) return 1;
    kr = mach_vm_deallocate(0x103, scratch, 0x4000);
    if (kr != KERN_SUCCESS) return 1;

    kr = mach_vm_remap(0x103, &tgt, 0x4000, 0, VM_FLAGS_FIXED,
                       0x103, src, 1, NULL, NULL, 1);
    if (kr != KERN_SUCCESS) return 1;
    if (tgt != scratch) return 1;
    if (*(volatile uint8_t *)tgt != 0x5a) return 1;
    if (*(volatile uint8_t *)(tgt + 0x3fff) != 0xa5) return 1;
    /* copy == TRUE: later writes in either direction are independent. */
    *(volatile uint8_t *)tgt = 0xbc;
    *(volatile uint8_t *)(src + 0x3fff) = 0xcb;
    if (*(volatile uint8_t *)src != 0x5a || *(volatile uint8_t *)(tgt + 0x3fff) != 0xa5) return 1;

    if (mach_vm_protect(0x103, src, 0x4000, 0, 0) != KERN_SUCCESS) return 1;
    kr = mach_vm_remap(0x103, &tgt, 0x4000, 0, VM_FLAGS_OVERWRITE,
                       0x103, src, 1, &cur, &max, 1);
    if (kr != KERN_PROTECTION_FAILURE || *(volatile uint8_t *)tgt != 0xbc || cur != -1 || max != -1) return 1;
    if (mach_vm_protect(0x103, src, 0x4000, 0, VM_PROT_READ) != KERN_SUCCESS) return 1;
    kr = mach_vm_remap(0x103, &tgt, 0x4000, 0, VM_FLAGS_OVERWRITE,
                       0x103, src, 1, &cur, &max, 1);
    char perms[8];
    if (kr != KERN_SUCCESS || tgt != scratch || cur != VM_PROT_READ || max != cur ||
        !perms_at(tgt, perms, sizeof(perms)) || strncmp(perms, "r--", 3) ||
        *(volatile uint8_t *)tgt != 0x5a) return 1;
    mach_vm_deallocate(0x103, tgt, 0x4000);
    mach_vm_deallocate(0x103, src, 0x4000);
    return 0;
}

static void test_remap_fixed_unmapped(void) {
    CHECK(run_in_child(probe_remap_fixed_unmapped) == 1);
}

/* Child probe: vm_copy to an unmapped destination. On the unpatched
 * tree the byte loop faults inside our own code and the child dies
 * by signal; with the fix it returns KERN_INVALID_ADDRESS. */
static int probe_vm_copy_unmapped_dest(void) {
    uint64_t src = 0;
    int kr = mach_vm_allocate(0x103, &src, 0x4000, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS || !src) return 1;
    *(volatile uint8_t *)src = 0x5a;

    uint64_t scratch = 0;
    kr = mach_vm_allocate(0x103, &scratch, 0x4000, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS || !scratch) return 1;
    kr = mach_vm_deallocate(0x103, scratch, 0x4000);
    if (kr != KERN_SUCCESS) return 1;

    kr = vm_copy_fn(0x103, src, 0x4000, scratch);
    if (kr != KERN_INVALID_ADDRESS) return 1;
    /* The source is untouched and the destination is still unmapped. */
    if (*(volatile uint8_t *)src != 0x5a) return 1;
    if (mapped_bytes_in_range(scratch, scratch + 0x4000) != 0) return 1;
    mach_vm_deallocate(0x103, src, 0x4000);
    return 0;
}

static void test_read_overwrite(read_overwrite_fn *read_fn) {
    uint64_t src = 0, out = 99;
    uint8_t dst[6] = {0, 0, 0, 0, 0, 99};
    assert(mach_vm_allocate(0x103, &src, 0x8000, VM_FLAGS_ANYWHERE) == 0);
    memcpy((void *)(src + 1), "abcde", 5);
    CHECK(read_fn(0x103, src + 1, 5, (uintptr_t)dst, &out) == 0);
    CHECK(out == 5 && !memcmp(dst, "abcde", 5) && dst[5] == 99);
    CHECK(read_fn(0x103, 0, 0, 0, &out) == 0 && out == 0);
    CHECK(read_fn(0, src, 1, (uintptr_t)dst, &out) == KERN_INVALID_ARGUMENT);
    CHECK(read_fn(0x103, src, 1, (uintptr_t)dst, NULL) == KERN_INVALID_ARGUMENT);
    assert(mprotect((void *)(src + 0x4000), 0x4000, PROT_NONE) == 0);
    CHECK(read_fn(0x103, src + 0x4000, 1, (uintptr_t)dst, &out) == KERN_INVALID_ADDRESS && out == 0);
    CHECK(read_fn(0x103, src + 0x3ffe, 4, (uintptr_t)dst, &out) == KERN_INVALID_ADDRESS && out == 0);
    CHECK(read_fn(0x103, src, 1, src + 0x4000, &out) == KERN_INVALID_ADDRESS);
    CHECK(read_fn(0x103, src, 1, (uintptr_t)dst, (void *)(src + 0x4000)) == KERN_INVALID_ADDRESS);
    assert(mach_vm_deallocate(0x103, src, 0x8000) == 0);
    CHECK(read_fn(0x103, src, 1, (uintptr_t)dst, &out) == KERN_INVALID_ADDRESS && out == 0);
    CHECK(read_fn(0x103, UINT64_MAX, 2, (uintptr_t)dst, &out) == KERN_INVALID_ADDRESS);
}

static void test_vm_copy_unmapped_dest(void) {
    CHECK(run_in_child(probe_vm_copy_unmapped_dest) == 1);

    /* Positive control: a valid destination copies and succeeds. */
    uint64_t src = 0, dst = 0;
    int kr = mach_vm_allocate(0x103, &src, 0x4000, VM_FLAGS_ANYWHERE);
    CHECK(kr == KERN_SUCCESS);
    kr = mach_vm_allocate(0x103, &dst, 0x4000, VM_FLAGS_ANYWHERE);
    CHECK(kr == KERN_SUCCESS);
    if (!src || !dst) {
        if (src) mach_vm_deallocate(0x103, src, 0x4000);
        if (dst) mach_vm_deallocate(0x103, dst, 0x4000);
        return;
    }
    *(volatile uint8_t *)src = 0x5a;
    *(volatile uint8_t *)(src + 0x3fff) = 0xa5;
    kr = vm_copy_fn(0x103, src, 0x4000, dst);
    CHECK(kr == KERN_SUCCESS);
    CHECK(*(volatile uint8_t *)dst == 0x5a);
    CHECK(*(volatile uint8_t *)(dst + 0x3fff) == 0xa5);
    memcpy((void *)src, "abcdefgh", 8);
    CHECK(vm_copy_fn(0x103, src, 6, src + 2) == KERN_SUCCESS);
    CHECK(memcmp((void *)src, "ababcdef", 8) == 0);
    CHECK(vm_copy_fn(0x103, src, 0, UINT64_MAX) == KERN_SUCCESS);
    CHECK(vm_copy_fn(0x103, UINT64_MAX, 2, dst) == KERN_INVALID_ADDRESS);
    CHECK(mprotect((void *)dst, 0x4000, PROT_READ) == 0);
    CHECK(vm_copy_fn(0x103, src, 0x4000, dst) == KERN_INVALID_ADDRESS);
    CHECK(*(volatile uint8_t *)dst == 0x5a);
    mach_vm_deallocate(0x103, src, 0x4000);
    mach_vm_deallocate(0x103, dst, 0x4000);

    /* Large VM copies traverse entries. A protection failure after a
     * writable prefix must not overwrite that prefix. */
    uint64_t region = 0;
    CHECK(mach_vm_allocate(0x103, &region, 0x18000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!region) return;
    dst = region + 0xc000;
    *(uint8_t *)region = 0x5a;
    CHECK(mprotect((void *)(dst + 0x8000), 0x4000, PROT_NONE) == 0);
    CHECK(vm_copy_fn(0x103, region, 0xc000, dst) == KERN_PROTECTION_FAILURE);
    CHECK(*(uint8_t *)dst == 0);
    CHECK(mach_vm_deallocate(0x103, dst + 0x8000, 0x4000) == KERN_SUCCESS);
    CHECK(vm_copy_fn(0x103, region, 0xc000, dst) == KERN_INVALID_ADDRESS);
    CHECK(*(uint8_t *)dst == 0);
    mach_vm_deallocate(0x103, region, 0x14000);
}

static void test_protect_rounding_16k(void) {
    uint64_t a = 0;
    int kr = mach_vm_allocate(0x103, &a, 0x8000, VM_FLAGS_ANYWHERE);
    CHECK(kr == KERN_SUCCESS);
    CHECK(a != 0);
    if (!a) return;
    *(volatile uint8_t *)a = 0x5a;

    /* Protect 0x5000 bytes read-only. With 16 KiB rounding the whole
     * second guest page (up to a + 0x8000) is read-only; with the
     * old 4 KiB rounding only [a, a + 0x5000) is, and a + 0x6000
     * stays writable. */
    int rc = lsk_mprotect_fn((void *)a, 0x5000, VM_PROT_READ);
    CHECK(rc == 0);
    char perms[8] = { 0 };
    CHECK(perms_at(a, perms, sizeof(perms)) == 1);
    CHECK(strchr(perms, 'w') == NULL);
    memset(perms, 0, sizeof(perms));
    CHECK(perms_at(a + 0x6000, perms, sizeof(perms)) == 1);
    printf("protect 0x5000: perms at a+0x6000 are %s (want no w)\n", perms);
    CHECK(strchr(perms, 'w') == NULL);

    rc = lsk_mprotect_fn((void *)a, 0x8000, VM_PROT_READ | VM_PROT_WRITE);
    CHECK(rc == 0);
    memset(perms, 0, sizeof(perms));
    CHECK(perms_at(a + 0x6000, perms, sizeof(perms)) == 1);
    CHECK(strchr(perms, 'w') != NULL);

    CHECK(lsk_mprotect_fn((void *)(a + 0x1000), 1, VM_PROT_READ) == -1 && guest_errno == 22);
    CHECK(lsk_munmap_fn((void *)(a + 0x1000), 1) == -1 && guest_errno == 22);
    CHECK(mach_vm_protect(0x103, a + 0x3fff, 2, 0, VM_PROT_READ) == KERN_SUCCESS);
    CHECK(perms_at(a, perms, sizeof(perms)) && !strchr(perms, 'w'));
    CHECK(perms_at(a + 0x7fff, perms, sizeof(perms)) && !strchr(perms, 'w'));
    CHECK(mach_vm_deallocate(0x103, UINT64_MAX, 2) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_protect(0x103, UINT64_MAX, 2, 0, VM_PROT_READ) == KERN_INVALID_ARGUMENT);
    mach_vm_deallocate(0x103, a, 0x8000);
    CHECK(mach_vm_protect(0x103, a, 0x8000, 0, VM_PROT_READ) == KERN_INVALID_ADDRESS);
}

/* Synthetic mapping_with_slide header, same private file mapping and
 * preferred VA as loader/dsc.c. No Apple binary is needed. */
static void test_cache_maximum(void) {
    const uint64_t page = 0x4000, base = 0x2b0df8000, length = 67 * page;
    const uint64_t config = base + page; /* 23G90 JSC's 0x2b0dfc000 */
    char dir[] = "./heap067-cache-XXXXXX";
    if (!mkdtemp(dir)) { CHECK(0); return; }
    char path[128];
    snprintf(path, sizeof(path), "%s/dyld_shared_cache_arm64e.01", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    if (fd < 0) { rmdir(dir); return; }
    char header[0x238] = "dyld_v1  arm64e";
    uint32_t table[] = {0x200, 1};
    uint32_t rights[] = {VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ};
    memcpy(header + 0x138, table, sizeof(table));
    memcpy(header + 0x200, &base, sizeof(base));
    memcpy(header + 0x208, &length, sizeof(length));
    memcpy(header + 0x230, rights, sizeof(rights));
    CHECK(ftruncate(fd, (off_t)length) == 0);
    CHECK(write(fd, header, sizeof(header)) == (ssize_t)sizeof(header));
    void *map = mmap((void *)base, length, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 0);
    if (map == MAP_FAILED && errno == EEXIST) {
        /* ASan reserves the cache VA as part of its shadow gap. Never
         * replace a pre-existing mapping to run this test. */
        printf("SKIP cache maximum: pinned VA occupied\n");
        goto out;
    }
    CHECK(map == (void *)base);
    if (map == MAP_FAILED) goto out;
    if (map != (void *)base) { munmap(map, length); goto out; }

    CHECK(mach_vm_protect(0x103, config, page, 1, VM_PROT_EXECUTE) == KERN_PROTECTION_FAILURE);
    CHECK(mach_vm_protect(0x103, config, page, 1, VM_PROT_READ) == KERN_SUCCESS);
    uint64_t query = config + 17, size = 0, offset;
    int info[VM_REGION_BASIC_INFO_COUNT_64];
    uint32_t count = VM_REGION_BASIC_INFO_COUNT_64;
    CHECK(mach_vm_region(0x103, &query, &size, VM_REGION_BASIC_INFO_64, info, &count, NULL) == KERN_SUCCESS);
    memcpy(&offset, &info[5], sizeof(offset));
    CHECK(query == config && size == page && offset == page);
    CHECK(info[0] == VM_PROT_READ && info[1] == VM_PROT_READ);
    query = base;
    CHECK(mach_vm_region(0x103, &query, &size, VM_REGION_BASIC_INFO_64, info, &count, NULL) == KERN_SUCCESS);
    CHECK(query == base && size == page && (info[1] & VM_PROT_WRITE));

    CHECK(mach_vm_protect(0x103, config, page, 1, rights[0]) == KERN_PROTECTION_FAILURE);
    CHECK(mach_vm_protect(0x103, base, 2 * page, 0, rights[0]) == KERN_PROTECTION_FAILURE);
    CHECK(lsk_mprotect_fn((void *)config, page, rights[0]) == -1 && guest_errno == 13);
    CHECK(mach_vm_protect(0x103, config, page, 0, PROT_NONE) == KERN_SUCCESS);
    CHECK(mach_vm_protect(0x103, config, page, 1, VM_PROT_READ) == KERN_SUCCESS);
    char perms[8];
    CHECK(perms_at(config, perms, sizeof(perms)) && perms[0] == '-'); /* no implicit grant */
    CHECK(mach_vm_protect(0x103, config, page, 0, VM_PROT_READ) == KERN_SUCCESS);
    CHECK(mach_vm_protect(0x103, config, page, 1, PROT_NONE) == KERN_SUCCESS);
    CHECK(perms_at(config, perms, sizeof(perms)) && perms[0] == '-');
    CHECK(mach_vm_protect(0x103, config, page, 0, VM_PROT_READ) == KERN_PROTECTION_FAILURE);

    /* The table fills before changing the overflowing request's VMA. */
    int kr = KERN_SUCCESS;
    for (uint64_t i = 2; i <= 64 && kr == KERN_SUCCESS; i++)
        kr = mach_vm_protect(0x103, base + i * page, page, 1, VM_PROT_READ);
    CHECK(kr == KERN_SUCCESS);
    CHECK(mach_vm_protect(0x103, base + 65 * page, page, 1, PROT_NONE) == 6 /* RESOURCE_SHORTAGE */);
    CHECK(perms_at(base + 65 * page, perms, sizeof(perms)) && perms[0] == 'r');

    /* A replacement with unrelated backing must not inherit an old cap. */
    CHECK(munmap((void *)config, page) == 0);
    map = mmap((void *)config, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(map == (void *)config);
    if (map == (void *)config) {
        CHECK(mach_vm_protect(0x103, config, page, 0, rights[0]) == KERN_SUCCESS);
        CHECK(mach_vm_protect(0x103, config, page, 1, VM_PROT_READ) == KERN_SUCCESS);
        CHECK(mach_vm_protect(0x103, config, page, 0, rights[0]) == KERN_PROTECTION_FAILURE);
    }
    /* 23G90 WTF::Config::finalize freezes another anonymous replacement
     * (0x1ed060000) that need not be a single-page VMA. */
    uint64_t wtf = base + 66 * page - 2 * page;
    CHECK(munmap((void *)wtf, 2 * page) == 0);
    map = mmap((void *)wtf, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(map == (void *)wtf);
    if (map == (void *)wtf) {
        CHECK(mach_vm_protect(0x103, wtf, page, 0, VM_PROT_READ) == KERN_SUCCESS);
        CHECK(mach_vm_protect(0x103, wtf, page, 1, VM_PROT_READ) == KERN_SUCCESS);
        CHECK(mach_vm_protect(0x103, wtf, page, 0, rights[0]) == KERN_PROTECTION_FAILURE);
        CHECK(perms_at(wtf + page, perms, sizeof(perms)) && perms[1] == 'w');
    }
    munmap((void *)base, length);
out:
    close(fd);
    unlink(path);
    rmdir(dir);
}

static void test_dealloc_round_down(void) {
    uint64_t a = 0;
    int kr = mach_vm_allocate(0x103, &a, 0x8000, VM_FLAGS_ANYWHERE);
    CHECK(kr == KERN_SUCCESS);
    CHECK(a != 0);
    if (!a) return;
    *(volatile uint8_t *)a = 0x5a;
    *(volatile uint8_t *)(a + 0x7fff) = 0xa5;

    /* Deallocate from a 4 KiB-aligned, non-16K-aligned address.
     * XNU rounds the address down to the page and extends the size,
     * so the whole 32 KiB allocation goes away. On the unpatched
     * tree munmap(a + 0x1000, 0x4000) leaves 0x4000 bytes mapped. */
    kr = mach_vm_deallocate(0x103, a + 0x1000, 0x4000);
    CHECK(kr == KERN_SUCCESS);
    uint64_t live = mapped_bytes_in_range(a, a + 0x8000);
    printf("dealloc round-down: %llu bytes still mapped (want 0)\n",
           (unsigned long long)live);
    CHECK(live == 0);

    /* Simulate a 4 KiB host guard in a 16 KiB guest page. Even a
     * one-byte Mach operation must not touch the neighbouring VMAs. */
    if (sysconf(_SC_PAGESIZE) != 4096) return;
    a = 0;
    CHECK(mach_vm_allocate(0x103, &a, 0x4000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!a) return;
    CHECK(mprotect((void *)(a + 0x1000), 0x1000, PROT_READ) == 0);
    CHECK(mach_vm_protect(0x103, a + 0x1001, 1, 0, PROT_NONE) == KERN_SUCCESS);
    char perms[8];
    CHECK(perms_at(a, perms, sizeof(perms)) && strchr(perms, 'w'));
    CHECK(perms_at(a + 0x1000, perms, sizeof(perms)) && perms[0] == '-');
    CHECK(perms_at(a + 0x2000, perms, sizeof(perms)) && strchr(perms, 'w'));
    CHECK(mach_vm_deallocate(0x103, a + 0x1001, 1) == KERN_SUCCESS);
    CHECK(mapped_bytes_in_range(a + 0x1000, a + 0x2000) == 0);
    CHECK(mapped_bytes_in_range(a, a + 0x4000) == 0x3000);
    mach_vm_deallocate(0x103, a, 0x4000);
}

static void test_madvise_free(void) {
    uint64_t a = 0;
    int kr = mach_vm_allocate(0x103, &a, 0x4000, VM_FLAGS_ANYWHERE);
    CHECK(kr == KERN_SUCCESS);
    CHECK(a != 0);
    if (!a) return;
    *(volatile uint8_t *)a = 0x5a;
    *(volatile uint8_t *)(a + 0x3fff) = 0xa5;

    /* Darwin MADV_FREE (5) must succeed and must not unmap the
     * range: the pages stay mapped and readable (a discard under
     * memory pressure reads back as zero, which is the contract).
     * On the base shim the call fails with -1 (no dispatch). */
    int rc = lsk_madvise_fn((void *)a, 0x4000, 5);
    printf("madvise FREE (5): rc %d (want 0)\n", rc);
    CHECK(rc == 0);
    CHECK(mapped_bytes_in_range(a, a + 0x4000) == 0x4000);
    CHECK(*(volatile uint8_t *)a == 0x5a);
    CHECK(*(volatile uint8_t *)(a + 0x3fff) == 0xa5);

    mach_vm_deallocate(0x103, a, 0x4000);
}

/* Crashpad's ScopedVMRead reads whole 16 KiB pages around the target.
 * The loader's .data began 0xdb0 into a 4 KiB host page whose 16 KiB guest
 * page also covered an unmapped hole, so Crashpad logged "Unable to
 * dyld_info.all_image_info_addr" and wrote no module list. */
static void test_vm_read_partial_guest_page(void) {
    void *res = mmap(NULL, 0x8000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(res != MAP_FAILED);
    if (res == MAP_FAILED) return;
    uint64_t g = ((uintptr_t)res + 0x3fff) & ~0x3fffULL;
    munmap(res, 0x8000);
    /* Guest page g: hole, hole, data, data. */
    uint8_t *data = mmap((void *)(uintptr_t)(g + 0x2000), 0x2000, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(data == (uint8_t *)(uintptr_t)(g + 0x2000));
    if (data != (uint8_t *)(uintptr_t)(g + 0x2000)) return;
    memset(data, 0xa5, 0x2000);
    uint64_t out = 0;
    uint32_t cnt = 0;
    CHECK(mach_vm_read(0x103, g, 0x4000, &out, &cnt) == KERN_SUCCESS && cnt == 0x4000);
    if (out) {
        const uint8_t *o = (const uint8_t *)(uintptr_t)out;
        CHECK(o[0] == 0 && o[0x1fff] == 0 && o[0x2000] == 0xa5 && o[0x3fff] == 0xa5);
        mach_vm_deallocate(0x103, out, cnt);
    }
    /* Exact reads stay exact. */
    out = 0;
    CHECK(mach_vm_read(0x103, g + 0x1000, 0x10, &out, &cnt) == KERN_INVALID_ADDRESS && !out);
    /* A guard page (mapped, unreadable) is not a hole. */
    void *guard = mmap((void *)(uintptr_t)g, 0x1000, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(guard == (void *)(uintptr_t)g);
    CHECK(mach_vm_read(0x103, g, 0x4000, &out, &cnt) == KERN_INVALID_ADDRESS);
    if (guard != MAP_FAILED) munmap(guard, 0x1000);
    /* Nothing readable in the guest page: fail. */
    munmap(data, 0x2000);
    CHECK(mach_vm_read(0x103, g, 0x4000, &out, &cnt) == KERN_INVALID_ADDRESS);
}

/* Crashpad MachVMRegionRecurseDeepest (short info, count 12) for every
 * thread stack; it got KERN_NOT_SUPPORTED (46) and captured no stacks. */
static void test_vm_region_recurse(void) {
    uint64_t a = 0;
    CHECK(mach_vm_allocate(0x103, &a, 0x10000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!a) return;
    CHECK(mprotect((void *)(uintptr_t)(a + 0x4000), 0x8000, PROT_READ) == 0);
    int info[20];
    memset(info, 0x7f, sizeof(info));
    uint32_t count = 12, depth = 5;
    uintptr_t addr = (uintptr_t)(a + 0x6000);
    size_t size = 0;
    CHECK(vm_region_recurse_64(0x103, &addr, &size, &depth, info, &count) == KERN_SUCCESS);
    CHECK(addr == a + 0x4000 && size == 0x8000 && depth == 0 && count == 12);
    CHECK(info[0] == VM_PROT_READ && (info[1] & VM_PROT_WRITE)); /* protection, max */
    CHECK(info[8] == 0);                                          /* is_submap (short @32) */
    CHECK(((const uint8_t *)info)[31] == 2);                      /* share_mode SM_PRIVATE */
    CHECK(info[12] == 0x7f7f7f7f);                                /* nothing past count */
    /* Long form V2 (19 words): is_submap @48, ref_count @40. */
    memset(info, 0x7f, sizeof(info));
    count = 19;
    addr = (uintptr_t)a;
    CHECK(vm_region_recurse_64(0x103, &addr, &size, &depth, info, &count) == KERN_SUCCESS);
    CHECK(addr == a && size == 0x4000 && count == 19);
    CHECK(info[0] == (VM_PROT_READ | VM_PROT_WRITE) && info[12] == 0 && info[10] == 1);
    CHECK(info[19] == 0x7f7f7f7f);
    count = 17;
    CHECK(vm_region_recurse_64(0x103, &addr, &size, &depth, info, &count) == KERN_SUCCESS && count == 17);
    /* A gap answers the next region; past the end is INVALID_ADDRESS. */
    CHECK(mach_vm_deallocate(0x103, a + 0x4000, 0x4000) == KERN_SUCCESS);
    count = 12;
    addr = (uintptr_t)(a + 0x4000);
    CHECK(vm_region_recurse_64(0x103, &addr, &size, &depth, info, &count) == KERN_SUCCESS);
    CHECK(addr == a + 0x8000 && size == 0x4000);
    addr = UINTPTR_MAX - 0x1000;
    CHECK(vm_region_recurse_64(0x103, &addr, &size, &depth, info, &count) == KERN_INVALID_ADDRESS);
    count = 11;
    addr = (uintptr_t)a;
    CHECK(vm_region_recurse_64(0x103, &addr, &size, &depth, info, &count) == KERN_INVALID_ARGUMENT);
    mach_vm_deallocate(0x103, a, 0x10000);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_vm_read_partial_guest_page();
    test_vm_region_recurse();
    test_vm_region_truthful();
    test_remap_copy_false_aliases();
    test_remap_fixed_unmapped();
    test_vm_copy_unmapped_dest();
    test_read_overwrite(vm_read_overwrite);
    test_read_overwrite(mach_vm_read_overwrite);
    test_protect_rounding_16k();
    test_cache_maximum();
    test_dealloc_round_down();
    test_madvise_free();
    printf("heap067_vm_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
