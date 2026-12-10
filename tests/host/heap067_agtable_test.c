/* Yattee Settings, iOS 23G90: AG::data::table::grow_region requires a
 * shared alias over the prefix of an already allocated, larger region.
 * Both the constructor and grow_region request RW, ANON|PRIVATE mmap.
 * Returning KERN_NOT_SUPPORTED here sends AttributeGraph to its trap. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern int vm_remap(uint32_t target_task, uintptr_t *target_address,
                    size_t size, uintptr_t mask, int flags,
                    uint32_t src_task, uintptr_t src_address, int copy,
                    int *cur_protection, int *max_protection,
                    int inheritance) __asm__("_vm_remap");
extern void *lsk_mmap_fn(void *addr, size_t len, int prot, int flags, int fd,
                         int64_t offset) __asm__("_mmap");
extern int lsk_madvise_fn(void *addr, size_t len, int advice) __asm__("_madvise");

/* errno.c uses tpidr_el0 and is not linked on the host. */
void set_errno(int err) { (void)err; }
int linux_to_darwin_errno(long linux_err) {
    return linux_err < 0 ? (int)(-linux_err) : 0;
}

#define TASK_SELF 0x103
#define VM_FLAGS_OVERWRITE 0x4000
#define VM_INHERIT_NONE 2
#define RW (0x01 | 0x02)
#define DARWIN_MAP_PRIVATE_ANON (0x02 | 0x1000)
#define DARWIN_MADV_FREE_REUSABLE 7
#define TABLE_SIZE ((size_t)0x100000)
#define KERN_NOT_SUPPORTED 46

/* Return PCs in the unslid 23G90 AttributeGraph. Only the caller identity
 * is supplied by the host test; all allocations and remaps go through vm.c. */
#define AG_CTOR_MMAP_RETURN 0x1b6ce19a0ULL
#define AG_GROW_MMAP_RETURN 0x1b6cf4a34ULL
static uintptr_t mmap_caller;

uintptr_t ag_vm_test_mmap_caller(void) { return mmap_caller; }
uintptr_t ag_vm_test_remap_caller(void) { return 0x1b6cf4a88ULL; }

#define REQUIRE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

static volatile uint8_t *private_region(size_t size, uintptr_t caller) {
    mmap_caller = caller;
    void *p = lsk_mmap_fn(NULL, size, RW, DARWIN_MAP_PRIVATE_ANON, -1, 0);
    mmap_caller = 0;
    return p;
}

/* Vary the pattern between pages as well as within each page. */
static uint8_t pattern(size_t offset, uint8_t seed) {
    return (uint8_t)(seed + offset + (offset >> 8) + (offset >> 16));
}

static void fill_pattern(volatile uint8_t *p, size_t size, uint8_t seed) {
    for (size_t i = 0; i < size; i++) p[i] = pattern(i, seed);
}

static int check_pattern(const volatile uint8_t *p, size_t size, uint8_t seed) {
    for (size_t i = 0; i < size; i++) {
        if (p[i] != pattern(i, seed)) return 0;
    }
    return 1;
}

/* All probes are single-threaded. A fault in one probe is reported by
 * its parent with waitpid; no signal handler or check-count pipe. */
static int wait_for_child(pid_t pid) {
    REQUIRE(pid >= 0);
    int status;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result == -1 && errno == EINTR);
    REQUIRE(result == pid);
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "FAIL child killed by signal %d\n", WTERMSIG(status));
        return 1;
    }
    return !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

/* VM_INHERIT_NONE applies to the remapped prefix only. Query the child's
 * mappings rather than deliberately faulting on the missing pages. */
static int check_inherited_region(const volatile uint8_t *grown, size_t size) {
    long page = sysconf(_SC_PAGESIZE);
    REQUIRE(page > 0);
    unsigned char resident;
    for (size_t off = 0; off < size; off += (size_t)page) {
        REQUIRE(mincore((void *)(grown + off), 1, &resident) == -1 && errno == ENOMEM);
    }
    REQUIRE(mincore((void *)(grown + size), 1, &resident) == 0);
    REQUIRE(grown[size] == 0x72);
    return 0;
}

static int check_growth(volatile uint8_t *old, size_t size, volatile uint8_t *grown) {
    /* Like grow_region, do not read or write the new prefix before vm_remap. */
    fill_pattern(grown + size, 3 * size, 0x72);

    uintptr_t target = (uintptr_t)grown;
    int cur = -1, max = -1;
    int kr = vm_remap(TASK_SELF, &target, size, 0, VM_FLAGS_OVERWRITE,
                      TASK_SELF, (uintptr_t)old, 0, &cur, &max, VM_INHERIT_NONE);
    if (kr != 0) {
        fprintf(stderr, "FAIL grow %zu -> %zu MiB: vm_remap returned %d\n",
                size / TABLE_SIZE, 4 * size / TABLE_SIZE, kr);
        return 1;
    }
    REQUIRE(target == (uintptr_t)grown);
    REQUIRE(cur == RW && max == RW);
    /* The first MiB is constructor data. On repeat growth the remaining
     * source bytes are the first grow's untouched tail. */
    REQUIRE(check_pattern(old, TABLE_SIZE, 0xa5));
    REQUIRE(check_pattern(old + TABLE_SIZE, size - TABLE_SIZE, 0x72));
    REQUIRE(check_pattern(grown, TABLE_SIZE, 0xa5));
    REQUIRE(check_pattern(grown + TABLE_SIZE, size - TABLE_SIZE, 0x72));

    fill_pattern(grown, size, 0x5a);
    REQUIRE(check_pattern(old, size, 0x5a));
    fill_pattern(old, size, 0xa5);
    REQUIRE(check_pattern(grown, size, 0xa5));
    REQUIRE(check_pattern(grown + size, 3 * size, 0x72));
    pid_t pid = fork();
    if (pid == 0) _exit(check_inherited_region(grown, size));
    return wait_for_child(pid);
}

