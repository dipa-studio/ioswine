/* dyld-light: libSystem mode boot (ARCHITECTURE.md §12 M2c). Orchestrator-owned.
   Loader stack:  pac mode -> cache -> TLS patch -> commpage -> our libsystem_kernel + swap -> exe (binds)
                  -> dyld APIs object -> temporary TSD -> seccomp -> switch to the Darwin stack.
   Darwin stack:  libSystem.B initializers(argc, argv, envp, apple, &ProgramVars) -> exe initializers
                  -> main -> libSystem exit(). */
#include "commpage.h"
#include "dsc.h"
#include "dyld.h"
#include "image_infos.h"
#include "lsk.h"
#include "macho.h"
#include "plugin.h"
#include "rt.h"
#include "sigsys.h"
#include "swift_opt.h"
#include "sys.h"
#include "../libsystem_kernel/src/gap_log.h"

extern uint64_t g_pagesize;

#define LSK_BASE 0x300000000ull
#define PR_PAC_SET_ENABLED_KEYS 60

static struct image g_exe, g_lsk;
static uint64_t g_libsystem;

/* loaded image list: [0] = main executable, then the dependency closure in BFS order */
#define MAX_IMAGES 2048
_Static_assert(!(MAX_IMAGES & (MAX_IMAGES - 1)) && MAX_IMAGES <= UINT16_MAX, "image index capacity");
static uint16_t g_image_slots[2 * MAX_IMAGES]; /* index + 1; append-only once published */
static struct iosw_dyld_image_info g_images[MAX_IMAGES];
static struct iosw_dyld_all_image_infos g_image_infos = {
    .version = IOSW_DYLD_ALL_IMAGE_INFOS_VERSION, .images = g_images, .self = &g_image_infos,
    .dyld_version = "ioswine", .platform = IOSW_PLATFORM_IOS,
    .shared_cache_base_address = 0x180000000ull, /* mapped unslid: slide 0 */
};
static struct dsc_exports g_img_exports[MAX_IMAGES];
static const struct image *g_init_files[MAX_IMAGES]; /* loose image's unrebased file, until initializers return */
static uint8_t g_img_inited[MAX_IMAGES];
static uint8_t g_img_local[MAX_IMAGES];
static const char *g_sysroot = "/data/local/tmp/ioswine/root";
static uint8_t g_img_via_upward[MAX_IMAGES];   /* reached through an upward link: its upward links are not followed */
static uint32_t g_nimg;
static int g_boot_argc;
static char **g_boot_argv, **g_boot_envp, **g_boot_apple;

#define MAX_FRAMEWORKS 128
static struct image g_frameworks[MAX_FRAMEWORKS];
static char g_framework_install_names[MAX_FRAMEWORKS][128];
static char g_framework_paths[MAX_FRAMEWORKS][512];
static int g_nframeworks = 0;
static uint64_t g_framework_next_base = 0x310000000ull;

struct rpath_res_entry {
    char from[128];
    char to[256];
};
#define MAX_RPATH_RES 128
static struct rpath_res_entry g_rpath_res[MAX_RPATH_RES];
static int g_nrpath_res = 0;

/* A framework can be reached by its install name or resolved path. The second
 * lookup after runpath expansion must only consider paths. Insertion order
 * keeps the earliest framework on cross-namespace collisions. */
struct framework_key { const char *name; uint16_t index; uint8_t is_path; };
static struct framework_key g_framework_keys[4 * MAX_FRAMEWORKS];
static struct framework_key g_resolution_keys[2 * MAX_RPATH_RES];
_Static_assert(!(MAX_FRAMEWORKS & (MAX_FRAMEWORKS - 1)) && MAX_FRAMEWORKS <= UINT16_MAX, "framework index capacity");
_Static_assert(!(MAX_RPATH_RES & (MAX_RPATH_RES - 1)), "runpath index capacity");

static struct framework_key *framework_slot(struct framework_key *keys, size_t count,
                                             const char *name, int paths_only) {
    uint32_t hash = 2166136261u;
    for (const char *p = name; *p; p++) hash = (hash ^ (uint8_t)*p) * 16777619u;
    size_t i = hash & (count - 1);
    while (keys[i].name && ((paths_only && !keys[i].is_path) || strcmp(keys[i].name, name)))
        i = (i + 1) & (count - 1);
    return keys + i;
}

static struct framework_key *framework_key(const char *name, int paths_only) {
    return framework_slot(g_framework_keys, 4 * MAX_FRAMEWORKS, name, paths_only);
}

/* Each successive loose mapping starts above every segment of its predecessor. */
static struct image *framework_at(uint64_t mh) {
    int lo = 0, hi = __atomic_load_n(&g_nframeworks, __ATOMIC_ACQUIRE);
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_frameworks[mid].base == mh) return &g_frameworks[mid];
        if (g_frameworks[mid].base < mh) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static char g_app_dir[256];
static char g_exe_name[128];
static char g_exe_abs_path[1024];

static void set_app_dir_from_exe(const char *exe_path) {
    g_exe_abs_path[0] = '\0';
    if (exe_path && exe_path[0] == '/') {
        size_t al = strlen(exe_path);
        if (al < sizeof(g_exe_abs_path)) memcpy(g_exe_abs_path, exe_path, al + 1);
    } else if (exe_path && exe_path[0]) {
        const char *rel = exe_path;
        while (rel[0] == '.' && rel[1] == '/') rel += 2;
        char cwd[512];
        long r = sys2(SYS_getcwd, cwd, sizeof(cwd));
        if (r > 0 && cwd[0] == '/') {
            size_t cl = strlen(cwd);
            while (cl > 1 && cwd[cl - 1] == '/') cl--;
            size_t rl = strlen(rel);
            if (cl + 1 + rl < sizeof(g_exe_abs_path)) {
                memcpy(g_exe_abs_path, cwd, cl);
                g_exe_abs_path[cl] = '/';
                memcpy(g_exe_abs_path + cl + 1, rel, rl + 1);
            }
        }
    }
    size_t l = strlen(exe_path);
    if (l >= sizeof(g_app_dir)) die("exe path too long: %s", exe_path);
    memcpy(g_app_dir, exe_path, l + 1);
    char *slash = 0;
    for (char *p = g_app_dir; *p; p++) if (*p == '/') slash = p;
    if (slash) {
        *slash = '\0';
        size_t nl = strlen(slash + 1);
        if (nl < sizeof(g_exe_name)) memcpy(g_exe_name, slash + 1, nl + 1);
        else g_exe_name[0] = '\0';
    } else {
        g_app_dir[0] = '.'; g_app_dir[1] = '\0';
        size_t nl = strlen(exe_path);
        if (nl < sizeof(g_exe_name)) memcpy(g_exe_name, exe_path, nl + 1);
    }
}

static int get_rpaths(uint64_t mh, const char *rpaths[], int max_rpaths) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    int count = 0;
    for (uint32_t i = 0; i < h->ncmds && count < max_rpaths; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        if (((const struct load_command *)cp)->cmd == 0x8000001c /* LC_RPATH */) {
            uint32_t off = ((const uint32_t *)cp)[2];
            rpaths[count++] = (const char *)cp + off;
        }
    }
    return count;
}

/* A dlsym reader may run concurrently with dlopen. For the rare bundled
   re-export miss, inspect only published, immutable rows, not the writer's
   open-addressed index. Never map a new, unfixed image during lookup. */
static uint64_t published_framework(const char *name, int paths_only) {
    int count = __atomic_load_n(&g_nframeworks, __ATOMIC_ACQUIRE);
    for (int i = 0; i < count; ++i)
        if (!strcmp(g_framework_paths[i], name) || (!paths_only && !strcmp(g_framework_install_names[i], name)))
            return g_frameworks[i].base;
    return 0;
}

static int image_index(uint64_t mh);
static const struct image *g_pending_plugin;   /* dlopen image being prepared (loader lock held) */

/* File path of a loaded or in-preparation image, for @loader_path. */
static const char *image_file_path(uint64_t mh) {
    struct image *fw = framework_at(mh);
    if (fw) return fw->path;
    if (g_pending_plugin && g_pending_plugin->base == mh) return g_pending_plugin->path;
    int i = image_index(mh);
    return i >= 0 ? g_images[i].path : NULL;
}

