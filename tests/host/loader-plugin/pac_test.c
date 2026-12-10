/* Exercise the loader's actual slide-v5 walk and patched initializer reads
 * with native functions. Record PAC operands; x86 does not authenticate. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "dyld.h"
#include "../../../loader/dsc.c"

static int recording;
static struct { uint64_t value, disc; unsigned key; } signed_args[8], auth_args[8];
static unsigned signs, auths;
#define TEST_TAG (1ull << 63)

/* Apply the production loop and its metadata lookup to prepare_dsc_test.py's
 * mixed 16 KiB-page fixture. Map at a kernel-chosen VA (also safe for ASan). */
void test_prepared_cache(const char *path, int prepared) {
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    size_t ps = 16384, len = 3 * ps;
    uint8_t *file = mmap(NULL, ps+len, PROT_READ, MAP_PRIVATE, fd, 0);
    uint8_t *live = mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE, fd, ps);
    assert(file != MAP_FAILED && live != MAP_FAILED && !close(fd));
    struct map_slide map;
    memcpy(&map, file+0x200, sizeof map);
    map.address = (uintptr_t)live;
    g_smaps[0] = (typeof(g_smaps[0])){map.address, len, (const void *)(file+map.slide_off), file+ps};
    g_nsmaps = 1;
    rebase_mapping(file, &map);
    assert(dsc_stat_auth == 2 && dsc_stat_plain == (prepared ? 0u : 5u));
    uint16_t div; int addr_div; unsigned key;
    assert(dsc_auth_meta(map.address+8, &div, &addr_div, &key) && key == 2 && addr_div && div == 0x1234);
    assert(dsc_auth_meta(map.address+16368, &div, &addr_div, &key) && !key && !addr_div && !div);
    assert(!dsc_auth_meta(map.address+4096, &div, &addr_div, &key));
    assert(*(uint64_t *)(live+8) == 0x180000009ull && *(uint64_t *)(live+16368) == 0x18000000cull);
    assert(*(uint64_t *)(live+ps+8) == 0xff00000180012345ull);

    /* A just-created source file may itself have dirty page-cache pages. The
       Anonymous field of this private file VMA counts only actual COW pages. */
    if (sysconf(_SC_PAGESIZE) == 4096) {
        FILE *smaps = fopen("/proc/self/smaps", "r");
        assert(smaps);
        char line[1024]; unsigned long lo, hi, kb; int inside = 0, found = 0;
        while (fgets(line, sizeof line, smaps)) {
            if (sscanf(line, "%lx-%lx", &lo, &hi) == 2) inside = lo == map.address;
            else if (inside && sscanf(line, "Anonymous: %lu kB", &kb) == 1) {
                assert(kb == (prepared ? 8u : 20u));
                found = 1;
                break;
            }
        }
        assert(found && !fclose(smaps));
    }
    assert(!munmap(live, len) && !munmap(file, ps+len));
}

uint64_t pac_strip_code(uint64_t value) { return value & ~TEST_TAG; }

uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) {
    if (!recording) return value;
    assert(signs < 8 && !(value & TEST_TAG));
    signed_args[signs++] = (typeof(*signed_args)){value, disc, key};
    return value | TEST_TAG;
}

uint64_t pac_auth(uint64_t value, unsigned key, uint64_t disc) {
    if (!recording) return value;
    assert(auths < 8 && (value & TEST_TAG));
    auth_args[auths++] = (typeof(*auth_args)){value, disc, key};
    return value & ~TEST_TAG;
}

/* Supply the same live slots to run_initializers first as a cached image,
 * then as a standalone image with ARM64E_USERLAND24 chained fixups. */
typedef void (*run_slots_fn)(uint64_t *slots, unsigned count, const struct image *file);

