/* Swap the cache's libsystem_kernel for ours (ARCHITECTURE.md §8, §12 M2b). Orchestrator-owned.
   Every code export entry of Apple's copy becomes a jump to our symbol of the same name:
     gap >= 16: ldr x16, #8 ; br x16 ; .quad target
     gap <  16: b <veneer>  (veneer of the form above, placed in an "island" inside the dead original
                __text, always within the ±128 MiB reach of b).
   Data exports stay in the cache (other images already point at them). */
#include "dsc.h"
#include "lsk.h"
#include "macho.h"
#include "rt.h"
#include "sigsys.h"
#include "sys.h"

extern uint64_t g_pagesize;
#define MAX_EXPORTS 4096
struct exp { uint64_t addr, flags; uint32_t name; };
static struct exp *g_exp;
static char *g_names;
static uint32_t g_nexp, g_names_used;
#define NAMES_SIZE (256 * 1024)

static uint64_t uleb(const uint8_t **p) {
    uint64_t v = 0; unsigned s = 0; uint8_t b;
    do { b = *(*p)++; v |= (uint64_t)(b & 0x7f) << s; s += 7; } while (b & 0x80);
    return v;
}

/* DFS over the export trie collecting (name, address, flags). */
static void walk(uint64_t mh, const uint8_t *trie, const uint8_t *node, char *buf, size_t len, int depth) {
    if (depth > 128) die("export trie too deep");
    const uint8_t *p = node;
    uint64_t tsize = uleb(&p);
    const uint8_t *children = p + tsize;
    if (tsize) {
        uint64_t flags = uleb(&p);
        uint64_t addr = 0;
        if (!(flags & 0x08)) {                       /* skip re-exports */
            if (flags & 0x10) addr = mh + uleb(&p);
            else { uint64_t v = uleb(&p); addr = (flags & 3) == 2 ? v : mh + v; }
            if (g_nexp == MAX_EXPORTS || g_names_used + len + 1 > NAMES_SIZE) die("too many exports");
            g_exp[g_nexp] = (struct exp){ addr, flags, g_names_used };
            memcpy(g_names + g_names_used, buf, len);
            g_names[g_names_used + len] = 0;
            g_names_used += len + 1;
            g_nexp++;
        }
    }
    p = children;
    uint8_t n = *p++;
    for (uint8_t i = 0; i < n; i++) {
        const char *edge = (const char *)p;
        size_t el = strlen(edge);
        p += el + 1;
        uint64_t off = uleb(&p);
        if (len + el >= 1024) die("export name too long");
        memcpy(buf + len, edge, el);
        walk(mh, trie, trie + off, buf, len + el, depth + 1);
    }
}

static const struct section_64 *find_text(uint64_t mh, const uint8_t **trie, uint32_t *trie_size) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    const struct section_64 *text = 0;
    uint64_t le = 0;
    uint32_t off = 0, size = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct load_command *lc = (const void *)cp;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sc = (const void *)lc;
            if (!strcmp(sc->segname, "__LINKEDIT")) le = sc->vmaddr - sc->fileoff;
            const struct section_64 *s = (const void *)(sc + 1);
            for (uint32_t k = 0; k < sc->nsects; k++)
                if (!strcmp(s[k].segname, "__TEXT") && !strncmp(s[k].sectname, "__text", 16)) text = &s[k];
        } else if (lc->cmd == (0x33 | LC_REQ_DYLD)) {
            off = ((const struct linkedit_data_command *)lc)->dataoff;
            size = ((const struct linkedit_data_command *)lc)->datasize;
        } else if ((lc->cmd == LC_DYLD_INFO || lc->cmd == LC_DYLD_INFO_ONLY) && !size) {
            off = ((const struct dyld_info_command *)lc)->export_off;
            size = ((const struct dyld_info_command *)lc)->export_size;
        }
    }
    if (!text || !size) die("libsystem_kernel: no __text or export trie");
    *trie = (const uint8_t *)(le + off);
    *trie_size = size;
    return text;
}

/* Equal-address aliases are patched using the first trie entry. Name offsets
   increase in traversal order, so this tie-break preserves that choice. */
static int exp_less(struct exp a, struct exp b) {
    return a.addr < b.addr || (a.addr == b.addr && a.name < b.name);
}

static void sift_exp(uint32_t root, uint32_t count, struct exp entry) {
    while (root < count / 2) {
        uint32_t child = 2 * root + 1;
        if (child + 1 < count && exp_less(g_exp[child], g_exp[child + 1])) child++;
        if (!exp_less(entry, g_exp[child])) break;
        g_exp[root] = g_exp[child];
        root = child;
    }
    g_exp[root] = entry;
}