static uint64_t resolve_embedded_framework(const char *name, uint64_t parent_mh, int allow_load) {
    if (allow_load) {
        struct framework_key *key = framework_key(name, 0);
        if (key->name) return g_frameworks[key->index].base;
    } else {
        uint64_t mh = published_framework(name, 0);
        if (mh) return mh;
    }

    const char *tail = 0;
    const char *rps[32];
    int nrps = 0;
    char loader_dir[sizeof g_framework_paths[0]];
    loader_dir[0] = '.'; loader_dir[1] = '\0';
    const char *parent_path = parent_mh && parent_mh != g_exe.base ? image_file_path(parent_mh) : NULL;
    if (parent_path && strlen(parent_path) < sizeof loader_dir) {
        memcpy(loader_dir, parent_path, strlen(parent_path) + 1);
        char *sl = 0;
        for (char *p = loader_dir; *p; p++) if (*p == '/') sl = p;
        if (sl) *sl = '\0';
    }

    if (!strncmp(name, "@rpath/", 7)) {
        tail = name + 7;
        if (parent_mh) nrps = get_rpaths(parent_mh, rps, 16);
        if (parent_mh != g_exe.base) {
            int extra = get_rpaths(g_exe.base, rps + nrps, 32 - nrps);
            nrps += extra;
        }
    } else if (!strncmp(name, "@executable_path/", 17)) {
        tail = name + 17;
        rps[0] = "@executable_path";
        nrps = 1;
    } else if (!strncmp(name, "@loader_path/", 13)) {
        tail = name + 13;
        rps[0] = "@loader_path";
        nrps = 1;
    } else {
        return 0;
    }

    char cand[sizeof g_framework_paths[0]];
    uint64_t cached_mh = 0;
    int r;
    for (r = 0; r < nrps; r++) {
        const char *rp = rps[r];
        char exp_rp[sizeof g_framework_paths[0]];
        if (!strncmp(rp, "@executable_path", 16)) {
            size_t la = strlen(g_app_dir), lrest = strlen(rp + 16);
            if (la + lrest < sizeof(exp_rp)) {
                memcpy(exp_rp, g_app_dir, la);
                memcpy(exp_rp + la, rp + 16, lrest + 1);
            } else continue;
        } else if (!strncmp(rp, "@loader_path", 12)) {
            size_t ld = strlen(loader_dir), lrest = strlen(rp + 12);
            if (ld + lrest < sizeof(exp_rp)) {
                memcpy(exp_rp, loader_dir, ld);
                memcpy(exp_rp + ld, rp + 12, lrest + 1);
            } else continue;
        } else {
            size_t lrp = strlen(rp);
            if (lrp < sizeof(exp_rp)) memcpy(exp_rp, rp, lrp + 1);
            else continue;
        }

        size_t ler = strlen(exp_rp), lt = strlen(tail);
        if (ler + 1 + lt < sizeof(cand)) {
            memcpy(cand, exp_rp, ler);
            cand[ler] = '/';
            memcpy(cand + ler + 1, tail, lt + 1);
            /* A runpath can name a shared-cache image without a loose file. */
            if (cand[0] == '/') {
                cached_mh = dsc_image(cand);
                if (cached_mh) {
                    if (!allow_load) return cached_mh;
                    break;
                }
            }
            if (!allow_load) {
                uint64_t mh = published_framework(cand, 1);
                if (mh) return mh;
                continue;
            }
            long fd = sys4(SYS_openat, AT_FDCWD, cand, O_RDONLY, 0);
            if (fd >= 0) {
                sys1(SYS_close, fd);
                break;
            }
        }
    }

    if (r == nrps) return 0;

    /* Record resolution */
    struct framework_key *res = framework_slot(g_resolution_keys, 2 * MAX_RPATH_RES, name, 0);
    if (!res->name && g_nrpath_res < MAX_RPATH_RES) {
        size_t lf = strlen(name);
        if (lf < sizeof(g_rpath_res[0].from)) memcpy(g_rpath_res[g_nrpath_res].from, name, lf + 1);
        const char *rel = cand;
        size_t adlen = strlen(g_app_dir);
        if (!strncmp(cand, g_app_dir, adlen) && cand[adlen] == '/') rel = cand + adlen + 1;
        size_t lr = strlen(rel);
        if (lr < sizeof(g_rpath_res[0].to)) memcpy(g_rpath_res[g_nrpath_res].to, rel, lr + 1);
        if (lf < sizeof(g_rpath_res[0].from)) res->name = g_rpath_res[g_nrpath_res].from;
        g_nrpath_res++;
    }
    if (cached_mh) return cached_mh;

    /* Check again if already mapped by path */
    struct framework_key *path_key = framework_key(cand, 1);
    if (path_key->name) return g_frameworks[path_key->index].base;

    if (g_nframeworks >= MAX_FRAMEWORKS) die("too many embedded frameworks");
    struct image *fw = &g_frameworks[g_nframeworks];
    uint64_t base = g_framework_next_base;

    /* macho_map retains its path for fixups and TLV diagnostics. */
    char *saved = g_framework_paths[g_nframeworks];
    memcpy(saved, cand, strlen(cand) + 1);
    macho_map(saved, (int64_t)base, fw);
    uint64_t max_end = base + 0x1000000ull;
    for (int s = 0; s < fw->nsegs; s++) {
        uint64_t seg_end = fw->segs[s].addr + fw->segs[s].size;
        if (seg_end > max_end) max_end = seg_end;
    }
    /* Advance to next 16 MiB boundary plus a 16 MiB guard gap so large apps
     * with 50+ frameworks stay well below vm.c's 0x500000000 mmap arena. */
    g_framework_next_base = ((max_end + 0xffffffull) & ~0xffffffull) + 0x1000000ull;
    size_t ln = strlen(name);
    if (ln < sizeof(g_framework_install_names[0])) memcpy(g_framework_install_names[g_nframeworks], name, ln + 1);
    *path_key = (struct framework_key){saved, g_nframeworks, 1};
    const char *install = g_framework_install_names[g_nframeworks];
    struct framework_key *key = framework_key(install, 0);
    if (!key->name) *key = (struct framework_key){install, g_nframeworks, 0};
    __atomic_store_n(&g_nframeworks, g_nframeworks + 1, __ATOMIC_RELEASE);
    return fw->base;
}

uint64_t dyld_loaded_reexport(const char *name, uint64_t parent) {
    if (!g_exe.base || (parent != g_exe.base && !framework_at(parent) && !plugin_address(parent))) return 0;
    return resolve_embedded_framework(name, parent, 0);
}

/* Readers only inspect published images. A newer slot ends their probe just
 * like an empty slot: no older insertion could have probed past it. */
static size_t image_slot(uint64_t mh, uint32_t count, int *index) {
    size_t mask = 2 * MAX_IMAGES - 1;
    size_t slot = image_address_hash(mh) & mask;
    for (;;) {
        uint16_t entry = __atomic_load_n(&g_image_slots[slot], __ATOMIC_RELAXED);
        if (!entry || entry > count) { *index = -1; return slot; }
        if (g_images[entry - 1].load_address == mh) { *index = entry - 1; return slot; }
        slot = (slot + 1) & mask;
    }
}

static int image_index(uint64_t mh) {
    int index;
    image_slot(mh, dyld_image_count(), &index);
    return index;
}

static int add_image(uint64_t mh, const char *path) {
    int index;
    size_t slot = image_slot(mh, g_nimg, &index);
    if (index >= 0) return 1;
    if (g_nimg == MAX_IMAGES) return 0;
    const char *canonical_path = dsc_image_path(mh);
    const char *image_path = canonical_path ? canonical_path : path;
    g_img_exports[g_nimg] = dsc_read_exports(mh);
    g_init_files[g_nimg] = mh == g_exe.base ? &g_exe : NULL;
    struct image *fw = framework_at(mh);
    if (fw) {
        g_init_files[g_nimg] = fw;
        image_path = fw->path;
    }
    g_images[g_nimg] = (struct iosw_dyld_image_info){ .load_address = mh, .path = image_path };
    g_img_local[g_nimg] = 0;
    g_img_via_upward[g_nimg] = 0;
    g_nimg++;
    __atomic_store_n(&g_image_slots[slot], g_nimg, __ATOMIC_RELAXED);
    return 1;
}

static void publish_images(uint32_t first) {
    for (uint32_t i = first; i < g_nimg; i++) swift_opt_add_image(g_images[i].load_address);
    uint64_t now = 0;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now)); /* mach_absolute_time's clock */
#endif
    __atomic_store_n(&g_image_infos.info_array_change_timestamp, now, __ATOMIC_RELAXED);
    __atomic_store_n(&g_image_infos.image_count, g_nimg, __ATOMIC_RELEASE);
}

/* i-th dylib load command of mh: returns install name, sets *is_weak and *upward. */
static const char *dep_cmd_info(uint64_t mh, uint64_t ord, int *is_weak, int *upward) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    uint64_t n = 0;
    if (is_weak) *is_weak = 0;
    if (upward) *upward = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        uint32_t c = ((const struct load_command *)cp)->cmd;
        if (c == LC_LOAD_DYLIB || c == LC_LOAD_WEAK_DYLIB || c == LC_REEXPORT_DYLIB ||
            c == LC_LOAD_UPWARD_DYLIB || c == LC_LAZY_LOAD_DYLIB)
            if (++n == ord) {
                if (is_weak) *is_weak = (c == LC_LOAD_WEAK_DYLIB);
                if (upward) *upward = (c == LC_LOAD_UPWARD_DYLIB) ? 1 : (c == LC_LAZY_LOAD_DYLIB) ? 2 : 0;
                return (const char *)cp + ((const uint32_t *)cp)[2];
            }
    }
    return 0;
}

static int loaded_path(const char *path);

/* dyld's runpath search for a dependency of parent_mh without mapping it:
 * returns 2 with *index set when a candidate is already a loaded image, 1 when
 * a candidate file exists (path in out), 0 otherwise. */
static int expand_runpath(const char *name, uint64_t parent_mh, char *out, size_t cap, int *index) {
    const char *tail, *rps[32];
    int nrps = 0;
    if (!strncmp(name, "@rpath/", 7)) {
        tail = name + 7;
        if (parent_mh) nrps = get_rpaths(parent_mh, rps, 16);
        if (parent_mh != g_exe.base && g_exe.base) nrps += get_rpaths(g_exe.base, rps + nrps, 32 - nrps);
    } else if (!strncmp(name, "@executable_path/", 17)) {
        tail = name + 17; rps[nrps++] = "@executable_path";
    } else if (!strncmp(name, "@loader_path/", 13)) {
        tail = name + 13; rps[nrps++] = "@loader_path";
    } else return 0;
    const char *parent_path = parent_mh ? image_file_path(parent_mh) : NULL;
    for (int r = 0; r < nrps; r++) {
        const char *rp = rps[r], *base = "", *rest = rp;
        size_t base_len = 0;
        if (!strncmp(rp, "@executable_path", 16)) { base = g_app_dir; base_len = strlen(g_app_dir); rest = rp + 16; }
        else if (!strncmp(rp, "@loader_path", 12)) {
            if (!parent_path) continue;
            base = parent_path;
            for (const char *q = parent_path; *q; q++) if (*q == '/') base_len = (size_t)(q - parent_path);
            rest = rp + 12;
        }
        size_t lr = strlen(rest), lt = strlen(tail);
        if (base_len + lr + 1 + lt >= cap) continue;
        memcpy(out, base, base_len);
        memcpy(out + base_len, rest, lr);
        out[base_len + lr] = '/';
        memcpy(out + base_len + lr + 1, tail, lt + 1);
        if (out[0] != '/') continue;
        int i = loaded_path(out);
        if (i >= 0) { *index = i; return 2; }
        long fd = sys4(SYS_openat, AT_FDCWD, out, O_RDONLY, 0);
        if (fd >= 0) { sys1(SYS_close, fd); return 1; }
    }
    return 0;
}

