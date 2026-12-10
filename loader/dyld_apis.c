/* Fake dyld4::gAPIs object for libdyld (ARCHITECTURE.md §12). Orchestrator-owned.
   libdyld calls: obj = *gAPIs; vt = autda(*obj, blend(obj, 0x63fa)); braa(vt[slot], blend(&vt[slot], div_slot)).
   We build obj + vtable in our memory, sign with the live keys (NOPs in arm64 PAC mode), point gAPIs at it.
   Slot layout and diversities: gen/data/dyld_apis_23G90.tsv (task 004). */
#include "dyld.h"
#include "macho.h"
#include "rt.h"
#include "sys.h"

#define GAPIS_ADDR      0x1ec954040ull   /* __ZN5dyld45gAPIsE in libdyld, __TPRO_CONST */
#define GAPIS_OBJ_DISC  0x63fa
#define NSLOTS          136

extern uint64_t g_pagesize;
uint64_t dyld_exe_mh(void);
#include "dyld.h"
#include "dsc.h"
#include "objc_opt.h"
#include "swift_opt.h"
const char *dyld_exe_path(void);

/* dlerror: per-thread last error, cleared on read (dlfcn(3)). Threads are keyed
   by kernel tid because guest TLS belongs to the iOS runtime. */
#define DLERR_SLOTS 128
#define DLERR_LEN   320
struct dlerr_slot { int tid; int pending; char msg[DLERR_LEN]; char out[DLERR_LEN]; };
static struct dlerr_slot g_dlerr[DLERR_SLOTS];
#ifndef DLERR_TID
#define DLERR_TID() ((int)sys0(SYS_gettid))
#endif

static struct dlerr_slot *dlerr_slot(int create) {
    int tid = DLERR_TID();
    unsigned h = (unsigned)tid % DLERR_SLOTS;
    for (unsigned i = 0; i < DLERR_SLOTS; i++) {
        struct dlerr_slot *s = &g_dlerr[(h + i) % DLERR_SLOTS];
        int cur = __atomic_load_n(&s->tid, __ATOMIC_ACQUIRE);
        if (cur == tid) return s;
        if (!cur) {
            if (!create) return 0;
            int z = 0;
            if (__atomic_compare_exchange_n(&s->tid, &z, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || z == tid) return s;
        }
    }
    return create ? &g_dlerr[h] : 0; /* table full: share a slot rather than drop the error */
}

static size_t dlerr_put(char *d, size_t o, const char *s) {
    while (s && *s && o + 1 < DLERR_LEN) d[o++] = *s++;
    d[o] = 0;
    return o;
}

static size_t dlerr_hex(char *d, size_t o, uint64_t v) {
    char b[19] = "0x";
    int n = 2;
    for (int sh = 60; sh >= 0; sh -= 4) {
        unsigned nib = (unsigned)(v >> sh) & 15;
        if (nib || n > 2 || !sh) b[n++] = "0123456789abcdef"[nib];
    }
    b[n] = 0;
    return dlerr_put(d, o, b);
}

static void dlerr_set(const char *fn, const char *path, uint64_t handle, int use_handle, const char *what) {
    struct dlerr_slot *s = dlerr_slot(1);
    size_t o = dlerr_put(s->msg, 0, fn);
    o = dlerr_put(s->msg, o, "(");
    if (use_handle) o = dlerr_hex(s->msg, o, handle), o = dlerr_put(s->msg, o, ", ");
    o = dlerr_put(s->msg, o, path ? path : "(null)");
    o = dlerr_put(s->msg, o, use_handle ? "): " : ", ...): ");
    dlerr_put(s->msg, o, what);
    __atomic_store_n(&s->pending, 1, __ATOMIC_RELEASE);
}

static const char *dlerr_take(void) {
    struct dlerr_slot *s = dlerr_slot(0);
    if (!s || !__atomic_exchange_n(&s->pending, 0, __ATOMIC_ACQ_REL)) return 0;
    dlerr_put(s->out, 0, s->msg);
    return s->out;
}

static uint64_t dlerr_dlopen(const char *path, int mode) {
    char why[160];
    uint64_t r = dyld_dlopen_why(path, mode, why, sizeof why);
    if (!r) dlerr_set("dlopen", path, 0, 0, why[0] ? why : "image not found");
    return r;
}

static uint64_t dlerr_dlsym(uint64_t handle, const char *sym, uint64_t caller) {
    uint64_t r = dyld_dlsym_from(handle, sym, caller);
    if (!r) dlerr_set("dlsym", sym, handle, 1, "symbol not found");
    return r;
}

static uint64_t dlerr_dlclose(uint64_t handle) {
    if (handle && (int64_t)handle >= 0 && dyld_image_index_containing(handle) < 0) {
        dlerr_set("dlclose", "", handle, 1, "invalid handle");
        return (uint64_t)-1;
    }
    return 0;
}

#ifndef IOSWINE_DLERROR_UNIT_TEST
static const struct { uint16_t div; uint8_t addr_div; const char *name; } g_slots[NSLOTS] = {
#define IA 0
#define DA 2
#include "../gen/data/dyld_apis_23G90.inc"
#undef IA
#undef DA
};

#ifndef IOSWINE_LOADER_HOST_TEST
static uint64_t g_obj[2] __attribute__((aligned(16)));
static uint64_t g_vtab[NSLOTS] __attribute__((aligned(16)));
#endif

/* 256 trampolines of 8 bytes: movz x16, #i ; b api_common. libdyld tail-calls
   the slot (braa), so x30 is still the guest caller's return address. */
extern char api_tramps[];
#ifndef IOSWINE_LOADER_HOST_TEST
__asm__(".text\n.p2align 3\n.globl api_tramps\napi_tramps:\n"
        ".set iosw_i, 0\n.rept 256\n\tmovz x16, #iosw_i\n\tb api_common\n.set iosw_i, iosw_i + 1\n.endr\n"
        "api_common:\n"
        "\tstp x29, x30, [sp, #-16]!\n\tmov x29, sp\n\tsub sp, sp, #64\n"
        "\tstp x0, x1, [sp]\n\tstp x2, x3, [sp, #16]\n\tstp x4, x5, [sp, #32]\n\tstp x6, x7, [sp, #48]\n"
        "\tmov x0, x16\n\tmov x1, sp\n\tmov x2, x30\n\tbl dyld_api_call_from\n"
        "\tldr x1, [sp, #8]\n"            /* second return register (16-byte struct returns) */
        "\tadd sp, sp, #64\n\tldp x29, x30, [sp], #16\n\tret\n");
#endif

/* Derive method names from the pinned slot metadata once. Swift/ObjC queries
   near the end of the dispatch chain otherwise reparse the same signature
   dozens of times per call. Keep the full signature for diagnostic logs. */
struct method_name { const char *text; size_t length; };
static struct method_name g_method_names[NSLOTS];
#define is(method, literal) ((method)->length == sizeof(literal) - 1 && \
                             !memcmp((method)->text, literal, sizeof(literal) - 1))

