/* Host test: dyld linked-SDK / min-OS gates from LC_BUILD_VERSION / LC_VERSION_MIN_IPHONEOS.
   Values match staged App Store binaries (vendor-local/apps): Yattee 14.0/16.2, ChatGPT 18.0/27.2,
   Telegram legacy VMIN 11.0/16.2. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../loader/dyld_apis.c"

static uint64_t g_test_exe;
uint64_t dyld_exe_mh(void) { return g_test_exe; }

#define V(a, b, c) ((uint32_t)((a) << 16 | (b) << 8 | (c)))
#define BV(p, v) ((uint64_t)(uint32_t)(v) << 32 | (uint32_t)(p))
#define SET(y, m) BV(0xffffffffu, (uint32_t)(y) << 16 | (m) << 8 | 1)

struct fixture { struct mach_header_64 h; uint32_t lc[16]; };

static struct fixture build(uint32_t platform, uint32_t minos, uint32_t sdk) {
    struct fixture im = {0};
    im.h.magic = 0xfeedfacf; im.h.ncmds = 2; im.h.sizeofcmds = 16 + 24;
    uint32_t pre[4] = {0x1b + 0x100, 16, 0, 0};   /* unrelated command first */
    uint32_t bv[6] = {0x32, 24, platform, minos, sdk, 0};
    memcpy(im.lc, pre, 16); memcpy(im.lc + 4, bv, 24);
    return im;
}

static struct fixture vmin(uint32_t minos, uint32_t sdk) {
    struct fixture im = {0};
    im.h.magic = 0xfeedfacf; im.h.ncmds = 1; im.h.sizeofcmds = 16;
    uint32_t c[4] = {0x25, 16, minos, sdk};
    memcpy(im.lc, c, 16);
    return im;
}

static int slot_of(const char *name) {
    for (int i = 0; i < NSLOTS; i++)
        if (g_method_names[i].text && g_method_names[i].length == strlen(name) &&
            !memcmp(g_method_names[i].text, name, strlen(name))) return i;
    assert(!"slot");
    return -1;
}

static uint64_t call(const char *name, uint64_t a0, uint64_t a1) {
    uint64_t a[8] = {0, a0, a1};
    return dyld_api_call((uint64_t)slot_of(name), a);
}