static int test_remap_grow(void) {
    volatile uint8_t *old = private_region(TABLE_SIZE, AG_CTOR_MMAP_RETURN);
    REQUIRE(old != (void *)-1);
    fill_pattern(old, TABLE_SIZE, 0xa5);
    volatile uint8_t *middle = private_region(4 * TABLE_SIZE, AG_GROW_MMAP_RETURN);
    REQUIRE(middle != (void *)-1 && middle != old);
    if (check_growth(old, TABLE_SIZE, middle)) return 1;

    /* The second source contains both an aliased prefix and the original
     * allocation's untouched tail. Saved addresses from both generations
     * must still refer to the same table bytes after this grow. */
    volatile uint8_t *latest = private_region(16 * TABLE_SIZE, AG_GROW_MMAP_RETURN);
    REQUIRE(latest != (void *)-1 && latest != middle && latest != old);
    if (check_growth(middle, 4 * TABLE_SIZE, latest)) return 1;
    latest[0] = 0xb7;
    REQUIRE(old[0] == 0xb7 && middle[0] == 0xb7);
    old[TABLE_SIZE - 1] = 0x18;
    REQUIRE(middle[TABLE_SIZE - 1] == 0x18 && latest[TABLE_SIZE - 1] == 0x18);
    return 0;
}

static int test_private_fork(void) {
    /* Same flags and sizes as the first grow, from an ordinary caller. */
    volatile uint8_t *small = private_region(TABLE_SIZE, 0);
    volatile uint8_t *large = private_region(4 * TABLE_SIZE, 0);
    REQUIRE(small != (void *)-1 && large != (void *)-1);
    small[0] = 0xa5;
    large[0] = 0x72;
    pid_t pid = fork();
    if (pid == 0) {
        if (small[0] != 0xa5 || large[0] != 0x72) _exit(1);
        small[0] = 0x3c;
        large[0] = 0x5a;
        _exit(0);
    }
    REQUIRE(wait_for_child(pid) == 0);
    REQUIRE(small[0] == 0xa5 && large[0] == 0x72);
    return 0;
}

static int test_madvise_no_fault(void) {
    volatile uint8_t *p = private_region(0x8000, 0);
    REQUIRE(p != (void *)-1);
    fill_pattern(p, 0x8000, 0x11);
    REQUIRE(lsk_madvise_fn((void *)p, 0x8000, DARWIN_MADV_FREE_REUSABLE) == 0);
    fill_pattern(p, 0x8000, 0x22);
    REQUIRE(check_pattern(p, 0x8000, 0x22));
    return 0;
}

static int test_unrelated_private_remap(void) {
    /* Even the AG remap return PC cannot alias unrelated private mappings. */
    volatile uint8_t *src = private_region(TABLE_SIZE, 0);
    volatile uint8_t *dst = private_region(4 * TABLE_SIZE, 0);
    REQUIRE(src != (void *)-1 && dst != (void *)-1);
    fill_pattern(src, TABLE_SIZE, 0xa5);
    fill_pattern(dst, 4 * TABLE_SIZE, 0x33);
    uintptr_t target = (uintptr_t)dst;
    int cur = -1, max = -1;
    REQUIRE(vm_remap(TASK_SELF, &target, TABLE_SIZE, 0, VM_FLAGS_OVERWRITE,
                     TASK_SELF, (uintptr_t)src, 0, &cur, &max, VM_INHERIT_NONE) == KERN_NOT_SUPPORTED);
    REQUIRE(target == (uintptr_t)dst && cur == -1 && max == -1);
    REQUIRE(check_pattern(src, TABLE_SIZE, 0xa5));
    REQUIRE(check_pattern(dst, 4 * TABLE_SIZE, 0x33));
    return 0;
}

static int run_probe(const char *name, int (*probe)(void)) {
    pid_t pid = fork();
    if (pid == 0) _exit(probe());
    int failed = wait_for_child(pid);
    printf("%s %s\n", failed ? "FAIL" : "PASS", name);
    return failed;
}

int main(void) {
    int failures = run_probe("MADV_FREE_REUSABLE", test_madvise_no_fault);
    failures += run_probe("ordinary PRIVATE fork isolation", test_private_fork);
    failures += run_probe("unrelated private mappings survive a rejected remap", test_unrelated_private_remap);
    failures += run_probe("AttributeGraph table growth", test_remap_grow);
    printf("heap067_agtable: 4 probes, %d failed\n", failures);
    return failures != 0;
}
