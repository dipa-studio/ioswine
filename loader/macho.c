/* Mach-O image mapping and fixups. Orchestrator-owned (ARCHITECTURE.md §3, §4, §6). */
#include "macho.h"
#include "dsc.h"
#include "rt.h"
#include "sys.h"

extern uint64_t g_pagesize;

static uint64_t rup(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

_Static_assert(sizeof(struct fat_header) == 8, "fat_header size");
_Static_assert(sizeof(struct fat_arch) == 20, "fat_arch size");
_Static_assert(sizeof(struct fat_arch_64) == 32, "fat_arch_64 size");
_Static_assert(sizeof(struct encryption_info_command_64) == 24, "encryption_info_command_64 size");

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p) {
    return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

static int slice_contains(uint64_t size, uint64_t off, uint64_t len) {
    return off <= size && len <= size - off;
}

static int arm64_subtype_priority(uint32_t cpusubtype) {
    /* Prefer plain arm64 over arm64e: third-party iOS apps run with PAC keys
       disabled, and bundled universal frameworks (e.g. libswiftCompatibilitySpan)
       ship both arm64 and arm64e slices. Fall back to arm64e when no plain
       arm64 slice is present. */
    switch (cpusubtype & CPU_SUBTYPE_MASK) {
    case CPU_SUBTYPE_ARM64_ALL: return 3;
    case CPU_SUBTYPE_ARM64_V8:  return 2;
    case CPU_SUBTYPE_ARM64E:    return 1;
    default:                    return 0;
    }
}

static int seg_contains_u64(const struct img_seg *seg, uint64_t addr) {
    return (seg->prot & PROT_WRITE) && seg->size >= sizeof(uint64_t) &&
           addr >= seg->addr && addr - seg->addr <= seg->size - sizeof(uint64_t);
}

int macho_select_slice(const uint8_t *file, uint64_t file_size, struct macho_slice *out) {
    if (out) memset(out, 0, sizeof *out);
    if (!file || !out || file_size < 4) return MACHO_SLICE_TRUNCATED;

    uint32_t le_magic;
    memcpy(&le_magic, file, sizeof le_magic);
    if (le_magic == MH_MAGIC_64) {
        if (file_size < sizeof(struct mach_header_64)) return MACHO_SLICE_TRUNCATED;
        struct mach_header_64 mh;
        memcpy(&mh, file, sizeof mh);
        out->offset = 0;
        out->size = file_size;
        out->cputype = mh.cputype;
        out->cpusubtype = mh.cpusubtype;
        out->is_fat = 0;
        return MACHO_SLICE_OK;
    }

    /* Mach-O fat headers are always big-endian on disk: 0xcafebabe (FAT_MAGIC,
       read as FAT_CIGAM on little-endian) or 0xcafebabf (FAT_MAGIC_64 / FAT_CIGAM_64). */
    uint32_t be_magic = read_be32(file);
    if (be_magic != FAT_MAGIC && be_magic != FAT_MAGIC_64) return MACHO_SLICE_NOT_MACHO;
    if (file_size < sizeof(struct fat_header)) return MACHO_SLICE_TRUNCATED;

    int is_fat64 = (be_magic == FAT_MAGIC_64);
    uint32_t nfat = read_be32(file + 4);
    if (!nfat || nfat > FAT_MAX_ARCHS) return MACHO_SLICE_BAD_FAT;

    uint64_t entry_size = is_fat64 ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch);
    uint64_t header_end = sizeof(struct fat_header) + (uint64_t)nfat * entry_size;
    if (header_end > file_size) return MACHO_SLICE_TRUNCATED;

    int best_prio = 0;
    uint64_t best_offset = 0, best_size = 0;
    uint32_t best_cpusubtype = 0;

    for (uint32_t i = 0; i < nfat; i++) {
        const uint8_t *e = file + sizeof(struct fat_header) + (uint64_t)i * entry_size;
        uint32_t cputype = read_be32(e);
        uint32_t cpusubtype = read_be32(e + 4);
        uint64_t offset, size;
        uint32_t align;
        if (is_fat64) {
            offset = read_be64(e + 8);
            size = read_be64(e + 16);
            align = read_be32(e + 24);
        } else {
            offset = read_be32(e + 8);
            size = read_be32(e + 12);
            align = read_be32(e + 16);
        }
        if (offset < header_end || !size || !slice_contains(file_size, offset, size) || align > 30)
            return MACHO_SLICE_BAD_FAT;

        if (cputype == CPU_TYPE_ARM64) {
            int prio = arm64_subtype_priority(cpusubtype);
            if (prio > best_prio) {
                best_prio = prio;
                best_offset = offset;
                best_size = size;
                best_cpusubtype = cpusubtype;
            }
        }
    }

    if (!best_prio) return MACHO_SLICE_NO_ARM64;
    if (best_offset & 7) return MACHO_SLICE_BAD_FAT;
    if (best_size < sizeof(struct mach_header_64)) return MACHO_SLICE_BAD_HEADER;

    struct mach_header_64 mh;
    memcpy(&mh, file + best_offset, sizeof mh);
    if (mh.magic != MH_MAGIC_64 || mh.cputype != CPU_TYPE_ARM64 ||
        (mh.cpusubtype & CPU_SUBTYPE_MASK) != (best_cpusubtype & CPU_SUBTYPE_MASK))
        return MACHO_SLICE_BAD_HEADER;

    out->offset = best_offset;
    out->size = best_size;
    out->cputype = mh.cputype;
    out->cpusubtype = mh.cpusubtype;
    out->is_fat = 1;
    return MACHO_SLICE_OK;
}

__attribute__((noreturn)) static void die_slice_error(const char *path, int status) {
    switch (status) {
    case MACHO_SLICE_TRUNCATED:
        die("%s: truncated Mach-O or fat header", path);
    case MACHO_SLICE_BAD_FAT:
        die("%s: invalid fat Mach-O header", path);
    case MACHO_SLICE_NO_ARM64:
        die("%s: fat Mach-O has no compatible arm64 slice", path);
    case MACHO_SLICE_BAD_HEADER:
        die("%s: invalid arm64 slice header in fat Mach-O", path);
    default:
        die("%s: not a 64-bit Mach-O", path);
    }
}