static uint64_t resolve_dylib_mh(const char *dn, uint64_t parent_mh, int is_weak) {
    if (!dn) return 0;
    if (dn[0] == '@') {
        /* A dlopen'd image may only link embedded frameworks that are already
         * mapped and fixed up; mapping one here would leave it unbound. */
        int plugin = plugin_address(parent_mh);
        uint64_t mh = resolve_embedded_framework(dn, parent_mh, !plugin);
        if (mh) return mh;
        char cand[PLUGIN_PATH_MAX];
        int index;
        if (plugin && expand_runpath(dn, parent_mh, cand, sizeof cand, &index) == 2)
            return g_images[index].load_address;   /* bundle image dlopen'd earlier */
    }
    (void)is_weak;
    return dsc_image(dn);   /* includes the cache's alias paths */
}

/* Launch/dlopen set: downward links only (LOAD, WEAK, REEXPORT); upward and lazy links are not followed */
static int close_over_deps(uint32_t from) {
    for (uint32_t i = from; i < g_nimg; i++) {
        const char *dn;
        int up = 0, is_weak = 0;
        for (uint64_t ord = 1; (dn = dep_cmd_info(g_images[i].load_address, ord, &is_weak, &up)); ord++) {
            if (up == 2 || (up && g_img_via_upward[i])) continue;
            uint64_t mh = resolve_dylib_mh(dn, g_images[i].load_address, is_weak);
            if (!mh) continue;
            uint32_t before = g_nimg;
            if (!add_image(mh, dn)) return 0;
            if (g_nimg > before) g_img_via_upward[g_nimg - 1] = (up == 1) | g_img_via_upward[i];
        }
    }
    return 1;
}

static void build_image_list(void) {
    g_nimg = 0;
    memset(g_image_slots, 0, sizeof g_image_slots);
    const char *main_path = g_exe_abs_path[0] ? g_exe_abs_path : (g_exe.path ? g_exe.path : g_exe_name);
    if (!add_image(g_exe.base, main_path) || !close_over_deps(0)) die("too many images");
    publish_images(0);
    LOG("images: %u loaded (exe + dependency closure)\n", g_nimg);
}

static void discard_unpublished_images(uint32_t first) {
    /* Reverse insertion order: no surviving probe chain crosses these holes. */
    while (g_nimg > first) {
        int index;
        size_t slot = image_slot(g_images[g_nimg - 1].load_address, g_nimg, &index);
        __atomic_store_n(&g_image_slots[slot], 0, __ATOMIC_RELAXED);
        g_nimg--;
    }
}

static void run_initializers(uint64_t mh, const struct image *file, int argc, char **argv, char **envp, char **apple);

/* Bottom-up (post-order DFS over dylib deps) initialization, each image once. */
static void init_image_tree(uint32_t idx, int depth) {
    if (g_img_inited[idx] || depth > 64) return;
    g_img_inited[idx] = 2;   /* in progress: breaks cycles (upward links) */
    const char *dn;
    int up = 0, is_weak = 0;
    for (uint64_t ord = 1; (dn = dep_cmd_info(g_images[idx].load_address, ord, &is_weak, &up)); ord++) {
        if (up) continue;   /* upward links are not "init before me" */
        int d = image_index(resolve_dylib_mh(dn, g_images[idx].load_address, is_weak));
        if (d >= 0 && !g_img_inited[d]) init_image_tree((uint32_t)d, depth + 1);
    }
    LOG("init image %s\n", g_images[idx].path);
    dyld_objc_init_image(idx);
    run_initializers(g_images[idx].load_address, g_init_files[idx], g_boot_argc, g_boot_argv, g_boot_envp, g_boot_apple);
    g_img_inited[idx] = 1;
}

static uint64_t g_objc_trampolines_mh = 0;

static uint64_t dyld_get_objc_trampolines_mh(void) {
    if (g_objc_trampolines_mh) return g_objc_trampolines_mh;

    size_t sz = 0x8000;
    void *p = sys_mmap((void *)0x320000000ull, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095) {
        p = sys_mmap(0, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if ((uintptr_t)p >= (uintptr_t)-4095) return 0;
    }
    memset(p, 0, sz);

    struct mach_header_64 *mh = (struct mach_header_64 *)p;
    mh->magic = 0xfeedfacf;
    mh->cputype = 0x0100000c;
    mh->cpusubtype = 0x00000002;
    mh->filetype = 0x6; /* MH_DYLIB */
    mh->ncmds = 1;
    mh->sizeofcmds = sizeof(struct segment_command_64);
    mh->flags = 0;

    struct segment_command_64 *seg = (struct segment_command_64 *)((uint8_t *)p + sizeof(struct mach_header_64));
    seg->cmd = 0x19; /* LC_SEGMENT_64 */
    seg->cmdsize = sizeof(struct segment_command_64);
    memcpy(seg->segname, "__TEXT", 7);
    seg->vmaddr = (uint64_t)p;
    seg->vmsize = 0x8000;
    seg->fileoff = 0;
    seg->filesize = 0x8000;
    seg->maxprot = 7;
    seg->initprot = 5;
    seg->nsects = 0;
    seg->flags = 0;

    /* Page 1 (offset 0x4000): trampolines */
    uint32_t *code = (uint32_t *)((uint8_t *)p + 0x4000);
    /* _objc_blockTrampolineImpl at offset 0 (0x4000) */
    code[0] = 0xf9400230;  /* ldr x16, [x17] */
    code[1] = 0xaa0003e1;  /* mov x1, x0 */
    code[2] = 0xaa1003e0;  /* mov x0, x16 */
    code[3] = 0xf9400810;  /* ldr x16, [x0, #16] */
    code[4] = 0x91004011;  /* add x17, x0, #16 */
    code[5] = 0xd71f0a11;  /* braa x16, x17 */

    /* Slots 8..2047: _objc_blockTrampolineStart is at slot 8 (offset 64 = 0x4040) */
    for (int i = 8; i < 2048; i++) {
        int idx = (i * 8) / 4;
        code[idx] = 0x10fc0011; /* adr x17, -0x8000 */
        code[idx + 1] = 0x14000000 | ((-(2 * i + 1)) & 0x03ffffff); /* b Impl */
    }

    sys3(SYS_mprotect, p, sz, PROT_READ | PROT_WRITE | PROT_EXEC);

    uint32_t first = g_nimg;
    if (!add_image((uint64_t)p, "/usr/lib/libobjc-trampolines.dylib")) { sys2(SYS_munmap, p, sz); return 0; }
    g_objc_trampolines_mh = (uint64_t)p;
    publish_images(first);
    int idx = image_index(g_objc_trampolines_mh);
    if (idx >= 0) g_img_inited[idx] = 1;
    LOG("synthesized /usr/lib/libobjc-trampolines.dylib at 0x%lx\n", g_objc_trampolines_mh);
    return g_objc_trampolines_mh;
}

static int g_pac_keys_forced;
static uint64_t g_gles_plugin_mh;

/* dlsym: handle = mh, or RTLD_DEFAULT (-2) / RTLD_NEXT (-1) / RTLD_SELF (-3) / RTLD_MAIN_ONLY (-5) */
static uint64_t dlsym_result(uint64_t addr) {
    if (!addr) return 0;
    /* A re-export may name an instruction in a different image. libdyld
     * tail-calls our slot; no Darwin wrapper signs the return value for us.
     * Under qemu-user (PR_PAC_SET_ENABLED_KEYS unsupported), user PAC keys stay
     * enabled even for arm64 executables; sign exports of the opt-in GLES
     * plugin so arm64e OpenGLES.framework/libGFXShared blraaz calls succeed. */
    int idx = dyld_image_index_containing(addr);
    if (idx < 0) return addr;
    uint64_t mh = dyld_image_mh((uint32_t)idx);
    if (!g_exe.arm64e && !(g_pac_keys_forced && g_gles_plugin_mh && mh == g_gles_plugin_mh))
        return addr;
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const void *)(h + 1);
    uint64_t slide = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct segment_command_64 *s = (const void *)cp;
        if (s->cmd != LC_SEGMENT_64) continue;
        if (!strncmp(s->segname, "__TEXT", 16)) slide = mh - s->vmaddr;
        if (!(s->initprot & PROT_EXEC)) continue;
        const struct section_64 *sections = (const void *)(s + 1);
        for (uint32_t j = 0; j < s->nsects; j++) {
            const struct section_64 *sec = &sections[j];
            if (addr - (sec->addr + slide) < sec->size && (sec->flags & 0x80000400u))
                return pac_sign(addr, 0, 0); /* instructions, not __TEXT constants */
        }
    }
    return addr;
}

static uint64_t dlsym_lookup(uint64_t handle, const char *name, uint64_t caller);

/* [gap] kind=dlsym name=<symbol> detail=<RTLD_* or image basename>. */
uint64_t dyld_dlsym_from(uint64_t handle, const char *name, uint64_t caller) {
    uint64_t r = dlsym_lookup(handle, name, caller);
    if (r || !name) return r;
    const char *where = (int64_t)handle == -2 ? "RTLD_DEFAULT" : (int64_t)handle == -1 ? "RTLD_NEXT"
                      : (int64_t)handle == -3 ? "RTLD_SELF" : (int64_t)handle == -5 ? "RTLD_MAIN_ONLY" : "handle";
    int idx = (int64_t)handle > 0 ? image_index(handle) : -1;
    if (idx >= 0 && g_images[idx].path) {
        where = g_images[idx].path;
        for (const char *p = where; *p; p++)
            if (*p == '/' && p[1]) where = p + 1;
    }
    iosw_gap("dlsym", name, where, 0);
    return 0;
}