#define SDK_26 0x001a0000ull
#define CACHE_BASE 0x180000000ull
#define CACHE_SIZE 0x142544000ull
#define OBJC_HDR_RO 0x1fa261658ull   /* cache base + ObjCOptimizationHeader.headerInfoROCacheOffset (task 007) */
#define OBJC_HDR_RW 0x1ec978000ull   /* cache base + headerInfoRWCacheOffset */

/* ---- image helpers ---- */
static const struct section_64 *find_sect(uint64_t mh, const char *sect, int64_t *slide) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    *slide = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct segment_command_64 *sc = (const void *)cp;
        if (sc->cmd != LC_SEGMENT_64) continue;
        if (!strcmp(sc->segname, "__TEXT")) *slide = (int64_t)(mh - sc->vmaddr);
        const struct section_64 *se = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++)
            if (!strncmp(se[k].sectname, sect, 16)) return &se[k];
    }
    return 0;
}

static int64_t image_slide(uint64_t mh) {
    int64_t slide = 0;
    if (mh) find_sect(mh, "__text", &slide);
    return slide;
}

int dyld_image_index_containing(uint64_t addr) {
    /* dladdr and the containing-image APIs accept a signed dlsym result.
     * The stripped address is only used for range comparisons. */
    addr = pac_strip_code(addr);
    for (uint32_t i = 0; i < dyld_image_count(); i++) {
        const struct mach_header_64 *h = (const void *)dyld_image_mh(i);
        const uint8_t *cp = (const uint8_t *)(h + 1);
        int64_t slide = 0;
        for (uint32_t k = 0; k < h->ncmds; k++, cp += ((const struct load_command *)cp)->cmdsize) {
            const struct segment_command_64 *sc = (const void *)cp;
            if (sc->cmd != LC_SEGMENT_64) continue;
            if (!strcmp(sc->segname, "__TEXT")) slide = (int64_t)((uint64_t)h - sc->vmaddr);
            if (!sc->filesize && !strcmp(sc->segname, "__PAGEZERO")) continue;
            if (addr >= sc->vmaddr + slide && addr < sc->vmaddr + slide + sc->vmsize) return (int)i;
        }
    }
    return -1;
}

/* _dyld_section_location_kind -> section name. Values VERIFIED against the cache's own PrebuiltLoader
   SectionLocations arrays (23G90): 6 imageinfo, 7 selrefs, 9 classrefs, 10 superrefs, 11 protorefs, 12 classlist,
   13 nlclslist, 14 stublist, 15 catlist, 16 catlist2, 17 nlcatlist, 18 protolist. 0-5, 8, 19, 20 inferred. */