static void sort_exp(void) {
    for (uint32_t i = g_nexp / 2; i > 0; i--) sift_exp(i - 1, g_nexp, g_exp[i - 1]);
    for (uint32_t n = g_nexp; n > 1; n--) {
        struct exp tail = g_exp[n - 1];
        g_exp[n - 1] = g_exp[0];
        sift_exp(0, n - 1, tail);
    }
}

static void put_abs_jump(uint32_t *at, uint64_t target) {
    at[0] = 0x58000050;            /* ldr x16, #8 */
    at[1] = 0xd61f0200;            /* br x16 */
    memcpy(at + 2, &target, sizeof target); /* __text entries need only 4-byte alignment */
}

/* IOConnectTrap0..6 zero their unused registers and tail-call this single
   12-byte IOKit export. Keep all seven wrappers and the next function intact.
   An aligned literal in our existing cache LSK island is within ADRP reach
   even when the replacement dylib itself is more than 4 GiB away. */
static void patch_iokit_trap(uint64_t our_mh, uint64_t island, uint64_t island_end) {
    uint64_t target = dsc_lookup(our_mh, "_lsk_iokit_user_client_trap");
    if (!target) return; /* older replacement dylib */
    sigsys_set_iokit_trap((iokit_trap_fn)target);
    uint64_t iokit = dsc_image("/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit");
    if (!iokit) return;
    uint64_t pc = dsc_lookup(iokit, "_iokit_user_client_trap");
    static const uint32_t mach_trap[] = {0x92800c70, 0xd4001001, 0xd65f03c0}; /* mov x16,#-100; svc #0x80; ret */
    if (!pc || memcmp((void *)pc, mach_trap, sizeof mach_trap)) die("unexpected IOKit user client trap");
    uint64_t literal = (island + 7) & ~UINT64_C(7);
    if (literal + 8 > island_end) die("lsk: no space for IOKit trap literal");
    int64_t pages = (int64_t)(literal >> 12) - (int64_t)(pc >> 12); /* ADRP always uses 4 KiB */
    if (pages < -(1 << 20) || pages >= (1 << 20)) die("lsk: IOKit trap literal out of ADRP range");
    *(uint64_t *)literal = target;

    uint64_t lo = pc & ~(g_pagesize - 1), hi = (pc + sizeof mach_trap + g_pagesize - 1) & ~(g_pagesize - 1);
    text_make_writable(lo, hi);
    uint32_t *code = (uint32_t *)pc, imm = (uint32_t)pages & 0x1fffff;
    code[0] = 0x90000010 | ((imm & 3) << 29) | ((imm >> 2) << 5); /* adrp x16, literal@page */
    code[1] = 0xf9400210 | (((literal & 0xfff) / 8) << 10);        /* ldr x16, [x16, #pageoff] */
    code[2] = 0xd61f0200;                                           /* br x16 */
    text_seal(lo, hi);
    LOG("IOKit: user client trap 0x%lx via 0x%lx -> 0x%lx\n", pc, literal, target);
}

/* Apple's 23G90 libsystem_platform __platform_bzero / __platform_memset use a
   hardcoded 64-byte DC ZVA loop for length >= 32 KiB (0x8000), assuming Apple
   Silicon's DCZID_EL0 (DZP=0, BS=4 -> 64 B). QEMU aarch64 -cpu max sets
   dcz_blocksize=7 (512 B), so each DC ZVA zeroes a 512-byte aligned block and
   clobbers adjacent heap metadata (such as caulk's consolidating_free_map
   NodePrefix on 32 KiB AudioBufferList allocations during AudioUnitInitialize).
   When DCZID_EL0 reports DZP=1 or BS != 4, redirect the DC ZVA entry into the
   adjacent 64-byte STNP loop (__platform_memset + 0x28). No-op on 64 B CPUs. */
static uint64_t read_dczid_el0(void) {
#if defined(__aarch64__) && !defined(IOSWINE_LOADER_HOST_TEST)
    uint64_t v = 0;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(v));
    return v;
#else
    extern uint64_t loader_test_dczid_el0(void) __attribute__((weak));
    return loader_test_dczid_el0 ? loader_test_dczid_el0() : 4u;
#endif
}