uint64_t dyld_dlsym(uint64_t handle, const char *name) { return dyld_dlsym_from(handle, name, 0); }

/* Already loaded image for a dependency name; never maps a new image. */
static int loaded_dep_index(const char *dn, uint64_t parent) {
    if (!dn) return -1;
    uint64_t mh = dn[0] == '@' ? resolve_embedded_framework(dn, parent, 0) : dsc_image(dn);
    return mh ? image_index(mh) : -1;
}

/* dyld4 Loader::hasExportedSymbol in dlsymSelf / dlsymNext mode: the image
 * itself (self mode only), then depth-first through its downward links. */
static int dlsym_search_deps(uint32_t idx, const char *sym, int search_self, uint8_t *searched, uint64_t *out) {
    if (searched[idx / 8] & (1u << (idx % 8))) return 0;
    searched[idx / 8] |= (uint8_t)(1u << (idx % 8));
    uint64_t mh = g_images[idx].load_address;
    if (search_self && dsc_lookup_prepared_checked(mh, &g_img_exports[idx], sym, out)) return 1;
    const char *dn;
    int up = 0, is_weak = 0;
    for (uint64_t ord = 1; (dn = dep_cmd_info(mh, ord, &is_weak, &up)); ord++) {
        if (up) continue;   /* upward and lazy links are not followed */
        int d = loaded_dep_index(dn, mh);
        if (d >= 0 && dlsym_search_deps((uint32_t)d, sym, 1, searched, out)) return 1;
    }
    return 0;
}

static uint64_t dlsym_lookup(uint64_t handle, const char *name, uint64_t caller) {
    if (!name) return 0;
    char sym[512];
    size_t l = strlen(name);
    if (l > 500) return 0;
    sym[0] = '_';
    memcpy(sym + 1, name, l + 1);
    if (!strcmp(name, "_objc_blockTrampolineImpl") || !strcmp(sym, "__objc_blockTrampolineImpl")) {
        uint64_t base = dyld_get_objc_trampolines_mh();
        return pac_sign(base + 0x4000, 0, 0);
    }
    if (!strcmp(name, "_objc_blockTrampolineStart") || !strcmp(sym, "__objc_blockTrampolineStart")) {
        uint64_t base = dyld_get_objc_trampolines_mh();
        return pac_sign(base + 0x4040, 0, 0);
    }
    if ((int64_t)handle == -5) return g_exe.base ? dlsym_result(dsc_lookup(g_exe.base, sym)) : 0;
    if ((int64_t)handle == -1 || (int64_t)handle == -3) {
        /* RTLD_NEXT: what the caller's image would see, excluding itself.
         * RTLD_SELF: the caller's image first. A caller outside every
         * known image (loader-internal) keeps the load-order search. */
        int ci = caller ? dyld_image_index_containing(caller) : -1;
        if (ci >= 0) {
            uint8_t searched[MAX_IMAGES / 8] = {0};
            uint64_t a = 0;
            if (!dlsym_search_deps((uint32_t)ci, sym, (int64_t)handle == -3, searched, &a)) return 0;
            return dlsym_result(a);
        }
    }
    if ((int64_t)handle < 0) {
        for (uint32_t i = 0; i < dyld_image_count(); i++) {
            if (__atomic_load_n(&g_img_local[i], __ATOMIC_ACQUIRE)) continue;
            uint64_t a = dsc_lookup_prepared(g_images[i].load_address, &g_img_exports[i], sym);
            if (a) return dlsym_result(a);
        }
        return 0;
    }
    return handle && image_index(handle) >= 0 ? dlsym_result(dsc_lookup(handle, sym)) : 0;
}

uint32_t dyld_image_count(void) { return __atomic_load_n(&g_image_infos.image_count, __ATOMIC_ACQUIRE); }
uint64_t dyld_image_mh(uint32_t i) { return i < dyld_image_count() ? g_images[i].load_address : 0; }
const char *dyld_image_path(uint32_t i) { return i < dyld_image_count() ? g_images[i].path : 0; }
const struct iosw_dyld_all_image_infos *dyld_all_image_infos(void) { return &g_image_infos; }

/* ProgramVars as passed to libSystem_initializer */
static int g_NXArgc;
static char **g_NXArgv, **g_environ;
static const char *g_progname;
static struct { const void *mh; int *argc; char ***argv; char ***envp; const char **progname; } g_vars;

/* ---------- binds ---------- */

/* Fixups run serially on the loader stack. Thousands of imports name the
   same few (parent, dylib ordinal) pairs. Cache only successful resolutions:
   a missing weak dependency must still follow the normal weak-bind rules. */
struct bind_library {
    uint64_t parent, target;
    int ordinal;
    struct dsc_exports exports;
};
#define BIND_LIBRARY_SLOTS 128
static struct bind_library g_bind_libraries[BIND_LIBRARY_SLOTS];

static int resolver_checked(const struct image *img, int ord, const char *sym, int weak, uint64_t *out) {
    uint64_t a = 0;
    int found = 0;
    /* Thread-local variables: our own TLV thunk in libsystem_kernel (see tlv_setup). */
    if (!strcmp(sym, "__tlv_bootstrap")) {
        a = dsc_lookup(LSK_BASE, "_lsk_tlv_get_addr");
        if (!a) die("libsystem_kernel lacks _lsk_tlv_get_addr");
        *out = a;
        return 1;
    }
    if (ord > 0) {
        struct bind_library *lib = &g_bind_libraries[ord % BIND_LIBRARY_SLOTS];
        if (lib->parent != img->base || lib->ordinal != ord) {
            int is_weak_cmd;
            const char *dn = dep_cmd_info(img->base, (uint64_t)ord, &is_weak_cmd, 0);
            if (!dn) die("%s: bad dylib ordinal %d for %s", img->path, ord, sym);
            uint64_t mh = resolve_dylib_mh(dn, img->base, is_weak_cmd);
            if (!mh) {
                if (weak || is_weak_cmd) { *out = 0; return 0; }
                die("%s needs %s (not found)", img->path, dn);
            }
            *lib = (struct bind_library){ img->base, mh, ord, dsc_read_exports(mh) };
        }
        found = dsc_lookup_prepared_checked(lib->target, &lib->exports, sym, &a);
    } else if (ord == 0 || ord == -1) {
        found = dsc_lookup_checked(img->base, sym, &a);
    } else {   /* flat / weak lookup: search in load order across all loaded images */
        for (uint32_t i = 0; i < g_nimg; i++) {
            found = dsc_lookup_prepared_checked(g_images[i].load_address, &g_img_exports[i], sym, &a);
            if (found) break;
        }
        if (!found && img) found = dsc_lookup_checked(img->base, sym, &a);
    }
    if (!found && !weak && !macho_binding_lazy) die("%s: symbol %s not found (ordinal %d)", img->path, sym, ord);
    *out = found ? a : 0;
    return found;
}

static uint64_t resolver(const struct image *img, int ord, const char *sym, int weak) {
    uint64_t a = 0;
    (void)resolver_checked(img, ord, sym, weak, &a);
    return a;
}


/* ---------- thread-local variables ----------
 * Each S_THREAD_LOCAL_VARIABLES descriptor is {thunk, key, offset}. The thunk is
 * bound to __tlv_bootstrap, which the resolver redirects to lsk_tlv_get_addr;
 * key points at a per-image record {template start, init size, total size}. */
struct tlv_info { uint64_t start, init_size, total_size; };
static struct tlv_info g_tlv_info[MAX_IMAGES];
static int g_ntlv;

static void tlv_setup(const struct image *img) {
    const struct mach_header_64 *h = (const void *)img->base;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    uint64_t tstart = ~0ull, tinit_end = 0, tend = 0;
    uint64_t vstart[8], vsize[8]; int nv = 0;
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct load_command *lc = (const void *)cp;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const void *)cp;
            const struct section_64 *sc = (const void *)(sg + 1);
            for (uint32_t j = 0; j < sg->nsects; j++) {
                uint32_t t = sc[j].flags & 0xff;
                uint64_t a = sc[j].addr + (uint64_t)img->slide;
                if (t == 0x11 || t == 0x12) {   /* S_THREAD_LOCAL_REGULAR / _ZEROFILL */
                    if (a < tstart) tstart = a;
                    if (a + sc[j].size > tend) tend = a + sc[j].size;
                    if (t == 0x11 && a + sc[j].size > tinit_end) tinit_end = a + sc[j].size;
                } else if (t == 0x13 && nv < 8) { /* S_THREAD_LOCAL_VARIABLES */
                    vstart[nv] = a; vsize[nv] = sc[j].size; nv++;
                }
            }
        }
        cp += lc->cmdsize;
    }
    if (!nv) return;
    if (g_ntlv >= (int)(sizeof(g_tlv_info) / sizeof(g_tlv_info[0]))) die("too many TLV images");
    struct tlv_info *ti = &g_tlv_info[g_ntlv++];
    if (tstart == ~0ull) tstart = tend = tinit_end = 0;
    ti->start = tstart;
    ti->init_size = tinit_end > tstart ? tinit_end - tstart : 0;
    ti->total_size = tend - tstart;
    uint64_t nd = 0;
    for (int v = 0; v < nv; v++) {
        uint64_t *d = (uint64_t *)vstart[v];
        for (uint64_t k = 0; k + 3 <= vsize[v] / 8; k += 3) { d[k + 1] = (uint64_t)ti; nd++; }
    }
    ldprintf(2, "[tlv] %s: %lu descriptors, template 0x%lx init %lu total %lu\n",
             img->path, nd, ti->start, ti->init_size, ti->total_size);
}

/* ---------- runtime dlopen ---------- */

/* File loads must be able to fail without aborting the running guest. This
 * milestone binds two-level imports against cache images, plus self/main. */
/* Why the last dlopen failed; written under the loader lock. */
static char g_dlopen_why[192];

