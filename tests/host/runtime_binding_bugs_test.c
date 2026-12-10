/*
 * tests/host/runtime_binding_bugs_test.c - Regression tests for the loader
 * binding bugs found by the runtime review:
 *   1. strong chained import of an absolute-0 export (__objc_empty_vtable)
 *   2. LC_DYLD_INFO weak_bind must keep the rebased local definition
 *   3. libobjc's mutable-image block gets the __NSConcreteGlobalBlock isa
 *   4. _dyld_is_preoptimized_objc_image_loaded reads libobjc's isLoaded bit
 *   5. NSVersionOfLinkTimeLibrary / NSVersionOfRunTimeLibrary / _dyld_launch_mode
 *   6. dlsym RTLD_NEXT / RTLD_SELF search relative to the caller's image
 *   7. dlopen of a bundled framework that links @rpath frameworks already
 *      loaded at launch (Messenger RTCAndSpark.framework), with dlerror reasons
 *   8. dlopen of a classic LC_DYLD_INFO image (Discord MuxCore.framework)
 *
 * Compiles the real loader/dyld.c into this file (white-box access to its
 * static image tables) and links the other loader sources. No Apple code.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include "../../loader/dyld.c"

int rt_log_enabled;
uint64_t g_pagesize = 4096;
void rt_boot_stage(const char *stage) { (void)stage; }
int ldprintf(int fd, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    int r = vdprintf(fd, fmt, a);
    va_end(a);
    return r;
}
void die(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "die: ");
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
    abort();
}
uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) { (void)key; (void)disc; return value; }
uint64_t pac_auth(uint64_t value, unsigned key, uint64_t disc) { (void)key; (void)disc; return value; }
uint64_t pac_strip_code(uint64_t value) { return value; }
void commpage_setup(void) { abort(); }
void lsk_swap(uint64_t our_mh, uint64_t *out_patched) { (void)our_mh; (void)out_patched; abort(); }
void sigsys_allow_range(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; abort(); }

extern uint64_t dyld_api_call(uint64_t slot, uint64_t *args);
extern uint64_t dyld_api_call_from(uint64_t slot, uint64_t *args, uint64_t caller);
extern uint64_t dyld_test_objc_hdr_rw;

static const struct { uint16_t div; uint8_t addr_div; const char *name; } g_test_slots[] = {
#define IA 0
#define DA 2
#include "../../gen/data/dyld_apis_23G90.inc"
#undef IA
#undef DA
};

static uint64_t slot_of(const char *method) {
    char want[160];
    snprintf(want, sizeof want, "dyld4::APIs::%s(", method);
    for (size_t i = 0; i < sizeof g_test_slots / sizeof g_test_slots[0]; i++)
        if (!strncmp(g_test_slots[i].name, want, strlen(want))) return i;
    fprintf(stderr, "no slot %s\n", method);
    abort();
}

static uint64_t api(const char *method, uint64_t a0, uint64_t a1, uint64_t caller) {
    uint64_t args[8] = {0, a0, a1};
    return dyld_api_call_from(slot_of(method), args, caller);
}

/* ---- synthetic Mach-O images: __TEXT (one page), __LINKEDIT (export trie) ---- */
struct synth {
    uint8_t *buf;
    uint8_t *cp;
    uint32_t ncmds;
};

static void synth_begin(struct synth *s, uint32_t filetype) {
    s->buf = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(s->buf != MAP_FAILED);
    struct mach_header_64 *mh = (void *)s->buf;
    mh->magic = MH_MAGIC_64;
    mh->cputype = CPU_TYPE_ARM64;
    mh->filetype = filetype;
    s->cp = s->buf + sizeof *mh;
    s->ncmds = 0;
}

static void synth_text(struct synth *s, int objc_imageinfo) {
    struct segment_command_64 *sc = (void *)s->cp;
    *sc = (struct segment_command_64){ .cmd = LC_SEGMENT_64, .vmaddr = 0, .vmsize = 4096,
                                       .filesize = 4096, .maxprot = 5, .initprot = 5 };
    memcpy(sc->segname, "__TEXT", 7);
    sc->cmdsize = sizeof *sc;
    if (objc_imageinfo) {
        struct section_64 *se = (void *)(sc + 1);
        memset(se, 0, sizeof *se);
        memcpy(se->sectname, "__objc_imageinfo", 16);
        memcpy(se->segname, "__TEXT", 7);
        se->addr = 0xf00;
        se->size = 8;
        sc->nsects = 1;
        sc->cmdsize += sizeof *se;
    }
    s->cp += sc->cmdsize;
    s->ncmds++;
}

