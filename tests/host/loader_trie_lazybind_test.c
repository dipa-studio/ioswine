/* Export tries with empty ("") child edges (MobileVLCKit) and lazy binds that
 * stay unresolved (Mpv.framework built with -undefined dynamic_lookup).
 * Optional argument: path to a real Mach-O whose every export is looked up. */
#include <assert.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "../../loader/dsc.c"
#include "../../loader/macho.c"

int rt_log_enabled;
uint64_t g_pagesize = 4096;
void rt_boot_stage(const char *stage) { (void)stage; }
int ldprintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = vdprintf(fd, fmt, ap);
    va_end(ap);
    return rc;
}
static jmp_buf g_die_jmp;
static int g_die_armed;
void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "die: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    if (g_die_armed) longjmp(g_die_jmp, 1);
    abort();
}

/* ---------- trie builder ---------- */
static uint8_t T[256];
static size_t tn;
static void b(uint8_t v) { T[tn++] = v; }
static void str(const char *s) { do b((uint8_t)*s); while (*s++); }

static int find(const char *sym, uint64_t *out) {
    return trie_lookup(0x100000000ull, T, (uint32_t)tn, sym, 0, out);
}

static void test_empty_edge(void) {
    /* root(0): 1 child "_OBJC_CLASS_$_VLCAudioEqualizer" -> N
     * N: tsize 0, children "Preset" -> P, "Band" -> B, "" -> E (the MobileVLCKit layout)
     * P/B/E: terminal, flags 0, offset */
    tn = 0;
    b(0); b(1); str("_OBJC_CLASS_$_VLCAudioEqualizer"); size_t r0 = tn; b(0);
    size_t n = tn; T[r0] = (uint8_t)n;
    b(0); b(3);
    str("Preset"); size_t cp = tn; b(0);
    str("Band");   size_t cb = tn; b(0);
    str("");       size_t ce = tn; b(0);
    T[cp] = (uint8_t)tn; b(2); b(0); b(0x10); b(0);
    T[cb] = (uint8_t)tn; b(2); b(0); b(0x20); b(0);
    T[ce] = (uint8_t)tn; b(2); b(0); b(0x30); b(0);
    uint64_t a = 0;
    assert(find("_OBJC_CLASS_$_VLCAudioEqualizer", &a) && a == 0x100000030ull);
    assert(find("_OBJC_CLASS_$_VLCAudioEqualizerPreset", &a) && a == 0x100000010ull);
    assert(find("_OBJC_CLASS_$_VLCAudioEqualizerBand", &a) && a == 0x100000020ull);
    assert(!find("_OBJC_CLASS_$_VLCAudioEqualizerX", &a));
    assert(!find("_OBJC_CLASS_$_VLCAudio", &a));
    printf("empty-edge trie: 3/3 found\n");
}

static void test_cycle(void) {
    /* root: tsize 0, children "" -> root (self loop), "x" -> root */
    tn = 0;
    b(0); b(2); str(""); b(0); str("x"); b(0);
    uint64_t a = 0;
    assert(!find("", &a));
    assert(!find("_foo", &a));
    assert(!find("xxxx", &a));
    printf("cyclic empty-edge trie rejected\n");
}

/* ---------- lazy bind ---------- */
static int fake_checked(const struct image *img, int ord, const char *sym, int weak, uint64_t *out) {
    (void)img; (void)ord; (void)sym;
    *out = 0;
    if (!weak && !macho_binding_lazy) die("symbol %s not found (ordinal %d)", sym, ord);
    return 0;
}

static int run_bind(int kind, uint64_t *slot) {
    static const uint8_t ops[] = { 0x70, 0x00, 0x3e, 0x40, '_', 'a', 's', 's', '_', 'a', 'l', 'l', 'o', 'c',
                                   '_', 'e', 'v', 'e', 'n', 't', 0, 0x90, 0x00 };
    struct image img = { .path = "Mpv.framework/Mpv", .nsegs = 1 };
    img.segs[0].addr = (uint64_t)(uintptr_t)slot;
    img.segs[0].size = sizeof *slot;
    img.segs[0].prot = PROT_READ | PROT_WRITE;
    g_die_armed = 1;
    if (setjmp(g_die_jmp)) { g_die_armed = 0; macho_binding_lazy = 0; return 0; }
    apply_bind_opcodes(&img, ops, ops + sizeof ops, kind, resolve_bind_checked, 1);
    g_die_armed = 0;
    return 1;
}