static void dlopen_why(const char *what, const char *arg) {
    size_t n = 0;
    for (const char *p = what; *p && n + 1 < sizeof g_dlopen_why; p++) g_dlopen_why[n++] = *p;
    if (arg && n + 2 < sizeof g_dlopen_why) {
        g_dlopen_why[n++] = ':';
        for (const char *p = arg; *p && n + 1 < sizeof g_dlopen_why; p++) g_dlopen_why[n++] = *p;
    }
    g_dlopen_why[n] = 0;
}

static int plugin_resolver(const struct image *img, int ord, const char *sym, int weak, uint64_t *out) {
    *out = 0;
    if (!strcmp(sym, "__tlv_bootstrap")) return (*out = dsc_lookup(LSK_BASE, "_lsk_tlv_get_addr")) != 0;
    uint64_t target;
    if (ord > 0) target = resolve_dylib_mh(dep_cmd_info(img->base, ord, NULL, NULL), img->base, 0);
    else if (ord == 0) target = img->base;
    else if (ord == -1) target = g_exe.base;
    else if (ord == -2 || ord == -3) {
        for (uint32_t i = 0; i < g_nimg; i++) {
            if (g_img_local[i]) continue;
            if (dsc_lookup_prepared_checked(g_images[i].load_address, &g_img_exports[i], sym, out)) return 1;
        }
        target = img->base;
    } else target = 0;
    if (target && dsc_lookup_checked(target, sym, out)) return 1;
    if (!weak && !macho_binding_lazy) dlopen_why("missing-symbol", sym);
    return 0;
}

static char g_bundle_dir[1024];

/* The main executable's .app directory, for Frameworks/ and PlugIns/ dlopen. */
static const char *bundle_dir(void) {
    if (!g_bundle_dir[0] && g_exe_abs_path[0] == '/') {
        size_t n = strlen(g_exe_abs_path);
        while (n && g_exe_abs_path[n - 1] != '/') n--;
        while (n > 1 && g_exe_abs_path[n - 1] == '/') n--;
        if (n >= 5 && n < sizeof g_bundle_dir && !memcmp(g_exe_abs_path + n - 4, ".app", 4)) {
            memcpy(g_bundle_dir, g_exe_abs_path, n);
            g_bundle_dir[n] = 0;
        }
    }
    return g_bundle_dir[0] ? g_bundle_dir : NULL;
}

static uint64_t open_image(const char *path, int mode, int preflight);

static int prepare_plugin(const char *path, struct image *img, int mode, int preflight) {
    if (!(plugin_guest_path(g_sysroot, path) ? plugin_map(g_sysroot, path, img, preflight)
                                             : plugin_map_bundle(bundle_dir(), path, img, preflight))) {
        dlopen_why(plugin_error[0] ? plugin_error : "not-loadable", NULL);
        return 0;
    }
    g_pending_plugin = img;
    const char *dep;
    int weak, up, deps_preflighted = 0;
    for (uint32_t ord = 1; (dep = dep_cmd_info(img->base, ord, &weak, &up)); ord++) {
        if (up == 2 || resolve_dylib_mh(dep, img->base, weak)) continue;
        char cand[PLUGIN_PATH_MAX];
        int index;
        if (dep[0] == '@' && expand_runpath(dep, img->base, cand, sizeof cand, &index) == 1) {
            /* A bundled dependency not loaded yet: dlopen it first (dyld loads
             * and initializes the dependency closure bottom-up). */
            uint64_t d = open_image(cand, mode & (4 | 8) /* RTLD_LOCAL | RTLD_GLOBAL */, preflight);
            g_pending_plugin = img;
            if (d) { deps_preflighted |= preflight; continue; }
            if (weak) continue;
            char nested[sizeof g_dlopen_why];
            memcpy(nested, g_dlopen_why, sizeof nested);
            dlopen_why(dep, nested);
            goto fail;
        }
        if (weak) continue;
        dlopen_why("missing-dependency", dep);
        goto fail;
    }
    /* Preflight cannot bind against dependencies it only preflighted. */
    if (deps_preflighted || (macho_chained_fixup(img, plugin_resolver) && macho_dyldinfo_apply(img, plugin_resolver, 0))) {
        g_pending_plugin = NULL;
        return 1;
    }
    if (!g_dlopen_why[0]) dlopen_why(img->dyldinfo_cmd ? "bad-dyld-info" : "bad-chained-fixups", NULL);
fail:
    g_pending_plugin = NULL;
    plugin_unmap(img);
    return 0;
}

static uint32_t load_owner, load_depth;
static void load_lock(void) {
    uint32_t tid = (uint32_t)sys0(SYS_gettid);
    for (;;) {
        uint32_t owner = 0;
        if (__atomic_compare_exchange_n(&load_owner, &owner, tid, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) || owner == tid) break;
        sys3(SYS_futex, &load_owner, 128 /* WAIT_PRIVATE */, owner);
    }
    load_depth++;
}
static void load_unlock(void) {
    if (--load_depth) return;
    __atomic_store_n(&load_owner, 0, __ATOMIC_RELEASE);
    sys3(SYS_futex, &load_owner, 129 /* WAKE_PRIVATE */, 1);
}

static int loaded_path(const char *path) {
    for (uint32_t i = 0; i < g_nimg; i++)
        if (!strcmp(g_images[i].path, path)) return (int)i;
    return -1;
}

/* Opt-in GLES engine redirect: zero impact unless IOSWINE_GLES_PLUGIN is set. */
static char g_gles_plugin_path[PLUGIN_PATH_MAX];

static int gles_plugin_configure(const char *stem) {
    g_gles_plugin_path[0] = '\0';
    g_gles_plugin_mh = 0;
    if (!stem || !*stem || !strcmp(stem, "0")) return 0;
    if (!strcmp(stem, "1")) stem = "IOSwineGLEngine";
    size_t n = 0;
    for (; stem[n]; n++) {
        char c = stem[n];
        if (n >= 248 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || (n && c == '.')))
            return 0;
    }
    static const char pfx[] = "/System/Library/Extensions/";
    static const char mid[] = ".bundle/";
    if (sizeof(pfx) - 1 + n + sizeof(mid) - 1 + n >= sizeof(g_gles_plugin_path)) return 0;
    size_t pos = 0;
    memcpy(g_gles_plugin_path + pos, pfx, sizeof(pfx) - 1); pos += sizeof(pfx) - 1;
    memcpy(g_gles_plugin_path + pos, stem, n); pos += n;
    memcpy(g_gles_plugin_path + pos, mid, sizeof(mid) - 1); pos += sizeof(mid) - 1;
    memcpy(g_gles_plugin_path + pos, stem, n); pos += n;
    g_gles_plugin_path[pos] = '\0';
    return 1;
}

static const char *gles_plugin_redirect(const char *path) {
    static const char glengine[] = "/System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle/GLEngine";
    static const char glengine_dbl[] = "/System/Library/Frameworks/OpenGLES.framework//GLEngine.bundle/GLEngine";
    if (!g_gles_plugin_path[0] || !path) return path;
    if (!strcmp(path, glengine) || !strcmp(path, glengine_dbl)) return g_gles_plugin_path;
    const char *guest = plugin_guest_path(g_sysroot, path);
    if (guest && !strcmp(guest, glengine)) return g_gles_plugin_path;
    if (g_sysroot && *g_sysroot) {
        size_t n = strlen(g_sysroot);
        while (n && g_sysroot[n - 1] == '/') n--;
        if (n && !strncmp(path, g_sysroot, n) && !strcmp(path + n, glengine_dbl))
            return g_gles_plugin_path;
    }
    return path;
}

static uint64_t image_mapped_end(const struct image *img) {
    uint64_t end = img ? img->base : 0;
    if (!img) return 0;
    for (int i = 0; i < img->nsegs; i++) {
        if (!strcmp(img->segs[i].name, "__PAGEZERO")) continue;
        uint64_t se = img->segs[i].addr + img->segs[i].size;
        if (se > end) end = se;
    }
    return end;
}

static void log_image_summary(const struct image *img, const char *path) {
    if (!img || !img->base) return;
    ldprintf(2, "[dyld] image base=0x%lx end=0x%lx slide=0x%lx path=%s\n",
             img->base, image_mapped_end(img), (uint64_t)img->slide,
             (path && *path) ? path : "(unknown)");
}

static uint64_t open_image(const char *path, int mode, int preflight) {
    enum { LOCAL = 4, GLOBAL = 8, NOLOAD = 16 };
    if (!path) return preflight ? 0 : g_exe.base;
    if (!strcmp(path, "/usr/lib/libobjc-trampolines.dylib")) {
        if (preflight) return 1;
        return mode & NOLOAD ? g_objc_trampolines_mh : dyld_get_objc_trampolines_mh();
    }
    path = gles_plugin_redirect(path);
    uint64_t mh = dsc_cached_image(path);
    if (mh && preflight) return 1;
    int idx;
    if (mh) idx = image_index(mh);
    else {
        const char *guest = plugin_guest_path(g_sysroot, path);
        if (!guest && !plugin_bundle_path(bundle_dir(), path)) { dlopen_why("not-found", NULL); return 0; }
        if (guest) path = guest;
        idx = loaded_path(path);
        if (idx >= 0) mh = g_images[idx].load_address;
    }
    if (idx >= 0 && !preflight && mode & GLOBAL) __atomic_store_n(&g_img_local[idx], 0, __ATOMIC_RELEASE);
    if (mode & NOLOAD) return idx < 0 ? 0 : mh;
    if (idx >= 0 && (preflight || g_img_inited[idx])) return mh;
    struct image img = {0};
    if (!mh) {
        if (g_nimg == MAX_IMAGES) { dlopen_why("too-many-images", NULL); return 0; }
        if (!prepare_plugin(path, &img, mode, preflight)) return 0;
        if (preflight) { plugin_unmap(&img); return 1; }
        size_t len = strlen(path) + 1;
        char *saved = sys_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (MAP_FAILED_P(saved)) { plugin_unmap(&img); return 0; }
        memcpy(saved, path, len);
        path = saved; mh = img.base;
    }
    uint32_t first = g_nimg;   /* after prepare_plugin: it may dlopen bundled dependencies */
    if (idx < 0 && (!add_image(mh, path) || !close_over_deps(first))) {
        dlopen_why("too-many-images", NULL);
        discard_unpublished_images(first);
        if (img.base) {
            plugin_unmap(&img);
            sys2(SYS_munmap, path, strlen(path) + 1);
        }
        return 0;
    }
    if (img.base) {
        tlv_setup(&img);
        g_init_files[first] = &img;
        g_img_local[first] = (mode & LOCAL) && !(mode & GLOBAL);
    }
    publish_images(first);
    if (img.base) log_image_summary(&img, path);
    if (g_gles_plugin_path[0] && !strcmp(path, g_gles_plugin_path)) g_gles_plugin_mh = mh;
    LOG("dlopen %s: %u new images\n", path, g_nimg - first);
    uint32_t end = g_nimg;
    /* A mapping callback can reenter dlopen. Return the existing handle, but
     * never invoke +load/constructors before libobjc finishes mapping it. */
    for (uint32_t i = first; i < end; i++) g_img_inited[i] = 2;
    dyld_objc_notify_new(first);
    for (uint32_t i = first; i < end; i++) g_img_inited[i] = 0;
    for (uint32_t i = first; i < end; i++) init_image_tree(i, 0);
    idx = image_index(mh);
    if (idx >= 0) init_image_tree((uint32_t)idx, 0);
    if (img.base) {
        g_init_files[first] = NULL;
        macho_unmap_file(&img);
    }
    return mh;
}