/* One-symbol export trie in the second page, image-relative value. */
static void synth_export(struct synth *s, const char *sym, uint64_t value) {
    struct segment_command_64 *le = (void *)s->cp;
    *le = (struct segment_command_64){ .cmd = LC_SEGMENT_64, .cmdsize = sizeof *le, .vmaddr = 4096,
                                       .vmsize = 4096, .fileoff = 4096, .filesize = 4096,
                                       .maxprot = 1, .initprot = 1 };
    memcpy(le->segname, "__LINKEDIT", 11);
    s->cp += sizeof *le;
    s->ncmds++;
    uint8_t *trie = s->buf + 4096;
    size_t p = 0, l = strlen(sym);
    trie[p++] = 0;
    trie[p++] = 1;
    memcpy(trie + p, sym, l + 1);
    p += l + 1;
    size_t child = p++;
    trie[child] = (uint8_t)p;
    assert(p < 128 && value < 128);
    trie[p++] = 2;      /* terminal size: flags + value */
    trie[p++] = 0;      /* regular */
    trie[p++] = (uint8_t)value;
    trie[p++] = 0;
    struct linkedit_data_command *et = (void *)s->cp;
    *et = (struct linkedit_data_command){ .cmd = LC_DYLD_EXPORTS_TRIE, .cmdsize = sizeof *et,
                                          .dataoff = 4096, .datasize = (uint32_t)p };
    s->cp += sizeof *et;
    s->ncmds++;
}

static void synth_dylib(struct synth *s, uint32_t cmd, const char *name, uint32_t current) {
    uint32_t *lc = (uint32_t *)s->cp;
    size_t l = strlen(name) + 1, size = (24 + l + 7) & ~(size_t)7;
    memset(lc, 0, size);
    lc[0] = cmd;
    lc[1] = (uint32_t)size;
    lc[2] = 24;
    lc[4] = current;
    lc[5] = 0x10000;
    memcpy(s->cp + 24, name, l);
    s->cp += size;
    s->ncmds++;
}

static uint64_t synth_end(struct synth *s) {
    struct mach_header_64 *mh = (void *)s->buf;
    mh->ncmds = s->ncmds;
    mh->sizeofcmds = (uint32_t)(s->cp - (s->buf + sizeof *mh));
    assert(mh->sizeofcmds < 0xf00);
    return (uint64_t)(uintptr_t)s->buf;
}

static void reset_loader_state(void) {
    g_nimg = 0;
    memset(g_image_slots, 0, sizeof g_image_slots);
    memset(g_images, 0, sizeof g_images);
    memset(g_img_exports, 0, sizeof g_img_exports);
    memset(g_img_local, 0, sizeof g_img_local);
    memset(g_img_inited, 0, sizeof g_img_inited);
    memset(&g_image_infos, 0, sizeof g_image_infos);
    g_image_infos.version = 2;
    g_image_infos.images = g_images;
    memset(&g_exe, 0, sizeof g_exe);
    memset(g_bind_libraries, 0, sizeof g_bind_libraries);
    memset(g_frameworks, 0, sizeof g_frameworks);
    memset(g_framework_keys, 0, sizeof g_framework_keys);
    g_nframeworks = 0;
}

/* Register an already mapped image as an embedded framework so "@rpath/"
 * dependency names resolve without a shared cache. Bases must ascend. */
static void publish_framework(uint64_t mh, const char *install) {
    int i = g_nframeworks;
    assert(i == 0 || g_frameworks[i - 1].base < mh);
    g_frameworks[i].base = mh;
    g_frameworks[i].path = install;
    snprintf(g_framework_install_names[i], sizeof g_framework_install_names[i], "%s", install);
    snprintf(g_framework_paths[i], sizeof g_framework_paths[i], "%s", install);
    g_nframeworks = i + 1;
}

/* ---- 1. chained fixups: strong absolute-0 export ---- */
static int abs0_resolve(const struct image *img, int ord, const char *sym, int weak, uint64_t *out) {
    (void)img; (void)ord; (void)weak;
    *out = 0;
    if (!strcmp(sym, "__objc_empty_vtable")) return 1;   /* found, absolute 0 */
    if (!strcmp(sym, "_present")) { *out = 0x180001000ull; return 1; }
    return 0;
}

static int chained_one_import(const char *sym, int weak) {
    uint8_t blob[256] = {0};
    struct dyld_chained_fixups_header *fh = (void *)blob;
    fh->starts_offset = sizeof *fh;
    fh->imports_offset = 128;
    fh->symbols_offset = 160;
    fh->imports_count = 1;
    fh->imports_format = 1;
    struct dyld_chained_starts_in_image *si = (void *)(blob + fh->starts_offset);
    si->seg_count = 1;
    uint32_t imp0 = 1u | ((uint32_t)weak << 8);
    memcpy(blob + fh->imports_offset, &imp0, sizeof imp0);
    strcpy((char *)blob + fh->symbols_offset, sym);
    struct linkedit_data_command lc = { .cmd = LC_DYLD_CHAINED_FIXUPS, .cmdsize = sizeof lc,
                                        .dataoff = 0, .datasize = sizeof blob };
    struct image img = { .path = "Abs0Test", .file = blob, .file_size = sizeof blob,
                         .base = 0x100000000ull, .nsegs = 1, .chained_cmd = &lc };
    img.segs[0] = (struct img_seg){ .addr = 0x100000000ull, .size = 4096, .prot = PROT_READ | PROT_WRITE };
    return macho_chained_fixup(&img, abs0_resolve);
}