int main(void) {
    dyld_apis_setup();
    struct fixture yattee = build(2, V(14, 0, 0), V(16, 2, 0));
    struct fixture chatgpt = build(2, V(18, 0, 0), V(27, 2, 0));
    struct fixture ios15 = build(2, V(15, 0, 0), V(15, 0, 0));
    struct fixture ios175 = build(2, V(17, 0, 0), V(17, 5, 0));
    struct fixture ios18 = build(2, V(16, 0, 0), V(18, 0, 0));
    struct fixture ios266 = build(2, V(17, 0, 0), V(26, 6, 0));
    struct fixture macos = build(1, V(14, 0, 0), V(15, 0, 0));
    struct fixture catalyst = build(6, V(14, 0, 0), V(17, 0, 0));
    struct fixture telegram = vmin(V(11, 0, 0), V(16, 2, 0));
    struct fixture none = {0}; none.h.magic = 0xfeedfacf;
    struct fixture bad = build(2, 0, 0); bad.lc[1] = 0x1000;   /* cmdsize overruns sizeofcmds */
    struct fixture garbage = {0};

    g_test_exe = (uint64_t)&yattee;
    assert(call("dyld_get_program_sdk_version", 0, 0) == V(16, 2, 0));
    assert(call("dyld_get_program_min_os_version", 0, 0) == V(14, 0, 0));
    assert(call("dyld_program_sdk_at_least", BV(2, V(16, 2, 0)), 0));
    assert(!call("dyld_program_sdk_at_least", BV(2, V(16, 3, 0)), 0));
    assert(!call("dyld_program_sdk_at_least", BV(2, V(18, 0, 0)), 0));
    assert(!call("dyld_program_sdk_at_least", BV(1, V(10, 0, 0)), 0));   /* wrong platform */
    assert(call("dyld_program_minos_at_least", BV(2, V(14, 0, 0)), 0));
    assert(!call("dyld_program_minos_at_least", BV(2, V(15, 0, 0)), 0));
    assert(call("dyld_program_sdk_at_least", SET(2022, 9), 0));          /* fall 2022 = iOS 16 */
    assert(!call("dyld_program_sdk_at_least", SET(2023, 3), 0));         /* spring 2023 = 16.4 */
    assert(!call("dyld_program_sdk_at_least", SET(2024, 9), 0));
    assert(call("dyld_get_program_sdk_version_token", 0, 0) == ((uint64_t)2 << 32 | V(16, 2, 0)));
    uint64_t tok = call("dyld_get_program_sdk_version_token", 0, 0);
    assert(call("dyld_version_token_get_platform", tok, 0) == 2);
    assert(call("dyld_version_token_at_least", tok, BV(2, V(16, 0, 0))));
    assert(!call("dyld_version_token_at_least", tok, BV(2, V(17, 0, 0))));
    assert(call("dyld_get_program_minos_version_token", 0, 0) == ((uint64_t)2 << 32 | V(14, 0, 0)));

    g_test_exe = (uint64_t)&chatgpt;
    assert(call("dyld_get_program_sdk_version", 0, 0) == V(27, 2, 0));
    assert(call("dyld_program_sdk_at_least", BV(2, V(26, 0, 0)), 0));
    assert(call("dyld_program_sdk_at_least", SET(2025, 9), 0));
    assert(call("dyld_program_minos_at_least", BV(2, V(18, 0, 0)), 0));
    assert(!call("dyld_program_minos_at_least", BV(2, V(18, 1, 0)), 0));

    /* per-image queries */
    assert(call("dyld_get_sdk_version", (uint64_t)&ios15, 0) == V(15, 0, 0));
    assert(call("dyld_get_min_os_version", (uint64_t)&ios175, 0) == V(17, 0, 0));
    assert(call("dyld_sdk_at_least", (uint64_t)&ios175, BV(2, V(17, 5, 0))));
    assert(!call("dyld_sdk_at_least", (uint64_t)&ios175, SET(2024, 9)));
    assert(call("dyld_sdk_at_least", (uint64_t)&ios18, SET(2024, 9)));
    assert(!call("dyld_sdk_at_least", (uint64_t)&ios18, SET(2025, 3)));  /* spring 2025 = 18.4 */
    assert(call("dyld_sdk_at_least", (uint64_t)&ios266, SET(2025, 9)));
    assert(call("dyld_minos_at_least", (uint64_t)&ios266, BV(2, V(17, 0, 0))));
    assert(!call("dyld_minos_at_least", (uint64_t)&ios266, BV(2, V(17, 0, 1))));
    assert(!call("dyld_sdk_at_least", (uint64_t)&macos, BV(2, V(1, 0, 0))));
    assert(call("dyld_sdk_at_least", (uint64_t)&macos, BV(1, V(15, 0, 0))));
    assert(!call("dyld_sdk_at_least", (uint64_t)&macos, SET(2020, 9)));
    assert(call("dyld_sdk_at_least", (uint64_t)&catalyst, BV(2, V(17, 0, 0))));
    assert(call("dyld_get_sdk_version", (uint64_t)&telegram, 0) == V(16, 2, 0));
    assert(call("dyld_get_min_os_version", (uint64_t)&telegram, 0) == V(11, 0, 0));
    assert(call("dyld_sdk_at_least", (uint64_t)&telegram, BV(2, V(16, 0, 0))));
    assert(!call("dyld_sdk_at_least", (uint64_t)&telegram, BV(2, V(17, 0, 0))));
    for (struct fixture *im = &none; im; im = im == &none ? &bad : im == &bad ? &garbage : 0) {
        assert(call("dyld_get_sdk_version", (uint64_t)im, 0) == 0);
        assert(!call("dyld_sdk_at_least", (uint64_t)im, BV(2, V(1, 0, 0))));
        assert(!call("dyld_minos_at_least", (uint64_t)im, BV(2, V(1, 0, 0))));
    }

    /* no executable recorded: previous behaviour (cache SDK 26.0, predicates true) */
    g_test_exe = 0;
    assert(call("dyld_get_program_sdk_version", 0, 0) == SDK_26);
    assert(call("dyld_program_sdk_at_least", BV(2, V(26, 0, 0)), 0));

    assert(dyld_version_set_to_ios(0x07e40901) == V(14, 0, 0));
    assert(dyld_version_set_to_ios(0x07e80901) == V(18, 0, 0));
    assert(dyld_version_set_to_ios(0x07e90901) == V(26, 0, 0));
    assert(dyld_version_set_to_ios(0x07e60a01) == V(16, 2, 0));
    assert(call("dyld_get_active_platform", 0, 0) == 2);
    assert(call("dyld_get_base_platform", 2, 0) == 2 && call("dyld_get_base_platform", 7, 0) == 2);
    assert(call("dyld_get_base_platform", 1, 0) == 1);
    assert(call("dyld_is_simulator_platform", 7, 0) && !call("dyld_is_simulator_platform", 2, 0));
    puts("dyld_sdk_gates_test: ok");
    return 0;
}