/* Long paths keep their informative tail ("…/Frameworks/X.framework/X"). */
static const char *gap_path_tail(const char *path) {
    size_t n = strlen(path);
    return n > 72 ? path + n - 72 : path;
}

uint64_t dyld_dlopen_why(const char *path, int mode, char *why, size_t cap) {
    load_lock();
    g_dlopen_why[0] = 0;
    uint64_t mh = open_image(path, mode, 0);
    if (!mh && !g_dlopen_why[0]) dlopen_why(path ? "not-found" : "null-path", NULL);
    if (why && cap) {
        size_t n = 0;
        for (; !mh && g_dlopen_why[n] && n + 1 < cap; n++) why[n] = g_dlopen_why[n];
        why[n] = 0;
    }
    char reason[sizeof g_dlopen_why];
    memcpy(reason, g_dlopen_why, sizeof reason);
    load_unlock();
    if (!mh && path && !(mode & 16 /* RTLD_NOLOAD */)) {
        iosw_gap("dlopen", gap_path_tail(path), reason, 0);
        ldprintf(2, "[dyld] dlopen failed: %s: %s\n", path, reason);
    }
    return mh;
}

uint64_t dyld_dlopen(const char *path, int mode) { return dyld_dlopen_why(path, mode, NULL, 0); }

int dyld_dlopen_preflight(const char *path) {
    load_lock();
    int found = open_image(path, 0, 1) != 0;
    load_unlock();
    return found;
}

/* ---------- TLS patch (ARCHITECTURE.md §7) ---------- */

static void apply_tls_sites(const char *path) {
    long fd = sys4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
    if (fd < 0) die("open %s: %ld (build it with `make tls-sites` and push)", path, fd);
    uint8_t st[128];
    sys2(SYS_fstat, fd, st);
    uint64_t size = *(uint64_t *)(st + 48);
    const uint8_t *f = sys_mmap(0, size, PROT_READ, MAP_PRIVATE, fd, 0);
    sys1(SYS_close, fd);
    if (MAP_FAILED_P(f) || size < 32 || memcmp(f, "IOSWTLS1", 8)) die("%s: bad TLS site file", path);
    /* f+8: cache UUID (checked against header offset 0x58) */
    if (memcmp(f + 8, (const void *)(0x180000000ull + 0x58), 16)) die("%s: built for a different cache", path);
    uint64_t n = *(const uint64_t *)(f + 24);
    const uint64_t *e = (const uint64_t *)(f + 32);
    if (n > (size - 32) / sizeof *e) die("%s truncated", path);
    uint64_t pages = 0, runs = 0, i = 0;
    const uint64_t page_mask = 0x00ffffffffffffffull & ~(g_pagesize - 1);
    while (i < n) {
        uint64_t page = e[i] & page_mask, end = page + g_pagesize, j = i + 1;
        /* Coalesce only touched, adjacent pages. Bound the temporary copy
           to 64 pages; gaps and out-of-order entries start a new run. */
        while (j < n) {
            uint64_t next = e[j] & page_mask;
            if (next == end && end - page < 64 * g_pagesize) end += g_pagesize;
            else if (next != end - g_pagesize) break;
            j++;
        }
        text_make_writable(page, end);
        for (; i < j; i++) {
            uint32_t *ins = (uint32_t *)(e[i] & 0x00ffffffffffffffull);
            unsigned kind = e[i] >> 56, rd = *ins & 31;
            if (kind == 1 && (*ins & 0xffffffe0) == 0xd53bd060) *ins = 0xd53bd040 | rd;      /* -> mrs xN, tpidr_el0 */
            else if (kind == 2 && (*ins & 0xffffffe0) == 0xd53bd040) *ins = 0xd2800000 | rd; /* -> movz xN, #0 (cpu 0) */
            else die("TLS site 0x%lx: unexpected instruction 0x%x (kind %u)", (uint64_t)ins, *ins, kind);
        }
        text_seal(page, end);
        pages += (end - page) / g_pagesize;
        runs++;
    }
    sys2(SYS_munmap, f, size);
    LOG("tls: %lu sites patched on %lu pages (%lu runs)\n", n, pages, runs);
}

/* ---------- initializers ---------- */

typedef void (*init_fn)(int, char **, char **, char **, void *);

static void run_initializers(uint64_t mh, const struct image *file, int argc, char **argv, char **envp, char **apple) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    int64_t slide = 0;
    unsigned segment = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct load_command *lc = (const void *)cp;
        if (lc->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sc = (const void *)lc;
        if (!strcmp(sc->segname, "__TEXT")) slide = (int64_t)(mh - sc->vmaddr);
        const struct section_64 *s = (const void *)(sc + 1);
        for (uint32_t k = 0; k < sc->nsects; k++) {
            uint32_t type = s[k].flags & 0xff;
            if (type == 0x16) {                /* S_INIT_FUNC_OFFSETS: u32 offsets from mh */
                const uint32_t *o = (const uint32_t *)(s[k].addr + slide);
                for (uint64_t j = 0; j < s[k].size / 4; j++) {
                    LOG("init 0x%lx (offset 0x%x)\n", mh + o[j], o[j]);
                    ((init_fn)(mh + o[j]))(argc, argv, envp, apple, &g_vars);
                }
            } else if (type == 0x9) {          /* S_MOD_INIT_FUNC_POINTERS */
                const uint64_t *p = (const uint64_t *)(s[k].addr + slide);
                for (uint64_t j = 0; j < s[k].size / 8; j++) {
                    uint64_t target = p[j];
                    if (file) target = macho_initializer_target(file, segment, sc->fileoff, &p[j]);
                    else {
                        uint16_t div; int addr_div; unsigned key;
                        if (dsc_auth_meta((uint64_t)&p[j], &div, &addr_div, &key))
                            target = pac_auth(target, key, pac_discriminator((uint64_t)&p[j], div, addr_div));
                    }
                    LOG("init ptr 0x%lx\n", target);
                    ((init_fn)target)(argc, argv, envp, apple, &g_vars);
                }
            }
        }
        segment++;
    }
}

/* The Android abstract socket has no owner in the filesystem. Check the real
 * peer on each new connection before any clipboard frame is sent. The guest
 * helper itself only imports Darwin APIs and never issues Linux syscalls. */
static uint32_t clipboard_uid;
static int clipboard_enabled;
static const char *clipboard_socket;
static int clipboard_peer(int fd) {
    struct { int pid; uint32_t uid, gid; } cred;
    unsigned size = sizeof cred;
    return sys5(SYS_getsockopt, fd, 1 /* SOL_SOCKET */, 17 /* SO_PEERCRED */, &cred, &size) == 0 &&
           size == sizeof cred && cred.pid > 0 && cred.uid == clipboard_uid;
}

static int clipboard_config(char **envp) {
    const char *enabled = NULL, *uid = NULL, *socket_path = NULL;
    for (char **e = envp; *e; ++e) {
        if (!strncmp(*e, "IOSWINE_CLIPBOARD_BRIDGE=", 25)) enabled = *e + 25;
        if (!strncmp(*e, "IOSWINE_CLIPBOARD_UID=", 22)) uid = *e + 22;
        if (!strncmp(*e, "IOSWINE_CLIPBOARD_SOCKET=", 25)) socket_path = *e + 25;
    }
    if (!enabled || strcmp(enabled, "1") || !uid || !*uid) return 0;
    uint32_t value = 0;
    for (; *uid; ++uid) {
        unsigned digit = (unsigned char)*uid - '0';
        if (digit > 9 || value > (UINT32_MAX - digit) / 10) return 0;
        value = value * 10 + digit;
    }
    clipboard_uid = value;
    clipboard_socket = socket_path;
    return value != UINT32_MAX;
}

static void start_clipboard(void) {
    if (!clipboard_enabled || g_exe.arm64e) return; /* Helper uses the arm64 block/callback ABI. */
    if (loaded_path("/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore") < 0) return;
    int (*declare)(void) = (void *)dsc_lookup(g_lsk.base, "_ioswine_declare_pasted");
    if (!declare) return;
    uint64_t mh = dyld_dlopen("/usr/lib/ioswine/pasted.dylib", 4 /* RTLD_LOCAL */);
    int (*start)(int (*)(int), const char *) = mh ? (void *)dsc_lookup(mh, "_ioswine_start_pasted") : NULL;
    /* Outside the dlopen lock: NSXPC's dispatch workers may load images while
     * the main thread waits for the named listener to finish checking in. */
    int ready = start && declare() && start(clipboard_peer, clipboard_socket);
    ldprintf(2, "[clipboard] listener ready=%d\n", ready);
}