void test_initializer_pac(uint64_t callback, run_slots_fn run_slots) {
    uint64_t live[4];
    const uint64_t next = 1ull << 52, auth = 1ull << 63;
    /* IA/address/zero (BRAA target,&slot), DA/address/nonzero,
     * IA/constant and a plain rebase on the same chain. */
    const uint64_t original[] = {auth | next | (1ull << 50),
        auth | next | (3ull << 50) | (0x4321ull << 34),
        auth | next | (0x8123ull << 34), 0};
    memcpy(live, original, sizeof live);
    struct { uint32_t version, page_size, pages, pad; uint64_t base; uint16_t starts[1]; } slide =
        {5, 4096, 1, 0, callback, {0}};
    uint64_t base = (uint64_t)live;
    struct map_slide map = {.address = base, .size = sizeof live};
    g_smaps[0] = (typeof(g_smaps[0])){base, sizeof live, (const void *)&slide, (const uint8_t *)original};
    g_nsmaps = 1;
    recording = 1;
    rebase_mapping((const uint8_t *)&slide, &map);
    run_slots(live, 4, NULL);
    uint64_t discs[] = {base, (0x4321ull << 48) | ((base + 8) & 0xffffffffffffull), 0x8123};
    unsigned keys[] = {0, 2, 0};
    assert(signs == 3 && auths == 3);
    for (unsigned i = 0; i < signs; i++) {
        assert(signed_args[i].value == callback && live[i] == (callback | TEST_TAG));
        assert(signed_args[i].key == keys[i] && signed_args[i].disc == discs[i]);
        assert(auth_args[i].value == live[i] && auth_args[i].key == keys[i] && auth_args[i].disc == discs[i]);
    }
    assert(live[3] == callback);
    assert(dsc_stat_auth == 3 && dsc_stat_plain == 1 && dsc_nsamples == 1);
    assert(dsc_samples[0].loc == base && dsc_samples[0].target == callback);
    assert(dsc_samples[0].disc == discs[0] && dsc_samples[0].key == keys[0]);
    /* Finish the last sample midway through this mapping. The following
       mapping takes the unsampled loop and must still sign and count. */
    dsc_nsamples = DSC_NSAMPLES - 1;
    uint64_t ordinal = (DSC_NSAMPLES - 1) * 100003u;
    dsc_stat_auth = ordinal - 1;
    for (unsigned pass = 0; pass < 2; pass++) {
        memcpy(live, original, sizeof live);
        signs = 0;
        rebase_mapping((const uint8_t *)&slide, &map);
        assert(signs == 3 && dsc_nsamples == DSC_NSAMPLES);
        for (unsigned i = 0; i < signs; i++) {
            assert(signed_args[i].value == callback && live[i] == (callback | TEST_TAG));
            assert(signed_args[i].disc == discs[i] && signed_args[i].key == keys[i]);
        }
    }
    struct dsc_auth_sample last = dsc_samples[DSC_NSAMPLES - 1];
    assert(last.loc == base + 8 && last.target == callback && last.disc == discs[1] && last.key == keys[1]);
    assert(dsc_stat_auth == ordinal + 5 && dsc_stat_plain == 3);
    g_nsmaps = 0;

    /* Original chained file and separately fixed-up live view. No chain at
     * live[1]; the plain rebase at live[2] has no auth even on arm64e. */
    struct {
        uint64_t words[4];
        struct dyld_chained_fixups_header header;
        uint32_t count, offsets[1];
        struct { uint32_t size; uint16_t page_size, format; uint64_t seg_off;
                 uint32_t max_pointer; uint16_t pages, starts[1]; } chain;
    } blob = {.words = {auth | (2ull << 51) | (3ull << 49) | (1ull << 48) | (0x55aaull << 32),
                        0, (1ull << 51), auth | (1ull << 49) | (0x4567ull << 32)},
              .header = {.starts_offset = sizeof blob.header}, .count = 1,
              .chain = {.size = sizeof blob.chain, .page_size = 4096, .format = DYLD_CHAINED_PTR_ARM64E_USERLAND24, .pages = 1}};
    blob.offsets[0] = (const uint8_t *)&blob.chain - (const uint8_t *)&blob.count;
    blob.chain.seg_off = base - callback;
    struct linkedit_data_command lc = {.dataoff = sizeof blob.words, .datasize = sizeof blob - sizeof blob.words};
    struct image image = {.base = callback, .file = (const uint8_t *)&blob, .file_size = sizeof blob, .chained_cmd = &lc,
                          .segs = {{.addr = base, .size = sizeof live, .prot = PROT_WRITE}}, .nsegs = 1};
    memcpy(live, blob.words, sizeof live);
    live[1] = callback;
    signs = auths = 0;
    assert(macho_chained_fixup(&image, NULL));
    run_slots(live, 4, &image);
    assert(signs == 2 && auths == 2);
    assert(auth_args[0].key == 3 && auth_args[0].disc == ((0x55aaull << 48) | (base & 0xffffffffffffull)));
    assert(auth_args[1].key == 1 && auth_args[1].disc == 0x4567);
    for (unsigned i = 0; i < signs; i++)
        assert(signed_args[i].key == auth_args[i].key && signed_args[i].disc == auth_args[i].disc);
    recording = 0;
}