int lsk_patch_platform_zva_region(uint64_t bzero_addr, uint64_t memset_addr,
                                  uint64_t dczid, int seal_pages) {
    /* DCZID_EL0[4] = DZP (1 = prohibited), [3:0] = BS (block size = 4 << BS).
       Apple's hardcoded 64-byte stride is safe iff DZP == 0 && BS == 4. */
    if ((dczid & 0x1fu) == 4u) return 0;
    if (!bzero_addr || !memset_addr || (bzero_addr & 3u) || (memset_addr & 3u)) return -1;

    uint64_t zva_entry = bzero_addr + 0x20u;
    uint64_t zva_insn_addr = bzero_addr + 0x40u;
    uint64_t memset_cbz_addr = memset_addr + 0x24u;
    uint64_t stnp_entry = memset_addr + 0x28u;

    int64_t branch_delta = (int64_t)stnp_entry - (int64_t)zva_entry;
    int64_t cbz_delta = (int64_t)zva_entry - (int64_t)memset_cbz_addr;
    if ((branch_delta & 3) || branch_delta < -(1LL << 27) || branch_delta >= (1LL << 27)) return -1;
    if ((cbz_delta & 3) || cbz_delta < -(1LL << 20) || cbz_delta >= (1LL << 20)) return -1;

    uint32_t branch_to_stnp = 0x14000000u | ((uint32_t)(branch_delta >> 2) & 0x03ffffffu);
    uint32_t expect_cbz = 0xb4000001u | (((uint32_t)(cbz_delta >> 2) & 0x7ffffu) << 5);
    const uint32_t nop_insn = 0xd503201fu;

    uint32_t *bz = (uint32_t *)bzero_addr;
    uint32_t *ms = (uint32_t *)memset_addr;

    /* Idempotent if already patched. */
    if (bz[0x20u / 4u] == branch_to_stnp && ms[0x24u / 4u] == nop_insn) return 1;

    /* Verify exact 23G90 __platform_bzero / __platform_memset layout:
       bzero+0x18:  cmp  x2, #0x8, lsl #12  (0xf140205f)
       bzero+0x20:  stnp q0, q0, [x0]       (0xac000000)
       bzero+0x40:  dc   zva, x3            (0xd50b7423)
       memset+0x1c: cmp  x2, #0x8, lsl #12  (0xf140205f)
       memset+0x24: cbz  x1, bzero+0x20     (expect_cbz)
       memset+0x28: stnp q0, q0, [x0]       (0xac000000) */
    if (bz[0x18u / 4u] != 0xf140205fu ||
        bz[0x20u / 4u] != 0xac000000u ||
        *(const uint32_t *)zva_insn_addr != 0xd50b7423u ||
        ms[0x1cu / 4u] != 0xf140205fu ||
        ms[0x24u / 4u] != expect_cbz ||
        ms[0x28u / 4u] != 0xac000000u) {
        return -1;
    }

    uint64_t lo = zva_entry < memset_cbz_addr ? zva_entry : memset_cbz_addr;
    uint64_t hi = (zva_entry > memset_cbz_addr ? zva_entry : memset_cbz_addr) + 4u;
    if (seal_pages) {
        lo &= ~(g_pagesize - 1u);
        hi = (hi + g_pagesize - 1u) & ~(g_pagesize - 1u);
        text_make_writable(lo, hi);
    }
    *(uint32_t *)zva_entry = branch_to_stnp;
    *(uint32_t *)memset_cbz_addr = nop_insn;
    if (seal_pages) {
        text_seal(lo, hi);
    }
    return 1;
}

static void patch_platform_zva(void) {
    uint64_t dczid = read_dczid_el0();
    if ((dczid & 0x1fu) == 4u) return;
    uint64_t plat = dsc_image("/usr/lib/system/libsystem_platform.dylib");
    if (!plat) return;
    uint64_t bz = dsc_lookup(plat, "__platform_bzero");
    uint64_t ms = dsc_lookup(plat, "__platform_memset");
    if (!bz || !ms) return;
    int rc = lsk_patch_platform_zva_region(bz, ms, dczid, 1);
    if (rc < 0) {
        LOG("platform: DCZID_EL0=0x%lx but __platform_bzero/memset layout unrecognized; skipped\n", dczid);
        return;
    }
    uint64_t bs = (dczid & 0x10u) ? 0u : (4ull << (dczid & 0xfu));
    LOG("platform: DCZID_EL0=0x%lx (zva=%luB), bypassed 64B DC ZVA at 0x%lx/0x%lx -> 0x%lx\n",
        dczid, bs, bz + 0x20u, ms + 0x24u, ms + 0x28u);
}

