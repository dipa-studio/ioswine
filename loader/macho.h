/* Mach-O definitions (subset) and the loader's image API. Orchestrator-owned. */
#pragma once
#include <stdint.h>
#include <stddef.h>

#define MH_MAGIC_64        0xfeedfacfu
#define FAT_MAGIC          0xcafebabeu
#define FAT_CIGAM          0xbebafecau
#define FAT_MAGIC_64       0xcafebabfu
#define FAT_CIGAM_64       0xbfbafecau
#define FAT_MAX_ARCHS      64u
#define CPU_TYPE_ARM64     0x0100000c
#define CPU_SUBTYPE_MASK   0x00ffffff
#define CPU_SUBTYPE_ARM64_ALL 0u
#define CPU_SUBTYPE_ARM64_V8  1u
#define CPU_SUBTYPE_ARM64E 2
#define MH_EXECUTE         2
#define MH_DYLIB           6
#define MH_BUNDLE          8

#define LC_REQ_DYLD             0x80000000u
#define LC_SEGMENT_64           0x19
#define LC_UNIXTHREAD           0x5
#define LC_LOAD_DYLIB           0xc
#define LC_LOAD_WEAK_DYLIB      (0x18 | LC_REQ_DYLD)
#define LC_REEXPORT_DYLIB       (0x1f | LC_REQ_DYLD)
#define LC_LAZY_LOAD_DYLIB      0x20
#define LC_LOAD_UPWARD_DYLIB    (0x23 | LC_REQ_DYLD)
#define LC_DYLD_INFO            0x22
#define LC_DYLD_INFO_ONLY       (0x22 | LC_REQ_DYLD)
#define LC_MAIN                 (0x28 | LC_REQ_DYLD)
#define LC_RPATH                (0x1c | LC_REQ_DYLD)
#define LC_ENCRYPTION_INFO_64   0x2c
#define LC_DYLD_CHAINED_FIXUPS  (0x34 | LC_REQ_DYLD)
#define LC_DYLD_EXPORTS_TRIE    (0x33 | LC_REQ_DYLD)

/* Fat Mach-O headers (big-endian on disk). */
struct fat_header {
    uint32_t magic, nfat_arch;
};
struct fat_arch {
    uint32_t cputype, cpusubtype, offset, size, align;
};
struct fat_arch_64 {
    uint32_t cputype, cpusubtype;
    uint64_t offset, size;
    uint32_t align, reserved;
};

