/* Native host: drive the SIGSYS register handler, then inspect the production
 * LSK swap in private mappings of the operator's cache. No guest code runs. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsc.h"
#include "lsk.h"
#include "macho.h"
#include "../../../loader/sigsys.c"

int rt_log_enabled;
uint64_t g_pagesize;
void ioswine_sigreturn(void) { abort(); } /* No signal frame is installed on the host. */
int ldprintf(int fd, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vdprintf(fd, fmt, args);
    va_end(args);
    return n;
}
void die(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    abort();
}
uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) {
    (void)key; (void)disc;
    return value;
}

static uint32_t mock_trap(uint32_t conn, uint32_t index, uintptr_t a, uintptr_t b,
                          uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f) {
    assert(conn == 0 && index == 1);
    assert(a == 0x100000002 && b == a + 1 && c == a + 2 && d == a + 3 && e == a + 4 && f == a + 5);
    return UINT32_MAX; /* would be errno 1 if sign-extended and passed to the BSD return path */
}

static void test_sigsys(void) {
    struct sigcontext_a64 mc = {.pstate = PSTATE_C | (1ull << 31)};
    for (unsigned i = 0; i < 8; i++) mc.regs[i] = 0x100000000ull + i;
    mc.regs[16] = -100;
    darwin_syscall(&mc);
    assert(mc.regs[0] == 0xe00002c7u && mc.pstate == (1ull << 31));
    mc.regs[0] = 0x100000000ull;
    mc.pstate |= PSTATE_C;
    sigsys_set_iokit_trap(mock_trap);
    darwin_syscall(&mc);
    assert(mc.regs[0] == UINT32_MAX && mc.pstate == (1ull << 31));
    for (unsigned i = 1; i < 8; i++) assert(mc.regs[i] == 0x100000000ull + i);
    puts("Mach -100: w0/w1, six 64-bit arguments, direct w0 result, carry clear");
}

static void check_wrapper(uint64_t image, unsigned nargs, uint64_t stub) {
    char name[32];
    snprintf(name, sizeof name, "_IOConnectTrap%u", nargs);
    const uint32_t *code = (const void *)dsc_lookup(image, name);
    assert(code);
    const uint32_t *branch = code;
    for (unsigned reg = 2 + nargs; reg < 8; reg++) assert(*branch++ == (0xd2800000u | reg));
    uint32_t insn = *branch;
    assert((insn >> 26) == 5); /* B, not BL */
    int64_t words = insn & 0x03ffffffu;
    if (words & (1 << 25)) words -= 1 << 26;
    assert((uintptr_t)branch + words * 4 == stub);
    printf("%s @ 0x%lx (%zu bytes) -> 0x%lx\n", name, (uintptr_t)code, (branch - code + 1) * 4, stub);
}

static uint64_t g_test_dczid = 4u;
uint64_t loader_test_dczid_el0(void) {
    return g_test_dczid;
}

static void init_synthetic_platform_bzero(uint32_t buf[0x34]) {
    for (unsigned i = 0; i < 0x34u; i++) buf[i] = 0xd503201fu;
    /* __platform_bzero at +0x00, __platform_memset at +0x60 */
    buf[0x18u / 4u] = 0xf140205fu; /* cmp  x2, #0x8, lsl #12 */
    buf[0x1cu / 4u] = 0x54000583u; /* b.lo +0xb0 */
    buf[0x20u / 4u] = 0xac000000u; /* stnp q0, q0, [x0] */
    buf[0x40u / 4u] = 0xd50b7423u; /* dc   zva, x3 */
    buf[(0x60u + 0x1cu) / 4u] = 0xf140205fu; /* cmp  x2, #0x8, lsl #12 */
    buf[(0x60u + 0x24u) / 4u] = 0xb4fffce1u; /* cbz  x1, bzero+0x20 */
    buf[(0x60u + 0x28u) / 4u] = 0xac000000u; /* stnp q0, q0, [x0] */
}

static void test_platform_zva_synthetic(void) {
    uint32_t code[0x34];
    uint64_t bz = (uintptr_t)&code[0];
    uint64_t ms = (uintptr_t)&code[0x60u / 4u];

    /* 64 B DC ZVA (DZP=0, BS=4): strict no-op */
    init_synthetic_platform_bzero(code);
    assert(lsk_patch_platform_zva_region(bz, ms, 4u, 0) == 0);
    assert(code[0x20u / 4u] == 0xac000000u);
    assert(code[(0x60u + 0x24u) / 4u] == 0xb4fffce1u);

    /* 512 B DC ZVA (QEMU -cpu max, BS=7): bypasses into STNP loop at ms+0x28 */
    assert(lsk_patch_platform_zva_region(bz, ms, 7u, 0) == 1);
    assert(code[0x18u / 4u] == 0xf140205fu);
    assert(code[0x1cu / 4u] == 0x54000583u);
    assert(code[0x20u / 4u] == 0x1400001au); /* b +0x68 (ms+0x28) */
    assert(code[0x40u / 4u] == 0xd50b7423u);
    assert(code[(0x60u + 0x24u) / 4u] == 0xd503201fu); /* nop */
    assert(code[(0x60u + 0x28u) / 4u] == 0xac000000u);
    /* Idempotent on repeat call */
    assert(lsk_patch_platform_zva_region(bz, ms, 7u, 0) == 1);

    /* 128 B DC ZVA (BS=5) and prohibited DC ZVA (DZP=1, BS=4 -> 0x14) also patch */
    init_synthetic_platform_bzero(code);
    assert(lsk_patch_platform_zva_region(bz, ms, 5u, 0) == 1);
    assert(code[0x20u / 4u] == 0x1400001au && code[(0x60u + 0x24u) / 4u] == 0xd503201fu);

    init_synthetic_platform_bzero(code);
    assert(lsk_patch_platform_zva_region(bz, ms, 0x14u, 0) == 1);
    assert(code[0x20u / 4u] == 0x1400001au && code[(0x60u + 0x24u) / 4u] == 0xd503201fu);

    /* Unrecognized instruction layout must refuse to patch */
    init_synthetic_platform_bzero(code);
    code[0x40u / 4u] = 0xd503201fu;
    assert(lsk_patch_platform_zva_region(bz, ms, 7u, 0) == -1);
    assert(code[0x20u / 4u] == 0xac000000u && code[(0x60u + 0x24u) / 4u] == 0xb4fffce1u);

    puts("platform DC ZVA synthetic: 64B no-op, 128B/512B/DZP bypass, mismatch rejected");
}

