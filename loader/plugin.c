#include "plugin.h"
#include "rt.h"
#include "sys.h"
#include "../libsystem_kernel/src/gap_log.h"

extern uint64_t g_pagesize;
#define MAX_PLUGIN_SIZE (256ull << 20)

/* Why the last plugin_map* call failed (dlopen runs under the loader lock). */
const char *plugin_error = "";
static int plugin_fail(const char *why) { plugin_error = why; return 0; }

/* objc_debug_isa_class_mask is 0xffffffff8 on 23G90. Arbitrary Linux
 * addresses lose class pointer bits when libobjc creates an instance. Leave
 * room for the cache, boot frameworks, and the guest heap at 0x500000000. */
#ifdef IOSWINE_LOADER_HOST_TEST
#define PLUGIN_START 0x30000000ull /* native ASan's high shadow gap covers the guest range */
#define PLUGIN_END   0x70000000ull
#else
#define PLUGIN_START 0x420000000ull
#define PLUGIN_END   0x500000000ull
#endif
int plugin_address(uint64_t addr) { return addr >= PLUGIN_START && addr < PLUGIN_END; }

static void *reserve_image(uint64_t span, uint64_t preferred) {
    for (uint64_t addr = PLUGIN_START + (preferred & 0x3fff); addr <= PLUGIN_END - span; addr += 0x100000) {
        void *p = sys_mmap((void *)addr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == (void *)addr) return p;
        if (!MAP_FAILED_P(p)) sys2(SYS_munmap, p, span); /* old kernels ignore NOREPLACE */
    }
    return NULL;
}

static int plugin_valid_components(const char *path) {
    if (path[0] != '/' || strlen(path) >= PLUGIN_PATH_MAX) return 0;
    const char *part = path + 1;
    for (;;) {
        const char *slash = strchr(part, '/');
        size_t len = slash ? (size_t)(slash - part) : strlen(part);
        if (!len || len > 255 || (part[0] == '.' &&
            (len == 1 || (len == 2 && part[1] == '.')))) return 0;
        if (!slash) return 1;
        part = slash + 1;
    }
}

/* CFBundle normally passes a guest path; accept a previously remapped path
 * too, without letting either form select an arbitrary host library. */
const char *plugin_guest_path(const char *root, const char *path) {
    if (!root || !*root || !path) return NULL;
    size_t n = strlen(root);
    while (n && root[n-1] == '/') n--;
    if (n && !strncmp(path, root, n) && path[n] == '/') {
        const char *tail = path + n;
        if (!strncmp(tail, "/System/", 8) || !strncmp(tail, "/Library/", 9) || !strncmp(tail, "/usr/lib/", 9)) path = tail;
    }
    if (strncmp(path, "/System/", 8) && strncmp(path, "/Library/", 9) &&
        strncmp(path, "/usr/lib/", 9)) return NULL;
    return plugin_valid_components(path) ? path : NULL;
}

/* Absolute path strictly below <bundle>/Frameworks/ or <bundle>/PlugIns/.
 * Returns the bundle-relative tail ("/Frameworks/..."); open_plugin then
 * refuses symlinks in every component below the bundle directory. */
const char *plugin_bundle_path(const char *bundle, const char *path) {
    if (!bundle || bundle[0] != '/' || !path) return NULL;
    size_t n = strlen(bundle);
    while (n > 1 && bundle[n-1] == '/') n--;
    if (n < 5 || memcmp(bundle + n - 4, ".app", 4) || strncmp(path, bundle, n)) return NULL;
    const char *tail = path + n;
    if (strncmp(tail, "/Frameworks/", 12) && strncmp(tail, "/PlugIns/", 9)) return NULL;
    return plugin_valid_components(tail) ? tail : NULL;
}

/* Pin each parent directory while opening its child. No file (or parent)
 * symlink is followed below the operator-selected root. */