struct mach_header_64 {
    uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct load_command { uint32_t cmd, cmdsize; };
struct segment_command_64 {
    uint32_t cmd, cmdsize;
    char     segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    int32_t  maxprot, initprot;
    uint32_t nsects, flags;
};
struct section_64 {
    char     sectname[16], segname[16];
    uint64_t addr, size;
    uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
struct entry_point_command { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; };
struct encryption_info_command_64 { uint32_t cmd, cmdsize, cryptoff, cryptsize, cryptid, pad; };
struct linkedit_data_command { uint32_t cmd, cmdsize, dataoff, datasize; };
struct dyld_info_command {
    uint32_t cmd, cmdsize;
    uint32_t rebase_off, rebase_size, bind_off, bind_size, weak_bind_off, weak_bind_size,
             lazy_bind_off, lazy_bind_size, export_off, export_size;
};

/* Chained fixups (mach-o/fixup-chains.h) */
struct dyld_chained_fixups_header {
    uint32_t fixups_version, starts_offset, imports_offset, symbols_offset,
             imports_count, imports_format, symbols_format;
};
struct dyld_chained_starts_in_image { uint32_t seg_count; uint32_t seg_info_offset[]; };
struct dyld_chained_starts_in_segment {
    uint32_t size;
    uint16_t page_size, pointer_format;
    uint64_t segment_offset;
    uint32_t max_valid_pointer;
    uint16_t page_count;
    uint16_t page_start[];
};
#define DYLD_CHAINED_PTR_START_NONE  0xFFFF
#define DYLD_CHAINED_PTR_START_MULTI 0x8000
#define DYLD_CHAINED_PTR_START_LAST  0x8000

enum {
    DYLD_CHAINED_PTR_ARM64E              = 1,
    DYLD_CHAINED_PTR_64                  = 2,
    DYLD_CHAINED_PTR_64_OFFSET           = 6,
    DYLD_CHAINED_PTR_ARM64E_USERLAND     = 9,
    DYLD_CHAINED_PTR_ARM64E_USERLAND24   = 12,
};

/* ARM thread state flavor for LC_UNIXTHREAD */
#define ARM_THREAD_STATE64 6

#define IMG_MAX_SEGS 16
struct img_seg {
    char     name[17];
    uint64_t addr, size;   /* runtime address (slid) and vmsize */
    int      prot;         /* Linux PROT_* derived from initprot */
    int      final;        /* file part already mapped with final protection */
};

enum { ENTRY_NONE, ENTRY_MAIN, ENTRY_UNIXTHREAD };

enum macho_slice_status {
    MACHO_SLICE_OK = 0,
    MACHO_SLICE_NOT_MACHO,
    MACHO_SLICE_TRUNCATED,
    MACHO_SLICE_BAD_FAT,
    MACHO_SLICE_NO_ARM64,
    MACHO_SLICE_BAD_HEADER,
};

struct macho_slice {
    uint64_t offset;
    uint64_t size;
    uint32_t cputype;
    uint32_t cpusubtype;
    int      is_fat;
};

struct image {
    const char *path;
    int         fd;
    const uint8_t *file;       /* selected slice mapped read-only, for linkedit parsing */
    uint64_t    file_size;     /* selected slice size */
    const uint8_t *file_map;   /* whole-file mmap base (NULL if not mmap-owned) */
    uint64_t    file_map_size; /* whole-file mmap size */
    uint64_t    slice_offset;  /* byte offset of selected slice in the file */
    int64_t     slide;         /* runtime addr - vmaddr */
    uint64_t    base;          /* runtime address of the mach header (__TEXT start) */
    int         arm64e;
    int         nsegs;
    struct img_seg segs[IMG_MAX_SEGS];
    int         entry_kind;
    uint64_t    entry;         /* runtime pc */
    uint64_t    stacksize;     /* LC_MAIN stacksize, 0 = default */
    const struct linkedit_data_command *chained_cmd;
    const struct dyld_info_command      *dyldinfo_cmd;
    uint32_t    n_chained_imports;
    uint32_t    n_bind;
    uint32_t    n_lazy;
    uint32_t    n_weak;
};

/* Select a 64-bit Mach-O slice from a thin or fat file view. */
int macho_select_slice(const uint8_t *file, uint64_t file_size, struct macho_slice *out);

/* Read the selected arm64/arm64e mach_header_64 (handles thin and fat files). Dies on error. */
void macho_read_header(const char *path, struct mach_header_64 *out);

/* Unmap the whole-file read-only view backing img->file. */
void macho_unmap_file(struct image *img);

/* Resolves imports: ordinal per Mach-O rules (>0 dylib index, 0 self, -1 main, -2 flat, -3 weak lookup). */
extern uint64_t (*macho_bind_resolver)(const struct image *img, int ordinal, const char *sym, int weak);
/* Optional checked resolver that distinguishes valid absolute-0 exports (e.g. __objc_empty_vtable)
   from missing symbols. Returns 1 and writes *out when found, 0 when missing. */
extern int (*macho_bind_resolver_checked)(const struct image *img, int ordinal, const char *sym, int weak, uint64_t *out);
extern int macho_binding_lazy;   /* set while applying LC_DYLD_INFO lazy_bind opcodes */
void macho_missing_lazy_symbol(void);

/* Map the image (all segments RW), apply fixups, set final protections. Dies on error. */
void macho_load(const char *path, int64_t slide, struct image *img);

/* Map image segments only (does not apply fixups). */
void macho_map(const char *path, int64_t slide, struct image *img);

/* Apply fixups (chained or classic) and set final protections. */
void macho_fixup(struct image *img);
/* Cumulative TPIDRRO_EL0 text scan cost (measured only with IOSWINE_BOOT_TIMING=1). */
extern uint64_t macho_tpidrro_ns, macho_tpidrro_bytes, macho_tpidrro_pages;
extern int macho_timing;

/* Apply chained imports and rebases only; return failure without publishing the image.
   The resolver returns 1 and writes *out when the symbol exists (absolute 0 included),
   0 when it is missing; missing strong imports fail the fixup. */
typedef int (*macho_resolver)(const struct image *, int ordinal, const char *sym, int weak, uint64_t *out);
int macho_chained_fixup(struct image *img, macho_resolver resolve);
/* Apply LC_DYLD_INFO rebase/bind/weak/lazy opcodes with resolve. fatal = 0 returns 0 on
   malformed opcodes or a missing strong (non-lazy) symbol instead of dying. */
int macho_dyldinfo_apply(struct image *img, macho_resolver resolve, int fatal);
/* Read an initializer slot after fixups, using its original file chain if authenticated. */
uint64_t macho_initializer_target(const struct image *img, unsigned segment,
                                  uint64_t fileoff, const uint64_t *slot);

static inline uint64_t pac_discriminator(uint64_t slot, uint16_t div, int addr_div) {
    return addr_div ? (slot & 0x0000ffffffffffffull) | ((uint64_t)div << 48) : div;
}

/* Fixed-register encodings let the loader stay plain armv8.0. Inline so the
   slide-v5 loop can select IA/DA without a call for each authenticated slot. */
#ifdef IOSWINE_LOADER_HOST_TEST
uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc);
uint64_t pac_strip_code(uint64_t value);
#else
static inline uint64_t pac_strip_code(uint64_t value) {
    register uint64_t x16 __asm__("x16") = value;
    __asm__(".inst 0xdac143f0" : "+r"(x16)); /* xpaci x16 */
    return x16;
}

static inline uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) {
    register uint64_t x16 __asm__("x16") = value;
    register uint64_t x17 __asm__("x17") = disc;
    switch (key) {
    case 0: __asm__ volatile(".inst 0xdac10230" : "+r"(x16) : "r"(x17)); break; /* IA */
    case 1: __asm__ volatile(".inst 0xdac10630" : "+r"(x16) : "r"(x17)); break; /* IB */
    case 2: __asm__ volatile(".inst 0xdac10a30" : "+r"(x16) : "r"(x17)); break; /* DA */
    default: __asm__ volatile(".inst 0xdac10e30" : "+r"(x16) : "r"(x17)); break; /* DB */
    }
    return x16;
}
#endif

/* Authenticate (strip) a signed pointer with the live keys; NOP when keys are disabled. */
uint64_t pac_auth(uint64_t value, unsigned key, uint64_t discriminator);

/* Make freshly written code visible to instruction fetch. */
void flush_icache(uint64_t start, uint64_t end);

/* Make page-aligned code [lo,hi) writable as private anonymous copies, then seal it RX again. */
void text_make_writable(uint64_t lo, uint64_t hi);
void text_seal(uint64_t lo, uint64_t hi);