static void test_lazy(void) {
    macho_bind_resolver_checked = fake_checked;
    uint64_t slot = 0;
    assert(run_bind(1, &slot));
    assert(slot == (uint64_t)(uintptr_t)macho_missing_lazy_symbol);
    assert(!macho_binding_lazy);
    slot = 0;
    assert(!run_bind(0, &slot));
    printf("lazy ordinal -2 -> trap stub; eager strong bind still fatal\n");
}

/* ---------- real binary: enumerate every export and look it up ---------- */
static const uint8_t *g_rt;
static uint32_t g_rts;
static unsigned g_total, g_fail, g_visits, g_reexp;
static void walk(uint32_t off, char *name, size_t len, int depth) {
    if (depth > 128 || ++g_visits > 10000000) return;
    const uint8_t *p = g_rt + off, *end = g_rt + g_rts;
    uint64_t ts, nc;
    if (!export_uleb(&p, end, &ts)) return;
    if (ts) {
        name[len] = 0;
        uint64_t a;
        g_total++;
        if (*p & 0x08) g_reexp++;   /* re-exports resolve through other images */
        else if (!trie_lookup(0x100000000ull, g_rt, g_rts, name, 0, &a)) {
            if (g_fail++ < 10) fprintf(stderr, "lookup failed: %s\n", name);
        }
    }
    p += ts;
    nc = *p++;
    for (uint64_t i = 0; i < nc; i++) {
        const char *e = (const char *)p;
        size_t el = strlen(e);
        p += el + 1;
        uint64_t child;
        if (!export_uleb(&p, end, &child)) return;
        if (len + el >= 4095) continue;
        memcpy(name + len, e, el);
        walk((uint32_t)child, name, len + el, depth + 1);
    }
}

static void test_real(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("real: %s missing, skipped\n", path); return; }
    struct stat st;
    fstat(fd, &st);
    const uint8_t *f = mmap(0, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    assert(f != MAP_FAILED);
    struct macho_slice sl;
    assert(macho_select_slice(f, (uint64_t)st.st_size, &sl) == MACHO_SLICE_OK);
    const uint8_t *m = f + sl.offset;
    const struct mach_header_64 *h = (const void *)m;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct load_command *lc = (const void *)cp;
        if (lc->cmd == LC_DYLD_EXPORTS_TRIE) {
            const struct linkedit_data_command *l = (const void *)lc;
            g_rt = m + l->dataoff; g_rts = l->datasize;
        } else if (lc->cmd == LC_DYLD_INFO || lc->cmd == LC_DYLD_INFO_ONLY) {
            const struct dyld_info_command *d = (const void *)lc;
            if (d->export_size) { g_rt = m + d->export_off; g_rts = d->export_size; }
        }
    }
    assert(g_rt);
    static char name[4096];
    walk(0, name, 0, 0);
    printf("real %s: %u exports (%u re-exports), %u lookup failures\n", path, g_total, g_reexp, g_fail);
    if (strstr(path, "MobileVLCKit")) {
        uint64_t a;
        assert(trie_lookup(0x100000000ull, g_rt, g_rts, "_OBJC_CLASS_$_VLCAudioEqualizer", 0, &a));
        printf("real: _OBJC_CLASS_$_VLCAudioEqualizer at +0x%llx\n", (unsigned long long)(a - 0x100000000ull));
    }
    assert(!g_fail);
}

int main(int argc, char **argv) {
    test_empty_edge();
    test_cycle();
    test_lazy();
    for (int i = 1; i < argc; i++) { g_rt = 0; g_total = g_fail = g_visits = g_reexp = 0; test_real(argv[i]); }
    return 0;
}