static void test_chained_abs0(void) {
    assert(chained_one_import("__objc_empty_vtable", 0) == 1);
    assert(chained_one_import("_present", 0) == 1);
    assert(chained_one_import("_missing", 1) == 1);   /* weak import: bound to 0 */
    assert(chained_one_import("_missing", 0) == 0);   /* strong miss still fails */
    printf("ok 1 chained strong absolute-0 import accepted, strong miss rejected\n");
}

/* ---- 2. weak_bind keeps the local definition when nothing exports it ---- */
static int weak_checked(const struct image *img, int ord, const char *sym, int weak, uint64_t *out) {
    (void)img; (void)ord;
    assert(weak == 1);
    if (!strcmp(sym, "__ZTV8Exported")) { *out = 0x200005000ull; return 1; }
    *out = 0;
    return 0;
}

static void test_weak_bind_keeps_local(void) {
    macho_bind_resolver_checked = weak_checked;
    uint64_t *slots = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(slots != MAP_FAILED);
    slots[0] = 0x100001234ull;   /* rebased local weak definition */
    slots[1] = 0x100005678ull;
    /* seg 0 off 0: SYMBOL _ZTV7LocalWk, DO_BIND; SYMBOL __ZTV8Exported, DO_BIND (off 8) */
    static const uint8_t ops[] = {
        0x70, 0x00,
        0x40, '_', '_', 'Z', 'T', 'V', '7', 'L', 'o', 'c', 'a', 'l', 'W', 'k', 0,
        0x90,
        0x40, '_', '_', 'Z', 'T', 'V', '8', 'E', 'x', 'p', 'o', 'r', 't', 'e', 'd', 0,
        0x90,
        0x00
    };
    struct dyld_info_command di = { .cmd = LC_DYLD_INFO_ONLY, .cmdsize = sizeof di,
                                    .weak_bind_off = 0, .weak_bind_size = sizeof ops };
    struct image img = { .path = "WeakBindTest", .nsegs = 1, .file = ops, .file_size = sizeof ops,
                         .dyldinfo_cmd = &di };
    img.segs[0] = (struct img_seg){ .addr = (uint64_t)(uintptr_t)slots, .size = 4096,
                                    .prot = PROT_READ | PROT_WRITE };
    macho_fixup(&img);
    assert(slots[0] == 0x100001234ull);   /* not exported elsewhere: local definition stays */
    assert(slots[1] == 0x200005000ull);   /* coalesced to the exported definition */
    macho_bind_resolver_checked = NULL;
    munmap(slots, 4096);
    printf("ok 2 weak_bind keeps unexported local definition, coalesces exported one\n");
}

/* ---- 3. mutable-image block isa from __NSConcreteGlobalBlock ---- */
static void *g_seen_block;
static uint32_t g_seen_count;
static void objc_mapped_cb(uint32_t count, const struct objc_mapped_info *infos, void *block) {
    (void)infos;
    g_seen_count = count;
    g_seen_block = block;
}

static void test_mutable_block_isa(void) {
    reset_loader_state();
    dyld_apis_setup();
    struct synth blocks;
    synth_begin(&blocks, MH_DYLIB);
    synth_text(&blocks, 1);
    synth_export(&blocks, "__NSConcreteGlobalBlock", 0x40);
    uint64_t mh = synth_end(&blocks);
    assert(add_image(mh, "/usr/lib/system/libsystem_blocks.dylib"));
    publish_images(0);
    struct { uint64_t version, mapped, init, unmapped, patch_class; } cb =
        { 4, (uint64_t)(uintptr_t)objc_mapped_cb, 0, 0, 0 };
    api("_dyld_objc_register_callbacks", (uint64_t)(uintptr_t)&cb, 0, 0);
    assert(g_seen_count == 1 && g_seen_block);
    assert(*(uint64_t *)g_seen_block == mh + 0x40);
    printf("ok 3 mutable-image block isa = __NSConcreteGlobalBlock (0x%llx)\n",
           (unsigned long long)*(uint64_t *)g_seen_block);
}