static long open_plugin(const char *root, const char *path) {
    long dir = sys4(SYS_openat, AT_FDCWD, root, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    const char *part = path + 1;
    while (dir >= 0) {
        const char *slash = strchr(part, '/');
        size_t len = slash ? (size_t)(slash - part) : strlen(part);
        char name[256];
        memcpy(name, part, len); name[len] = 0;
        long fd = sys4(SYS_openat, dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW |
                       (slash ? O_DIRECTORY : O_NONBLOCK), 0);
        sys1(SYS_close, dir);
        if (!slash) return fd;
        dir = fd;
        part = slash + 1;
    }
    return -1;
}

struct layout {
    const struct segment_command_64 *segments[IMG_MAX_SEGS];
    const struct segment_command_64 *linkedit;
    uint32_t export_off, export_size;
    uint64_t text, end;
};

static int contains(uint64_t size, uint64_t off, uint64_t bytes) {
    return off <= size && bytes <= size - off;
}

static int parse_segment(struct image *img, struct layout *l, const struct segment_command_64 *s) {
    if (s->cmdsize < sizeof *s || s->nsects > (s->cmdsize - sizeof *s) / sizeof(struct section_64) ||
        img->nsegs == IMG_MAX_SEGS || !contains(img->file_size, s->fileoff, s->filesize) ||
        s->filesize > s->vmsize || !(s->initprot & PROT_READ) || (s->initprot & ~7) ||
        (s->initprot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC) ||
        ((s->vmaddr | s->fileoff) & (g_pagesize - 1))) return plugin_fail("bad-segment");
    if (!img->nsegs) {
        const struct mach_header_64 *h = (const void *)img->file;
        if (strncmp(s->segname, "__TEXT", 16) || s->fileoff || s->filesize < sizeof *h + h->sizeofcmds ||
            (s->initprot & PROT_WRITE)) return plugin_fail("bad-segment");
        l->text = s->vmaddr;
    } else if (s->vmaddr < l->end || !strncmp(s->segname, "__TEXT", 16)) return plugin_fail("bad-segment");
    if (s->vmaddr < l->text || !contains(MAX_PLUGIN_SIZE, s->vmaddr - l->text, s->vmsize) ||
        s->vmaddr > UINT64_MAX - s->vmsize) return plugin_fail("bad-segment");
    l->end = s->vmaddr + s->vmsize;
    if (!strncmp(s->segname, "__LINKEDIT", 16)) {
        if (l->linkedit || (s->initprot & PROT_WRITE)) return plugin_fail("bad-segment");
        l->linkedit = s;
    }
    const struct section_64 *sections = (const void *)(s + 1);
    for (uint32_t j = 0; j < s->nsects; j++) {
        const struct section_64 *sc = &sections[j];
        if (sc->addr < s->vmaddr || !contains(s->vmsize, sc->addr - s->vmaddr, sc->size)) return plugin_fail("bad-segment");
        if ((sc->flags & 0xff) == 0x13 && (!(s->initprot & PROT_WRITE) || (sc->addr & 7) || sc->size % 24)) return plugin_fail("bad-segment");
    }
    l->segments[img->nsegs++] = s;
    return 1;
}

/* Absolute install names, or runpath-relative ones that dyld expands against
 * already loaded bundle frameworks (@rpath/, @loader_path/, @executable_path/). */
static int guest_dylib_name(const struct load_command *lc) {
    if (lc->cmdsize < 24) return 0;
    uint32_t off = ((const uint32_t *)lc)[2];
    const char *p = (const char *)lc;
    if (off < 24 || off >= lc->cmdsize) return 0;
    const char *name = p + off;
    size_t room = lc->cmdsize - off;
    if (name[0] != '/' &&
        !(room > 7 && !strncmp(name, "@rpath/", 7)) &&
        !(room > 13 && !strncmp(name, "@loader_path/", 13)) &&
        !(room > 17 && !strncmp(name, "@executable_path/", 17))) return 0;
    while (off < lc->cmdsize && p[off]) off++;
    return off < lc->cmdsize;
}

/* A bundled image uses a Mach-O feature we do not load; dyld_dlopen reports it. */
static int plugin_reject(const struct image *img, const char *why, uint32_t lc) {
    static char detail[32];
    (void)img;
    return plugin_fail(why ? why : iosw_gap_num(detail, sizeof(detail), "load-command:", lc, 1));
}

static int parse_plugin(struct image *img, struct layout *l) {
    const struct mach_header_64 *h = (const void *)img->file;
    if (img->file_size < sizeof *h || h->magic != MH_MAGIC_64 || h->cputype != CPU_TYPE_ARM64 ||
        (h->filetype != MH_DYLIB && h->filetype != MH_BUNDLE) ||
        !contains(img->file_size, sizeof *h, h->sizeofcmds)) return plugin_fail("bad-header");
    uint32_t subtype = h->cpusubtype & CPU_SUBTYPE_MASK;
    if (subtype != 0 && subtype != CPU_SUBTYPE_ARM64E && subtype != 1) return plugin_fail("bad-cpu-subtype");
    img->arm64e = subtype == CPU_SUBTYPE_ARM64E;
    const uint8_t *cp = (const void *)(h + 1);
    uint32_t left = h->sizeofcmds;
    int have_exports = 0, have_dyldinfo = 0;
    for (uint32_t i = 0; i < h->ncmds; i++) {
        const struct load_command *lc = (const void *)cp;
        if (left < sizeof *lc || lc->cmdsize < 8 || lc->cmdsize > left || (lc->cmdsize & 7)) return plugin_fail("bad-load-commands");
        switch (lc->cmd) {
        case LC_SEGMENT_64:
            if (!parse_segment(img, l, (const void *)lc)) return 0;   /* reason set */
            break;
        case LC_LOAD_DYLIB: case LC_LOAD_WEAK_DYLIB: case LC_REEXPORT_DYLIB:
        case LC_LOAD_UPWARD_DYLIB:
            if (!guest_dylib_name(lc)) return plugin_fail("bad-dylib-name");
            break;
        case LC_DYLD_CHAINED_FIXUPS: case LC_DYLD_EXPORTS_TRIE: {
            const struct linkedit_data_command *d = (const void *)lc;
            if (lc->cmdsize < sizeof *d || !contains(img->file_size, d->dataoff, d->datasize)) return plugin_fail("bad-load-commands");
            if (lc->cmd == LC_DYLD_CHAINED_FIXUPS) {
                if (img->chained_cmd || img->dyldinfo_cmd) return plugin_fail("bad-load-commands");
                img->chained_cmd = d;
            } else {
                if (have_exports || l->export_size) return plugin_fail("bad-load-commands");
                have_exports = 1; l->export_off = d->dataoff; l->export_size = d->datasize;
            }
            break;
        }
        case LC_DYLD_INFO: case LC_DYLD_INFO_ONLY: {
            const struct dyld_info_command *di = (const void *)lc;
            if (have_dyldinfo || lc->cmdsize < sizeof *di || img->chained_cmd) return plugin_fail("bad-load-commands");
            if ((di->rebase_size && !contains(img->file_size, di->rebase_off, di->rebase_size)) ||
                (di->bind_size && !contains(img->file_size, di->bind_off, di->bind_size)) ||
                (di->weak_bind_size && !contains(img->file_size, di->weak_bind_off, di->weak_bind_size)) ||
                (di->lazy_bind_size && !contains(img->file_size, di->lazy_bind_off, di->lazy_bind_size)))
                return plugin_fail("bad-dyld-info");
            if (di->rebase_size || di->bind_size || di->weak_bind_size || di->lazy_bind_size)
                img->dyldinfo_cmd = di;   /* classic opcodes, applied by macho_dyldinfo_apply */
            have_dyldinfo = 1;
            if (di->export_size) {
                if (have_exports) return plugin_fail("bad-load-commands");
                l->export_off = di->export_off; l->export_size = di->export_size;
            }
            break;
        }
        case LC_ENCRYPTION_INFO_64: {
            const struct encryption_info_command_64 *enc = (const void *)lc;
            if (lc->cmdsize < sizeof *enc ||
                (enc->cryptsize && !contains(img->file_size, enc->cryptoff, enc->cryptsize))) return plugin_fail("bad-load-commands");
            if (enc->cryptid) return plugin_reject(img, "encrypted", 0);
            break;
        }
        case LC_MAIN: case LC_UNIXTHREAD: case LC_LAZY_LOAD_DYLIB: return plugin_reject(img, NULL, lc->cmd);
        case 0x1b: /* LC_UUID, read by _dyld_get_image_uuid */
            if (lc->cmdsize < 24) return plugin_fail("bad-load-commands");
            break;
        case LC_RPATH: /* expands @rpath dependencies (resolve_embedded_framework) */
            if (lc->cmdsize < 16 || ((const uint32_t *)lc)[2] < 12 || ((const uint32_t *)lc)[2] >= lc->cmdsize)
                return plugin_fail("bad-load-commands");
            break;
        default: if (lc->cmd & LC_REQ_DYLD) return plugin_reject(img, NULL, lc->cmd);
        }
        cp += lc->cmdsize; left -= lc->cmdsize;
    }
    const struct segment_command_64 *le = l->linkedit;
    if (!(!left && img->nsegs && l->end > l->text && (!l->export_size ||
          (le && l->export_off >= le->fileoff && contains(le->filesize, l->export_off - le->fileoff, l->export_size)))))
        return plugin_fail("bad-linkedit");
    return 1;
}

void plugin_unmap(struct image *img) {
    if (img->base) sys2(SYS_munmap, img->base, img->segs[img->nsegs-1].addr + img->segs[img->nsegs-1].size - img->base);
    macho_unmap_file(img);
    memset(img, 0, sizeof *img);
}

static int map_at(const char *root, const char *guest_path, struct image *img, int preflight);

int plugin_map(const char *root, const char *guest_path, struct image *img, int preflight) {
    memset(img, 0, sizeof *img);
    img->path = guest_path;
    guest_path = plugin_guest_path(root, guest_path);
    if (!guest_path) return plugin_fail("not-a-guest-path");
    return map_at(root, guest_path, img, preflight);
}

int plugin_map_bundle(const char *bundle, const char *path, struct image *img, int preflight) {
    memset(img, 0, sizeof *img);
    img->path = path;
    const char *tail = plugin_bundle_path(bundle, path);
    if (!tail) return plugin_fail("outside-bundle");
    char dir[PLUGIN_PATH_MAX];
    size_t n = (size_t)(tail - path);
    if (n >= sizeof dir) return plugin_fail("path-too-long");
    memcpy(dir, path, n); dir[n] = 0;
    return map_at(dir, tail, img, preflight);
}

static int map_at(const char *root, const char *guest_path, struct image *img, int preflight) {
    plugin_error = "";
    long fd = open_plugin(root, guest_path);
    if (fd < 0) return plugin_fail("not-found");
    int ok = 0;
    struct layout layout = {0};
    struct { uint64_t dev, ino; uint32_t mode; uint8_t rest[116]; } st;
    plugin_error = "not-a-regular-file";
    if (sys2(SYS_fstat, fd, &st) < 0 || (st.mode & 0170000) != 0100000) goto out;
    long size = sys3(SYS_lseek, fd, 0, 2);
    plugin_error = "bad-size";
    if (size <= 0 || (uint64_t)size > MAX_PLUGIN_SIZE) goto out;
    void *f = sys_mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    plugin_error = "map-failed";
    if (MAP_FAILED_P(f)) goto out;
    img->file_map = f;
    img->file_map_size = (uint64_t)size;
    struct macho_slice slice;
    plugin_error = "no-arm64-slice";
    if (macho_select_slice(f, (uint64_t)size, &slice) != MACHO_SLICE_OK) goto out;
    img->file = (const uint8_t *)f + slice.offset;
    img->file_size = slice.size;
    img->slice_offset = slice.offset;
    if (!parse_plugin(img, &layout)) goto out;
    uint64_t span = layout.end - layout.text;
    void *base = reserve_image(span, layout.text);
    plugin_error = "no-address-space";
    if (!base) goto out;
    plugin_error = "map-failed";
    img->base = (uintptr_t)base; img->slide = (int64_t)(img->base - layout.text);
    for (int i = 0; i < img->nsegs; i++) {
        const struct segment_command_64 *s = layout.segments[i];
        img->segs[i] = (struct img_seg){.addr = img->base + (s->vmaddr - layout.text),
                                         .size = s->vmsize, .prot = s->initprot};
    }
    for (int i = 0; i < img->nsegs; i++) {
        const struct segment_command_64 *s = layout.segments[i];
        const struct img_seg *seg = &img->segs[i];
        int prot = preflight ? seg->prot & ~PROT_EXEC : seg->prot;
        uint64_t backed = (s->filesize + g_pagesize - 1) & ~(g_pagesize - 1);
        uint64_t file_off = img->slice_offset + s->fileoff;
        /* MAP_FIXED replaces only our private reservation, never a guest mapping. */
        if (backed && (file_off & (g_pagesize - 1))) {
            uint64_t total = (seg->size + g_pagesize - 1) & ~(g_pagesize - 1);
            if (total && MAP_FAILED_P(sys_mmap((void *)seg->addr, total, PROT_READ | PROT_WRITE,
                                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0))) goto out;
            if (s->filesize) memcpy((void *)seg->addr, img->file + s->fileoff, s->filesize);
            if (prot != (PROT_READ | PROT_WRITE) && sys3(SYS_mprotect, seg->addr, total, prot) < 0) goto out;
            if (prot & PROT_EXEC) flush_icache(seg->addr, seg->addr + total);
        } else {
            if (backed && MAP_FAILED_P(sys_mmap((void *)seg->addr, backed, prot, MAP_PRIVATE | MAP_FIXED, fd, (long)file_off))) goto out;
            if ((prot & PROT_WRITE) && backed > s->filesize)
                memset((void *)(seg->addr + s->filesize), 0, backed - s->filesize);
            if (seg->size > backed && MAP_FAILED_P(sys_mmap((void *)(seg->addr + backed), seg->size - backed,
                                 prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0))) goto out;
        }
    }
    ok = 1;
    plugin_error = "";
out:
    sys1(SYS_close, fd);
    if (!ok) plugin_unmap(img);
    return ok;
}