static int webkit_enabled;

static int nonroot(void) { return sys0(174 /* getuid */) != 0 && sys0(175 /* geteuid */) != 0; }

static int webkit_config(char **envp) {
    int helper = 0, guest_uid = 0;
    for (char **e = envp; *e; ++e) {
        if (!strcmp(*e, "IOSWINE_WEBKIT_HELPER=1")) helper = 1;
        else if (!strncmp(*e, "IOSWINE_WEBKIT_CHILD_FD=", 24) || !strncmp(*e, "IOSWINE_TRUST_LAUNCH=", 21) ||
                 !strncmp(*e, "IOSWINE_TRUST_BRIDGE_SOCK=", 26)) return 0;
        else if (!strncmp(*e, "IOSWINE_GUEST_UID=", 18)) guest_uid = 1;
    }
    /* Non-root guests never need capabilities; harmless EPERM/EINVAL otherwise. */
    if (guest_uid && nonroot())
        for (int cap = 0; cap < 64; cap++) sys5(SYS_prctl, 24 /* PR_CAPBSET_DROP */, cap, 0, 0, 0);
    return helper;
}

static void start_webkit(void) {
    if (!webkit_enabled) return;
    if (loaded_path("/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore") < 0) return;
    if (!nonroot()) { ldprintf(1, "[webkit] refused: uid=0\n"); return; }
    static int started;
    if (started) return;
    started = 1;
    uint64_t mh = dyld_dlopen("/usr/lib/ioswine/webkit_bridge.dylib", 4 /* RTLD_LOCAL */);
    int (*start)(void) = mh ? (void *)dsc_lookup(mh, "_ioswine_start_webkit") : NULL;
    int ok = start ? start() : -1;
    ldprintf(2, "[webkit] bridge start=%d\n", ok);
}

/* Runs on the Darwin stack (entered via call_main_on_stack). */
__attribute__((noreturn)) static void darwin_boot(int argc, char **argv, char **envp, char **apple) {
    g_NXArgc = argc;
    g_NXArgv = argv;
    g_environ = envp;
    g_progname = argc ? argv[0] : "";
    for (const char *p = g_progname; *p; p++) if (*p == '/') g_progname = p + 1;
    g_vars = (typeof(g_vars)){ (const void *)g_exe.base, &g_NXArgc, &g_NXArgv, &g_environ, &g_progname };

    g_boot_argc = argc; g_boot_argv = argv; g_boot_envp = envp; g_boot_apple = apple;
    {   /* libdyld's exported crt variables (task 009 fix 3) */
        uint64_t ld = dsc_image("/usr/lib/system/libdyld.dylib"), v;
        if (ld && (v = dsc_lookup(ld, "_NXArgc"))) *(int *)v = argc;
        if (ld && (v = dsc_lookup(ld, "_NXArgv"))) *(char ***)v = argv;
        if (ld && (v = dsc_lookup(ld, "_environ"))) *(char ***)v = envp;
        if (ld && (v = dsc_lookup(ld, "___progname"))) *(const char **)v = g_progname;
    }
    LOG("boot: libSystem initializers\n");
    rt_boot_stage("initialize");
    int ls = image_index(g_libsystem);
    if (ls >= 0) g_img_inited[ls] = 2;
    run_initializers(g_libsystem, NULL, argc, argv, envp, apple);
    __atomic_store_n(&g_image_infos.libsystem_initialized, 1, __ATOMIC_RELEASE);
    if (ls >= 0) g_img_inited[ls] = 1;
    /* Catch up images initialized during libSystem bootstrap, when libobjc
       may not yet have registered. Other +load calls belong to their image's
       bottom-up init, after its dependencies' constructors have returned. */
    for (uint32_t i = 0; i < g_nimg; i++)
        if (g_img_inited[i] == 1) dyld_objc_init_image(i);
    LOG("boot: remaining initializers (bottom-up)\n");
    for (uint32_t i = 1; i < g_nimg; i++) init_image_tree(i, 0);
    start_clipboard();
    start_webkit();
    if (g_lsk.base) {
        int (*install_uttype)(void) = (void *)dsc_lookup(g_lsk.base, "_uttype_registry_install_hooks");
        if (install_uttype) install_uttype();
    }
    LOG("boot: exe initializers\n");
    init_image_tree(0, 0);
    LOG("boot: main 0x%lx\n", g_exe.entry);
    rt_boot_stage("app_main_handoff");
    int r = ((int (*)(int, char **, char **, char **))g_exe.entry)(argc, argv, envp, apple);
    uint64_t ex = dsc_lookup(g_libsystem, "_exit");
    LOG("boot: main returned %d, exit 0x%lx\n", r, ex);
    if (ex) ((void (*)(int))ex)(r);
    sys1(SYS_exit_group, r);
    __builtin_unreachable();
}

/* ---------- setup on the loader stack ---------- */

int loader_take_ready_fd(char **envp) {
    static const char key[] = "IOSWINE_READY_FD=";
    int fd = -1;
    char **out = envp;
    for (char **e = envp; *e; ++e) {
        if (strncmp(*e, key, sizeof key - 1)) {
            *out++ = *e;
            continue;
        }
        const char *s = *e + sizeof key - 1;
        if (fd >= 0 || !*s) die("invalid supervisor readiness descriptor");
        fd = 0;
        for (; *s; ++s) {
            unsigned digit = (unsigned char)*s - '0';
            if (digit > 9 || (unsigned)fd > (INT32_MAX - digit) / 10)
                die("invalid supervisor readiness descriptor");
            fd = fd * 10 + (int)digit;
        }
        /* Verify before any open/mmap setup can reuse an invalid fd number. */
        uint8_t st[128];
        uint32_t mode;
        if (sys2(SYS_fstat, fd, st) < 0) die("missing supervisor readiness pipe");
        memcpy(&mode, st + 16, sizeof mode);
        long flags = sys3(SYS_fcntl, fd, 3 /* F_GETFL */, 0);
        if ((mode & 0170000) != 0010000 || flags < 0 || (flags & 3) != O_RDONLY)
            die("expected read-only supervisor readiness pipe");
        memset(*e, 0, s - *e);
    }
    *out = NULL;
    return fd;
}

void loader_wait_ready(int fd) {
    if (fd < 0) return;
    rt_boot_stage("wait_supervisor");
    char token;
    long n;
    do { n = sys3(SYS_read, fd, &token, 1); } while (n == -4 /* EINTR */);
    if (sys1(SYS_close, fd) < 0 || n != 1 || token != 'G')
        die("supervisor readiness barrier failed");
}

