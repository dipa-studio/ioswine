/* Host unit tests for fat Mach-O (FAT_MAGIC / FAT_MAGIC_64) slice selection,
 * mapping, fixups, plugin_map, and bounds/negative controls. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "dsc.h"
#include "macho.h"
#include "plugin.h"
#include "rt.h"

int rt_log_enabled;
uint64_t g_pagesize;

static int g_expect_die;

int ldprintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = vdprintf(fd, fmt, ap);
    va_end(ap);
    return rc;
}

void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("[loader] FATAL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    fflush(stderr);
    if (g_expect_die) _exit(127);
    abort();
}

/* Deterministic PAC mock for arm64e chained-fixup + initializer auth checks. */
#define TEST_PAC_TAG (1ull << 62)
static uint64_t g_last_sign_val, g_last_sign_disc, g_last_auth_val, g_last_auth_disc;
static unsigned g_last_sign_key, g_last_auth_key;
static unsigned g_sign_count, g_auth_count;

uint64_t pac_strip_code(uint64_t value) { return value & ~TEST_PAC_TAG; }

uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) {
    g_last_sign_val = value;
    g_last_sign_key = key;
    g_last_sign_disc = disc;
    g_sign_count++;
    return value | TEST_PAC_TAG;
}

uint64_t pac_auth(uint64_t value, unsigned key, uint64_t disc) {
    g_last_auth_val = value;
    g_last_auth_key = key;
    g_last_auth_disc = disc;
    g_auth_count++;
    return value & ~TEST_PAC_TAG;
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_be64(uint8_t *p, uint64_t v) {
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}

static size_t put_uleb(uint8_t *p, uint64_t v) {
    size_t n = 0;
    do {
        uint8_t b = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v) b |= 0x80u;
        p[n++] = b;
    } while (v);
    return n;
}

/* Build a minimal 1-symbol export trie: root -> edge(sym) -> terminal(flags=0, addr). */
static size_t build_export_trie(uint8_t *buf, const char *sym, uint64_t off) {
    uint8_t term[16];
    size_t tlen = 0;
    tlen += put_uleb(term + tlen, 0);   /* flags = regular */
    tlen += put_uleb(term + tlen, off); /* image-relative offset */

    size_t slen = strlen(sym);
    /* Root node: tsize=0, nchild=1, edge=sym\0, child_off (1 byte if < 128). */
    size_t child_off = 2 + slen + 1 + 1;
    assert(child_off < 128);
    size_t pos = 0;
    buf[pos++] = 0; /* root terminal size */
    buf[pos++] = 1; /* 1 child */
    memcpy(buf + pos, sym, slen + 1);
    pos += slen + 1;
    buf[pos++] = (uint8_t)child_off;
    assert(pos == child_off);
    buf[pos++] = (uint8_t)tlen;
    memcpy(buf + pos, term, tlen);
    pos += tlen;
    buf[pos++] = 0; /* leaf has 0 children */
    return pos;
}

struct dylib_cmd_64 {
    uint32_t cmd, cmdsize, name_off, timestamp, cur, compat;
    char     name[32];
};

/* Classic LC_DYLD_INFO_ONLY dylib slice matching YouTube's libswiftCompatibilitySpan.dylib
 * arm64 layout: __TEXT (RX, 16 KiB), __DATA (RW, 16 KiB), __LINKEDIT (R, non-page size),
 * rebase + bind + lazy_bind + export trie + LC_ENCRYPTION_INFO_64 (cryptid=0). */