static const char *section_kind_name(uint64_t kind) {
    switch (kind) {
    case 0: return "__swift5_protos";  case 1: return "__swift5_proto";   case 2: return "__swift5_types";
    case 3: return "__swift5_replace"; case 4: return "__swift5_replac2"; case 5: return "__swift5_acfuncs";
    case 6: return "__objc_imageinfo"; case 7: return "__objc_selrefs";   case 8: return "__objc_msgrefs";
    case 9: return "__objc_classrefs"; case 10: return "__objc_superrefs"; case 11: return "__objc_protorefs";
    case 12: return "__objc_classlist"; case 13: return "__objc_nlclslist"; case 14: return "__objc_stublist";
    case 15: return "__objc_catlist";  case 16: return "__objc_catlist2"; case 17: return "__objc_nlcatlist";
    case 18: return "__objc_protolist"; case 19: return "__objc_fork_ok"; case 20: return "__objc_rawisa";
    default: return 0;
    }
}

/* ---- objc ---- */
struct objc_callbacks { uint64_t version, mapped, init, unmapped, patch_class; };
static struct objc_callbacks g_objc;
static struct objc_mapped_info *g_infos;
static uint32_t g_ninfos;
#define MAX_INFOS 2048
static uint16_t g_info_for_image[MAX_INFOS]; /* index + 1; zero if no ObjC sections */
static uint8_t g_objc_initialized[MAX_INFOS];

static int has_sect(uint64_t mh, const char *n) { int64_t sl; const struct section_64 *s = find_sect(mh, n, &sl); return s && s->size; }

/* objc's map_images 3rd parameter is a BLOCK on iOS 26 (dyld4 `_dyld_objc_mark_image_mutable`:
 * void (^)(uint32_t index into the info array of that call)). libobjc invokes it via [blk+16] (blraa). It must make the
 * image's __DATA_CONST writable (libobjc then patches class/category data in place). */
static uint32_t g_mut_first;
static void mark_image_mutable_invoke(void *blk, uint32_t idx) {
    (void)blk;
    uint64_t mh = g_infos[g_mut_first + idx].mh;
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    int64_t slide = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct segment_command_64 *sc = (const void *)cp;
        if (sc->cmd != LC_SEGMENT_64) continue;
        if (!strcmp(sc->segname, "__TEXT")) slide = (int64_t)(mh - sc->vmaddr);
        if (strcmp(sc->segname, "__DATA_CONST") && strcmp(sc->segname, "__AUTH_CONST")) continue;
        uint64_t mask = g_pagesize - 1;
        uint64_t a = (sc->vmaddr + slide) & ~mask, e = (sc->vmaddr + slide + sc->vmsize + mask) & ~mask;
        long r = sys3(SYS_mprotect, (long)a, (long)(e - a), PROT_READ | PROT_WRITE);
        char seg[17];
        memcpy(seg, sc->segname, 16);
        seg[16] = 0;
        LOG("objc: mark_image_mutable(%u) %s %s -> %ld\n", idx, g_infos[g_mut_first + idx].path, seg, r);
    }
}
static const struct { uint64_t size, copy_helper_unused; } g_mut_desc = { 32, 0 };
static struct { void *isa; int32_t flags, reserved; void (*invoke)(void *, uint32_t); const void *desc; } g_mut_block = {
    0, (1 << 28) /* BLOCK_IS_GLOBAL */, 0, mark_image_mutable_invoke, &g_mut_desc };