uint64_t dyld_setup(const char *exe_path, const char *dsc_path, char **envp, uint64_t *boot_fn) {
    const char *lsk_path = 0, *tls_path = 0, *vdec_sock = 0;
    int swift_cache = 0;
    /* Pin the launcher's decision/UID before any guest initializer runs. */
    if (IOSW_GAP_LINKED(iosw_gap_set_env)) iosw_gap_set_env(envp);
    clipboard_enabled = clipboard_config(envp);
    webkit_enabled = webkit_config(envp);
    for (char **e = envp; *e; e++) {
        if (!strncmp(*e, "IOSWINE_SYSROOT=", 16) && (*e)[16]) g_sysroot = *e + 16;
        if (!strncmp(*e, "IOSWINE_LSK=", 12)) lsk_path = *e + 12;
        if (!strncmp(*e, "IOSWINE_TLS=", 12)) tls_path = *e + 12;
        if (!strcmp(*e, "IOSWINE_SWIFT_CACHE=1")) swift_cache = 1;
        if (!strncmp(*e, "IOSWINE_GLES_PLUGIN=", 20)) gles_plugin_configure(*e + 20);
        if (!strncmp(*e, "IOSWINE_VDEC_SOCK=", 18) && (*e)[18]) vdec_sock = *e + 18;
    }
    if (!lsk_path) lsk_path = "./libsystem_kernel.dylib";
    if (!tls_path) tls_path = "./tls_sites.bin";

    /* PAC mode: arm64 executables run with user keys disabled (PAC instructions become NOPs), as XNU does
       for non-arm64e tasks. Must precede cache signing. */
    {
        struct mach_header_64 mh;
        macho_read_header(exe_path, &mh);
        int arm64e = (mh.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E;
        if (!arm64e) {
            long r = sys5(SYS_prctl, PR_PAC_SET_ENABLED_KEYS, 0xf, 0, 0, 0);
            /* qemu-user lacks this prctl: keep keys on and run as arm64e (host crash-repro only). */
            if (r < 0) { LOG("pac: PR_PAC_SET_ENABLED_KEYS unsupported (%ld), keys stay enabled\n", r); arm64e = 1; g_pac_keys_forced = 1; }
        }
        LOG("pac: %s executable, user keys %s\n", arm64e ? "arm64e" : "arm64", arm64e ? "enabled" : "disabled");
    }

    rt_boot_stage("cache_map");
    dsc_load(dsc_path);
    if (swift_cache) {
        rt_boot_stage("swift_cache");
        int active = swift_opt_init((const void *)0x180000000ull);
        ldprintf(2, "[dyld] Swift conformance cache: %s\n", active ? "active" : "unsupported");
    }
    rt_boot_stage("prepare_images_bind");
    g_libsystem = dsc_image("/usr/lib/libSystem.B.dylib");
    if (!g_libsystem) die("no libSystem.B in cache");
    apply_tls_sites(tls_path);
    commpage_setup();

    macho_load(lsk_path, (int64_t)LSK_BASE, &g_lsk);
    lsk_swap(g_lsk.base, 0);
    if (vdec_sock) lsk_patch_videotoolbox(g_lsk.base);
    for (int i = 0; i < g_lsk.nsegs; i++)
        if (g_lsk.segs[i].prot & PROT_EXEC) sigsys_allow_range(g_lsk.segs[i].addr, g_lsk.segs[i].addr + g_lsk.segs[i].size);

    macho_bind_resolver = resolver;
    macho_bind_resolver_checked = resolver_checked;
    set_app_dir_from_exe(exe_path);
    macho_timing = rt_boot_timing;
    rt_boot_stage("map_images");
    macho_map(exe_path, 0, &g_exe);
    if (g_exe.entry_kind != ENTRY_MAIN) die("libSystem mode needs an LC_MAIN executable");

    build_image_list();
    log_image_summary(&g_exe, g_exe_abs_path[0] ? g_exe_abs_path : g_exe.path);
    log_image_summary(&g_lsk, lsk_path);
    for (int k = 0; k < g_nframeworks; k++) {
        log_image_summary(&g_frameworks[k], g_framework_paths[k]);
    }

    /* Crash reporters (KSCrash/Sentry/PLCrashReporter in Claude, ChatGPT, etc.)
     * dereference dyld_all_image_infos->dyld_load_address directly to parse
     * dyld's Mach-O header and LC_UUID. Point to mapped libdyld.dylib (or LSK). */
    g_image_infos.dyld_load_address = g_lsk.base;
    g_image_infos.dyld_path = lsk_path;
    for (uint32_t i = 0; i < g_nimg; i++) {
        if (g_images[i].path && strcmp(g_images[i].path, "/usr/lib/system/libdyld.dylib") == 0) {
            g_image_infos.dyld_load_address = g_images[i].load_address;
            g_image_infos.dyld_path = g_images[i].path;
            break;
        }
    }
    memcpy(g_image_infos.shared_cache_uuid, (const void *)(0x180000000ull + 0x58), 16);
    g_image_infos.initial_image_count = g_nimg;

    /* Optional when paired with a pre-077 guest library. Supply process-owned
     * state before guest initializers can query TASK_DYLD_INFO. */
    const struct iosw_dyld_all_image_infos **slot = (void *)dsc_lookup(g_lsk.base, "_ioswine_task_dyld_infos");
    if (slot) *slot = &g_image_infos;

    /* Apply fixups in dependency order: embedded frameworks first, then main executable */
    rt_boot_stage("fixups");
    for (int k = g_nframeworks - 1; k >= 0; k--) {
        macho_fixup(&g_frameworks[k]);
        tlv_setup(&g_frameworks[k]);
    }
    macho_fixup(&g_exe);
    tlv_setup(&g_exe);
    if (rt_boot_timing)
        ldprintf(2, "[boot-timing] tpidrro_scan ns=%lu bytes=%lu patched_pages=%lu (inside fixups)\n",
                 macho_tpidrro_ns, macho_tpidrro_bytes, macho_tpidrro_pages);

    rt_boot_stage("dyld_apis");
    dyld_apis_setup();

    /* temporary TSD until libpthread installs the main thread's: page aligned so the patched
       cpu-number readers (and any leftover low-bit users) see 0 */
    uint64_t *tsd = sys_mmap(0, g_pagesize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED_P(tsd)) die("tsd mmap");
#ifndef IOSWINE_LOADER_HOST_TEST
    __asm__ volatile("msr tpidr_el0, %0" ::"r"(tsd));
#endif

    *boot_fn = (uint64_t)darwin_boot;
    return g_exe.entry;
}

static void find_exe_in_target(const char *target, char *out_exe, size_t out_sz) {
    long fd = sys4(SYS_openat, AT_FDCWD, target, O_RDONLY, 0);
    if (fd >= 0) {
        uint8_t st[128];
        if (sys2(SYS_fstat, fd, st) == 0) {
            uint32_t mode = *(uint32_t *)(st + 24);
            if ((mode & 0170000) != 0040000) {
                sys1(SYS_close, fd);
                size_t l = strlen(target);
                if (l < out_sz) { memcpy(out_exe, target, l + 1); return; }
            }
        }
        sys1(SYS_close, fd);
    }

    char plist_path[512];
    size_t tl = strlen(target);
    while (tl > 0 && target[tl - 1] == '/') tl--;
    if (tl < sizeof(plist_path) - 15) {
        memcpy(plist_path, target, tl);
        memcpy(plist_path + tl, "/Info.plist", 12);
        long pfd = sys4(SYS_openat, AT_FDCWD, plist_path, O_RDONLY, 0);
        if (pfd >= 0) {
            char buf[4096];
            long r = sys3(SYS_read, pfd, buf, sizeof(buf) - 1);
            sys1(SYS_close, pfd);
            if (r > 0) {
                buf[r] = '\0';
                const char *key = "<key>CFBundleExecutable</key>";
                char *k = buf;
                while (*k) {
                    if (!strncmp(k, key, 29)) {
                        char *s = k + 29;
                        while (*s && strncmp(s, "<string>", 8)) s++;
                        if (*s) {
                            s += 8;
                            char *e = s;
                            while (*e && strncmp(e, "</string>", 9)) e++;
                            if (*e) {
                                *e = '\0';
                                size_t nlen = strlen(s);
                                if (tl + 1 + nlen < out_sz) {
                                    memcpy(out_exe, target, tl);
                                    out_exe[tl] = '/';
                                    memcpy(out_exe + tl + 1, s, nlen + 1);
                                    return;
                                }
                            }
                        }
                        break;
                    }
                    k++;
                }
            }
        }
    }

    const char *slash = 0;
    for (const char *p = target; *p; p++) if (*p == '/') slash = p;
    const char *base = slash ? slash + 1 : target;
    char bname[128];
    size_t bl = strlen(base);
    if (bl > 4 && !strcmp(base + bl - 4, ".app")) bl -= 4;
    if (bl < sizeof(bname)) {
        memcpy(bname, base, bl);
        bname[bl] = '\0';
        if (tl + 1 + bl < out_sz) {
            memcpy(out_exe, target, tl);
            out_exe[tl] = '/';
            memcpy(out_exe + tl + 1, bname, bl + 1);
            return;
        }
    }
    size_t l = strlen(target);
    if (l < out_sz) memcpy(out_exe, target, l + 1);
}

void dyld_print_plan(const char *target, const char *dsc_path, char **envp) {
    (void)envp;
    dsc_load(dsc_path);
    g_libsystem = dsc_image("/usr/lib/libSystem.B.dylib");
    if (!g_libsystem) die("no libSystem.B in cache");

    char actual_exe[512];
    find_exe_in_target(target, actual_exe, sizeof(actual_exe));
    set_app_dir_from_exe(actual_exe);

    macho_bind_resolver = resolver;
    macho_bind_resolver_checked = resolver_checked;
    macho_map(actual_exe, 0, &g_exe);
    build_image_list();

    ldprintf(1, "=== Load Plan ===\n");
    ldprintf(1, "Images (%u):\n", g_nimg);
    for (uint32_t i = 0; i < g_nimg; i++) {
        const char *name = g_images[i].path;
        if (i == 0) name = g_exe_name[0] ? g_exe_name : g_exe.path;
        ldprintf(1, "  [%4u] %s\n", i, name);
    }
    ldprintf(1, "\n");

    const struct dsc_alias_entry *aliases = 0;
    int naliases = 0;
    dsc_get_aliases(&aliases, &naliases);
    ldprintf(1, "Aliases taken (%d):\n", naliases);
    for (int i = 0; i < naliases; i++) {
        ldprintf(1, "  %s -> %s\n", aliases[i].from, aliases[i].to);
    }
    ldprintf(1, "\n");

    ldprintf(1, "@rpath resolution (%d):\n", g_nrpath_res);
    for (int i = 0; i < g_nrpath_res; i++) {
        ldprintf(1, "  %s -> %s\n", g_rpath_res[i].from, g_rpath_res[i].to);
    }
    ldprintf(1, "\n");

    uint32_t total_binds = 0;
    ldprintf(1, "Binds per kind:\n");

    if (g_exe.n_chained_imports || g_exe.n_bind || g_exe.n_lazy || g_exe.n_weak) {
        ldprintf(1, "  %s:\n", g_exe_name[0] ? g_exe_name : "main");
        if (g_exe.n_chained_imports) {
            ldprintf(1, "    chained: %u\n", g_exe.n_chained_imports);
            total_binds += g_exe.n_chained_imports;
        }
        if (g_exe.n_bind) {
            ldprintf(1, "    bind: %u\n", g_exe.n_bind);
            total_binds += g_exe.n_bind;
        }
        if (g_exe.n_lazy) {
            ldprintf(1, "    lazy: %u\n", g_exe.n_lazy);
            total_binds += g_exe.n_lazy;
        }
        if (g_exe.n_weak) {
            ldprintf(1, "    weak: %u\n", g_exe.n_weak);
            total_binds += g_exe.n_weak;
        }
    }

    for (int k = 0; k < g_nframeworks; k++) {
        struct image *fw = &g_frameworks[k];
        if (fw->n_chained_imports || fw->n_bind || fw->n_lazy || fw->n_weak) {
            const char *fn = g_framework_paths[k];
            const char *slash = 0;
            for (const char *p = fn; *p; p++) if (*p == '/') slash = p;
            const char *base = slash ? slash + 1 : fn;
            ldprintf(1, "  %s:\n", base);
            if (fw->n_chained_imports) {
                ldprintf(1, "    chained: %u\n", fw->n_chained_imports);
                total_binds += fw->n_chained_imports;
            }
            if (fw->n_bind) {
                ldprintf(1, "    bind: %u\n", fw->n_bind);
                total_binds += fw->n_bind;
            }
            if (fw->n_lazy) {
                ldprintf(1, "    lazy: %u\n", fw->n_lazy);
                total_binds += fw->n_lazy;
            }
            if (fw->n_weak) {
                ldprintf(1, "    weak: %u\n", fw->n_weak);
                total_binds += fw->n_weak;
            }
        }
    }
    ldprintf(1, "  Total binds: %u\n\n", total_binds);
}

uint64_t dyld_exe_mh(void) { return g_exe.base; }
const char *dyld_exe_path(void) { return g_exe_abs_path[0] ? g_exe_abs_path : g_exe.path; }