/* ---- 4. _dyld_is_preoptimized_objc_image_loaded ---- */
static void test_objc_image_loaded(void) {
    static uint32_t rw[2 + 2 * 4] = {4, 8};
    uint64_t *entries = (uint64_t *)(rw + 2);
    dyld_test_objc_hdr_rw = 0;
    assert(api("_dyld_is_preoptimized_objc_image_loaded", 2, 0, 0) == 0);   /* no table */
    dyld_test_objc_hdr_rw = (uint64_t)(uintptr_t)rw;
    assert(api("_dyld_is_preoptimized_objc_image_loaded", 2, 0, 0) == 0);
    entries[2] = 1 | (5ull << 2);   /* isLoaded, plus "next" bits */
    entries[3] = 2;                  /* allClassesRealized only */
    assert(api("_dyld_is_preoptimized_objc_image_loaded", 2, 0, 0) == 1);
    assert(api("_dyld_is_preoptimized_objc_image_loaded", 3, 0, 0) == 0);
    assert(api("_dyld_is_preoptimized_objc_image_loaded", 4, 0, 0) == 0);   /* out of range */
    assert(api("_dyld_is_preoptimized_objc_image_loaded", 3500, 0, 0) == 0);
    dyld_test_objc_hdr_rw = 0;
    printf("ok 4 preoptimized objc image loaded follows the isLoaded bit\n");
}

/* ---- 5. NSVersionOf*Library, _dyld_launch_mode ---- */
static void test_library_versions(void) {
    reset_loader_state();
    struct synth exe, libz;
    synth_begin(&exe, MH_EXECUTE);
    synth_text(&exe, 0);
    synth_dylib(&exe, LC_LOAD_DYLIB, "/usr/lib/libSystem.B.dylib", 0x05470000);
    synth_dylib(&exe, LC_LOAD_DYLIB, "/System/Library/Frameworks/UIKit.framework/UIKit", 0x1e2b0300);
    synth_dylib(&exe, LC_LOAD_WEAK_DYLIB, "/usr/lib/libz.1.dylib", 0x010203);
    g_exe.base = synth_end(&exe);
    synth_begin(&libz, MH_DYLIB);
    synth_text(&libz, 0);
    synth_dylib(&libz, 0xd /* LC_ID_DYLIB */, "/usr/lib/libz.1.dylib", 0x010302);
    uint64_t z = synth_end(&libz);
    assert(add_image(g_exe.base, "/app/Exe") && add_image(z, "/usr/lib/libz.1.dylib"));
    publish_images(0);

    assert(api("NSVersionOfLinkTimeLibrary", (uintptr_t)"System", 0, 0) == 0x05470000);
    assert(api("NSVersionOfLinkTimeLibrary", (uintptr_t)"UIKit", 0, 0) == 0x1e2b0300);
    assert(api("NSVersionOfLinkTimeLibrary", (uintptr_t)"z", 0, 0) == 0x010203);
    assert((int32_t)api("NSVersionOfLinkTimeLibrary", (uintptr_t)"Foundation", 0, 0) == -1);
    assert((int32_t)api("NSVersionOfLinkTimeLibrary", (uintptr_t)"libSystem", 0, 0) == -1);
    assert(api("NSVersionOfRunTimeLibrary", (uintptr_t)"z", 0, 0) == 0x010302);
    assert((int32_t)api("NSVersionOfRunTimeLibrary", (uintptr_t)"UIKit", 0, 0) == -1);
    assert(api("_dyld_launch_mode", 0, 0, 0) == 0x40);
    printf("ok 5 NSVersionOfLinkTimeLibrary/RunTimeLibrary from load commands, launch mode 0x40\n");
}