static void objc_map_from(uint32_t from) {
    if (!g_objc.mapped) return;
    if (!g_infos) {
        g_infos = sys_mmap(0, MAX_INFOS * sizeof *g_infos, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (MAP_FAILED_P(g_infos)) die("objc mapped infos mmap");
    }
    uint32_t first = g_ninfos, n = dyld_image_count();
    for (uint32_t i = from; i < n && g_ninfos < MAX_INFOS; i++) {
        uint64_t mh = dyld_image_mh(i);
        if (!has_sect(mh, "__objc_imageinfo")) continue;
        int is_cache = (mh >= CACHE_BASE && mh < CACHE_BASE + CACHE_SIZE);
        uint32_t flags = is_cache ? 1 : 0;   /* bit 0 = isPreoptimized (cache only). Bit 1 (TPRO) must be 0 */
        if (has_sect(mh, "__objc_nlclslist") || has_sect(mh, "__objc_nlcatlist")) flags |= 4;
        g_infos[g_ninfos++] = (struct objc_mapped_info){ mh, dyld_image_path(i), 0, flags, 0 };   /* no Loader*: NULL */
        g_info_for_image[i] = g_ninfos;
    }
    if (g_ninfos == first) return;
    LOG("objc: mapped(%u images)\n", g_ninfos - first);
    uint32_t previous = g_mut_first;
    g_mut_first = first;
    if (!g_mut_block.isa) g_mut_block.isa = (void *)dyld_dlsym((uint64_t)-2, "_NSConcreteGlobalBlock");
    ((void (*)(uint32_t, const struct objc_mapped_info *, void *))g_objc.mapped)(g_ninfos - first, g_infos + first, &g_mut_block);
    g_mut_first = previous;
}

static void objc_register(const struct objc_callbacks *cb) {
    if (cb->version != 4) die("objc callbacks version %lu (want 4)", cb->version);
    g_objc = *cb;
    /* libdyld's slot 107 arguments are IA/zero function pointers. The ELF
     * loader calls via ordinary Linux function pointers. libobjc invokes the
     * mutable block with BLRAA using the address of its invoke field. */
    if (cb->mapped) g_objc.mapped = pac_auth(cb->mapped, 0, 0);
    if (cb->init) g_objc.init = pac_auth(cb->init, 0, 0);
    g_mut_block.invoke = (void (*)(void *, uint32_t))pac_sign((uintptr_t)mark_image_mutable_invoke, 0,
                                                             (uintptr_t)&g_mut_block.invoke);
    objc_map_from(0);
}

void dyld_objc_notify_new(uint32_t from) { objc_map_from(from); }

void dyld_objc_init_image(uint32_t image) {
    if (!g_objc.init || image >= MAX_INFOS || !g_info_for_image[image]) return;
    unsigned i = g_info_for_image[image] - 1;
    if (!(g_infos[i].flags & 4) || g_objc_initialized[i]) return;
    g_objc_initialized[i] = 1;
    LOG("objc: +load %s\n", g_infos[i].path);
    ((void (*)(const struct objc_mapped_info *))g_objc.init)(&g_infos[i]);
}

/* Block callbacks: invoke(block, void *obj, bool isLoaded, bool *stop); invoke at +16, signed IA with
   address diversity (disc 0) when keys are enabled. */
static int block_cb(uint64_t obj, void *ctx) {
    uint64_t *blk = ctx;
    uint64_t fn = pac_auth(blk[2], 0, (uint64_t)&blk[2]);
    uint8_t stop = 0;
    int loaded = dyld_image_index_containing(obj) >= 0;
    ((void (*)(void *, uint64_t, int, uint8_t *))fn)(blk, obj, loaded, &stop);
    return stop;
}

static int image_uuid(uint64_t mh, uint8_t *uuid) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    for (uint32_t i = 0; h && i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize)
        if (((const struct load_command *)cp)->cmd == 0x1b) { memcpy(uuid, cp + 8, 16); return 1; }
    return 0;
}

/* ---- linked SDK / min OS (LC_BUILD_VERSION 0x32, LC_VERSION_MIN_IPHONEOS 0x25) ----
   dyld_build_version_t {uint32 platform; uint32 version} arrives packed in one register: low half platform,
   high half version (nibbles xxxx.yy.zz). platform 0xffffffff means a version set (0xYYYYMMDD-ish year token,
   e.g. fall 2022 = 0x07e60901), mapped to the iOS release of that season. */
#define PLATFORM_IOS 2
#define VERSION_SET 0xffffffffu

uint32_t dyld_version_set_to_ios(uint32_t set);
uint32_t dyld_version_set_to_ios(uint32_t set) {
    uint32_t year = set >> 16, month = (set >> 8) & 0xff;
    if (year < 2007) return set;   /* not a set token */
    uint32_t fall = month >= 9 ? year : year - 1;   /* fall release this season belongs to */
    uint32_t major = fall >= 2025 ? fall - 1999 : fall - 2006;   /* 2024 -> 18, 2025 -> 26 */
    uint32_t minor = month >= 10 ? 2 : month == 9 ? 0 : month >= 5 ? 5 : 4;
    return major << 16 | minor << 8;
}

static uint32_t base_platform(uint32_t p) {
    return p == 6 || p == 7 ? PLATFORM_IOS : p == 8 ? 3 : p == 9 ? 4 : p == 12 ? 5 : p;
}

int dyld_image_versions(uint64_t mh, uint32_t *platform, uint32_t *minos, uint32_t *sdk);
int dyld_image_versions(uint64_t mh, uint32_t *platform, uint32_t *minos, uint32_t *sdk) {
    const struct mach_header_64 *h = (const void *)mh;
    if (!h || (h->magic != 0xfeedfacf && h->magic != 0xfeedface)) return 0;
    const uint8_t *cp = (const uint8_t *)h + (h->magic == 0xfeedfacf ? 32 : 28);
    const uint8_t *end = cp + h->sizeofcmds;
    for (uint32_t i = 0; i < h->ncmds && cp + 8 <= end; i++) {
        const uint32_t *lc = (const uint32_t *)cp;
        if (lc[1] < 8 || cp + lc[1] > end) return 0;
        if (lc[0] == 0x32 && lc[1] >= 24) { *platform = lc[2]; *minos = lc[3]; *sdk = lc[4]; return 1; }
        if (lc[0] == 0x25 && lc[1] >= 16) { *platform = PLATFORM_IOS; *minos = lc[2]; *sdk = lc[3]; return 1; }
        cp += lc[1];
    }
    return 0;
}