void macho_read_header(const char *path, struct mach_header_64 *out) {
    long fd = sys4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
    if (fd < 0) die("open %s: errno %ld", path, -fd);
    uint8_t st[128];
    if (sys2(SYS_fstat, fd, st) < 0) die("fstat %s", path);
    int64_t st_size;
    memcpy(&st_size, st + 48, sizeof st_size);
    if (st_size <= 0) die("%s: empty or invalid file size", path);
    uint64_t whole_size = (uint64_t)st_size;
    void *f = sys_mmap(0, whole_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (MAP_FAILED_P(f)) die("mmap file %s", path);
    struct macho_slice slice;
    int rc = macho_select_slice(f, whole_size, &slice);
    if (rc != MACHO_SLICE_OK) die_slice_error(path, rc);
    memcpy(out, (const uint8_t *)f + slice.offset, sizeof *out);
    sys2(SYS_munmap, f, whole_size);
    sys1(SYS_close, fd);
}

void macho_unmap_file(struct image *img) {
    if (img->file_map) {
        sys2(SYS_munmap, img->file_map, img->file_map_size);
        img->file_map = NULL;
        img->file_map_size = 0;
        img->file = NULL;
        img->file_size = 0;
        img->slice_offset = 0;
    } else if (img->file) {
        sys2(SYS_munmap, img->file, img->file_size);
        img->file = NULL;
        img->file_size = 0;
    }
}

static int prot_from_vm(int vmprot) {
    int p = 0;
    if (vmprot & 1) p |= PROT_READ;
    if (vmprot & 2) p |= PROT_WRITE;
    if (vmprot & 4) p |= PROT_EXEC;
    return p;
}

/* ---------- cache maintenance ---------- */

void flush_icache(uint64_t start, uint64_t end) {
#ifdef IOSWINE_LOADER_HOST_TEST
    (void)start; (void)end;
#else
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t dline = 4ull << ((ctr >> 16) & 0xf), iline = 4ull << (ctr & 0xf);
    for (uint64_t a = start & ~(dline - 1); a < end; a += dline)
        __asm__ volatile("dc cvau, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    for (uint64_t a = start & ~(iline - 1); a < end; a += iline)
        __asm__ volatile("ic ivau, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
#endif
}

/* ---------- PAC ---------- */
/* AUTIA/AUTIB/AUTDA/AUTDB x16, x17 */
#ifndef IOSWINE_LOADER_HOST_TEST
uint64_t pac_auth(uint64_t value, unsigned key, uint64_t disc) {
    register uint64_t x16 __asm__("x16") = value;
    register uint64_t x17 __asm__("x17") = disc;
    switch (key) {
    case 0: __asm__ volatile(".inst 0xdac11230" : "+r"(x16) : "r"(x17)); break;
    case 1: __asm__ volatile(".inst 0xdac11630" : "+r"(x16) : "r"(x17)); break;
    case 2: __asm__ volatile(".inst 0xdac11a30" : "+r"(x16) : "r"(x17)); break;
    default: __asm__ volatile(".inst 0xdac11e30" : "+r"(x16) : "r"(x17)); break;
    }
    return x16;
}
#endif

/* ---------- chained fixups ---------- */

static uint64_t g_fixup_count;
uint64_t (*macho_bind_resolver)(const struct image *img, int ordinal, const char *sym, int weak);
int (*macho_bind_resolver_checked)(const struct image *img, int ordinal, const char *sym, int weak, uint64_t *out);

int macho_binding_lazy;
static uint32_t g_missing_lazy;

/* Lazy pointers whose symbol was not found at load (dyld leaves them unbound) land here. */
void macho_missing_lazy_symbol(void) {
    die("called a lazily bound symbol that was missing at load time");
}

/* Returns 1 when the symbol was found (its address may be absolute 0, e.g.
 * __objc_empty_vtable), 0 when a weak import or weak definition is missing. */
static int resolve_bind_checked(const struct image *img, int ord, const char *sym, int weak, uint64_t *out) {
    uint64_t a = 0;
    if (macho_bind_resolver_checked) {
        int found = macho_bind_resolver_checked(img, ord, sym, weak, &a);
        if (!found && !weak && macho_binding_lazy) {
            if (g_missing_lazy++ < 8)
                LOG("lazy symbol %s (ordinal %d) missing in %s; bound to trap\n", sym, ord, img->path);
            *out = (uint64_t)(uintptr_t)macho_missing_lazy_symbol;
            return 1;
        }
        if (!found && !weak) die("unresolved symbol %s (ordinal %d) in %s", sym, ord, img->path);
        *out = found ? a : 0;
        return found;
    }
    if (!macho_bind_resolver) die("%s binds %s but no resolver is installed", img->path, sym);
    a = macho_bind_resolver(img, ord, sym, weak);
    if (!a && !weak) die("unresolved symbol %s (ordinal %d) in %s", sym, ord, img->path);
    *out = a;
    return a != 0;
}

static int fixup_chain(struct image *img, uint16_t fmt, uint8_t *loc, size_t remaining,
                       const uint64_t *imports, uint32_t count) {
    while (remaining >= sizeof(uint64_t)) {
        uint64_t raw, next, val;
        /* PTR_64 can be unaligned. Request fixed-size copies explicitly:
           the freestanding loader disables implicit memcpy builtins. */
        __builtin_memcpy(&raw, loc, sizeof raw);
        switch (fmt) {
        case DYLD_CHAINED_PTR_64:
        case DYLD_CHAINED_PTR_64_OFFSET: {
            /* rebase: target:36 high8:8 reserved:7 next:12 bind:1 ; stride 4 */
            if (raw >> 63) {   /* bind: ordinal:24 addend:8 reserved:19 next:12 bind:1 */
                uint32_t ordinal = raw & 0xffffff;
                if (ordinal >= count) return 0;
                uint64_t t = imports[ordinal];
                val = t ? t + ((raw >> 24) & 0xff) : 0;
                next = ((raw >> 51) & 0xfff) * 4;
                break;
            }
            uint64_t target = raw & 0xfffffffffull, high8 = (raw >> 36) & 0xff;
            next = (raw >> 51) & 0xfff;
            val = (fmt == DYLD_CHAINED_PTR_64) ? target + img->slide : img->base + target;
            val |= high8 << 56;
            next *= 4;
            break;
        }
        case DYLD_CHAINED_PTR_ARM64E:
        case DYLD_CHAINED_PTR_ARM64E_USERLAND:
        case DYLD_CHAINED_PTR_ARM64E_USERLAND24: {
            /* stride 8; bit63 auth, bit62 bind, bits 51..61 next */
            int auth = raw >> 63, bind = (raw >> 62) & 1;
            next = ((raw >> 51) & 0x7ff) * 8;
            if (bind) {
                uint64_t ord = fmt == DYLD_CHAINED_PTR_ARM64E_USERLAND24 ? raw & 0xffffff : raw & 0xffff;
                if (ord >= count) return 0;
                uint64_t t = imports[ord];
                if (auth) {   /* ordinal, zero:16, diversity:16, addrDiv:1, key:2 */
                    uint16_t div = (raw >> 32) & 0xffff;
                    int addr_div = (raw >> 48) & 1;
                    unsigned key = (raw >> 49) & 3;
                    val = t ? pac_sign(t, key, pac_discriminator((uint64_t)loc, div, addr_div)) : 0;
                } else {      /* ordinal, zero, addend:19 (sign-extended) */
                    int64_t addend = (int64_t)(raw << 13) >> 45;
                    val = t ? t + addend : 0;
                }
                break;
            }
            if (auth) {
                /* target:32 (offset from base) diversity:16 addrDiv:1 key:2 */
                uint64_t target = raw & 0xffffffffull;
                uint16_t div = (raw >> 32) & 0xffff;
                int addr_div = (raw >> 48) & 1;
                unsigned key = (raw >> 49) & 3;
                uint64_t d = pac_discriminator((uint64_t)loc, div, addr_div);
                val = pac_sign(img->base + target, key, d);
            } else {
                /* target:43 high8:8; ARM64E: vmaddr, USERLAND*: offset from base */
                uint64_t target = raw & 0x7ffffffffffull, high8 = (raw >> 43) & 0xff;
                val = (fmt == DYLD_CHAINED_PTR_ARM64E) ? target + img->slide : img->base + target;
                val |= high8 << 56;
            }
            break;
        }
        default:
            return 0;
        }
        g_fixup_count++;
        __builtin_memcpy(loc, &val, sizeof val);
        if (!next) return 1;
        if (next < sizeof val || next > remaining) return 0;
        remaining -= next;
        loc += next;
    }
    return 0;
}

int macho_chained_fixup(struct image *img, macho_resolver resolve) {
    const struct linkedit_data_command *lc = img->chained_cmd;
    if (!lc) return 1;
    uint32_t size = lc->datasize;
    if (lc->dataoff > img->file_size || size > img->file_size - lc->dataoff ||
        size < sizeof(struct dyld_chained_fixups_header) || (lc->dataoff & 3)) return 0;
    const uint8_t *blob = img->file + lc->dataoff;
    const struct dyld_chained_fixups_header *h = (const void *)blob;
    if (h->fixups_version || h->symbols_format || h->starts_offset > size - 4 ||
        (h->starts_offset & 3) || h->symbols_offset > size || h->imports_offset > size) return 0;
    uint32_t count = h->imports_count;
    uint64_t *imports = NULL;
    int ok = 0;
    if (count) {
        uint32_t stride = h->imports_format == 1 ? 4 : h->imports_format == 2 ? 8 : 16;
        if (!resolve || h->imports_format < 1 || h->imports_format > 3 ||
            count > (size - h->imports_offset) / stride) return 0;
        imports = sys_mmap(0, count * 8ull, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (MAP_FAILED_P(imports)) return 0;
        const uint8_t *imp = blob + h->imports_offset;
        const char *syms = (const char *)blob + h->symbols_offset;
        for (uint32_t i = 0; i < count; i++, imp += stride) {
            int ord, weak;
            uint32_t name_off;
            int64_t addend = 0;
            switch (h->imports_format) {
            case 1: case 2: {
                uint32_t v; __builtin_memcpy(&v, imp, 4);
                ord = v & 0xff; if (ord > 0xf0) ord -= 0x100;
                weak = (v >> 8) & 1; name_off = v >> 9;
                if (stride == 8) { int32_t a; __builtin_memcpy(&a, imp + 4, 4); addend = a; }
                break;
            }
            default: {
                uint64_t v; __builtin_memcpy(&v, imp, 8); __builtin_memcpy(&addend, imp + 8, 8);
                ord = v & 0xffff; if (ord > 0xfff0) ord -= 0x10000;
                weak = (v >> 16) & 1; name_off = v >> 32;
            }
            }
            if (name_off >= size - h->symbols_offset) goto done;
            const char *sym = syms + name_off, *p = sym;
            while (p < (const char *)blob + size && *p) p++;
            if (p == (const char *)blob + size || p == sym) goto done;
            uint64_t a = 0;
            int found = resolve(img, ord, sym, weak, &a);
            if (!found && !weak) goto done;
            imports[i] = found ? a + addend : 0;
        }
        LOG("%u imports resolved\n", count);
    }
    const struct dyld_chained_starts_in_image *si = (const void *)(blob + h->starts_offset);
    uint32_t available = size - h->starts_offset;
    if (si->seg_count > (uint32_t)img->nsegs || si->seg_count > (available - 4) / 4) goto done;
    for (uint32_t s = 0; s < si->seg_count; s++) {
        if (!si->seg_info_offset[s]) continue;
        uint32_t off = si->seg_info_offset[s];
        size_t hdrsize = offsetof(struct dyld_chained_starts_in_segment, page_start);
        if (off > available || available - off < hdrsize) goto done;
        const uint8_t *data = (const uint8_t *)si + off;
        struct dyld_chained_starts_in_segment header;
        memcpy(&header, data, hdrsize);
        const struct dyld_chained_starts_in_segment *ss = &header;
        const struct img_seg *seg = &img->segs[s];
        if (ss->size < hdrsize || ss->size > available - off ||
            ss->page_count > (ss->size - hdrsize) / 2 || !(seg->prot & PROT_WRITE) ||
            ss->segment_offset != seg->addr - img->base ||
            (ss->page_size != 4096 && ss->page_size != 16384)) goto done;
        LOG("chained seg %u fmt=%u pages=%u pagesz=0x%x\n", s, ss->pointer_format, ss->page_count, ss->page_size);
        for (uint16_t p = 0; p < ss->page_count; p++) {
            uint16_t start;
            memcpy(&start, data + hdrsize + p * 2, 2);
            if (start == DYLD_CHAINED_PTR_START_NONE) continue;
            uint64_t pg = (uint64_t)p * ss->page_size;
            if (pg >= seg->size || start >= ss->page_size) goto done;
            size_t bytes = seg->size - pg;
            if (bytes > ss->page_size) bytes = ss->page_size;
            if (start >= bytes || !fixup_chain(img, ss->pointer_format, (void *)(seg->addr + pg + start),
                                                bytes - start, imports, count)) goto done;
        }
    }
    ok = 1;
done:
    if (imports) sys2(SYS_munmap, imports, count * 8ull);
    return ok;
}

uint64_t macho_initializer_target(const struct image *img, unsigned segment,
                                  uint64_t fileoff, const uint64_t *slot) {
    uint64_t value = *slot;
    if (!img->chained_cmd) return value; /* classic rebases are plain */
    /* macho_chained_fixup has validated the starts and applied the chain.
     * Inspect the untouched file view: neither the Mach CPU subtype nor the
     * high bits of the live pointer identify how a slot was bound. */
    const uint8_t *blob = img->file + img->chained_cmd->dataoff;
    const struct dyld_chained_fixups_header *header = (const void *)blob;
    const struct dyld_chained_starts_in_image *starts = (const void *)(blob + header->starts_offset);
    if (segment >= starts->seg_count || !starts->seg_info_offset[segment]) return value;
    const uint8_t *data = (const uint8_t *)starts + starts->seg_info_offset[segment];
    struct dyld_chained_starts_in_segment chain;
    memcpy(&chain, data, offsetof(struct dyld_chained_starts_in_segment, page_start));
    if (chain.pointer_format != DYLD_CHAINED_PTR_ARM64E && chain.pointer_format != DYLD_CHAINED_PTR_ARM64E_USERLAND &&
        chain.pointer_format != DYLD_CHAINED_PTR_ARM64E_USERLAND24) return value;
    uint64_t offset = (uint64_t)slot - img->segs[segment].addr;
    uint64_t page = offset / chain.page_size, want = offset % chain.page_size;
    if (page >= chain.page_count) return value;
    uint16_t first;
    memcpy(&first, data + offsetof(struct dyld_chained_starts_in_segment, page_start) + page * 2, sizeof first);
    for (uint64_t pos = first; pos <= want;) {
        uint64_t at = fileoff + (offset - want) + pos, raw;
        if (at < fileoff || at > img->file_size || sizeof raw > img->file_size - at) break;
        memcpy(&raw, img->file + at, sizeof raw);
        if (pos == want && raw >> 63) {
            uint64_t disc = pac_discriminator((uint64_t)slot, (uint16_t)(raw >> 32), (raw >> 48) & 1);
            return pac_auth(value, (raw >> 49) & 3, disc);
        }
        uint64_t next = (raw >> 51) & 0x7ff;
        if (!next) break;
        pos += next * 8;
    }
    return value;
}

/* ---------- classic rebase opcodes (LC_DYLD_INFO) ---------- */

static uint64_t uleb(const uint8_t **p, const uint8_t *end) {
    uint64_t v = 0; unsigned shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        if (shift < 64) v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
    }
    return v;
}

/* Classic LC_DYLD_INFO opcodes. fatal: die on malformed input (launch);
 * otherwise return 0 so a runtime dlopen can fail without killing the guest. */
#define FIXUP_FAIL(...) do { if (fatal) die(__VA_ARGS__); return 0; } while (0)

static int apply_rebase_opcodes(struct image *img, const struct dyld_info_command *di, int fatal) {
    const uint8_t *p = img->file + di->rebase_off, *end = p + di->rebase_size;
    uint64_t addr = 0;
    int seg = -1;
    while (p < end) {
        uint8_t op = *p & 0xf0, imm = *p & 0x0f;
        p++;
        uint64_t n, skip;
        switch (op) {
        case 0x00: return 1;                                  /* DONE */
        case 0x10: if (imm != 1) FIXUP_FAIL("rebase type %u", imm); break; /* SET_TYPE_IMM (pointer) */
        case 0x20: seg = imm; if (seg >= img->nsegs) FIXUP_FAIL("rebase seg %d", seg);
                   addr = img->segs[seg].addr + uleb(&p, end); break;
        case 0x30: addr += uleb(&p, end); break;
        case 0x40: addr += (uint64_t)imm * 8; break;
        case 0x50: case 0x60: case 0x70: case 0x80:
            n = (op == 0x50) ? imm : (op == 0x70 ? 1 : uleb(&p, end));
            skip = (op == 0x70 || op == 0x80) ? uleb(&p, end) : 0;
            if (n && (seg < 0 || n > img->segs[seg].size / sizeof(uint64_t)))
                FIXUP_FAIL("rebase out of bounds in %s", img->path);
            while (n--) {
                if (!seg_contains_u64(&img->segs[seg], addr))
                    FIXUP_FAIL("rebase out of bounds in %s", img->path);
                uint64_t v;
                __builtin_memcpy(&v, (void *)addr, sizeof v);
                v += (uint64_t)img->slide;
                __builtin_memcpy((void *)addr, &v, sizeof v);
                g_fixup_count++;
                addr += 8 + skip;
            }
            break;
        default: FIXUP_FAIL("rebase opcode 0x%x", op);
        }
    }
    return 1;
}

/* count distinct symbols (opcode 0x40) in a dyldinfo bind stream */
static uint32_t count_bind_0x40(const uint8_t *p, const uint8_t *end, int is_lazy) {
    uint32_t c = 0;
    while (p < end) {
        uint8_t op = *p & 0xf0, imm = *p & 0x0f;
        p++;
        if (op == 0x00) { if (!is_lazy) break; }
        else if (op == 0x40) {
            c++;
            while (p < end && *p) p++;
            if (p < end) p++;
        }
        else if (op == 0x20 || op == 0x70 || op == 0x80 || op == 0xa0) { uleb(&p, end); }
        else if (op == 0x60) {
            while (p < end) { uint8_t b = *p++; if (!(b & 0x80)) break; }
        }
        else if (op == 0xc0) { uleb(&p, end); uleb(&p, end); }
        else if (op == 0xd0 && imm == 0) { uleb(&p, end); }
    }
    return c;
}

/* classic bind opcodes; kind: 0 = normal bind, 1 = lazy bind, 2 = weak bind (coalescing) */
static int apply_bind_opcodes(struct image *img, const uint8_t *p, const uint8_t *end, int kind,
                              macho_resolver resolve, int fatal) {
    uint64_t addr = 0;
    int seg = -1;
    int ord = (kind == 2) ? -3 : 0;
    int weak = (kind == 2) ? 1 : 0;
    int64_t addend = 0;
    const char *sym = 0;
    while (p < end) {
        uint8_t op = *p & 0xf0, imm = *p & 0x0f;
        p++;
        uint64_t n, skip;
        switch (op) {
        case 0x00: if (kind == 1) break; return 1;                                  /* DONE (lazy: per-entry) */
        case 0x10: ord = imm; break;                                             /* DYLIB_ORDINAL_IMM */
        case 0x20: ord = (int)uleb(&p, end); break;                              /* DYLIB_ORDINAL_ULEB */
        case 0x30: ord = imm ? (int)(int8_t)(0xf0 | imm) : 0; break;             /* DYLIB_SPECIAL_IMM */
        case 0x40: {
            const uint8_t *nul = p;
            while (nul < end && *nul) nul++;
            if (nul == end) FIXUP_FAIL("unterminated bind symbol in %s", img->path);
            sym = (const char *)p;
            p = nul + 1;
            weak = (kind == 2) ? 1 : (imm & 1);
            break; /* SYMBOL_TRAILING_FLAGS_IMM */
        }
        case 0x50: if (imm != 1) FIXUP_FAIL("bind type %u", imm); break;                /* TYPE_IMM pointer */
        case 0x60: { uint64_t v = 0; unsigned sh = 0; uint8_t b = 0;             /* ADDEND_SLEB */
                     do {
                         if (p >= end) FIXUP_FAIL("truncated bind sleb in %s", img->path);
                         b = *p++;
                         if (sh < 64) v |= (uint64_t)(b & 0x7f) << sh;
                         sh += 7;
                     } while (b & 0x80);
                     if (sh < 64 && (b & 0x40)) v |= -(1ull << sh);
                     addend = (int64_t)v; break; }
        case 0x70: seg = imm; if (seg >= img->nsegs) FIXUP_FAIL("bind seg %u", imm);    /* SET_SEGMENT_AND_OFFSET_ULEB */
                   addr = img->segs[seg].addr + uleb(&p, end); break;
        case 0x80: addr += uleb(&p, end); break;                                 /* ADD_ADDR_ULEB */
        case 0x90: case 0xa0: case 0xb0: case 0xc0: {                            /* DO_BIND variants */
            n = 1; skip = 0;
            if (op == 0xc0) { n = uleb(&p, end); skip = uleb(&p, end); }
            if (!sym) FIXUP_FAIL("bind without symbol in %s", img->path);
            if (n && (seg < 0 || n > img->segs[seg].size / sizeof(uint64_t)))
                FIXUP_FAIL("bind out of bounds in %s", img->path);
            macho_binding_lazy = (kind == 1);
            uint64_t v = 0;
            int found = resolve(img, ord, sym, weak, &v);
            macho_binding_lazy = 0;
            if (!found && !weak) {
                /* Fallible (dlopen) path: a missing lazy symbol binds to the
                 * trap like at launch; a missing eager symbol fails the load. */
                if (kind != 1) return 0;
                v = (uint64_t)(uintptr_t)macho_missing_lazy_symbol;
                found = 1;
            }
            uint64_t val = found ? v + (uint64_t)addend : 0;
            /* Weak-definition coalescing: without an exported definition
             * elsewhere the slot keeps its rebased local definition. */
            int keep = kind == 2 && !found;
            while (n--) {
                if (!seg_contains_u64(&img->segs[seg], addr))
                    FIXUP_FAIL("bind out of bounds in %s", img->path);
                if (!keep) {
                    __builtin_memcpy((void *)addr, &val, sizeof val);
                    g_fixup_count++;
                }
                addr += 8 + skip;
            }
            if (op == 0xa0) addr += uleb(&p, end);
            if (op == 0xb0) addr += (uint64_t)imm * 8;
            break;
        }
        default: FIXUP_FAIL("bind opcode 0x%x", op);
        }
    }
    return 1;
}

int macho_dyldinfo_apply(struct image *img, macho_resolver resolve, int fatal) {
    const struct dyld_info_command *di = img->dyldinfo_cmd;
    if (!di) return 1;
    const uint8_t *le = img->file;
    uint64_t size = img->file_size;
    if (!fatal && ((di->rebase_size && (di->rebase_off > size || di->rebase_size > size - di->rebase_off)) ||
                   (di->bind_size && (di->bind_off > size || di->bind_size > size - di->bind_off)) ||
                   (di->weak_bind_size && (di->weak_bind_off > size || di->weak_bind_size > size - di->weak_bind_off)) ||
                   (di->lazy_bind_size && (di->lazy_bind_off > size || di->lazy_bind_size > size - di->lazy_bind_off))))
        return 0;
    if (di->rebase_size && !apply_rebase_opcodes(img, di, fatal)) return 0;
    if (di->bind_size && !apply_bind_opcodes(img, le + di->bind_off, le + di->bind_off + di->bind_size, 0, resolve, fatal))
        return 0;
    if (di->weak_bind_size && !apply_bind_opcodes(img, le + di->weak_bind_off, le + di->weak_bind_off + di->weak_bind_size,
                                                  2, resolve, fatal))
        return 0;
    if (di->lazy_bind_size && !apply_bind_opcodes(img, le + di->lazy_bind_off, le + di->lazy_bind_off + di->lazy_bind_size,
                                                  1, resolve, fatal))
        return 0;
    return 1;
}

/* ---------- loading ---------- */

void macho_map(const char *path, int64_t slide, struct image *img) {
    memset(img, 0, sizeof *img);
    img->path = path;
    img->slide = slide;
    long fd = sys4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
    if (fd < 0) die("open %s: errno %ld", path, -fd);
    uint8_t st[128];
    if (sys2(SYS_fstat, fd, st) < 0) die("fstat %s", path);
    img->fd = (int)fd;
    int64_t st_size;
    memcpy(&st_size, st + 48, sizeof st_size);
    if (st_size <= 0) die("%s: empty or invalid file size", path);
    uint64_t whole_size = (uint64_t)st_size;
    void *f = sys_mmap(0, whole_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (MAP_FAILED_P(f)) die("mmap file %s", path);
    img->file_map = f;
    img->file_map_size = whole_size;

    struct macho_slice slice;
    int rc = macho_select_slice(f, whole_size, &slice);
    if (rc != MACHO_SLICE_OK) die_slice_error(path, rc);
    img->file = (const uint8_t *)f + slice.offset;
    img->file_size = slice.size;
    img->slice_offset = slice.offset;
    if (slice.is_fat) {
        LOG("%s: selected fat slice offset 0x%lx size 0x%lx subtype 0x%x\n",
            path, slice.offset, slice.size, slice.cpusubtype);
    }

    const struct mach_header_64 *mh = (const void *)img->file;
    if (img->file_size < sizeof *mh || mh->magic != MH_MAGIC_64) die("%s: not a 64-bit Mach-O", path);
    if (mh->cputype != CPU_TYPE_ARM64) die("%s: cputype 0x%x is not arm64", path, mh->cputype);
    if (mh->filetype != MH_EXECUTE && mh->filetype != MH_DYLIB) die("%s: filetype %u unsupported", path, mh->filetype);
    img->arm64e = (mh->cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E;

    uint64_t text_vmaddr = (uint64_t)-1;
    if (mh->sizeofcmds > img->file_size - sizeof *mh) die("%s: load commands past EOF", path);
    const uint8_t *cp = (const uint8_t *)(mh + 1), *cend = cp + mh->sizeofcmds;

    /* pass 1: segments */
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if ((uint64_t)(cend - cp) < sizeof(struct load_command)) die("%s: bad load command %u", path, i);
        const struct load_command *lc = (const void *)cp;
        if (lc->cmdsize < sizeof(struct load_command) || (lc->cmdsize & 7) ||
            lc->cmdsize > (uint64_t)(cend - cp))
            die("%s: bad load command %u", path, i);
        switch (lc->cmd) {
        case LC_SEGMENT_64: {
            if (lc->cmdsize < sizeof(struct segment_command_64)) die("%s: bad LC_SEGMENT_64", path);
            const struct segment_command_64 *sc = (const void *)lc;
            if (img->nsegs == IMG_MAX_SEGS) die("too many segments");
            struct img_seg *s = &img->segs[img->nsegs++];
            memcpy(s->name, sc->segname, 16);
            s->addr = sc->vmaddr + (uint64_t)slide;
            s->size = sc->vmsize;
            s->prot = prot_from_vm(sc->initprot);
            if (sc->fileoff == 0 && sc->filesize) text_vmaddr = sc->vmaddr;
            if (!sc->vmsize || (sc->initprot == 0 && sc->maxprot == 0 && sc->filesize == 0)) {
                LOG("skip %s\n", s->name);   /* __PAGEZERO: left unmapped */
                s->size = 0;
                break;
            }
            if ((s->addr | sc->fileoff) & (g_pagesize - 1)) die("segment %s not page aligned", s->name);
            if (!slice_contains(img->file_size, sc->fileoff, sc->filesize)) die("segment %s past EOF", s->name);
            if (sc->filesize > UINT64_MAX - g_pagesize || sc->vmsize > UINT64_MAX - g_pagesize)
                die("segment %s size overflow", s->name);
            uint64_t fmap = rup(sc->filesize, g_pagesize), total = rup(sc->vmsize, g_pagesize);
            if (fmap > total) fmap = total;
            uint64_t file_off = img->slice_offset + sc->fileoff;
            if (fmap && (file_off & (g_pagesize - 1))) {
                /* Unaligned fat slice (e.g. 4 KiB-aligned slice on a 16 KiB kernel):
                   copy into an anonymous mapping, then seal if non-writable. */
                void *m = sys_mmap((void *)s->addr, total, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
                if (m != (void *)s->addr) die("map %s at 0x%lx: %ld", s->name, s->addr, (long)m);
                uint64_t copy_len = sc->filesize < total ? sc->filesize : total;
                if (copy_len) memcpy((void *)s->addr, img->file + sc->fileoff, copy_len);
                s->final = !(s->prot & PROT_WRITE);
                if (s->final) {
                    if (sys3(SYS_mprotect, s->addr, total, s->prot) < 0) die("mprotect %s", s->name);
                    if (s->prot & PROT_EXEC) flush_icache(s->addr, s->addr + total);
                }
            } else {
                if (fmap) {
                    /* Non-writable segments (text, linkedit) are mapped with their final protection straight
                       away: SELinux (execmod) forbids making a written file mapping executable for uid shell.
                       Fixups never target them. */
                    s->final = !(s->prot & PROT_WRITE);
                    void *m = sys_mmap((void *)s->addr, fmap, s->final ? s->prot : PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, (long)file_off);
                    if (m != (void *)s->addr) die("map %s at 0x%lx: %ld", s->name, s->addr, (long)m);
                    if (!s->final && fmap > sc->filesize) memset((void *)(s->addr + sc->filesize), 0, fmap - sc->filesize);
                }
                if (total > fmap) {
                    void *m = sys_mmap((void *)(s->addr + fmap), total - fmap, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
                    if (m != (void *)(s->addr + fmap)) die("zerofill %s: %ld", s->name, (long)m);
                }
            }
            LOG("map %s 0x%lx-0x%lx file 0x%lx+0x%lx prot %d\n", s->name, s->addr, s->addr + total,
                file_off, sc->filesize, s->prot);
            break;
        }
        case LC_MAIN: {
            if (lc->cmdsize < sizeof(struct entry_point_command)) die("%s: bad LC_MAIN", path);
            const struct entry_point_command *ep = (const void *)lc;
            img->entry_kind = ENTRY_MAIN;
            img->entry = ep->entryoff;          /* relocated after pass 1 */
            img->stacksize = ep->stacksize;
            break;
        }
        case LC_UNIXTHREAD: {
            if (lc->cmdsize < sizeof(struct load_command) + 8 + 33 * 8) die("%s: bad LC_UNIXTHREAD", path);
            const uint32_t *t = (const uint32_t *)(lc + 1);
            if (t[0] != ARM_THREAD_STATE64) die("LC_UNIXTHREAD flavor %u", t[0]);
            /* state after flavor,count: x0..x28, fp, lr, sp, pc */
            img->entry_kind = ENTRY_UNIXTHREAD;
            img->entry = *(const uint64_t *)((const uint8_t *)(t + 2) + 32 * 8) + (uint64_t)slide;
            break;
        }
        case LC_ENCRYPTION_INFO_64: {
            if (lc->cmdsize < sizeof(struct encryption_info_command_64)) die("%s: bad LC_ENCRYPTION_INFO_64", path);
            const struct encryption_info_command_64 *enc = (const void *)lc;
            if (enc->cryptid) die("%s: encrypted Mach-O (cryptid %u) unsupported", path, enc->cryptid);
            if (enc->cryptsize && !slice_contains(img->file_size, enc->cryptoff, enc->cryptsize))
                die("%s: LC_ENCRYPTION_INFO_64 out of bounds", path);
            break;
        }
        case LC_DYLD_EXPORTS_TRIE: {
            if (lc->cmdsize < sizeof(struct linkedit_data_command)) die("%s: bad LC_DYLD_EXPORTS_TRIE", path);
            const struct linkedit_data_command *d = (const void *)lc;
            if (d->datasize && !slice_contains(img->file_size, d->dataoff, d->datasize))
                die("%s: LC_DYLD_EXPORTS_TRIE out of bounds", path);
            break;
        }
        case LC_DYLD_CHAINED_FIXUPS: {
            if (lc->cmdsize < sizeof(struct linkedit_data_command)) die("%s: bad LC_DYLD_CHAINED_FIXUPS", path);
            const struct linkedit_data_command *d = (const void *)lc;
            if (d->datasize && !slice_contains(img->file_size, d->dataoff, d->datasize))
                die("%s: LC_DYLD_CHAINED_FIXUPS out of bounds", path);
            img->chained_cmd = d;
            break;
        }
        case LC_DYLD_INFO: case LC_DYLD_INFO_ONLY: {
            if (lc->cmdsize < sizeof(struct dyld_info_command)) die("%s: bad LC_DYLD_INFO", path);
            const struct dyld_info_command *di = (const void *)lc;
            if ((di->rebase_size && !slice_contains(img->file_size, di->rebase_off, di->rebase_size)) ||
                (di->bind_size && !slice_contains(img->file_size, di->bind_off, di->bind_size)) ||
                (di->weak_bind_size && !slice_contains(img->file_size, di->weak_bind_off, di->weak_bind_size)) ||
                (di->lazy_bind_size && !slice_contains(img->file_size, di->lazy_bind_off, di->lazy_bind_size)) ||
                (di->export_size && !slice_contains(img->file_size, di->export_off, di->export_size)))
                die("%s: LC_DYLD_INFO out of bounds", path);
            img->dyldinfo_cmd = di;
            break;
        }
        default: break;
        }
        cp += lc->cmdsize;
    }
    if (text_vmaddr == (uint64_t)-1) die("no __TEXT segment");
    img->base = text_vmaddr + (uint64_t)slide;
    if (img->entry_kind == ENTRY_MAIN) img->entry += img->base;
    if (img->entry_kind == ENTRY_NONE && mh->filetype == MH_EXECUTE) die("no entry point");

    /* Count binds for plan / diagnostics */
    if (img->chained_cmd && img->chained_cmd->datasize >= sizeof(struct dyld_chained_fixups_header)) {
        struct dyld_chained_fixups_header ch;
        memcpy(&ch, img->file + img->chained_cmd->dataoff, sizeof ch);
        img->n_chained_imports = ch.imports_count;
    }
    if (img->dyldinfo_cmd) {
        const uint8_t *le = img->file;
        if (img->dyldinfo_cmd->bind_size)
            img->n_bind = count_bind_0x40(le + img->dyldinfo_cmd->bind_off, le + img->dyldinfo_cmd->bind_off + img->dyldinfo_cmd->bind_size, 0);
        if (img->dyldinfo_cmd->lazy_bind_size)
            img->n_lazy = count_bind_0x40(le + img->dyldinfo_cmd->lazy_bind_off, le + img->dyldinfo_cmd->lazy_bind_off + img->dyldinfo_cmd->lazy_bind_size, 1);
        if (img->dyldinfo_cmd->weak_bind_size)
            img->n_weak = count_bind_0x40(le + img->dyldinfo_cmd->weak_bind_off, le + img->dyldinfo_cmd->weak_bind_off + img->dyldinfo_cmd->weak_bind_size, 0);
    }
}

/* Patch inlined `mrs xN, TPIDRRO_EL0` (0xd53bd060..0xd53bd07f) -> `mrs xN, TPIDR_EL0`
   inside executable pure-instruction sections of loaded app/framework Mach-O images.
   Modern Xcode/Swift/C++ frameworks (e.g. Telegram 13.5 TelegramCoreFramework) inline
   _os_tsd_get_direct directly in __TEXT,__text; Linux leaves TPIDRRO_EL0 zero. */
uint64_t macho_tpidrro_ns, macho_tpidrro_bytes, macho_tpidrro_pages;

/* Any `mrs xN, TPIDRRO_EL0` in [lo, hi)? Branch-free so the compiler
   vectorizes it: app executables carry 100+ MB of text scanned per launch. */
static int text_has_tpidrro(uint64_t lo, uint64_t hi) {
    const uint32_t *p = (const uint32_t *)lo, *end = (const uint32_t *)hi;
    uint32_t hit = 0;
    for (; p < end; p++) hit |= (*p & 0xffffffe0u) == 0xd53bd060u;
    return hit != 0;
}

int macho_timing; /* set by dyld_setup from IOSWINE_BOOT_TIMING */

static uint64_t tpidrro_now_ns(void) {
    if (!macho_timing) return 0;
    long ts[2]; /* struct timespec; CLOCK_MONOTONIC = 1 */
    if (sys2(SYS_clock_gettime, 1, ts) < 0) return 0;
    return (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
}

/* One page-sized slice of a pure-instruction section: [lo, hi) within page. */
struct tp_item { uint64_t page, lo, hi; uint32_t hit; };
struct tp_scan { struct tp_item *items; uint32_t n, next; };

static void *tp_scan_worker(void *arg) {
    struct tp_scan *scan = arg;
    for (;;) {
        uint32_t first = __atomic_fetch_add(&scan->next, 16, __ATOMIC_RELAXED);
        if (first >= scan->n) break;
        uint32_t end = first + 16 < scan->n ? first + 16 : scan->n;
        for (uint32_t k = first; k < end; k++)
            scan->items[k].hit = (uint32_t)text_has_tpidrro(scan->items[k].lo, scan->items[k].hi);
    }
    return NULL;
}

/* Visit every page slice of the image's pure-instruction sections in
   load-command order: count them (items == 0) or fill items. */
static uint32_t tp_collect(const struct image *img, struct tp_item *items) {
    const struct mach_header_64 *h = (const void *)img->base;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    const uint8_t *end = cp + h->sizeofcmds;
    uint32_t n = 0;
    for (uint32_t i = 0; i < h->ncmds && cp + sizeof(struct load_command) <= end; i++) {
        const struct load_command *lc = (const void *)cp;
        if (lc->cmdsize < sizeof(struct load_command) || cp + lc->cmdsize > end) break;
        if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *sc = (const void *)lc;
            uint32_t max_sects = (uint32_t)((lc->cmdsize - sizeof(*sc)) / sizeof(struct section_64));
            uint32_t nsects = sc->nsects < max_sects ? sc->nsects : max_sects;
            if ((sc->initprot & 4) && sc->filesize) {
                uint64_t seg_lo = sc->vmaddr + (uint64_t)img->slide;
                uint64_t seg_hi = seg_lo + sc->filesize;
                const struct section_64 *secs = (const void *)(sc + 1);
                for (uint32_t k = 0; k < nsects; k++) {
                    if (!(secs[k].flags & 0x80000000u) || secs[k].size < 4) continue;
                    uint64_t lo = secs[k].addr + (uint64_t)img->slide;
                    uint64_t hi = lo + (secs[k].size & ~3ull);
                    if (lo < seg_lo || hi > seg_hi || lo >= hi || (lo & 3)) continue;
                    for (uint64_t page = lo & ~(g_pagesize - 1); page < hi; page += g_pagesize, n++) {
                        if (!items) continue;
                        items[n].page = page;
                        items[n].lo = page > lo ? page : lo;
                        items[n].hi = (page + g_pagesize) < hi ? (page + g_pagesize) : hi;
                        items[n].hit = 0;
                    }
                }
            }
        }
        cp += lc->cmdsize;
    }
    return n;
}

/* App executables carry 100+ MB of text: scan its pages on the loader's
   worker threads (read-only, before any guest code), then patch the rare hit
   pages serially in load-command order. */
static void macho_patch_tpidrro(const struct image *img) {
    if (!img || !img->base) return;
    uint64_t t0 = tpidrro_now_ns();
    uint64_t patched = 0;
    struct tp_scan scan = { 0, tp_collect(img, 0), 0 };
    if (scan.n) {
        size_t bytes = (size_t)scan.n * sizeof *scan.items;
        scan.items = sys_mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (MAP_FAILED_P(scan.items)) die("tpidrro scan mmap");
        if (tp_collect(img, scan.items) != scan.n) die("tpidrro scan changed");
        void *args[LOADER_MAX_THREADS];
        for (int t = 0; t < LOADER_MAX_THREADS; t++) args[t] = &scan;
        loader_run_parallel(tp_scan_worker, args, scan.n >= 64 ? LOADER_MAX_THREADS : 1);
        for (uint32_t k = 0; k < scan.n; k++) {
            const struct tp_item *it = &scan.items[k];
            macho_tpidrro_bytes += it->hi - it->lo;
            if (!it->hit) continue;
            macho_tpidrro_pages++;
            text_make_writable(it->page, it->page + g_pagesize);
            for (uint64_t a = it->lo; a < it->hi; a += 4) {
                uint32_t *ins = (uint32_t *)a;
                if ((*ins & 0xffffffe0u) == 0xd53bd060u) {
                    *ins = 0xd53bd040u | (*ins & 31u);
                    patched++;
                }
            }
            text_seal(it->page, it->page + g_pagesize);
        }
        sys2(SYS_munmap, scan.items, bytes);
    }
    if (t0) macho_tpidrro_ns += tpidrro_now_ns() - t0;
    if (patched) LOG("tls: patched %lu TPIDRRO_EL0 sites in %s\n", patched, img->path);
}

void macho_fixup(struct image *img) {
    g_fixup_count = 0;
    if (img->chained_cmd) {
        if (!macho_chained_fixup(img, resolve_bind_checked)) die("invalid chained fixups in %s", img->path);
    }
    else if (img->dyldinfo_cmd) {
        macho_dyldinfo_apply(img, resolve_bind_checked, 1);
    }
    else if (img->slide) die("no fixup info but slide != 0");
    LOG("%lu fixups applied, arm64e=%d in %s\n", g_fixup_count, img->arm64e, img->path);

    for (int i = 0; i < img->nsegs; i++) {
        struct img_seg *s = &img->segs[i];
        if (!s->size || s->final) continue;
        uint64_t len = rup(s->size, g_pagesize);
        if (sys3(SYS_mprotect, s->addr, len, s->prot) < 0) die("mprotect %s", s->name);
        if (s->prot & PROT_EXEC) flush_icache(s->addr, s->addr + len);
    }
    macho_patch_tpidrro(img);
}

void macho_load(const char *path, int64_t slide, struct image *img) {
    macho_map(path, slide, img);
    macho_fixup(img);
    LOG("entry %s 0x%lx\n", img->entry_kind == ENTRY_MAIN ? "LC_MAIN" : "LC_UNIXTHREAD", img->entry);
}

/* ---------- patching file-backed code (SELinux execmod-safe) ---------- */
/* Replace [lo,hi) (page aligned) with anonymous RW copies; seal with text_seal() afterwards. */
void text_make_writable(uint64_t lo, uint64_t hi) {
    uint64_t len = hi - lo;
    void *tmp = sys_mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED_P(tmp)) die("text copy mmap");
    memcpy(tmp, (void *)lo, len);
    void *m = sys_mmap((void *)lo, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (m != (void *)lo) die("text anon remap 0x%lx: %ld", lo, (long)m);
    memcpy((void *)lo, tmp, len);
    sys2(SYS_munmap, tmp, len);
}

void text_seal(uint64_t lo, uint64_t hi) {
    if (sys3(SYS_mprotect, lo, hi - lo, PROT_READ | PROT_EXEC) < 0) die("text seal mprotect 0x%lx", lo);
    flush_icache(lo, hi);
}