/* ---- 6. RTLD_NEXT / RTLD_SELF ---- */
static void test_rtld_next_self(void) {
    reset_loader_state();
    dyld_apis_setup();
    struct synth s[5];
    uint64_t mh[5];
    static const char *const names[5] = {"exe", "@rpath/A.framework/A", "@rpath/B.framework/B",
                                         "@rpath/U.framework/U", "@rpath/X.framework/X"};
    /* exe -> A -> B; A -> (upward) U; X exports the symbol but is nobody's dependency. */
    for (int i = 0; i < 5; i++) {
        synth_begin(&s[i], i ? MH_DYLIB : MH_EXECUTE);
        synth_text(&s[i], 0);
        if (i == 0) synth_dylib(&s[i], LC_LOAD_DYLIB, names[1], 0x10000);
        if (i == 1) {
            synth_dylib(&s[i], LC_LOAD_UPWARD_DYLIB, names[3], 0x10000);
            synth_dylib(&s[i], LC_LOAD_DYLIB, names[2], 0x10000);
        }
        if (i != 2) synth_export(&s[i], "_target_fn", 0x10 * (i + 1));
        mh[i] = synth_end(&s[i]);
    }
    /* B exports a different symbol only, so NEXT from A must not stop at B. */
    synth_export(&s[2], "_other_fn", 0x30);
    mh[2] = synth_end(&s[2]);
    uint64_t order[4] = {mh[1], mh[2], mh[3], mh[4]};
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++)
            if (order[j] < order[i]) { uint64_t t = order[i]; order[i] = order[j]; order[j] = t; }
    for (int i = 0; i < 4; i++)
        for (int k = 1; k < 5; k++)
            if (mh[k] == order[i]) publish_framework(mh[k], names[k]);
    g_exe.base = mh[0];
    for (int i = 0; i < 5; i++) assert(add_image(mh[i], names[i]));
    publish_images(0);

    uint64_t in_exe = mh[0] + 0x800, in_a = mh[1] + 0x800, in_b = mh[2] + 0x800;
    assert(dyld_dlsym((uint64_t)-2, "target_fn") == mh[0] + 0x10);
    assert(dyld_dlsym_from((uint64_t)-1, "target_fn", in_exe) == mh[1] + 0x20);   /* exe -> A */
    assert(dyld_dlsym_from((uint64_t)-3, "target_fn", in_exe) == mh[0] + 0x10);
    assert(dyld_dlsym_from((uint64_t)-3, "target_fn", in_a) == mh[1] + 0x20);
    /* NEXT from A: B lacks it, upward U and unrelated X are not searched. */
    assert(dyld_dlsym_from((uint64_t)-1, "target_fn", in_a) == 0);
    assert(dyld_dlsym_from((uint64_t)-1, "other_fn", in_a) == mh[2] + 0x30);
    assert(dyld_dlsym_from((uint64_t)-1, "other_fn", in_exe) == mh[2] + 0x30);
    assert(dyld_dlsym_from((uint64_t)-1, "target_fn", in_b) == 0);
    /* Unknown (loader-internal) caller: load-order search. */
    assert(dyld_dlsym_from((uint64_t)-1, "target_fn", 0) == mh[0] + 0x10);
    /* Through libdyld's slot: caller = the guest's return address. */
    assert(api("dlsym", (uint64_t)-1, (uintptr_t)"target_fn", in_exe) == mh[1] + 0x20);
    assert(api("dlsym", (uint64_t)-3, (uintptr_t)"target_fn", in_a) == mh[1] + 0x20);
    printf("ok 6 dlsym RTLD_NEXT/RTLD_SELF follow the caller's dependency graph\n");
}


/* ---- 7. dlopen of a bundle framework with @rpath dependencies ---- */
static void put_cmd(uint8_t *f, size_t *off, uint32_t *ncmds, const void *cmd, size_t size) {
    memcpy(f + *off, cmd, size);
    *off += size;
    ++*ncmds;
}

static void put_dylib_cmd(uint8_t *f, size_t *off, uint32_t *ncmds, uint32_t cmd, const char *name) {
    size_t l = strlen(name) + 1, size = (24 + l + 7) & ~(size_t)7;
    uint32_t head[6] = {cmd, (uint32_t)size, 24, 0, 0x10000, 0x10000};
    memset(f + *off, 0, size);
    memcpy(f + *off, head, sizeof head);
    memcpy(f + *off + 24, name, l);
    *off += size;
    ++*ncmds;
}

/* Thin arm64 MH_DYLIB: __TEXT, __DATA (one chained bind of `import` from
 * ordinal 1 at offset 0), __LINKEDIT (chained fixups), LC_RPATH, one dep. */