static uint8_t *build_classic_slice(uint32_t cpusubtype, const char *export_sym,
                                    uint64_t export_off, size_t *out_size) {
    const size_t seg_sz = 0x4000;
    const size_t le_sz = 0x1234;
    const size_t total = seg_sz * 2 + le_sz;
    uint8_t *buf = calloc(1, total);
    assert(buf);

    struct mach_header_64 mh = {
        .magic = MH_MAGIC_64,
        .cputype = CPU_TYPE_ARM64,
        .cpusubtype = cpusubtype,
        .filetype = MH_DYLIB,
        .ncmds = 6,
    };
    struct segment_command_64 s_text = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_text, .segname = "__TEXT",
        .vmaddr = 0, .vmsize = seg_sz, .fileoff = 0, .filesize = seg_sz,
        .maxprot = 5, .initprot = 5,
    };
    struct segment_command_64 s_data = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_data, .segname = "__DATA",
        .vmaddr = seg_sz, .vmsize = seg_sz, .fileoff = seg_sz, .filesize = seg_sz,
        .maxprot = 3, .initprot = 3,
    };
    struct segment_command_64 s_le = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_le, .segname = "__LINKEDIT",
        .vmaddr = seg_sz * 2, .vmsize = seg_sz, .fileoff = seg_sz * 2, .filesize = le_sz,
        .maxprot = 1, .initprot = 1,
    };
    struct dylib_cmd_64 dep = {
        .cmd = LC_LOAD_DYLIB, .cmdsize = sizeof dep,
        .name_off = offsetof(struct dylib_cmd_64, name),
        .name = "/usr/lib/libSystem.B.dylib",
    };
    struct encryption_info_command_64 enc = {
        .cmd = LC_ENCRYPTION_INFO_64, .cmdsize = sizeof enc,
        .cryptoff = 0x1000, .cryptsize = 0x1000, .cryptid = 0,
    };

    /* Initial __DATA values: slot 0 is rebased (+slide). */
    uint64_t init_rebase = 0x1234ull;
    memcpy(buf + seg_sz + 0, &init_rebase, sizeof init_rebase);

    /* Linkedit streams inside __LINKEDIT (slice offset 0x8000). */
    uint32_t rebase_off = (uint32_t)(seg_sz * 2 + 0x000);
    uint8_t *rp = buf + rebase_off;
    *rp++ = 0x11; /* SET_TYPE_IMM pointer */
    *rp++ = 0x21; /* SET_SEGMENT_AND_OFFSET_ULEB seg=1 */
    *rp++ = 0x00; /* offset=0 */
    *rp++ = 0x51; /* DO_REBASE_IMM_TIMES 1 */
    *rp++ = 0x00; /* DONE */
    uint32_t rebase_size = (uint32_t)(rp - (buf + rebase_off));

    uint32_t bind_off = (uint32_t)(seg_sz * 2 + 0x040);
    uint8_t *bp = buf + bind_off;
    *bp++ = 0x11; /* ord=1 */
    *bp++ = 0x51; /* type=pointer */
    *bp++ = 0x71; /* seg=1 */
    *bp++ = 0x08; /* offset=8 */
    *bp++ = 0x60; /* ADDEND_SLEB */
    *bp++ = 0x20; /* +0x20 */
    *bp++ = 0x40; /* sym strong */
    memcpy(bp, "_sym_bind", 10); bp += 10;
    *bp++ = 0x90; /* DO_BIND (advances +8 to 0x10) */
    *bp++ = 0x60; *bp++ = 0x00; /* addend 0 */
    *bp++ = 0x71; *bp++ = 0x18; /* seg=1 offset=0x18 */
    *bp++ = 0x41; /* sym weak (imm & 1) */
    memcpy(bp, "_sym_weak_missing", 18); bp += 18;
    *bp++ = 0x90; /* DO_BIND */
    *bp++ = 0x00; /* DONE */
    uint32_t bind_size = (uint32_t)(bp - (buf + bind_off));

    uint32_t lazy_off = (uint32_t)(seg_sz * 2 + 0x0c0);
    uint8_t *lp = buf + lazy_off;
    *lp++ = 0x71; *lp++ = 0x10; /* seg=1 offset=0x10 */
    *lp++ = 0x11; /* ord=1 */
    *lp++ = 0x40; /* sym */
    memcpy(lp, "_sym_lazy", 10); lp += 10;
    *lp++ = 0x90; /* DO_BIND */
    *lp++ = 0x00; /* DONE (lazy per-entry) */
    uint32_t lazy_size = (uint32_t)(lp - (buf + lazy_off));

    uint32_t trie_off = (uint32_t)(seg_sz * 2 + 0x140);
    uint32_t trie_size = (uint32_t)build_export_trie(buf + trie_off, export_sym, export_off);

    struct dyld_info_command di = {
        .cmd = LC_DYLD_INFO_ONLY, .cmdsize = sizeof di,
        .rebase_off = rebase_off, .rebase_size = rebase_size,
        .bind_off = bind_off, .bind_size = bind_size,
        .lazy_bind_off = lazy_off, .lazy_bind_size = lazy_size,
        .export_off = trie_off, .export_size = trie_size,
    };

    size_t pos = sizeof mh;
    memcpy(buf + pos, &s_text, sizeof s_text); pos += sizeof s_text;
    memcpy(buf + pos, &s_data, sizeof s_data); pos += sizeof s_data;
    memcpy(buf + pos, &s_le, sizeof s_le); pos += sizeof s_le;
    memcpy(buf + pos, &dep, sizeof dep); pos += sizeof dep;
    memcpy(buf + pos, &enc, sizeof enc); pos += sizeof enc;
    memcpy(buf + pos, &di, sizeof di); pos += sizeof di;
    mh.sizeofcmds = (uint32_t)(pos - sizeof mh);
    memcpy(buf, &mh, sizeof mh);

    *out_size = total;
    return buf;
}

/* Chained-fixups dylib/bundle slice matching YouTube's arm64e slice structure
 * (__TEXT, __DATA_CONST, zerofill __DATA, __LINKEDIT, LC_DYLD_CHAINED_FIXUPS,
 * LC_DYLD_EXPORTS_TRIE, LC_ENCRYPTION_INFO_64). */
