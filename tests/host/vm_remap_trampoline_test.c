/*
 * vm_remap_trampoline_test.c -- host unit test for vm_remap / mach_vm_remap,
 * covering the iOS 26.6.2 libobjc block-trampoline remap pattern (4 KiB host
 * page vs 16 KiB guest page source alignment, VM_FLAGS_OVERWRITE + copy=TRUE +
 * VM_INHERIT_SHARE, file-backed r-x code pages, contiguous multi-VMA sources,
 * VM_MAKE_TAG flags) and invalid/error boundary cases.
 */

#define _GNU_SOURCE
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

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

extern int vm_allocate(uint32_t target, uintptr_t *address, size_t size, int flags) __asm__("_vm_allocate");
extern int vm_deallocate(uint32_t target, uintptr_t address, size_t size) __asm__("_vm_deallocate");
extern int vm_remap(uint32_t target_task, uintptr_t *target_address, size_t size,
                    uintptr_t mask, int flags, uint32_t src_task, uintptr_t src_address,
                    int copy, int *cur_protection, int *max_protection,
                    int inheritance) __asm__("_vm_remap");
extern int mach_vm_allocate(uint32_t target, uint64_t *address, uint64_t size, int flags) __asm__("_mach_vm_allocate");
extern int mach_vm_deallocate(uint32_t target, uint64_t address, uint64_t size) __asm__("_mach_vm_deallocate");
extern int mach_vm_remap(uint32_t target_task, uint64_t *target_address, uint64_t size, uint64_t mask,
                         int flags, uint32_t src_task, uint64_t src_address, int copy,
                         int *cur_protection, int *max_protection,
                         int inheritance) __asm__("_mach_vm_remap");
extern void *lsk_mmap_fn(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) __asm__("_mmap");
extern int lsk_munmap_fn(void *addr, size_t len) __asm__("_munmap");

void set_errno(int err) { (void)err; }
int linux_to_darwin_errno(long linux_err) {
    return linux_err < 0 ? (int)(-linux_err) : 0;
}

#define TASK_SELF               0x103u
#define KERN_SUCCESS            0
#define KERN_INVALID_ADDRESS    1
#define KERN_PROTECTION_FAILURE 2
#define KERN_NO_SPACE           3
#define KERN_INVALID_ARGUMENT   4
#define KERN_NOT_SUPPORTED      46

#define VM_FLAGS_FIXED          0x0000
#define VM_FLAGS_ANYWHERE       0x0001
#define VM_FLAGS_OVERWRITE      0x4000
#define VM_MAKE_TAG(t)          ((int)((unsigned)(t) << 24))

#define VM_PROT_NONE            0x00
#define VM_PROT_READ            0x01
#define VM_PROT_WRITE           0x02
#define VM_PROT_EXECUTE         0x04
#define VM_PROT_ALL             (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)

#define VM_INHERIT_SHARE        0
#define VM_INHERIT_COPY         1
#define VM_INHERIT_NONE         2

#define DARWIN_MAP_SHARED       0x01

static int perms_at(uint64_t addr, char *out, size_t outsz) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        uint64_t start = 0, end = 0;
        char perms[8] = {0};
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

static int run_in_child(int (*fn)(void *), void *ctx) {
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        _exit(fn(ctx));
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 0;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 1 : 0;
}

struct child_check_ctx {
    uintptr_t data_page;
    uintptr_t code_page;
};

static int child_verify_shared_trampoline(void *arg) {
    struct child_check_ctx *ctx = (struct child_check_ctx *)arg;
    const volatile uint8_t *code = (const volatile uint8_t *)ctx->code_page;
    if (code[0] != 0xcf || code[0x7fff] != 0x5a) return 1;
    return 0;
}

/*
 * Reproduces the exact iOS 26.6.2 libobjc block-trampoline sequence:
 *   1. Synthesized libobjc-trampolines.dylib (__TEXT, 0x8000 bytes) lands at a
 *      4 KiB-aligned, non-16 KiB-aligned address on a 4 KiB Linux host (e.g.
 *      when 0x320000000 is occupied by an app's embedded frameworks).
 *   2. libobjc calls vm_allocate(&data_page, 0xc000, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(41)).
 *   3. libobjc calls vm_remap(&target [data_page + 0x4000], 0x8000, 0,
 *      VM_FLAGS_OVERWRITE, self, src_4k, TRUE, &cur, &max, VM_INHERIT_SHARE).
 */