static void write_plugin_ex(const char *path, const char *dep, const char *import, const char *export) {
    static uint8_t f[3 * 4096];
    memset(f, 0, sizeof f);
    struct mach_header_64 *mh = (void *)f;
    *mh = (struct mach_header_64){ .magic = MH_MAGIC_64, .cputype = CPU_TYPE_ARM64, .filetype = MH_DYLIB };
    size_t off = sizeof *mh;
    uint32_t n = 0;
    static const char *const names[3] = {"__TEXT", "__DATA", "__LINKEDIT"};
    static const uint32_t prots[3] = {5, 3, 1};
    for (int i = 0; i < 3; i++) {
        struct segment_command_64 sc = { .cmd = LC_SEGMENT_64, .cmdsize = sizeof sc, .vmaddr = 4096u * i,
                                         .vmsize = 4096, .fileoff = 4096u * i, .filesize = 4096,
                                         .maxprot = prots[i], .initprot = prots[i] };
        memcpy(sc.segname, names[i], strlen(names[i]));
        put_cmd(f, &off, &n, &sc, sizeof sc);
    }
    /* chained fixups blob at 8192 */
    uint8_t *blob = f + 8192;
    struct dyld_chained_fixups_header *h = (void *)blob;
    *h = (struct dyld_chained_fixups_header){ .starts_offset = 32, .imports_offset = 96,
                                              .symbols_offset = 100, .imports_count = 1, .imports_format = 1 };
    uint32_t *starts = (uint32_t *)(blob + 32);
    starts[0] = 3; starts[1] = 0; starts[2] = 16; starts[3] = 0;   /* seg_info_offset[1] -> blob+48 */
    uint8_t *seg = blob + 48;
    uint32_t size = 24; uint16_t ps = 4096, fmt = DYLD_CHAINED_PTR_64_OFFSET, pc = 1, start = 0;
    uint64_t segoff = 4096;
    memcpy(seg, &size, 4); memcpy(seg + 4, &ps, 2); memcpy(seg + 6, &fmt, 2);
    memcpy(seg + 8, &segoff, 8); memcpy(seg + 20, &pc, 2); memcpy(seg + 22, &start, 2);
    uint32_t imp = 1u;   /* ordinal 1, strong, name offset 0 */
    memcpy(blob + 96, &imp, 4);
    strcpy((char *)blob + 100, import);
    uint64_t bind = 1ull << 63;   /* bind, ordinal 0 (import 0), no next */
    memcpy(f + 4096, &bind, 8);
    struct linkedit_data_command cf = { .cmd = LC_DYLD_CHAINED_FIXUPS, .cmdsize = sizeof cf,
                                        .dataoff = 8192, .datasize = 256 };
    put_cmd(f, &off, &n, &cf, sizeof cf);
    {   /* LC_RPATH: cmd, cmdsize, path offset 12 */
        uint8_t rp[40] = {0};
        uint32_t rc[3] = {LC_RPATH, sizeof rp, 12};
        memcpy(rp, rc, sizeof rc);
        memcpy(rp + 12, "@executable_path/Frameworks", 28);
        put_cmd(f, &off, &n, rp, sizeof rp);
    }
    put_dylib_cmd(f, &off, &n, LC_LOAD_DYLIB, dep);
    if (export) {   /* one-symbol trie at linkedit+512, value 0x10 */
        uint8_t *t = f + 8192 + 512;
        size_t p = 0, l = strlen(export);
        t[p++] = 0; t[p++] = 1;
        memcpy(t + p, export, l + 1); p += l + 1;
        size_t child = p++;
        t[child] = (uint8_t)p;
        t[p++] = 2; t[p++] = 0; t[p++] = 0x10; t[p++] = 0;
        struct linkedit_data_command et = { .cmd = LC_DYLD_EXPORTS_TRIE, .cmdsize = sizeof et,
                                            .dataoff = 8192 + 512, .datasize = (uint32_t)p };
        put_cmd(f, &off, &n, &et, sizeof et);
    }
    mh->ncmds = n;
    mh->sizeofcmds = (uint32_t)(off - sizeof *mh);
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    assert(fd >= 0 && write(fd, f, sizeof f) == (ssize_t)sizeof f);
    close(fd);
}

static void write_plugin(const char *path, const char *dep, const char *import) {
    write_plugin_ex(path, dep, import, NULL);
}