static uint8_t *build_chained_slice(uint32_t cpusubtype, uint32_t filetype,
                                    const char *export_sym, uint64_t export_off,
                                    size_t *out_size) {
    const size_t seg_sz = 0x4000;
    const size_t le_sz = 0x1110;
    const size_t total = seg_sz * 2 + le_sz;
    uint8_t *buf = calloc(1, total);
    assert(buf);

    int is_arm64e = (cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E;
    struct mach_header_64 mh = {
        .magic = MH_MAGIC_64,
        .cputype = CPU_TYPE_ARM64,
        .cpusubtype = cpusubtype,
        .filetype = filetype,
        .ncmds = 8,
    };
    struct segment_command_64 s_text = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_text, .segname = "__TEXT",
        .vmaddr = 0, .vmsize = seg_sz, .fileoff = 0, .filesize = seg_sz,
        .maxprot = 5, .initprot = 5,
    };
    struct segment_command_64 s_dc = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_dc, .segname = "__DATA_CONST",
        .vmaddr = seg_sz, .vmsize = seg_sz, .fileoff = seg_sz, .filesize = seg_sz,
        .maxprot = 3, .initprot = 3,
    };
    struct segment_command_64 s_zero = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_zero, .segname = "__DATA",
        .vmaddr = seg_sz * 2, .vmsize = seg_sz, .fileoff = 0, .filesize = 0,
        .maxprot = 3, .initprot = 3,
    };
    struct segment_command_64 s_le = {
        .cmd = LC_SEGMENT_64, .cmdsize = sizeof s_le, .segname = "__LINKEDIT",
        .vmaddr = seg_sz * 3, .vmsize = seg_sz, .fileoff = seg_sz * 2, .filesize = le_sz,
        .maxprot = 1, .initprot = 1,
    };
    struct dylib_cmd_64 dep = {
        .cmd = LC_LOAD_DYLIB, .cmdsize = sizeof dep,
        .name_off = offsetof(struct dylib_cmd_64, name),
        .name = "/usr/lib/libSystem.B.dylib",
    };
    struct encryption_info_command_64 enc = {
        .cmd = LC_ENCRYPTION_INFO_64, .cmdsize = sizeof enc,
        .cryptoff = 0x1000, .cryptsize = 0x1000, .cryptid = 0,
    };

    /* Slot 0 in __DATA_CONST: rebase target +0x1000 (auth IA div=0x2222 addrDiv=1 for arm64e);
     * Slot 1 (+8): bind import 0 (_sym_chained). */
    uint64_t w0, w1;
    if (is_arm64e) {
        w0 = (1ull << 63) | (1ull << 51) | (0ull << 49) | (1ull << 48) | (0x2222ull << 32) | 0x1000ull;
        w1 = (1ull << 62) | 0ull; /* non-auth bind ordinal 0, next 0 */
    } else {
        w0 = (2ull << 51) | 0x1000ull; /* PTR_64_OFFSET: next=2*4=8, target=0x1000 */
        w1 = (1ull << 63) | 0ull;      /* bind ordinal 0, next 0 */
    }
    memcpy(buf + seg_sz + 0, &w0, sizeof w0);
    memcpy(buf + seg_sz + 8, &w1, sizeof w1);

    /* Chained fixups blob at slice offset 0x8000 (__LINKEDIT + 0). */
    uint32_t cf_off = (uint32_t)(seg_sz * 2);
    struct {
        struct dyld_chained_fixups_header hdr;
        uint32_t seg_count;
        uint32_t seg_offsets[4];
        struct {
            uint32_t size;
            uint16_t page_size, pointer_format;
            uint64_t segment_offset;
            uint32_t max_valid_pointer;
            uint16_t page_count;
            uint16_t page_start[1];
        } seg1;
        uint32_t import0;
        char syms[16];
    } cf = {
        .hdr = {
            .fixups_version = 0,
            .imports_count = 1,
            .imports_format = 1,
            .symbols_format = 0,
        },
        .seg_count = 4,
        .seg1 = {
            .size = sizeof cf.seg1,
            .page_size = 4096,
            .pointer_format = is_arm64e ? DYLD_CHAINED_PTR_ARM64E_USERLAND24 : DYLD_CHAINED_PTR_64_OFFSET,
            .segment_offset = seg_sz,
            .page_count = 1,
            .page_start = {0},
        },
        .import0 = 1u | (0u << 8) | (1u << 9), /* ord=1, weak=0, name_off=1 */
        .syms = "\0_sym_chained",
    };
    cf.hdr.starts_offset = (uint32_t)offsetof(typeof(cf), seg_count);
    cf.hdr.imports_offset = (uint32_t)offsetof(typeof(cf), import0);
    cf.hdr.symbols_offset = (uint32_t)offsetof(typeof(cf), syms);
    cf.seg_offsets[1] = (uint32_t)(offsetof(typeof(cf), seg1) - offsetof(typeof(cf), seg_count));
    memcpy(buf + cf_off, &cf, sizeof cf);

    struct linkedit_data_command lc_cf = {
        .cmd = LC_DYLD_CHAINED_FIXUPS, .cmdsize = sizeof lc_cf,
        .dataoff = cf_off, .datasize = (uint32_t)sizeof cf,
    };

    uint32_t trie_off = (uint32_t)(seg_sz * 2 + 0x200);
    uint32_t trie_size = (uint32_t)build_export_trie(buf + trie_off, export_sym, export_off);
    struct linkedit_data_command lc_et = {
        .cmd = LC_DYLD_EXPORTS_TRIE, .cmdsize = sizeof lc_et,
        .dataoff = trie_off, .datasize = trie_size,
    };

    size_t pos = sizeof mh;
    memcpy(buf + pos, &s_text, sizeof s_text); pos += sizeof s_text;
    memcpy(buf + pos, &s_dc, sizeof s_dc); pos += sizeof s_dc;
    memcpy(buf + pos, &s_zero, sizeof s_zero); pos += sizeof s_zero;
    memcpy(buf + pos, &s_le, sizeof s_le); pos += sizeof s_le;
    memcpy(buf + pos, &dep, sizeof dep); pos += sizeof dep;
    memcpy(buf + pos, &enc, sizeof enc); pos += sizeof enc;
    memcpy(buf + pos, &lc_cf, sizeof lc_cf); pos += sizeof lc_cf;
    memcpy(buf + pos, &lc_et, sizeof lc_et); pos += sizeof lc_et;
    mh.sizeofcmds = (uint32_t)(pos - sizeof mh);
    memcpy(buf, &mh, sizeof mh);

    *out_size = total;
    return buf;
}

struct fat_spec {
    uint32_t cputype;
    uint32_t cpusubtype;
    uint64_t offset;
    uint32_t align;
    const uint8_t *data;
    size_t size;
};

static uint8_t *build_fat(int is_fat64, const struct fat_spec *specs, uint32_t n, size_t *out_size) {
    size_t total = sizeof(struct fat_header) + (size_t)n * (is_fat64 ? sizeof(struct fat_arch_64) : sizeof(struct fat_arch));
    for (uint32_t i = 0; i < n; i++) {
        size_t end = (size_t)specs[i].offset + specs[i].size;
        if (end > total) total = end;
    }
    uint8_t *buf = calloc(1, total);
    assert(buf);
    put_be32(buf + 0, is_fat64 ? FAT_MAGIC_64 : FAT_MAGIC);
    put_be32(buf + 4, n);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *e = buf + 8 + (size_t)i * (is_fat64 ? 32 : 20);
        put_be32(e + 0, specs[i].cputype);
        put_be32(e + 4, specs[i].cpusubtype);
        if (is_fat64) {
            put_be64(e + 8, specs[i].offset);
            put_be64(e + 16, specs[i].size);
            put_be32(e + 24, specs[i].align);
            put_be32(e + 28, 0);
        } else {
            put_be32(e + 8, (uint32_t)specs[i].offset);
            put_be32(e + 12, (uint32_t)specs[i].size);
            put_be32(e + 16, specs[i].align);
        }
        if (specs[i].data && specs[i].size)
            memcpy(buf + specs[i].offset, specs[i].data, specs[i].size);
    }
    *out_size = total;
    return buf;
}

static void write_file(const char *path, const uint8_t *buf, size_t size) {
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(buf, 1, size, f) == size && fclose(f) == 0);
}

static uint64_t reserve_slide(size_t span) {
    void *p = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED && munmap(p, span) == 0);
    return (uintptr_t)p;
}

static void unmap_loaded_image(struct image *img) {
    for (int i = 0; i < img->nsegs; i++) {
        if (!img->segs[i].size) continue;
        uint64_t len = (img->segs[i].size + g_pagesize - 1) & ~(g_pagesize - 1);
        assert(munmap((void *)img->segs[i].addr, len) == 0);
    }
    macho_unmap_file(img);
    if (img->fd >= 0) close(img->fd);
    memset(img, 0, sizeof *img);
}

static uint64_t test_resolver(const struct image *img, int ordinal, const char *sym, int weak) {
    (void)img;
    if (ordinal == 1 && !strcmp(sym, "_sym_bind")) return 0xdead0000ull;
    if (ordinal == 1 && !strcmp(sym, "_sym_lazy")) return 0xbeef0000ull;
    if (ordinal == 1 && !strcmp(sym, "_sym_chained")) return 0xcafe0000ull;
    if (weak && !strcmp(sym, "_sym_weak_missing")) return 0;
    return 0;
}