void test_dlsym_pac(uint64_t mh) {
    signs = 0;
    recording = 1;
    uint64_t code = dsc_lookup(mh, "_probeCacheFunction");
    uint64_t data = dsc_lookup(mh, "__objc_empty_cache");
    assert(code && data);
    assert(dyld_dlsym((uint64_t)-5, "probeCacheFunction") == (code | TEST_TAG));
    assert(dyld_dlsym((uint64_t)-2, "probeCacheFunction") == (code | TEST_TAG));
    assert(dyld_dlsym(mh, "probeCacheFunction") == (code | TEST_TAG));
    assert(dyld_image_index_containing(code | TEST_TAG) == 0);
    assert(dyld_dlsym(mh, "_objc_empty_cache") == data && !dyld_dlsym(mh, "noSuchExport"));
    assert(signs == 3);
    for (unsigned i = 0; i < signs; i++)
        assert(signed_args[i].value == code && signed_args[i].key == 0 && signed_args[i].disc == 0);
    recording = 0;
}

void test_gles_dlsym_pac(uint64_t mh, int expect_signed) {
    signs = 0;
    recording = 1;
    uint64_t code = dsc_lookup(mh, "_probeCacheFunction");
    assert(code);
    uint64_t got = dyld_dlsym(mh, "probeCacheFunction");
    if (expect_signed) {
        assert(got == (code | TEST_TAG) && signs == 1);
        assert(signed_args[0].value == code && signed_args[0].key == 0 && signed_args[0].disc == 0);
    } else {
        assert(got == code && signs == 0);
    }
    recording = 0;
}

/* dsc_load over two slide mappings large enough for several rebase chunks
 * and threads: every slot of every rebased page, skipped pages and the
 * final protection must match a serial walk. */
void test_parallel_rebase(const char *dir) {
    enum { PAGES = 3 * REBASE_CHUNK_PAGES + 5, MAPS = 2, PS = 4096 };
    const uint64_t value_add = 0x180000000ull;
    size_t map_bytes = (size_t)PAGES * PS;
    size_t slide_bytes = (sizeof(struct slide5) + PAGES * 2 + 7) & ~7ul;
    size_t head = 2 * (size_t)g_pagesize;
    size_t data_off = head, slide_off = data_off + MAPS * map_bytes;
    size_t file_size = (slide_off + MAPS * slide_bytes + g_pagesize - 1) & ~((size_t)g_pagesize - 1);
    uint8_t *file = calloc(1, file_size);
    assert(file);
    /* Use the bottom of a large hole: dsc_load's own file mapping takes its top. */
    size_t hole = 64u << 20;
    uint8_t *space = mmap(NULL, hole, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(space != MAP_FAILED && !munmap(space, hole));
    *(uint32_t *)(file + 0x138) = 0x200;
    *(uint32_t *)(file + 0x13c) = MAPS;
    *(uint32_t *)(file + 0x1c0) = 0x400;
    *(uint32_t *)(file + 0x1c4) = 0;
    uint64_t want_plain = 0;
    for (unsigned m = 0; m < MAPS; m++) {
        struct map_slide *ms = (void *)(file + 0x200 + m * sizeof *ms);
        *ms = (struct map_slide){(uintptr_t)space + m * map_bytes, map_bytes, data_off + m * map_bytes,
                                 slide_off + m * slide_bytes, slide_bytes, 0, 3, m ? 1 : 3};
        struct slide5 *si = (void *)(file + ms->slide_off);
        *si = (struct slide5){5, PS, PAGES, 0, value_add};
        for (unsigned p = 0; p < PAGES; p++) {
            if (p % 7 == 3) { si->page_starts[p] = V5_NO_REBASE; continue; }
            unsigned first = (p % 5) * 8;
            si->page_starts[p] = (uint16_t)first;
            uint64_t *words = (void *)(file + ms->file_off + (size_t)p * PS);
            for (unsigned k = 0, off = first; k < 3; k++) {
                unsigned next = k < 2 ? 1 + (p + k) % 9 : 0;
                uint64_t target = ((uint64_t)m << 28) | ((uint64_t)p << 10) | (k << 3);
                words[off / 8] = ((uint64_t)next << 52) | ((uint64_t)(p & 0xff) << 34) | target;
                off += next * 8;
                want_plain++;
            }
        }
    }
    char path[256];
    snprintf(path, sizeof path, "%s/parallel-cache", dir);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(file, 1, file_size, f) == file_size && !fclose(f));
    g_nsmaps = 0;
    dsc_stat_plain = dsc_stat_auth = 0;
    dsc_nsamples = DSC_NSAMPLES;
    dsc_load(path);
    assert(dsc_stat_plain == want_plain && dsc_stat_auth == 0);
    for (unsigned m = 0; m < MAPS; m++) {
        const struct map_slide *ms = (const void *)(file + 0x200 + m * sizeof *ms);
        const uint64_t *live = (const void *)(uintptr_t)ms->address;
        const uint64_t *orig = (const void *)(file + ms->file_off);
        for (size_t w = 0; w < map_bytes / 8; w++) {
            uint64_t raw = orig[w], want = raw;
            unsigned p = (unsigned)(w * 8 / PS);
            unsigned first = (p % 5) * 8;
            size_t in_page = w * 8 % PS;
            if (p % 7 != 3 && raw && in_page >= first)
                want = (value_add + (raw & 0x3ffffffffull)) | (((raw >> 34) & 0xff) << 56);
            assert(live[w] == want);
        }
        /* The second mapping's initprot is read-only after the parallel rebase.
           Read the protection from /proc/self/maps rather than faulting a child
           (a deliberate write made ASan print a SEGV report). */
        {
            FILE *maps = fopen("/proc/self/maps", "r");
            char line[512], perms[8] = "";
            assert(maps);
            while (fgets(line, sizeof line, maps)) {
                unsigned long lo, hi;
                if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 &&
                    lo <= (uintptr_t)live && (uintptr_t)live < hi) break;
                perms[0] = 0;
            }
            fclose(maps);
            assert(perms[0] == 'r' && perms[1] == (m ? '-' : 'w'));
        }
    }
    assert(!unlink(path));
    free(file);
}