static void test_dlopen_rpath_plugin(void) {
    reset_loader_state();
    dyld_apis_setup();
    char dir[] = "/tmp/rbt-XXXXXX", path[512];
    assert(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/Test.app", dir); assert(!mkdir(path, 0755));
    snprintf(path, sizeof path, "%s/Test.app/Frameworks", dir); assert(!mkdir(path, 0755));
    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework", dir); assert(!mkdir(path, 0755));
    char exe_path[512];
    snprintf(exe_path, sizeof exe_path, "%s/Test.app/Test", dir);
    set_app_dir_from_exe(exe_path);
    g_bundle_dir[0] = 0;

    struct synth exe, dep;
    synth_begin(&exe, MH_EXECUTE);
    synth_text(&exe, 0);
    g_exe.base = synth_end(&exe);
    synth_begin(&dep, MH_DYLIB);
    synth_text(&dep, 0);
    synth_export(&dep, "_dep_fn", 0x24);
    uint64_t dep_mh = synth_end(&dep);
    char dep_path[512];
    snprintf(dep_path, sizeof dep_path, "%s/Test.app/Frameworks/Dep.framework/Dep", dir);
    publish_framework(dep_mh, "@rpath/Dep.framework/Dep");
    snprintf(g_framework_paths[0], sizeof g_framework_paths[0], "%s", dep_path);
    assert(add_image(g_exe.base, g_exe_abs_path) && add_image(dep_mh, "@rpath/Dep.framework/Dep"));
    publish_images(0);
    g_img_inited[0] = g_img_inited[1] = 1;

    char why[160];
    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework/P", dir);
    write_plugin(path, "@rpath/Dep.framework/Dep", "_dep_fn");
    uint64_t mh = dyld_dlopen_why(path, 2 /* RTLD_NOW */, why, sizeof why);
    if (!mh) fprintf(stderr, "dlopen P: %s\n", why);
    assert(mh && plugin_address(mh) && !why[0]);
    assert(*(uint64_t *)(uintptr_t)(mh + 4096) == dep_mh + 0x24);   /* bound through @rpath */
    assert(dyld_dlopen_why(path, 2, why, sizeof why) == mh);          /* same handle */

    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework/Q", dir);
    write_plugin(path, "@rpath/Missing.framework/Missing", "_dep_fn");
    assert(!dyld_dlopen_why(path, 2, why, sizeof why));
    assert(!strcmp(why, "missing-dependency:@rpath/Missing.framework/Missing"));

    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework/R", dir);
    write_plugin(path, "@rpath/Dep.framework/Dep", "_absent_fn");
    assert(!dyld_dlopen_why(path, 2, why, sizeof why));
    assert(!strcmp(why, "missing-symbol:_absent_fn"));

    /* A bundled dependency that is not loaded yet is dlopen'd first. */
    char d2[512];
    snprintf(d2, sizeof d2, "%s/Test.app/Frameworks/D2.framework", dir); assert(!mkdir(d2, 0755));
    snprintf(d2, sizeof d2, "%s/Test.app/Frameworks/D2.framework/D2", dir);
    write_plugin_ex(d2, "@rpath/Dep.framework/Dep", "_dep_fn", "_d2_fn");
    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework/P2", dir);
    write_plugin(path, "@rpath/D2.framework/D2", "_d2_fn");
    assert(dyld_dlopen_preflight(path));   /* preflight maps nothing permanently */
    assert(loaded_path(d2) < 0);
    uint64_t p2 = dyld_dlopen_why(path, 2, why, sizeof why);
    if (!p2) fprintf(stderr, "dlopen P2: %s\n", why);
    int i_d2 = loaded_path(d2), i_p2 = image_index(p2);
    assert(p2 && i_d2 >= 0 && i_p2 > i_d2);   /* dependency first */
    uint64_t d2_mh = g_images[i_d2].load_address;
    assert(*(uint64_t *)(uintptr_t)(d2_mh + 4096) == dep_mh + 0x24);
    assert(*(uint64_t *)(uintptr_t)(p2 + 4096) == d2_mh + 0x10);
    assert(g_img_inited[i_d2] == 1 && g_img_inited[i_p2] == 1);

    /* A failing bundled dependency names itself and its own reason. */
    char d3[512];
    snprintf(d3, sizeof d3, "%s/Test.app/Frameworks/D3.framework", dir); assert(!mkdir(d3, 0755));
    snprintf(d3, sizeof d3, "%s/Test.app/Frameworks/D3.framework/D3", dir);
    write_plugin(d3, "@rpath/Missing.framework/Missing", "_dep_fn");
    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework/P3", dir);
    write_plugin(path, "@rpath/D3.framework/D3", "_x");
    assert(!dyld_dlopen_why(path, 2, why, sizeof why));
    assert(!strcmp(why, "@rpath/D3.framework/D3:missing-dependency:@rpath/Missing.framework/Missing"));

    snprintf(path, sizeof path, "%s/Test.app/Frameworks/P.framework/none", dir);
    assert(!dyld_dlopen_why(path, 2, why, sizeof why) && !strcmp(why, "not-found"));

    /* dlerror carries the reason through libdyld's dlopen slot. */
    assert(!api("dlopen", (uintptr_t)path, 2, 0));
    const char *e = (const char *)(uintptr_t)api("dlerror", 0, 0, 0);
    assert(e && strstr(e, "): not-found"));
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    assert(system(cmd) == 0);
    printf("ok 7 dlopen of a bundle framework with @rpath deps; failure reasons reach dlerror\n");
}

/* ---- 8. dlopen of an LC_DYLD_INFO (classic opcodes) bundle image ---- */
static void write_classic_plugin(const char *path, const char *dep, const char *eager, const char *lazy) {
    static uint8_t f[3 * 4096];
    memset(f, 0, sizeof f);
    struct mach_header_64 *mh = (void *)f;
    *mh = (struct mach_header_64){ .magic = MH_MAGIC_64, .cputype = CPU_TYPE_ARM64, .filetype = MH_DYLIB };
    size_t off = sizeof *mh;
    uint32_t n = 0;
    static const char *const names[3] = {"__TEXT", "__DATA", "__LINKEDIT"};
    static const uint32_t prots[3] = {5, 3, 1};
    for (int i = 0; i < 3; i++) {
        struct segment_command_64 sc = { .cmd = LC_SEGMENT_64, .cmdsize = sizeof sc, .vmaddr = 4096u * i,
                                         .vmsize = 4096, .fileoff = 4096u * i, .filesize = 4096,
                                         .maxprot = prots[i], .initprot = prots[i] };
        memcpy(sc.segname, names[i], strlen(names[i]));
        put_cmd(f, &off, &n, &sc, sizeof sc);
    }
    uint64_t local = 0x20;                       /* unslid pointer into __TEXT */
    memcpy(f + 4096 + 8, &local, 8);
    uint8_t *le = f + 8192;
    size_t r = 0, b = 64, l = 128;
    const uint8_t rebase[] = {0x11, 0x21, 0x08, 0x51, 0x00};
    memcpy(le + r, rebase, sizeof rebase);
    le[b++] = 0x11; le[b++] = 0x40;
    strcpy((char *)le + b, eager); b += strlen(eager) + 1;
    le[b++] = 0x51; le[b++] = 0x71; le[b++] = 0x00; le[b++] = 0x90; le[b++] = 0x00;
    le[l++] = 0x71; le[l++] = 0x10; le[l++] = 0x11; le[l++] = 0x40;
    strcpy((char *)le + l, lazy); l += strlen(lazy) + 1;
    le[l++] = 0x90; le[l++] = 0x00;
    struct dyld_info_command di = { .cmd = LC_DYLD_INFO_ONLY, .cmdsize = sizeof di,
                                    .rebase_off = 8192, .rebase_size = sizeof rebase,
                                    .bind_off = 8192 + 64, .bind_size = (uint32_t)(b - 64),
                                    .lazy_bind_off = 8192 + 128, .lazy_bind_size = (uint32_t)(l - 128) };
    put_cmd(f, &off, &n, &di, sizeof di);
    uint8_t rp[40] = {0};
    uint32_t rc[3] = {LC_RPATH, sizeof rp, 12};
    memcpy(rp, rc, sizeof rc);
    memcpy(rp + 12, "@executable_path/Frameworks", 28);
    put_cmd(f, &off, &n, rp, sizeof rp);
    put_dylib_cmd(f, &off, &n, LC_LOAD_DYLIB, dep);
    mh->ncmds = n;
    mh->sizeofcmds = (uint32_t)(off - sizeof *mh);
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    assert(fd >= 0 && write(fd, f, sizeof f) == (ssize_t)sizeof f);
    close(fd);
}

static void test_dlopen_dyldinfo_plugin(void) {
    reset_loader_state();
    char dir[] = "/tmp/rbt-XXXXXX", path[512], exe_path[512];
    assert(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/Test.app", dir); assert(!mkdir(path, 0755));
    snprintf(path, sizeof path, "%s/Test.app/Frameworks", dir); assert(!mkdir(path, 0755));
    snprintf(path, sizeof path, "%s/Test.app/Frameworks/C.framework", dir); assert(!mkdir(path, 0755));
    snprintf(exe_path, sizeof exe_path, "%s/Test.app/Test", dir);
    set_app_dir_from_exe(exe_path);
    g_bundle_dir[0] = 0;
    struct synth exe, dep;
    synth_begin(&exe, MH_EXECUTE);
    synth_text(&exe, 0);
    g_exe.base = synth_end(&exe);
    synth_begin(&dep, MH_DYLIB);
    synth_text(&dep, 0);
    synth_export(&dep, "_dep_fn", 0x24);
    uint64_t dep_mh = synth_end(&dep);
    publish_framework(dep_mh, "@rpath/Dep.framework/Dep");
    assert(add_image(g_exe.base, exe_path) && add_image(dep_mh, "@rpath/Dep.framework/Dep"));
    publish_images(0);
    g_img_inited[0] = g_img_inited[1] = 1;

    char why[160];
    snprintf(path, sizeof path, "%s/Test.app/Frameworks/C.framework/C", dir);
    write_classic_plugin(path, "@rpath/Dep.framework/Dep", "_dep_fn", "_absent_lazy");
    uint64_t mh = dyld_dlopen_why(path, 2, why, sizeof why);
    if (!mh) fprintf(stderr, "dlopen C: %s\n", why);
    assert(mh);
    const uint64_t *data = (const uint64_t *)(uintptr_t)(mh + 4096);
    assert(data[0] == dep_mh + 0x24);                                   /* bind */
    assert(data[1] == mh + 0x20);                                       /* rebase */
    assert(data[2] == (uint64_t)(uintptr_t)macho_missing_lazy_symbol); /* missing lazy: trap */

    snprintf(path, sizeof path, "%s/Test.app/Frameworks/C.framework/C2", dir);
    write_classic_plugin(path, "@rpath/Dep.framework/Dep", "_absent", "_dep_fn");
    assert(!dyld_dlopen_why(path, 2, why, sizeof why));
    assert(!strcmp(why, "missing-symbol:_absent"));   /* fails the dlopen, guest survives */
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    assert(system(cmd) == 0);
    printf("ok 8 dlopen of a classic LC_DYLD_INFO image: rebase, bind, lazy trap, missing symbol\n");
}

int main(void) {
    g_pagesize = (uint64_t)sysconf(_SC_PAGESIZE);
    test_chained_abs0();
    test_weak_bind_keeps_local();
    test_mutable_block_isa();
    test_objc_image_loaded();
    test_library_versions();
    test_rtld_next_self();
    test_dlopen_rpath_plugin();
    test_dlopen_dyldinfo_plugin();
    printf("runtime_binding: 8 groups passed\n");
    return 0;
}