void lsk_swap(uint64_t our_mh, uint64_t *out_patched) {
    uint64_t lsk = dsc_image("/usr/lib/system/libsystem_kernel.dylib");
    if (!lsk) die("cache has no libsystem_kernel");
    size_t scratch_bytes = MAX_EXPORTS * sizeof *g_exp + NAMES_SIZE;
    g_exp = sys_mmap(0, scratch_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED_P(g_exp)) die("lsk mmap");
    g_names = (char *)(g_exp + MAX_EXPORTS);
    const uint8_t *trie;
    uint32_t trie_size;
    const struct section_64 *text = find_text(lsk, &trie, &trie_size);
    char buf[1024];
    walk(lsk, trie, trie, buf, 0, 0);
    sort_exp();
    struct dsc_exports replacements = dsc_read_exports(our_mh);
    uint64_t tlo = text->addr, thi = text->addr + text->size;

    /* island: tail of the export with the largest gap */
    uint64_t best = 0, best_gap = 0;
    for (uint32_t i = 0; i < g_nexp; i++) {
        uint64_t a = g_exp[i].addr;
        if (a < tlo || a >= thi) continue;
        uint64_t nx = i + 1 < g_nexp ? g_exp[i + 1].addr : thi;
        if (nx - a > best_gap) { best_gap = nx - a; best = a; }
    }
    uint64_t island = best + 16, island_end = best + best_gap;

    uint64_t plo = tlo & ~(g_pagesize - 1), phi = (thi + g_pagesize - 1) & ~(g_pagesize - 1);
    text_make_writable(plo, phi);
    uint64_t patched = 0, missing = 0, data = 0, veneers = 0;
    for (uint32_t i = 0; i < g_nexp; i++) {
        uint64_t a = g_exp[i].addr;
        const char *name = g_names + g_exp[i].name;
        if (a < tlo || a >= thi) { data++; continue; }
        if (i && g_exp[i - 1].addr == a) continue;                 /* alias already patched */
        uint64_t target = dsc_lookup_prepared(our_mh, &replacements, name);
        if (!target) { missing++; LOG("lsk: no replacement for %s\n", name); continue; }
        uint64_t nx = thi;
        for (uint32_t j = i + 1; j < g_nexp; j++) if (g_exp[j].addr > a) { nx = g_exp[j].addr; break; }
        if (nx - a >= 16 || a == best) {
            put_abs_jump((uint32_t *)a, target);
        } else {
            if (island + 16 > island_end) die("lsk: trampoline island full");
            put_abs_jump((uint32_t *)island, target);
            int64_t d = (int64_t)(island - a);
            *(uint32_t *)a = 0x14000000 | ((uint32_t)(d >> 2) & 0x03ffffff);   /* b island */
            island += 16;
            veneers++;
        }
        patched++;
    }
    patch_iokit_trap(our_mh, island, island_end);
    text_seal(plo, phi);
    patch_platform_zva();
    LOG("lsk: %u exports, %lu code patched (%lu via island), %lu data kept, %lu without replacement\n",
        g_nexp, patched, veneers, data, missing);
    if (missing) die("lsk: %lu code exports have no replacement in our dylib", missing);

    /* Data exports stay in the cache. Our dylib reaches them through pointer variables named
       iosw_ref_<name without leading underscore> (Mach-O: _iosw_ref_...), filled here. */
    uint64_t refs = 0;
    for (uint32_t i = 0; i < g_nexp; i++) {
        uint64_t a = g_exp[i].addr;
        if (a >= tlo && a < thi) continue;
        const char *name = g_names + g_exp[i].name;
        char rn[300];
        size_t l = strlen(name);
        if (l > 280) continue;
        memcpy(rn, "_iosw_ref_", 10);
        memcpy(rn + 10, name + 1, l);           /* drop the leading '_' of the C symbol */
        uint64_t ref = dsc_lookup_prepared(our_mh, &replacements, rn);
        if (ref) { *(uint64_t *)ref = a; refs++; }
        LOG("lsk: data export %s @0x%lx%s\n", name, a, ref ? " (ref bound)" : "");
    }
    LOG("lsk: %lu data refs bound\n", refs);
    /* No installed trampoline or bound data reference points into the export
       walk's scratch storage. Release its dirty pages before guest handoff. */
    if (sys2(SYS_munmap, g_exp, scratch_bytes) < 0) die("lsk scratch munmap");
    g_exp = NULL;
    g_names = NULL;
    g_nexp = g_names_used = 0;
    if (out_patched) *out_patched = patched;
}