static void test_cache(const char *cache, const char *dylib) {
    struct image lsk;
    g_pagesize = sysconf(_SC_PAGESIZE);
    dsc_load(cache);
    macho_load(dylib, 0x300000000ull, &lsk); /* same slide as dyld.c */
    uint64_t image = dsc_image("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit");
    assert(image);
    uint32_t *stub = (void *)dsc_lookup(image, "_iokit_user_client_trap");
    assert(stub && stub[0] == 0x92800c70 && stub[1] == 0xd4001001 && stub[2] == 0xd65f03c0);
    uint32_t before = stub[-1], after = stub[3];
    uint64_t plat = dsc_image("/usr/lib/system/libsystem_platform.dylib");
    assert(plat);
    uint64_t bz_addr = dsc_lookup(plat, "__platform_bzero");
    uint64_t ms_addr = dsc_lookup(plat, "__platform_memset");
    assert(bz_addr && ms_addr && ms_addr == bz_addr + 0x60u);
    const uint32_t *bz = (const void *)bz_addr;
    const uint32_t *ms = (const void *)ms_addr;
    assert(bz[0x20u / 4u] == 0xac000000u && bz[0x40u / 4u] == 0xd50b7423u);
    assert(ms[0x24u / 4u] == 0xb4fffce1u && ms[0x28u / 4u] == 0xac000000u);

    /* With DCZID_EL0 = 4 (64 B), lsk_swap must leave libsystem_platform untouched. */
    g_test_dczid = 4u;
    lsk_swap(lsk.base, NULL);
    assert(bz[0x20u / 4u] == 0xac000000u && ms[0x24u / 4u] == 0xb4fffce1u);

    /* With DCZID_EL0 = 7 (512 B, QEMU -cpu max), patch real 23G90 DSC page cleanly. */
    assert(lsk_patch_platform_zva_region(bz_addr, ms_addr, 7u, 1) == 1);
    assert(bz[0x18u / 4u] == 0xf140205fu && bz[0x1cu / 4u] == 0x54000583u);
    assert(bz[0x20u / 4u] == 0x1400001au); /* b ms_addr+0x28 */
    assert(ms[0x24u / 4u] == 0xd503201fu); /* nop */
    assert(ms[0x28u / 4u] == 0xac000000u);
    assert(lsk_patch_platform_zva_region(bz_addr, ms_addr, 7u, 1) == 1);
    printf("__platform_bzero @ 0x%lx: +0x20=0x%08x, __platform_memset+0x24=0x%08x\n",
           bz_addr, bz[0x20u / 4u], ms[0x24u / 4u]);

    for (unsigned i = 0; i <= 6; i++) check_wrapper(image, i, (uintptr_t)stub);
    assert(before == stub[-1] && after == stub[3]);
    assert((stub[0] & 0x9f00001fu) == 0x90000010u); /* ADRP x16 */
    assert((stub[1] & 0xffc003ffu) == 0xf9400210u); /* LDR x16,[x16,#imm] */
    assert(stub[2] == 0xd61f0200u);                 /* BR x16 */
    int64_t pages = (((stub[0] >> 5) & 0x7ffff) << 2) | ((stub[0] >> 29) & 3);
    if (pages & (1 << 20)) pages -= 1 << 21;
    uint64_t literal = ((uintptr_t)stub & ~0xfffull) + pages * 4096 + ((stub[1] >> 10) & 0xfff) * 8;
    uint64_t target = dsc_lookup(lsk.base, "_lsk_iokit_user_client_trap");
    assert(target && target == *(uint64_t *)literal && target == (uintptr_t)g_iokit_trap);
    printf("_iokit_user_client_trap @ 0x%lx:", (uintptr_t)stub);
    for (unsigned i = 0; i < 12; i++) printf(" %02x", ((uint8_t *)stub)[i]);
    printf("; [0x%lx] = 0x%lx (LSK and SIGSYS)\n", literal, target);
}

int main(int argc, char **argv) {
    assert(argc == 1 || argc == 3);
    test_sigsys();
    test_platform_zva_synthetic();
    if (argc == 3) test_cache(argv[1], argv[2]);
    return 0;
}