static int test_resolver_checked(const struct image *img, int ordinal, const char *sym, int weak, uint64_t *out) {
    *out = test_resolver(img, ordinal, sym, weak);
    return *out != 0;
}

static uint64_t stub_all_resolver(const struct image *img, int ordinal, const char *sym, int weak) {
    (void)img; (void)ordinal; (void)sym; (void)weak;
    return 0x11223344ull;
}

static void assert_macho_map_dies(const char *path, const char *want_substr) {
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], 2);
        close(pfd[1]);
        g_expect_die = 1;
        struct image img;
        macho_map(path, (int64_t)reserve_slide(0x40000), &img);
        _exit(0);
    }
    close(pfd[1]);
    char errbuf[512];
    size_t total = 0;
    while (total + 1 < sizeof(errbuf)) {
        ssize_t n = read(pfd[0], errbuf + total, sizeof(errbuf) - 1 - total);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        total += (size_t)n;
    }
    close(pfd[0]);
    errbuf[total] = '\0';
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 127 || strstr(errbuf, want_substr) == NULL) {
        fprintf(stderr, "assert_macho_map_dies(%s, \"%s\") FAILED: status=0x%x err=\"%s\"\n",
                path, want_substr, status, errbuf);
        abort();
    }
}

static void test_selector_negative_controls(void) {
    struct macho_slice sl;

    /* Empty / tiny buffers */
    uint8_t tiny[32] = {0};
    assert(macho_select_slice(NULL, 64, &sl) == MACHO_SLICE_TRUNCATED);
    assert(macho_select_slice(tiny, 0, &sl) == MACHO_SLICE_TRUNCATED);
    assert(macho_select_slice(tiny, 3, &sl) == MACHO_SLICE_TRUNCATED);

    /* Truncated thin MH_MAGIC_64 (31 bytes) */
    uint32_t mh_magic = MH_MAGIC_64;
    memcpy(tiny, &mh_magic, 4);
    assert(macho_select_slice(tiny, 31, &sl) == MACHO_SLICE_TRUNCATED);

    /* Non-Mach-O magics: ELF, 32-bit Mach-O, little-endian FAT_CIGAM bytes */
    uint8_t elf[64] = {0x7f, 'E', 'L', 'F'};
    assert(macho_select_slice(elf, sizeof elf, &sl) == MACHO_SLICE_NOT_MACHO);
    uint8_t le_fat[64] = {0xbe, 0xba, 0xfe, 0xca, 0x01, 0x00, 0x00, 0x00};
    assert(macho_select_slice(le_fat, sizeof le_fat, &sl) == MACHO_SLICE_NOT_MACHO);

    /* Truncated fat headers (6 bytes) */
    uint8_t fat_short[8] = {0xca, 0xfe, 0xba, 0xbe, 0x00, 0x00, 0x00, 0x01};
    assert(macho_select_slice(fat_short, 6, &sl) == MACHO_SLICE_TRUNCATED);
    fat_short[3] = 0xbf;
    assert(macho_select_slice(fat_short, 6, &sl) == MACHO_SLICE_TRUNCATED);

    /* nfat_arch == 0 and absurd nfat_arch (> FAT_MAX_ARCHS) for both 32-bit and 64-bit */
    for (int f64 = 0; f64 <= 1; f64++) {
        uint8_t hdr[64] = {0};
        put_be32(hdr, f64 ? FAT_MAGIC_64 : FAT_MAGIC);
        put_be32(hdr + 4, 0);
        assert(macho_select_slice(hdr, sizeof hdr, &sl) == MACHO_SLICE_BAD_FAT);
        put_be32(hdr + 4, FAT_MAX_ARCHS + 1);
        assert(macho_select_slice(hdr, sizeof hdr, &sl) == MACHO_SLICE_BAD_FAT);
        put_be32(hdr + 4, 0xffffffffu);
        assert(macho_select_slice(hdr, sizeof hdr, &sl) == MACHO_SLICE_BAD_FAT);
        /* Truncated arch table (nfat=2, only 1 entry fits) */
        put_be32(hdr + 4, 2);
        assert(macho_select_slice(hdr, f64 ? 40 : 28, &sl) == MACHO_SLICE_TRUNCATED);
    }

    /* Java .class file (CA FE BA BE 00 00 00 34) must be rejected cleanly */
    uint8_t javacls[128] = {0xca, 0xfe, 0xba, 0xbe, 0x00, 0x00, 0x00, 0x34};
    int jrc = macho_select_slice(javacls, sizeof javacls, &sl);
    assert(jrc == MACHO_SLICE_TRUNCATED || jrc == MACHO_SLICE_BAD_FAT);

    /* Valid dummy arm64 header for crafting bad fat entries */
    struct mach_header_64 dummy_arm64 = {
        .magic = MH_MAGIC_64, .cputype = CPU_TYPE_ARM64,
        .cpusubtype = CPU_SUBTYPE_ARM64_ALL, .filetype = MH_DYLIB,
    };
    struct mach_header_64 dummy_x86 = {
        .magic = MH_MAGIC_64, .cputype = 0x01000007u, .cpusubtype = 3, .filetype = MH_DYLIB,
    };

    /* Wrong arch only -> MACHO_SLICE_NO_ARM64 */
    {
        struct fat_spec sp[1] = {{0x01000007u, 3, 0x100, 12, (const uint8_t *)&dummy_x86, sizeof dummy_x86}};
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 1, &fsz);
        assert(macho_select_slice(f, fsz, &sl) == MACHO_SLICE_NO_ARM64);
        free(f);
    }

    /* Unknown arm64 subtype -> MACHO_SLICE_NO_ARM64 */
    {
        struct mach_header_64 weird = dummy_arm64;
        weird.cpusubtype = 99;
        struct fat_spec sp[1] = {{CPU_TYPE_ARM64, 99, 0x100, 12, (const uint8_t *)&weird, sizeof weird}};
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 1, &fsz);
        assert(macho_select_slice(f, fsz, &sl) == MACHO_SLICE_NO_ARM64);
        free(f);
    }

    /* Slice overlapping header, zero size, past EOF, 32-bit/64-bit overflow, absurd align */
    {
        uint8_t f32[256] = {0};
        put_be32(f32, FAT_MAGIC);
        put_be32(f32 + 4, 1);
        put_be32(f32 + 8, CPU_TYPE_ARM64);
        put_be32(f32 + 12, 0);
        /* offset overlaps header (< 28) */
        put_be32(f32 + 16, 16); put_be32(f32 + 20, 32); put_be32(f32 + 24, 12);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_FAT);
        /* size == 0 */
        put_be32(f32 + 16, 64); put_be32(f32 + 20, 0);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_FAT);
        /* past EOF by 1 byte */
        put_be32(f32 + 16, 225); put_be32(f32 + 20, 32);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_FAT);
        /* 32-bit offset + size overflow */
        put_be32(f32 + 16, 0xfffff000u); put_be32(f32 + 20, 0x2000u);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_FAT);
        /* align > 30 */
        put_be32(f32 + 16, 64); put_be32(f32 + 20, 32); put_be32(f32 + 24, 31);
        memcpy(f32 + 64, &dummy_arm64, sizeof dummy_arm64);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_FAT);
        /* non-8-byte-aligned offset */
        put_be32(f32 + 16, 68); put_be32(f32 + 20, 32); put_be32(f32 + 24, 2);
        memcpy(f32 + 68, &dummy_arm64, sizeof dummy_arm64);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_FAT);
        /* slice size < sizeof(mach_header_64) */
        put_be32(f32 + 16, 64); put_be32(f32 + 20, 16); put_be32(f32 + 24, 4);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_HEADER);
        /* inner magic bad / nested fat */
        put_be32(f32 + 16, 64); put_be32(f32 + 20, 64); put_be32(f32 + 24, 4);
        put_be32(f32 + 64, FAT_MAGIC);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_HEADER);
        /* inner cputype mismatch */
        memcpy(f32 + 64, &dummy_x86, sizeof dummy_x86);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_HEADER);
        /* inner subtype mismatch (fat says arm64, slice says arm64e) */
        struct mach_header_64 arm64e_hdr = dummy_arm64;
        arm64e_hdr.cpusubtype = 0x80000002u;
        memcpy(f32 + 64, &arm64e_hdr, sizeof arm64e_hdr);
        assert(macho_select_slice(f32, sizeof f32, &sl) == MACHO_SLICE_BAD_HEADER);
    }

    /* 64-bit FAT_MAGIC_64 offset + size uint64_t overflow */
    {
        uint8_t f64[256] = {0};
        put_be32(f64, FAT_MAGIC_64);
        put_be32(f64 + 4, 1);
        put_be32(f64 + 8, CPU_TYPE_ARM64);
        put_be32(f64 + 12, 0);
        put_be64(f64 + 16, 0xfffffffffffff000ull);
        put_be64(f64 + 24, 0x2000ull);
        put_be32(f64 + 32, 14);
        assert(macho_select_slice(f64, sizeof f64, &sl) == MACHO_SLICE_BAD_FAT);
    }
}