/* Images without version info behave as before: the cache's own SDK. */
static uint32_t image_sdk(uint64_t mh, int want_sdk) {
    uint32_t p, minos, sdk;
    if (!dyld_image_versions(mh, &p, &minos, &sdk)) return mh ? 0 : SDK_26;
    return want_sdk ? sdk : minos;
}

static uint64_t image_token(uint64_t mh, int want_sdk) {
    uint32_t p = PLATFORM_IOS, minos = SDK_26, sdk = SDK_26;
    dyld_image_versions(mh, &p, &minos, &sdk);
    return (uint64_t)p << 32 | (want_sdk ? sdk : minos);
}

static int version_at_least(uint32_t platform, uint32_t have, uint64_t want) {
    uint32_t wp = (uint32_t)want, wv = (uint32_t)(want >> 32);
    if (wp == VERSION_SET) return base_platform(platform) == PLATFORM_IOS && have >= dyld_version_set_to_ios(wv);
    return base_platform(wp) == base_platform(platform) && have >= wv;
}

static int image_at_least(uint64_t mh, int want_sdk, uint64_t want) {
    uint32_t p, minos, sdk;
    if (!dyld_image_versions(mh, &p, &minos, &sdk)) return !mh;
    return version_at_least(p, want_sdk ? sdk : minos, want);
}

/* ---- NSVersionOf*Library (dyld4 DyldAPIs.cpp nameMatch) ---- */
static int library_name_match(const char *install, const char *lib) {
    const char *leaf = install;
    for (const char *p = install; *p; p++) if (*p == '/') leaf = p + 1;
    if (!strcmp(leaf, lib)) return 1;   /* -framework: exact leaf name */
    /* -lxxx: "lib" <lib> "." ... ".dylib" */
    size_t ll = strlen(leaf), nl = strlen(lib);
    if (ll < nl + 9 || strncmp(leaf, "lib", 3) || strcmp(leaf + ll - 6, ".dylib") ||
        strncmp(leaf + 3, lib, nl)) return 0;
    return leaf[nl + 3] == '.';
}

/* Walks LC_*_DYLIB commands of mh: id = 1 selects LC_ID_DYLIB, else dependents.
   dylib_command: cmd, cmdsize, name offset, timestamp, current_version, compat. */
static int32_t dylib_version(uint64_t mh, const char *lib, int id) {
    const struct mach_header_64 *h = (const void *)mh;
    if (!h || !lib || h->magic != 0xfeedfacf) return -1;
    const uint8_t *cp = (const uint8_t *)(h + 1), *end = cp + h->sizeofcmds;
    int32_t result = -1;
    for (uint32_t i = 0; i < h->ncmds && cp + 8 <= end; i++) {
        const uint32_t *lc = (const uint32_t *)cp;
        if (lc[1] < 8 || cp + lc[1] > end) break;
        uint32_t c = lc[0];
        int dep = c == LC_LOAD_DYLIB || c == LC_LOAD_WEAK_DYLIB || c == LC_REEXPORT_DYLIB ||
                  c == LC_LOAD_UPWARD_DYLIB || c == LC_LAZY_LOAD_DYLIB;
        if ((id ? c == 0xd /* LC_ID_DYLIB */ : dep) && lc[1] >= 24 && lc[2] < lc[1] &&
            library_name_match((const char *)cp + lc[2], lib))
            result = (int32_t)lc[4];   /* dependents: the last match wins, as in dyld4 */
        if (id && c == 0xd) break;
        cp += lc[1];
    }
    return result;
}

static int32_t runtime_library_version(const char *lib) {
    for (uint32_t i = 0; i < dyld_image_count(); i++) {
        int32_t v = dylib_version(dyld_image_mh(i), lib, 1);
        if (v != -1) return v;
    }
    return -1;
}

/* dyld_priv.h: our main executable is never a PrebuiltLoader; the pinned cache
   is a customer (production) cache. */
#define DYLD_LAUNCH_MODE_OPTIMIZED_DYLD_CACHE 0x40

/* ObjC preoptimized header_info RW table: {count, entsize, entries}; bit 0 of an
   entry is isLoaded, set by libobjc when map_images adds that image. */
#ifdef IOSWINE_LOADER_HOST_TEST
uint64_t dyld_test_objc_hdr_rw;
#define OBJC_HDR_RW_TABLE dyld_test_objc_hdr_rw
#else
#define OBJC_HDR_RW_TABLE OBJC_HDR_RW
#endif
static int objc_image_loaded(uint64_t image_id) {
    const uint32_t *rw = (const uint32_t *)(uintptr_t)OBJC_HDR_RW_TABLE;
    if (!rw || image_id >= rw[0] || rw[1] < 1 || rw[1] > 8) return 0;
    return ((const uint8_t *)(rw + 2))[image_id * rw[1]] & 1;
}