static void test_objc_trampoline_4k_source(int make_writable) {
    if (sysconf(_SC_PAGESIZE) != 4096) return;

    /* Reserve a 16 KiB-aligned 48 KiB window, free it, then place an exact
     * 32 KiB VMA at base + 0x1000 so (src & 0x3fff) == 0x1000 and [base,
     * base + 0x1000) is unmapped. */
    uint64_t window = 0;
    CHECK(mach_vm_allocate(TASK_SELF, &window, 0xc000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!window) return;
    CHECK(mach_vm_deallocate(TASK_SELF, window, 0xc000) == KERN_SUCCESS);

    uintptr_t src = (uintptr_t)(window + 0x1000);
    void *mapped = mmap((void *)src, 0x8000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(mapped == (void *)src);
    if (mapped != (void *)src) {
        if (mapped != MAP_FAILED) munmap(mapped, 0x8000);
        return;
    }

    uint8_t *buf = (uint8_t *)mapped;
    memset(buf, 0x90, 0x8000);
    buf[0] = 0xcf;
    buf[1] = 0xfa;
    buf[2] = 0xed;
    buf[3] = 0xfe;
    buf[0x7fff] = 0x5a;

#if defined(__x86_64__)
    /* Tiny host x86_64 trampoline at offset 0x4000:
     *   lea rax, [rip - 0x8007]   ; 48 8d 05 f9 7f ff ff  (points to data_page + 0!)
     *   mov rax, [rax]            ; 48 8b 00
     *   ret                       ; c3
     * Since RIP after the 7-byte LEA is (data_page + 0x8007), RIP - 0x8007 == data_page. */
    static const uint8_t x64_tramp[] = {
        0x48, 0x8d, 0x05, 0xf9, 0x7f, 0xff, 0xff,
        0x48, 0x8b, 0x00,
        0xc3,
    };
    memcpy(buf + 0x4000, x64_tramp, sizeof(x64_tramp));
#endif

    int src_lprot = make_writable ? (PROT_READ | PROT_WRITE | PROT_EXEC) : (PROT_READ | PROT_EXEC);
    int expect_vprot = make_writable ? VM_PROT_ALL : (VM_PROT_READ | VM_PROT_EXECUTE);
    CHECK(mprotect(mapped, 0x8000, src_lprot) == 0);

    uintptr_t data_page = 0;
    int kr = vm_allocate(TASK_SELF, &data_page, 0xc000, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(41));
    CHECK(kr == KERN_SUCCESS && data_page != 0 && (data_page & 0x3fff) == 0);
    if (kr != KERN_SUCCESS || !data_page) {
        munmap(mapped, 0x8000);
        return;
    }
    *(volatile uint64_t *)data_page = 0x1122334455667788ULL;

    uintptr_t target = data_page + 0x4000;
    int cur_prot = 0, max_prot = 0;
    kr = vm_remap(TASK_SELF, &target, 0x8000, 0, VM_FLAGS_OVERWRITE,
                  TASK_SELF, src, 1 /* copy = TRUE */, &cur_prot, &max_prot, VM_INHERIT_SHARE);
    CHECK(kr == KERN_SUCCESS);
    CHECK(target == data_page + 0x4000);
    CHECK(cur_prot == expect_vprot && max_prot == expect_vprot);

    if (kr == KERN_SUCCESS) {
        char perms[8] = {0};
        CHECK(perms_at(data_page, perms, sizeof(perms)) && strncmp(perms, "rw-", 3) == 0);
        CHECK(perms_at(target, perms, sizeof(perms)) &&
              strcmp(perms, make_writable ? "rwxs" : "r-xs") == 0);
        CHECK(*(const volatile uint8_t *)target == 0xcf);
        CHECK(*(const volatile uint8_t *)(target + 3) == 0xfe);
        CHECK(*(const volatile uint8_t *)(target + 0x7fff) == 0x5a);
        CHECK(*(const volatile uint64_t *)data_page == 0x1122334455667788ULL);

#if defined(__x86_64__)
        /* Execute the remapped trampoline and verify it reads data_page[0]. */
        typedef uint64_t (*tramp_fn_t)(void);
        tramp_fn_t fn = (tramp_fn_t)(uintptr_t)(target + 0x4000);
        CHECK(fn() == 0x1122334455667788ULL);
        *(volatile uint64_t *)data_page = 0xdeadbeefcafebabeULL;
        CHECK(fn() == 0xdeadbeefcafebabeULL);
#endif

        /* copy=TRUE isolation: writing source does not mutate the remapped copy. */
        if (make_writable) {
            *(volatile uint8_t *)(src + 0x7fff) = 0x11;
            CHECK(*(const volatile uint8_t *)(target + 0x7fff) == 0x5a);
        }

        /* VM_INHERIT_SHARE: forked child sees the remapped pages. */
        struct child_check_ctx ctx = { data_page, target };
        CHECK(run_in_child(child_verify_shared_trampoline, &ctx) == 1);
    }

    CHECK(vm_deallocate(TASK_SELF, data_page, 0xc000) == KERN_SUCCESS);
    CHECK(munmap(mapped, 0x8000) == 0);
}

/*
 * DSC/mmap-backed read-only executable file mapping at a 4 KiB-aligned
 * interior offset (like DSC dylibs whose __TEXT starts at +0x2000 inside a
 * subcache mapping).
 */
static void test_dsc_file_backed_4k_code_remap(void) {
    if (sysconf(_SC_PAGESIZE) != 4096) return;

    int fd = memfd_create("fake-dsc-text", MFD_CLOEXEC);
    CHECK(fd >= 0);
    if (fd < 0) return;
    CHECK(ftruncate(fd, 0x10000) == 0);

    uint8_t page_data[0x8000];
    for (size_t i = 0; i < sizeof(page_data); i++) {
        page_data[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
    }
    CHECK(pwrite(fd, page_data, sizeof(page_data), 0x2000) == (ssize_t)sizeof(page_data));

    void *dsc = mmap(NULL, 0x10000, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    close(fd);
    CHECK(dsc != MAP_FAILED);
    if (dsc == MAP_FAILED) return;

    /* Pick a 4 KiB-aligned, non-16 KiB-aligned interior address. */
    uintptr_t base = (uintptr_t)dsc;
    uintptr_t off = ((base & 0x3fff) == 0x2000) ? 0x1000 : 0x2000;
    uintptr_t src_4k = base + off;
    CHECK((src_4k & 0xfff) == 0 && (src_4k & 0x3fff) != 0);

    uintptr_t data_page = 0;
    CHECK(vm_allocate(TASK_SELF, &data_page, 0xc000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!data_page) { munmap(dsc, 0x10000); return; }

    uintptr_t target = data_page + 0x4000;
    int cur = -1, max = -1;
    int kr = vm_remap(TASK_SELF, &target, 0x8000, 0, VM_FLAGS_OVERWRITE | VM_MAKE_TAG(41),
                      TASK_SELF, src_4k, 1, &cur, &max, VM_INHERIT_SHARE);
    CHECK(kr == KERN_SUCCESS);
    CHECK(target == data_page + 0x4000);
    CHECK(cur == (VM_PROT_READ | VM_PROT_EXECUTE) && max == cur);
    if (kr == KERN_SUCCESS) {
        CHECK(memcmp((const void *)target, (const void *)src_4k, 0x8000) == 0);
        char perms[8] = {0};
        CHECK(perms_at(target, perms, sizeof(perms)) && strcmp(perms, "r-xs") == 0);
    }

    CHECK(vm_deallocate(TASK_SELF, data_page, 0xc000) == KERN_SUCCESS);
    CHECK(munmap(dsc, 0x10000) == 0);
}

/*
 * copy=FALSE shared alias from a 4 KiB-aligned interior offset of a shared VMA.
 */
static void test_shared_alias_4k_source(void) {
    if (sysconf(_SC_PAGESIZE) != 4096) return;

    int fd = memfd_create("shared-4k-remap", MFD_CLOEXEC);
    CHECK(fd >= 0);
    if (fd < 0) return;
    CHECK(ftruncate(fd, 0x8000) == 0);

    volatile uint8_t *src = lsk_mmap_fn(NULL, 0x8000, VM_PROT_READ | VM_PROT_WRITE,
                                        DARWIN_MAP_SHARED, fd, 0);
    close(fd);
    CHECK(src != (void *)-1);
    if (src == (void *)-1) return;

    src[0x1000] = 0x42;
    src[0x4fff] = 0x99;

    uint64_t tgt = 0;
    int cur = -1, max = -1;
    int kr = mach_vm_remap(TASK_SELF, &tgt, 0x4000, 0, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(7),
                           TASK_SELF, (uint64_t)(uintptr_t)src + 0x1000, 0, &cur, &max, VM_INHERIT_SHARE);
    CHECK(kr == KERN_SUCCESS && tgt != 0 && (tgt & 0x3fff) == 0);
    if (kr == KERN_SUCCESS) {
        volatile uint8_t *alias = (volatile uint8_t *)(uintptr_t)tgt;
        CHECK(cur == (VM_PROT_READ | VM_PROT_WRITE) && max == cur);
        CHECK(alias[0] == 0x42 && alias[0x3fff] == 0x99);
        alias[0] = 0x77;
        CHECK(src[0x1000] == 0x77);
        src[0x4fff] = 0x88;
        CHECK(alias[0x3fff] == 0x88);
        CHECK(mach_vm_deallocate(TASK_SELF, tgt, 0x4000) == KERN_SUCCESS);
    }

    CHECK(lsk_munmap_fn((void *)src, 0x8000) == 0);
}

/*
 * Contiguous multi-VMA sources:
 *   - Uniform protection + copy=TRUE -> succeeds across VMA boundary.
 *   - Uniform protection + copy=FALSE -> KERN_NOT_SUPPORTED.
 *   - Mismatched protection + copy=TRUE -> KERN_NOT_SUPPORTED (no elevation).
 *   - Unmapped hole in tail -> KERN_INVALID_ADDRESS (target untouched).
 */
static void test_multi_vma_and_holes(void) {
    uint64_t src = 0, dst = 0;
    CHECK(mach_vm_allocate(TASK_SELF, &src, 0x8000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    CHECK(mach_vm_allocate(TASK_SELF, &dst, 0x8000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!src || !dst) return;

    memset((void *)src, 0x33, 0x4000);
    memset((void *)(src + 0x4000), 0x44, 0x4000);
    memset((void *)dst, 0xee, 0x8000);

    /* Split src into two contiguous VMAs with identical r-- protection via MADV_DONTFORK. */
    CHECK(mprotect((void *)src, 0x8000, PROT_READ) == 0);
    CHECK(madvise((void *)(src + 0x4000), 0x4000, MADV_DONTFORK) == 0);

    uint64_t target = dst;
    int cur = -1, max = -1;
    int kr = mach_vm_remap(TASK_SELF, &target, 0x8000, 0, VM_FLAGS_OVERWRITE,
                           TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE);
    CHECK(kr == KERN_SUCCESS);
    CHECK(cur == VM_PROT_READ && max == VM_PROT_READ);
    CHECK(*(const volatile uint8_t *)dst == 0x33);
    CHECK(*(const volatile uint8_t *)(dst + 0x4000) == 0x44);

    /* copy=FALSE across two VMAs must return KERN_NOT_SUPPORTED. */
    uint64_t any = 0;
    CHECK(mach_vm_remap(TASK_SELF, &any, 0x8000, 0, VM_FLAGS_ANYWHERE,
                        TASK_SELF, src, 0, &cur, &max, VM_INHERIT_SHARE) == KERN_NOT_SUPPORTED);
    CHECK(any == 0);

    /* Mismatched protection across contiguous VMAs must return KERN_NOT_SUPPORTED. */
    CHECK(mprotect((void *)(src + 0x4000), 0x4000, PROT_READ | PROT_WRITE) == 0);
    CHECK(mach_vm_remap(TASK_SELF, &any, 0x8000, 0, VM_FLAGS_ANYWHERE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_NOT_SUPPORTED);
    CHECK(any == 0);

    /* Unmapped hole in second half must return KERN_INVALID_ADDRESS and keep dst intact. */
    CHECK(mach_vm_deallocate(TASK_SELF, src + 0x4000, 0x4000) == KERN_SUCCESS);
    CHECK(mprotect((void *)dst, 0x8000, PROT_READ | PROT_WRITE) == 0);
    *(volatile uint8_t *)dst = 0xab;
    target = dst;
    cur = -1;
    max = -1;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x8000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);
    CHECK(*(volatile uint8_t *)dst == 0xab && cur == -1 && max == -1);

    CHECK(mach_vm_deallocate(TASK_SELF, src, 0x4000) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(TASK_SELF, dst, 0x8000) == KERN_SUCCESS);
}

/*
 * Security, alignment, bounds, and error checks.
 */
static void test_remap_error_cases(void) {
    uint64_t src = 0, dst = 0;
    CHECK(mach_vm_allocate(TASK_SELF, &src, 0x8000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    CHECK(mach_vm_allocate(TASK_SELF, &dst, 0x8000, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    if (!src || !dst) return;
    memset((void *)src, 0x12, 0x8000);
    memset((void *)dst, 0x9a, 0x8000);

    int cur = -1, max = -1;
    uint64_t target = dst;

    /* Sub-4 KiB unaligned src_address -> KERN_INVALID_ADDRESS. */
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src + 1, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src + 0x100, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src + 0xfff, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);

    /* Non-16 KiB-aligned fixed target_address -> KERN_INVALID_ADDRESS. */
    target = dst + 0x1000;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);
    target = dst + 1;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);

    /* Overflowing src_address or target_address -> KERN_INVALID_ADDRESS. */
    target = dst;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, UINT64_MAX - 0xfffULL, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);
    target = UINT64_MAX - 0x3fffULL;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);

    /* Invalid task, size, null pointers, inheritance, unsupported non-tag flags. */
    target = dst;
    CHECK(mach_vm_remap(0, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        0, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_remap(TASK_SELF, NULL, 0x4000, 0, VM_FLAGS_ANYWHERE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0, 0, VM_FLAGS_ANYWHERE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_ANYWHERE,
                        TASK_SELF, 0, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_ANYWHERE,
                        TASK_SELF, src, 1, &cur, &max, 3) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_ANYWHERE | 0x0002,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_NOT_SUPPORTED);

    /* Overlapping fixed source and target -> KERN_NO_SPACE / KERN_NOT_SUPPORTED. */
    target = src;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_FIXED,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_NO_SPACE);
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_NOT_SUPPORTED);

    /* Unreadable source -> KERN_PROTECTION_FAILURE, dst untouched. */
    CHECK(mprotect((void *)src, 0x4000, PROT_NONE) == 0);
    target = dst;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_PROTECTION_FAILURE);
    CHECK(*(volatile uint8_t *)dst == 0x9a);

    /* Unmapped source -> KERN_INVALID_ADDRESS, dst untouched. */
    CHECK(mach_vm_deallocate(TASK_SELF, src, 0x8000) == KERN_SUCCESS);
    target = dst;
    CHECK(mach_vm_remap(TASK_SELF, &target, 0x4000, 0, VM_FLAGS_OVERWRITE,
                        TASK_SELF, src, 1, &cur, &max, VM_INHERIT_SHARE) == KERN_INVALID_ADDRESS);
    CHECK(*(volatile uint8_t *)dst == 0x9a);

    CHECK(mach_vm_deallocate(TASK_SELF, dst, 0x8000) == KERN_SUCCESS);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_objc_trampoline_4k_source(0);
    test_objc_trampoline_4k_source(1);
    test_dsc_file_backed_4k_code_remap();
    test_shared_alias_4k_source();
    test_multi_vma_and_holes();
    test_remap_error_cases();
    printf("vm_remap_trampoline_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