static void test_subtype_preferences(void) {
    struct mach_header_64 h_all = {MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, MH_DYLIB, 0, 0, 0, 0};
    struct mach_header_64 h_v8  = {MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_V8,  MH_DYLIB, 0, 0, 0, 0};
    struct mach_header_64 h_e   = {MH_MAGIC_64, CPU_TYPE_ARM64, 0x80000002u,           MH_DYLIB, 0, 0, 0, 0};
    struct mach_header_64 h_x86 = {MH_MAGIC_64, 0x01000007u,    3,                     MH_DYLIB, 0, 0, 0, 0};
    struct macho_slice sl;
    size_t sz;

    /* [arm64e, arm64_v8] -> arm64_v8 */
    struct fat_spec s1[2] = {
        {CPU_TYPE_ARM64, 0x80000002u, 0x4000, 14, (const uint8_t *)&h_e, sizeof h_e},
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_V8, 0x8000, 14, (const uint8_t *)&h_v8, sizeof h_v8},
    };
    uint8_t *f1 = build_fat(0, s1, 2, &sz);
    assert(macho_select_slice(f1, sz, &sl) == MACHO_SLICE_OK);
    assert(sl.is_fat && sl.offset == 0x8000 && (sl.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64_V8);
    free(f1);

    /* [arm64_v8, arm64_all] -> arm64_all */
    struct fat_spec s2[2] = {
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_V8, 0x4000, 14, (const uint8_t *)&h_v8, sizeof h_v8},
        {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x8000, 14, (const uint8_t *)&h_all, sizeof h_all},
    };
    uint8_t *f2 = build_fat(0, s2, 2, &sz);
    assert(macho_select_slice(f2, sz, &sl) == MACHO_SLICE_OK);
    assert(sl.is_fat && sl.offset == 0x8000 && (sl.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64_ALL);
    free(f2);

    /* [x86_64, arm64e] -> falls back to arm64e */
    struct fat_spec s3[2] = {
        {0x01000007u, 3, 0x4000, 14, (const uint8_t *)&h_x86, sizeof h_x86},
        {CPU_TYPE_ARM64, 0x80000002u, 0x8000, 14, (const uint8_t *)&h_e, sizeof h_e},
    };
    uint8_t *f3 = build_fat(0, s3, 2, &sz);
    assert(macho_select_slice(f3, sz, &sl) == MACHO_SLICE_OK);
    assert(sl.is_fat && sl.offset == 0x8000 && (sl.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E);
    free(f3);
}

static void verify_classic_loaded(const char *path, uint64_t want_off, size_t want_slice_sz) {
    struct mach_header_64 hdr = {0};
    macho_read_header(path, &hdr);
    assert(hdr.magic == MH_MAGIC_64 && hdr.cputype == CPU_TYPE_ARM64 &&
           (hdr.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64_ALL);

    struct image img;
    uint64_t slide = reserve_slide(0x40000);
    macho_bind_resolver = test_resolver;
    macho_load(path, (int64_t)slide, &img);

    assert(img.base == slide);
    assert(img.slice_offset == want_off);
    assert(img.file_size == want_slice_sz);
    assert(!img.arm64e);
    assert(img.nsegs == 3);
    assert(img.n_bind == 2);
    assert(img.n_lazy == 1);

    /* Verify __DATA fixups (rebase, bind+addend, lazy bind, weak missing=0) */
    const uint64_t *data_words = (const uint64_t *)(img.base + 0x4000);
    assert(data_words[0] == 0x1234ull + slide);
    assert(data_words[1] == 0xdead0020ull);
    assert(data_words[2] == 0xbeef0000ull);
    assert(data_words[3] == 0ull);

    /* Verify exports trie points to arm64 slice's export, not arm64e slice's */
    assert(dsc_lookup(img.base, "_arm64_marker") == img.base + 0x1234);
    assert(dsc_lookup(img.base, "_arm64e_marker") == 0);

    unmap_loaded_image(&img);
}

static void test_end_to_end_fat_loads(const char *tmpdir) {
    size_t arm64_sz = 0, arm64e_sz = 0;
    uint8_t *arm64_sl = build_classic_slice(CPU_SUBTYPE_ARM64_ALL, "_arm64_marker", 0x1234, &arm64_sz);
    uint8_t *arm64e_sl = build_chained_slice(0x80000002u, MH_DYLIB, "_arm64e_marker", 0x2345, &arm64e_sz);

    char path[256];

    /* 1. Exact YouTube layout: FAT_MAGIC, arm64@0x4000 + arm64e@0x18000 */
    {
        struct fat_spec sp[2] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, arm64_sl, arm64_sz},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, arm64e_sl, arm64e_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 2, &fsz);
        snprintf(path, sizeof path, "%s/yt-fat32.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        verify_classic_loaded(path, 0x4000, arm64_sz);
        assert(unlink(path) == 0);
    }

    /* 2. Reversed order: arm64e@0x4000 FIRST, arm64@0x18000 SECOND -> still picks arm64@0x18000 */
    {
        struct fat_spec sp[2] = {
            {CPU_TYPE_ARM64, 0x80000002u, 0x4000, 14, arm64e_sl, arm64e_sz},
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x18000, 14, arm64_sl, arm64_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 2, &fsz);
        snprintf(path, sizeof path, "%s/rev-fat32.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        verify_classic_loaded(path, 0x18000, arm64_sz);
        assert(unlink(path) == 0);
    }

    /* 3. FAT_MAGIC_64 (64-bit fat_arch_64): arm64@0x4000 + arm64e@0x18000 */
    {
        struct fat_spec sp[2] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, arm64_sl, arm64_sz},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, arm64e_sl, arm64e_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(1, sp, 2, &fsz);
        snprintf(path, sizeof path, "%s/yt-fat64.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        verify_classic_loaded(path, 0x4000, arm64_sz);
        assert(unlink(path) == 0);
    }

    /* 4. Unaligned fat slice offset (0x200, 8-byte aligned but not page-aligned):
     *    exercises anonymous-copy fallback in macho_map. */
    {
        struct fat_spec sp[1] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x200, 9, arm64_sl, arm64_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 1, &fsz);
        snprintf(path, sizeof path, "%s/unaligned-fat32.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        verify_classic_loaded(path, 0x200, arm64_sz);
        assert(unlink(path) == 0);
    }

    /* 5. arm64e-only fat file (x86_64@0x4000 + arm64e@0x18000) in FAT_MAGIC_64:
     *    exercises arm64e fallback, chained fixups, zerofill segment, and macho_initializer_target! */
    {
        struct mach_header_64 dummy_x86 = {MH_MAGIC_64, 0x01000007u, 3, MH_DYLIB, 0, 0, 0, 0};
        struct fat_spec sp[2] = {
            {0x01000007u, 3, 0x4000, 14, (const uint8_t *)&dummy_x86, sizeof dummy_x86},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, arm64e_sl, arm64e_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(1, sp, 2, &fsz);
        snprintf(path, sizeof path, "%s/arm64e-only-fat64.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);

        struct mach_header_64 hdr = {0};
        macho_read_header(path, &hdr);
        assert((hdr.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E);

        g_sign_count = g_auth_count = 0;
        struct image img;
        uint64_t slide = reserve_slide(0x40000);
        macho_bind_resolver = test_resolver;
        macho_load(path, (int64_t)slide, &img);

        assert(img.arm64e == 1);
        assert(img.slice_offset == 0x18000);
        assert(img.file_size == arm64e_sz);
        assert(img.nsegs == 4);
        assert(img.n_chained_imports == 1);

        const uint64_t *dc = (const uint64_t *)(img.base + 0x4000);
        uint64_t want_disc = pac_discriminator((uint64_t)&dc[0], 0x2222, 1);
        assert(g_sign_count == 1);
        assert(g_last_sign_val == img.base + 0x1000);
        assert(g_last_sign_key == 0);
        assert(g_last_sign_disc == want_disc);
        assert(dc[0] == ((img.base + 0x1000) | TEST_PAC_TAG));
        assert(dc[1] == 0xcafe0000ull);

        /* Verify macho_initializer_target reads the unrebased slice at 0x18000 + 0x4000! */
        uint64_t target = macho_initializer_target(&img, 1, 0x4000, &dc[0]);
        assert(g_auth_count == 1);
        assert(g_last_auth_val == dc[0]);
        assert(target == img.base + 0x1000);
        assert(g_last_auth_key == 0);
        assert(g_last_auth_disc == want_disc);

        /* Zerofill __DATA segment at +0x8000 is mapped and zeroed */
        const uint64_t *zf = (const uint64_t *)(img.base + 0x8000);
        assert(zf[0] == 0);

        /* Export trie in arm64e slice resolves _arm64e_marker */
        assert(dsc_lookup(img.base, "_arm64e_marker") == img.base + 0x2345);
        assert(dsc_lookup(img.base, "_arm64_marker") == 0);

        unmap_loaded_image(&img);
        assert(unlink(path) == 0);
    }

    /* 6. Fatal negative controls via macho_map (in forked children) */
    {
        /* No compatible arm64 slice */
        struct mach_header_64 dummy_x86 = {MH_MAGIC_64, 0x01000007u, 3, MH_DYLIB, 0, 0, 0, 0};
        struct fat_spec sp[1] = {{0x01000007u, 3, 0x4000, 14, (const uint8_t *)&dummy_x86, sizeof dummy_x86}};
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 1, &fsz);
        snprintf(path, sizeof path, "%s/no-arm64.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        assert_macho_map_dies(path, "no compatible arm64 slice");
        assert(unlink(path) == 0);

        /* Segment escapes slice 0 into slice 1 (within whole file, but past slice_size!) */
        uint8_t *bad_sl = malloc(arm64_sz);
        assert(bad_sl);
        memcpy(bad_sl, arm64_sl, arm64_sz);
        /* Patch __LINKEDIT filesize (3rd segment) to exceed arm64_sz by 0x1000 */
        struct segment_command_64 *le_sc = (void *)(bad_sl + sizeof(struct mach_header_64) + 2 * sizeof(struct segment_command_64));
        le_sc->filesize = (uint64_t)arm64_sz; /* fileoff(0x8000) + filesize(arm64_sz) > arm64_sz! */
        struct fat_spec sp2[2] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, bad_sl, arm64_sz},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, arm64e_sl, arm64e_sz},
        };
        f = build_fat(0, sp2, 2, &fsz);
        snprintf(path, sizeof path, "%s/seg-escape.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        free(bad_sl);
        assert_macho_map_dies(path, "past EOF");
        assert(unlink(path) == 0);

        /* Encrypted slice (LC_ENCRYPTION_INFO_64 cryptid=1) */
        uint8_t *enc_sl = malloc(arm64_sz);
        assert(enc_sl);
        memcpy(enc_sl, arm64_sl, arm64_sz);
        size_t enc_off = sizeof(struct mach_header_64) + 3 * sizeof(struct segment_command_64) + sizeof(struct dylib_cmd_64);
        struct encryption_info_command_64 *enc_cmd = (void *)(enc_sl + enc_off);
        assert(enc_cmd->cmd == LC_ENCRYPTION_INFO_64);
        enc_cmd->cryptid = 1;
        struct fat_spec sp3[1] = {{CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, enc_sl, arm64_sz}};
        f = build_fat(0, sp3, 1, &fsz);
        snprintf(path, sizeof path, "%s/encrypted.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        free(enc_sl);
        assert_macho_map_dies(path, "encrypted Mach-O");
        assert(unlink(path) == 0);

        /* LC_ENCRYPTION_INFO_64 range escapes slice 0 into slice 1 */
        uint8_t *enc_oob = malloc(arm64_sz);
        assert(enc_oob);
        memcpy(enc_oob, arm64_sl, arm64_sz);
        struct encryption_info_command_64 *enc2 = (void *)(enc_oob + enc_off);
        enc2->cryptoff = (uint32_t)arm64_sz;
        enc2->cryptsize = 0x1000;
        struct fat_spec sp4[2] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, enc_oob, arm64_sz},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, arm64e_sl, arm64e_sz},
        };
        f = build_fat(0, sp4, 2, &fsz);
        snprintf(path, sizeof path, "%s/enc-oob.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        free(enc_oob);
        assert_macho_map_dies(path, "LC_ENCRYPTION_INFO_64 out of bounds");
        assert(unlink(path) == 0);

        /* LC_DYLD_INFO bind_off escapes slice 0 into slice 1 */
        uint8_t *di_oob = malloc(arm64_sz);
        assert(di_oob);
        memcpy(di_oob, arm64_sl, arm64_sz);
        size_t di_off = enc_off + sizeof(struct encryption_info_command_64);
        struct dyld_info_command *di_cmd = (void *)(di_oob + di_off);
        assert(di_cmd->cmd == LC_DYLD_INFO_ONLY);
        di_cmd->bind_off = (uint32_t)arm64_sz;
        struct fat_spec sp5[2] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, di_oob, arm64_sz},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, arm64e_sl, arm64e_sz},
        };
        f = build_fat(0, sp5, 2, &fsz);
        snprintf(path, sizeof path, "%s/di-oob.dylib", tmpdir);
        write_file(path, f, fsz);
        free(f);
        free(di_oob);
        assert_macho_map_dies(path, "LC_DYLD_INFO out of bounds");
        assert(unlink(path) == 0);

        /* Truncated fat file */
        uint8_t trunc_fat[12] = {0xca, 0xfe, 0xba, 0xbe, 0x00, 0x00, 0x00, 0x02, 0, 0, 0, 0};
        snprintf(path, sizeof path, "%s/trunc-fat.dylib", tmpdir);
        write_file(path, trunc_fat, sizeof trunc_fat);
        assert_macho_map_dies(path, "truncated Mach-O or fat header");
        assert(unlink(path) == 0);
    }

    free(arm64_sl);
    free(arm64e_sl);
}