uint64_t dyld_api_call_from(uint64_t slot, uint64_t *a, uint64_t caller);
uint64_t dyld_api_call_from(uint64_t slot, uint64_t *a, uint64_t caller) {
    const char *signature = slot < NSLOTS ? g_slots[slot].name : "?";
    static const struct method_name unknown = {0};
    const struct method_name *n = slot < NSLOTS ? &g_method_names[slot] : &unknown;
    uint64_t *x = a + 1;   /* x0 = this (the APIs object); real arguments start at x1 */
    uint64_t r = 0, r1 = a[1];
    int idx;
    /* Hot Swift APIs, pinned 23G90 slot numbers. The trampoline restores
     * x1 from a[1]; both halves of every conformance result are outputs. */
    if (slot == 99 || slot == 100 || slot == 109 || slot == 110) {
        struct swift_opt_result result = SWIFT_OPT_MISS;
        if (slot == 99) result = swift_opt_find(x[0], x[1], x[2]);
        if (slot == 100) result = swift_opt_find_foreign(x[0], (const char *)x[1], x[2]);
        r = result.kind;
        r1 = result.descriptor;
        goto done;
    }
    if (is(n, "_libdyld_initialize")) r = 0;
    else if (is(n, "_dyld_image_count")) r = dyld_image_count();
    else if (is(n, "_dyld_all_image_infos_TEMP")) r = (uintptr_t)dyld_all_image_infos();
    else if (is(n, "_dyld_get_image_header")) r = dyld_image_mh((uint32_t)x[0]);
    else if (is(n, "_dyld_get_prog_image_header")) r = dyld_exe_mh();
    else if (is(n, "_dyld_get_image_vmaddr_slide")) r = x[0] < dyld_image_count() ? image_slide(dyld_image_mh((uint32_t)x[0])) : 0;
    else if (is(n, "_dyld_get_image_slide")) r = image_slide(x[0]);
    else if (is(n, "_dyld_find_unwind_sections")) {   /* (addr, dyld_unwind_sections*) -> bool */
        idx = dyld_image_index_containing(x[0]);
        if (idx >= 0 && x[1]) {
            uint64_t mh = dyld_image_mh(idx), *o = (uint64_t *)x[1];
            int64_t sl;
            const struct section_64 *eh = find_sect(mh, "__eh_frame", &sl), *cu = find_sect(mh, "__unwind_info", &sl);
            o[0] = mh;
            o[1] = eh ? eh->addr + sl : 0; o[2] = eh ? eh->size : 0;
            o[3] = cu ? cu->addr + sl : 0; o[4] = cu ? cu->size : 0;
            r = 1;
        }
    }
    else if (is(n, "_dyld_get_image_name")) r = (uint64_t)dyld_image_path((uint32_t)x[0]);
    else if (is(n, "dyld_image_path_containing_address")) { idx = dyld_image_index_containing(x[0]); r = idx < 0 ? 0 : (uint64_t)dyld_image_path(idx); }
    else if (is(n, "dyld_get_program_sdk_version")) r = image_sdk(dyld_exe_mh(), 1);
    else if (is(n, "dyld_get_program_min_os_version")) r = image_sdk(dyld_exe_mh(), 0);
    else if (is(n, "dyld_get_sdk_version")) r = image_sdk(x[0], 1);
    else if (is(n, "dyld_get_min_os_version")) r = image_sdk(x[0], 0);
    else if (is(n, "dyld_get_program_sdk_version_token")) r = image_token(dyld_exe_mh(), 1);
    else if (is(n, "dyld_get_program_minos_version_token")) r = image_token(dyld_exe_mh(), 0);
    else if (is(n, "dyld_version_token_get_platform")) r = x[0] >> 32;
    else if (is(n, "dyld_version_token_at_least")) r = version_at_least((uint32_t)(x[0] >> 32), (uint32_t)x[0], x[1]);
    else if (is(n, "dyld_program_sdk_at_least")) r = image_at_least(dyld_exe_mh(), 1, x[0]);
    else if (is(n, "dyld_program_minos_at_least")) r = image_at_least(dyld_exe_mh(), 0, x[0]);
    else if (is(n, "dyld_sdk_at_least")) r = image_at_least(x[0], 1, x[1]);
    else if (is(n, "dyld_minos_at_least")) r = image_at_least(x[0], 0, x[1]);
    else if (is(n, "dyld_get_active_platform")) r = PLATFORM_IOS;
    else if (is(n, "dyld_get_base_platform")) r = base_platform((uint32_t)x[0]);
    else if (is(n, "dyld_is_simulator_platform")) { uint32_t p = (uint32_t)x[0]; r = p == 7 || p == 8 || p == 9 || p == 12; }
    else if (is(n, "dyld_process_is_restricted") || is(n, "dyld_shared_cache_some_image_overridden")) r = 0;
    else if (is(n, "_dyld_stack_range")) {
        uint64_t sp_approx = (uint64_t)&slot;
        uint64_t top = (sp_approx + 0x1000000ull) & ~0xfffull;
        uint64_t bot = top - 0x800000ull;
        if (x[0]) *(uint64_t *)x[0] = bot;
        if (x[1]) *(uint64_t *)x[1] = top;
        r = 0;
    }
    else if (is(n, "_dyld_register_func_for_add_image")) {
        /* arm64e callers pass IA/zero-discriminator function pointers. */
        void (*fn)(uint64_t, long) = x[0] ? (void (*)(uint64_t, long))pac_auth(x[0], 0, 0) : 0;
        for (uint32_t i = 0; fn && i < dyld_image_count(); i++) {
            uint64_t mh = dyld_image_mh(i);
            fn(mh, image_slide(mh));
        }
    }
    else if (is(n, "_dyld_register_func_for_remove_image")) r = 0;
    else if (is(n, "_dyld_register_for_bulk_image_loads")) {   /* cb(count, mhs[], paths[]) */
        uint32_t c = dyld_image_count();
        static uint64_t mhs[2048], paths[2048];
        for (uint32_t i = 0; i < c && i < 2048; i++) { mhs[i] = dyld_image_mh(i); paths[i] = (uint64_t)dyld_image_path(i); }
        if (x[0]) ((void (*)(uint32_t, uint64_t *, uint64_t *))pac_auth(x[0], 0, 0))(c, mhs, paths);
    }
    else if (is(n, "_NSGetExecutablePath")) {   /* (buf, uint32_t *bufsize) -> 0 / -1 */
        const char *p = dyld_exe_path();
        uint32_t need = (uint32_t)strlen(p) + 1, *sz = (uint32_t *)x[1];
        if (*sz < need) { *sz = need; r = (uint64_t)-1; } else { memcpy((void *)x[0], p, need); r = 0; }
    }
    else if (is(n, "_dyld_shared_cache_real_path")) { uint64_t mh = dsc_cached_image((const char *)x[0]); r = mh ? (uint64_t)dsc_image_path(mh) : 0; }
    else if (is(n, "_dyld_swift_optimizations_version")) r = swift_opt_version();
    else if (is(n, "_dyld_objc_class_count")) r = objc_opt_class_count();
    else if (is(n, "dyld_image_header_containing_address")) { idx = dyld_image_index_containing(x[0]); r = idx < 0 ? 0 : dyld_image_mh(idx); }
    else if (is(n, "dladdr")) {
        idx = dyld_image_index_containing(x[0]);
        uint64_t *info = (uint64_t *)x[1];   /* dli_fname, dli_fbase, dli_sname, dli_saddr */
        if (idx >= 0 && info) { info[0] = (uint64_t)dyld_image_path(idx); info[1] = dyld_image_mh(idx); info[2] = 0; info[3] = 0; r = 1; }
    }
    else if (is(n, "_dyld_get_shared_cache_uuid")) { if (x[0]) memcpy((void *)x[0], (const void *)(CACHE_BASE + 0x58), 16); r = 1; }
    else if (is(n, "_dyld_get_shared_cache_range")) { if (x[0]) *(uint64_t *)x[0] = CACHE_SIZE; r = CACHE_BASE; }
    else if (is(n, "_dyld_shared_cache_contains_path")) r = dsc_cached_image((const char *)x[0]) != 0;
    else if (is(n, "_dyld_is_memory_immutable")) r = 0;
    else if (is(n, "_dyld_objc_uses_large_shared_cache")) r = 1;
    else if (is(n, "_dyld_objc_register_callbacks")) objc_register((const struct objc_callbacks *)x[0]);
    else if (is(n, "_dyld_for_objc_header_opt_ro")) r = OBJC_HDR_RO;
    else if (is(n, "_dyld_for_objc_header_opt_rw")) r = OBJC_HDR_RW;
    else if (is(n, "_dyld_is_preoptimized_objc_image_loaded")) r = objc_image_loaded((uint16_t)x[0]);
    else if (is(n, "_dyld_lookup_section_info")) {   /* (mh, section_meta, kind) -> {ptr, size} */
        if (x[2] > 20) { r = 0; r1 = (uint64_t)-1; goto done; }
        const char *sn = section_kind_name(x[2]);
        int64_t sl;
        const struct section_64 *se = sn ? find_sect(x[0], sn, &sl) : 0;
        r = se ? se->addr + sl : 0;
        r1 = se ? se->size : 0;
    }
    else if (is(n, "_dyld_for_each_objc_class")) r = 0, objc_opt_find_class((const char *)x[0], block_cb, (void *)x[1]);
    else if (is(n, "_dyld_for_each_objc_protocol")) r = 0, objc_opt_find_protocol((const char *)x[0], block_cb, (void *)x[1]);
    else if (is(n, "dlopen") || is(n, "dlopen_from") || is(n, "dlopen_audited")) r = dlerr_dlopen((const char *)x[0], (int)x[1]);
    else if (is(n, "_dyld_get_dlopen_image_header")) { idx = dyld_image_index_containing(x[0]); r = idx >= 0 && dyld_image_mh(idx) == x[0] ? x[0] : 0; }
    else if (is(n, "dlsym")) r = dlerr_dlsym(x[0], (const char *)x[1], caller ? pac_strip_code(caller) : 0);
    else if (is(n, "dlclose")) r = dlerr_dlclose(x[0]);
    else if (is(n, "dlerror")) r = (uint64_t)dlerr_take();
    else if (is(n, "dlopen_preflight") || is(n, "_dyld_dlopen_preflight")) r = dyld_dlopen_preflight((const char *)x[0]);
    else if (is(n, "_dyld_get_image_uuid")) r = image_uuid(x[0], (uint8_t *)x[1]);
    else if (is(n, "_dyld_images_for_addresses")) {
        /* infos[i] = { uuid[16], offsetInImage, image }; unknown addresses get a zeroed entry. */
        const uint64_t *addrs = (const uint64_t *)x[1];
        uint8_t *out = (uint8_t *)x[2];
        for (uint32_t i = 0; addrs && out && i < (uint32_t)x[0]; i++, out += 32) {
            memset(out, 0, 32);
            idx = dyld_image_index_containing(addrs[i]);
            if (idx < 0) continue;
            uint64_t mh = dyld_image_mh(idx);
            if (!image_uuid(mh, out)) continue;
            ((uint64_t *)out)[2] = addrs[i] - mh;
            ((uint64_t *)out)[3] = mh;
        }
    }
    else if (is(n, "dyld_has_inserted_or_interposing_libraries")) r = 0;
    else if (is(n, "NSVersionOfLinkTimeLibrary")) r = (uint64_t)(int64_t)dylib_version(dyld_exe_mh(), (const char *)x[0], 0);
    else if (is(n, "NSVersionOfRunTimeLibrary")) r = (uint64_t)(int64_t)runtime_library_version((const char *)x[0]);
    else if (is(n, "_dyld_launch_mode")) r = DYLD_LAUNCH_MODE_OPTIMIZED_DYLD_CACHE;
    else if (is(n, "_dyld_get_objc_selector")) r = objc_opt_find_selector((const char *)x[0]);
    else if (is(n, "_dyld_is_objc_constant") || is(n, "_dyld_get_swift_prespecialized_data") ||
             is(n, "_dyld_has_preoptimized_swift_protocol_conformances")) r = 0;
    else ldprintf(2, "[dyld] api slot %lu %s -> 0 (stub)\n", slot, signature);
done:
    LOG("dyld api %lu %s(0x%lx, 0x%lx, 0x%lx) = 0x%lx\n", slot, signature, x[0], x[1], x[2], r);
    a[1] = r1;
    return r;
}