/* macho_fixup's TPIDRRO_EL0 patch over many pages (scanned on loader worker
 * threads): every `mrs xN, TPIDRRO_EL0` in a pure-instruction section, and
 * nothing else, becomes `mrs xN, TPIDR_EL0`, including at section edges. */
void test_tpidrro_patch(void) {
    enum { PAGES = 90 };
    size_t ps = (size_t)g_pagesize, size = PAGES * ps;
    uint8_t *base = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(base != MAP_FAILED);
    struct mach_header_64 *h = (void *)base;
    struct segment_command_64 *sc = (void *)(h + 1);
    struct section_64 *sec = (void *)(sc + 1);
    h->magic = MH_MAGIC_64;
    h->ncmds = 1;
    h->sizeofcmds = sizeof *sc + 3 * sizeof *sec;
    *sc = (struct segment_command_64){ .cmd = LC_SEGMENT_64, .cmdsize = h->sizeofcmds, .vmaddr = (uintptr_t)base,
                                       .vmsize = size, .filesize = size, .initprot = 5, .maxprot = 5, .nsects = 3 };
    /* pure text: pages 1..59 and 70..89 (ending mid-page); 60..69 data */
    sec[0] = (struct section_64){ .addr = (uintptr_t)base + ps, .size = 59 * ps, .flags = 0x80000400u };
    sec[1] = (struct section_64){ .addr = (uintptr_t)base + 60 * ps, .size = 10 * ps, .flags = 0 };
    sec[2] = (struct section_64){ .addr = (uintptr_t)base + 70 * ps, .size = 20 * ps - 64, .flags = 0x80000400u };
    uint32_t *w = (uint32_t *)(base + ps);
    size_t words = (size - ps) / 4;
    for (size_t i = 0; i < words; i++) w[i] = 0xd503201fu ^ (uint32_t)(i * 0x9e3779b1u & 0x00ff0000u); /* nop-ish */
    const struct { size_t off; uint32_t reg; int patch; } sites[] = {
        { 3 * ps + 100, 5, 1 },            /* inside the first section */
        { 60 * ps - 4, 31, 1 },            /* last word of the first section */
        { 64 * ps + 8, 2, 0 },             /* data section: untouched */
        { 70 * ps, 0, 1 },                 /* first word of the last section */
        { 90 * ps - 64 - 4, 7, 1 },        /* last word of the last section */
        { 90 * ps - 32, 9, 0 },            /* past the section end: untouched */
    };
    for (unsigned i = 0; i < sizeof sites / sizeof sites[0]; i++)
        *(uint32_t *)(base + sites[i].off) = 0xd53bd060u | sites[i].reg;
    uint8_t *copy = malloc(size);
    assert(copy);
    memcpy(copy, base, size);
    struct image img = { .base = (uintptr_t)base, .path = "tpidrro-fixture" };
    macho_fixup(&img);
    for (unsigned i = 0; i < sizeof sites / sizeof sites[0]; i++) {
        uint32_t want = (sites[i].patch ? 0xd53bd040u : 0xd53bd060u) | sites[i].reg;
        assert(*(uint32_t *)(base + sites[i].off) == want);
        *(uint32_t *)(copy + sites[i].off) = want;
    }
    assert(!memcmp(base, copy, size));
    free(copy);
    munmap(base, size);
}