static void test_plugin_map_fat(const char *tmpdir) {
    char root[256], libdir[320], host_path[384];
    snprintf(root, sizeof root, "%s/sysroot", tmpdir);
    snprintf(libdir, sizeof libdir, "%s/usr", root);
    assert(mkdir(root, 0700) == 0);
    assert(mkdir(libdir, 0700) == 0);
    snprintf(libdir, sizeof libdir, "%s/usr/lib", root);
    assert(mkdir(libdir, 0700) == 0);

    size_t a64_sz = 0, a64e_sz = 0;
    uint8_t *a64_sl = build_chained_slice(CPU_SUBTYPE_ARM64_ALL, MH_BUNDLE, "_plug_arm64", 0x1111, &a64_sz);
    uint8_t *a64e_sl = build_chained_slice(0x80000002u, MH_BUNDLE, "_plug_arm64e", 0x2222, &a64e_sz);

    /* 1. Page-aligned FAT_MAGIC plugin: arm64e@0x4000, arm64@0x18000 -> picks arm64@0x18000 */
    {
        struct fat_spec sp[2] = {
            {CPU_TYPE_ARM64, 0x80000002u, 0x4000, 14, a64e_sl, a64e_sz},
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x18000, 14, a64_sl, a64_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 2, &fsz);
        snprintf(host_path, sizeof host_path, "%s/fat32.bundle", libdir);
        write_file(host_path, f, fsz);
        free(f);

        struct image img;
        assert(plugin_map(root, "/usr/lib/fat32.bundle", &img, 0));
        assert(img.slice_offset == 0x18000 && img.file_size == a64_sz && !img.arm64e);
        assert(macho_chained_fixup(&img, test_resolver_checked));
        const uint64_t *dc = (const uint64_t *)(img.base + 0x4000);
        assert(dc[0] == img.base + 0x1000 && dc[1] == 0xcafe0000ull);
        assert(dsc_lookup(img.base, "_plug_arm64") == img.base + 0x1111);
        assert(dsc_lookup(img.base, "_plug_arm64e") == 0);
        plugin_unmap(&img);
        assert(unlink(host_path) == 0);
    }

    /* 2. Unaligned FAT_MAGIC_64 plugin (arm64@0x200) -> exercises unaligned fallback in plugin_map */
    {
        struct fat_spec sp[1] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x200, 9, a64_sl, a64_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(1, sp, 1, &fsz);
        snprintf(host_path, sizeof host_path, "%s/unaligned64.bundle", libdir);
        write_file(host_path, f, fsz);
        free(f);

        struct image img;
        assert(plugin_map(root, "/usr/lib/unaligned64.bundle", &img, 1));
        assert(img.slice_offset == 0x200 && img.file_size == a64_sz && !img.arm64e);
        assert(macho_chained_fixup(&img, test_resolver_checked));
        assert(dsc_lookup(img.base, "_plug_arm64") == img.base + 0x1111);
        plugin_unmap(&img);
        assert(unlink(host_path) == 0);
    }

    /* 3. Rejected fat plugin: chained fixups offset escapes slice 0 into slice 1 */
    {
        uint8_t *bad_sl = malloc(a64_sz);
        assert(bad_sl);
        memcpy(bad_sl, a64_sl, a64_sz);
        size_t cf_lc_off = sizeof(struct mach_header_64) + 4 * sizeof(struct segment_command_64) +
                           sizeof(struct dylib_cmd_64) + sizeof(struct encryption_info_command_64);
        struct linkedit_data_command *lc_cf = (void *)(bad_sl + cf_lc_off);
        assert(lc_cf->cmd == LC_DYLD_CHAINED_FIXUPS);
        lc_cf->dataoff = (uint32_t)a64_sz; /* outside slice 0, inside whole fat file! */
        struct fat_spec sp[2] = {
            {CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, bad_sl, a64_sz},
            {CPU_TYPE_ARM64, 0x80000002u, 0x18000, 14, a64e_sl, a64e_sz},
        };
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 2, &fsz);
        snprintf(host_path, sizeof host_path, "%s/bad-slice.bundle", libdir);
        write_file(host_path, f, fsz);
        free(f);
        free(bad_sl);

        struct image img;
        assert(!plugin_map(root, "/usr/lib/bad-slice.bundle", &img, 0));
        assert(img.base == 0 && img.file == NULL && img.file_map == NULL);
        assert(unlink(host_path) == 0);
    }

    /* 4. LC_RPATH (Messenger RTCAndSpark dlopen) is accepted; a malformed one is not */
    for (int bad = 0; bad < 2; bad++) {
        uint8_t *rp_sl = malloc(a64_sz);
        assert(rp_sl);
        memcpy(rp_sl, a64_sl, a64_sz);
        size_t enc_off = sizeof(struct mach_header_64) + 4 * sizeof(struct segment_command_64) +
                         sizeof(struct dylib_cmd_64);
        uint32_t *rp = (void *)(rp_sl + enc_off);
        assert(rp[0] == LC_ENCRYPTION_INFO_64 && rp[1] == 24);
        rp[0] = LC_RPATH;
        rp[2] = bad ? 24 : 12;
        memcpy(rp + 3, "@lp/Fw\0\0\0\0\0", 12);
        struct fat_spec sp[1] = {{CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, 0x4000, 14, rp_sl, a64_sz}};
        size_t fsz;
        uint8_t *f = build_fat(0, sp, 1, &fsz);
        snprintf(host_path, sizeof host_path, "%s/rpath.bundle", libdir);
        write_file(host_path, f, fsz);
        free(f);
        free(rp_sl);
        struct image img;
        if (bad) {
            assert(!plugin_map(root, "/usr/lib/rpath.bundle", &img, 0));
        } else {
            assert(plugin_map(root, "/usr/lib/rpath.bundle", &img, 0));
            assert(macho_chained_fixup(&img, test_resolver_checked));
            assert(dsc_lookup(img.base, "_plug_arm64") == img.base + 0x1111);
            plugin_unmap(&img);
        }
        assert(unlink(host_path) == 0);
    }

    assert(rmdir(libdir) == 0);
    snprintf(libdir, sizeof libdir, "%s/usr", root);
    assert(rmdir(libdir) == 0);
    assert(rmdir(root) == 0);
    free(a64_sl);
    free(a64e_sl);
}