static int vt_insn_is_pc_rel(uint32_t insn) {
    if ((insn & 0x1f000000u) == 0x10000000u) return 1; /* ADR / ADRP */
    if ((insn & 0x7c000000u) == 0x14000000u) return 1; /* B / BL */
    if ((insn & 0xff000010u) == 0x54000000u) return 1; /* B.cond */
    if ((insn & 0x7e000000u) == 0x34000000u) return 1; /* CBZ / CBNZ */
    if ((insn & 0x7e000000u) == 0x36000000u) return 1; /* TBZ / TBNZ */
    if ((insn & 0x3b000000u) == 0x18000000u) return 1; /* LDR literal */
    return 0;
}

static void lsk_patch_mediatoolbox_local(void);

void lsk_patch_videotoolbox(uint64_t our_mh) {
    static const struct {
        const char *vt_sym;
        const char *hook_sym;
        int skip_leading_cbz_x0;
    } specs[] = {
        { "_VTDecompressionSessionCreateWithOptions",
          "_vt_vdec_hook_CreateWithOptions", 0 },
        { "_VTDecompressionSessionDecodeFrameWithOptions",
          "_vt_vdec_hook_DecodeFrameWithOptions", 0 },
        { "_VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler",
          "_vt_vdec_hook_DecodeFrameWithOptionsAndOutputHandler", 0 },
        { "_VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler",
          "_vt_vdec_hook_DecodeFrameWithOptionsAndMultiImageCapableOutputHandler", 0 },
        { "_VTDecompressionSessionWaitForAsynchronousFrames",
          "_vt_vdec_hook_WaitForAsynchronousFrames", 0 },
        { "_VTDecompressionSessionFinishDelayedFrames",
          "_vt_vdec_hook_FinishDelayedFrames", 0 },
        { "_VTDecompressionSessionCanAcceptFormatDescription",
          "_vt_vdec_hook_CanAcceptFormatDescription", 0 },
        { "_VTDecompressionSessionInvalidate",
          "_vt_vdec_hook_Invalidate", 1 },
        { "_VTSessionSetProperty",
          "_vt_vdec_hook_VTSessionSetProperty", 0 },
        { "_VTSessionCopyProperty",
          "_vt_vdec_hook_VTSessionCopyProperty", 0 },
        { "_VTIsHardwareDecodeSupported",
          "_vt_vdec_hook_VTIsHardwareDecodeSupported", 0 },
    };
    const unsigned n = (unsigned)(sizeof(specs) / sizeof(specs[0]));
    uint64_t vt = dsc_image("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox");
    if (!vt) return;
    struct dsc_exports our_exp = dsc_read_exports(our_mh);
    uint64_t orig_tbl_addr = dsc_lookup_prepared(our_mh, &our_exp, "_iosw_vt_orig_table");
    if (!orig_tbl_addr) return; /* older libsystem_kernel without vt_vdec hooks */
    uint64_t *orig_tbl = (uint64_t *)orig_tbl_addr;

    struct dsc_exports vt_exp = dsc_read_exports(vt);
    uint64_t patch_addr[16];
    uint64_t hook_addr[16];
    uint64_t pages[32];
    unsigned npages = 0, npatched = 0;

    for (unsigned i = 0; i < n; i++) {
        patch_addr[i] = 0;
        hook_addr[i] = 0;
        uint64_t va = dsc_lookup_prepared(vt, &vt_exp, specs[i].vt_sym);
        uint64_t hk = dsc_lookup_prepared(our_mh, &our_exp, specs[i].hook_sym);
        if (!va || !hk) {
            LOG("vt: skip %s (va=0x%lx hk=0x%lx)\n", specs[i].vt_sym, va, hk);
            continue;
        }
        if (specs[i].skip_leading_cbz_x0) {
            uint32_t first = *(const uint32_t *)va;
            if ((first & 0xff00001fu) == 0xb4000000u) va += 4;
        }
        int bad = 0;
        for (unsigned k = 0; k < 4; k++) {
            if (vt_insn_is_pc_rel(((const uint32_t *)va)[k])) { bad = 1; break; }
        }
        if (bad) {
            LOG("vt: skip %s @0x%lx (pc-relative prologue)\n", specs[i].vt_sym, va);
            continue;
        }
        patch_addr[i] = va;
        hook_addr[i] = hk;
        uint64_t p0 = va & ~(g_pagesize - 1);
        uint64_t p1 = (va + 15) & ~(g_pagesize - 1);
        uint64_t cand[2] = { p0, p1 };
        for (unsigned c = 0; c < 2; c++) {
            int seen = 0;
            for (unsigned j = 0; j < npages; j++) if (pages[j] == cand[c]) { seen = 1; break; }
            if (!seen && npages < 32) pages[npages++] = cand[c];
        }
        npatched++;
    }
    if (!npatched) return;

    uint8_t *tramp = sys_mmap(0, g_pagesize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED_P(tramp)) die("vt trampoline mmap");
    for (unsigned i = 0; i < n; i++) {
        if (!patch_addr[i]) continue;
        uint32_t *slot = (uint32_t *)(tramp + (size_t)i * 32u);
        memcpy(slot, (const void *)patch_addr[i], 16);
        put_abs_jump(slot + 4, patch_addr[i] + 16);
        orig_tbl[i] = (uint64_t)slot;
    }
    text_seal((uint64_t)tramp, (uint64_t)tramp + g_pagesize);

    for (unsigned j = 0; j < npages; j++) text_make_writable(pages[j], pages[j] + g_pagesize);
    for (unsigned i = 0; i < n; i++) {
        if (!patch_addr[i]) continue;
        put_abs_jump((uint32_t *)patch_addr[i], hook_addr[i]);
    }
    for (unsigned j = 0; j < npages; j++) text_seal(pages[j], pages[j] + g_pagesize);
    ldprintf(2, "[vt-vdec] patched %u/%u VideoToolbox entry points\n", npatched, n);
    lsk_patch_mediatoolbox_local();
}