uint64_t dyld_api_call(uint64_t slot, uint64_t *a);
uint64_t dyld_api_call(uint64_t slot, uint64_t *a) { return dyld_api_call_from(slot, a, 0); }

void dyld_apis_setup(void) {
    for (int i = 0; i < NSLOTS; i++) {
        const char *name = g_slots[i].name;
        if (!strncmp(name, "dyld4::APIs::", 13)) name += 13;
        const char *args = strchr(name, '(');
        if (args) g_method_names[i] = (struct method_name){ name, (size_t)(args - name) };
#ifndef IOSWINE_LOADER_HOST_TEST
        uint64_t t = (uint64_t)(api_tramps + 8 * i);
        uint64_t d = pac_discriminator((uint64_t)&g_vtab[i], g_slots[i].div, g_slots[i].addr_div);
        g_vtab[i] = pac_sign(t, 0, d);
#endif
    }
#ifndef IOSWINE_LOADER_HOST_TEST
    g_obj[0] = pac_sign((uint64_t)g_vtab, 2, pac_discriminator((uint64_t)g_obj, GAPIS_OBJ_DISC, 1));
    uint64_t pg = GAPIS_ADDR & ~(g_pagesize - 1);
    if (sys3(SYS_mprotect, pg, g_pagesize, PROT_READ | PROT_WRITE) < 0) die("gAPIs mprotect RW");
    *(uint64_t *)GAPIS_ADDR = (uint64_t)g_obj;
    sys3(SYS_mprotect, pg, g_pagesize, PROT_READ);
    LOG("dyld apis: gAPIs -> %p, %d slots\n", (void *)g_obj, NSLOTS);
#endif
}
#endif /* IOSWINE_DLERROR_UNIT_TEST */