static void test_optional_youtube_dylib(void) {
    const char *candidates[] = {
        getenv("IOSWINE_YOUTUBE_SPAN_DYLIB"),
        "vendor-local/apps/com.google.ios.youtube-21.49.5/x/Payload/YouTube.app/Frameworks/libswiftCompatibilitySpan.dylib",
    };
    const char *found = NULL;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (candidates[i] && candidates[i][0] && access(candidates[i], R_OK) == 0) {
            found = candidates[i];
            break;
        }
    }
    if (!found) {
        fprintf(stderr, "optional YouTube libswiftCompatibilitySpan.dylib not present; skipping real-file check\n");
        return;
    }

    struct mach_header_64 hdr = {0};
    macho_read_header(found, &hdr);
    assert(hdr.magic == MH_MAGIC_64 && hdr.cputype == CPU_TYPE_ARM64 &&
           (hdr.cpusubtype & CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64_ALL);

    struct image img;
    uint64_t slide = reserve_slide(0x40000);
    macho_bind_resolver = stub_all_resolver;
    macho_load(found, (int64_t)slide, &img);

    assert(img.slice_offset == 0x4000);
    assert(img.file_size == 0x116a0);
    assert(!img.arm64e);
    assert(img.nsegs == 3);
    assert(img.n_bind == 4);
    assert(img.n_lazy == 5);
    assert(dsc_lookup(img.base, "_$ss4SpanVMa") == img.base + 0x42f8);
    assert(dsc_lookup(img.base, "_$ss7RawSpanVMa") == img.base + 0x42e8);

    unmap_loaded_image(&img);
    fprintf(stderr, "real YouTube libswiftCompatibilitySpan.dylib loaded (arm64@0x4000, exports verified)\n");
}

int main(void) {
    g_pagesize = (uint64_t)sysconf(_SC_PAGESIZE);
    assert(g_pagesize >= 4096 && (g_pagesize & (g_pagesize - 1)) == 0);

    test_selector_negative_controls();
    test_subtype_preferences();

    char tmpdir[] = "build/fat-macho-test-XXXXXX";
    assert(mkdir("build", 0755) == 0 || errno == EEXIST);
    assert(mkdtemp(tmpdir) != NULL);

    test_end_to_end_fat_loads(tmpdir);
    test_plugin_map_fat(tmpdir);
    assert(rmdir(tmpdir) == 0);

    test_optional_youtube_dylib();

    puts("fat_macho_test: all checks passed");
    return 0;
}