/* Route MediaToolbox AVSampleBufferDisplayLayer / RenderSynchronizer / AudioRenderer
   creators to their in-process local implementations instead of mediaplaybackd XPC. */
static void lsk_patch_mediatoolbox_local(void) {
    static const struct {
        const char *remote_sym;
        const char *local_sym;
    } pairs[] = {
        { "_FigVideoQueueCreateRemoteWithOptions",
          "_FigVideoQueueCreateLocalWithOptions" },
        { "_FigSampleBufferRenderSynchronizerCreateRemoteWithOptions",
          "_FigSampleBufferRenderSynchronizerCreateWithOptions" },
        { "_FigSampleBufferAudioRendererCreateRemoteWithOptions",
          "_FigSampleBufferAudioRendererCreateWithOptions" },
    };
    const unsigned n = (unsigned)(sizeof(pairs) / sizeof(pairs[0]));
    uint64_t mt = dsc_image("/System/Library/Frameworks/MediaToolbox.framework/MediaToolbox");
    if (!mt) return;
    struct dsc_exports mt_exp = dsc_read_exports(mt);
    uint64_t rva[4], lva[4], pages[8];
    unsigned npages = 0, npatched = 0;

    for (unsigned i = 0; i < n; i++) {
        rva[i] = dsc_lookup_prepared(mt, &mt_exp, pairs[i].remote_sym);
        lva[i] = dsc_lookup_prepared(mt, &mt_exp, pairs[i].local_sym);
        if (!rva[i] || !lva[i]) {
            LOG("mt: skip %s (r=0x%lx l=0x%lx)\n", pairs[i].remote_sym, rva[i], lva[i]);
            rva[i] = 0;
            continue;
        }
        uint64_t p0 = rva[i] & ~(g_pagesize - 1);
        uint64_t p1 = (rva[i] + 15) & ~(g_pagesize - 1);
        uint64_t cand[2] = { p0, p1 };
        for (unsigned c = 0; c < 2; c++) {
            int seen = 0;
            for (unsigned j = 0; j < npages; j++) if (pages[j] == cand[c]) { seen = 1; break; }
            if (!seen && npages < 8) pages[npages++] = cand[c];
        }
        npatched++;
    }
    if (!npatched) return;
    for (unsigned j = 0; j < npages; j++) text_make_writable(pages[j], pages[j] + g_pagesize);
    for (unsigned i = 0; i < n; i++) {
        if (!rva[i]) continue;
        put_abs_jump((uint32_t *)rva[i], lva[i]);
    }
    for (unsigned j = 0; j < npages; j++) text_seal(pages[j], pages[j] + g_pagesize);
    ldprintf(2, "[vt-vdec] routed %u/%u MediaToolbox FigSampleBuffer/VideoQueue creators in-process\n",
             npatched, n);
}
