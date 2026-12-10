/* dyld shared cache loader (ARCHITECTURE.md §8, §12). Orchestrator-owned.
   Eagerly process live v5 chains. In a prepare-dsc view plain slots are already
   file-backed; the remaining chains still require per-process PAC signing. */
#include "dsc.h"
#include "macho.h"
#include "rt.h"
#include "sys.h"
#ifdef IOSWINE_LOADER_HOST_TEST
#include <pthread.h>
/* Small standalone cache fixtures don't all link the loader timing runtime. */
extern void rt_boot_stage(const char *) __attribute__((weak));
#define cache_stage(name) do { if (rt_boot_stage) rt_boot_stage(name); } while (0)
#else
#define cache_stage(name) rt_boot_stage(name)
#endif

extern uint64_t g_pagesize;
uint64_t dsc_stat_plain, dsc_stat_auth;
struct dsc_auth_sample dsc_samples[DSC_NSAMPLES];
int dsc_nsamples;

/* dyld_cache_header offsets (verified against 23G90) */
#define H_MAPPING_OFF        0x10
#define H_MAPPING_CNT        0x14
#define H_SR_START           0xe0
#define H_DYLIBS_TRIE_ADDR   0x108
#define H_DYLIBS_TRIE_SIZE   0x110
#define H_MAPSLIDE_OFF       0x138
#define H_MAPSLIDE_CNT       0x13c
#define H_SUBCACHE_OFF       0x188
#define H_SUBCACHE_CNT       0x18c
#define H_IMAGES_OFF         0x1c0
#define H_IMAGES_CNT         0x1c4

struct map_slide { uint64_t address, size, file_off, slide_off, slide_size, flags; uint32_t maxprot, initprot; };
struct subcache_entry { uint8_t uuid[16]; uint64_t vm_off; char suffix[32]; };
struct image_info { uint64_t address, mtime, inode; uint32_t path_off, pad; };
/* In 23G90 the next slide record can follow an odd count of uint16_t page starts. */
struct __attribute__((packed)) slide5 { uint32_t version, page_size, page_starts_count, pad; uint64_t value_add; uint16_t page_starts[]; };
#define V5_NO_REBASE 0xffff

#define LC_ID_DYLIB            0xd
struct dylib_command { uint32_t cmd, cmdsize, name_off, timestamp, cur, compat; };

static const uint8_t *g_hdr;     /* main cache header, read-only file mapping */
/* slide-info mappings kept for dsc_auth_meta() (subcache files stay mapped read-only) */
#define MAX_SLIDE_MAPS 512
static struct { uint64_t address, size; const struct slide5 *si; const uint8_t *orig; } g_smaps[MAX_SLIDE_MAPS];
static int g_nsmaps;
/* Kept separate from the long-lived auth metadata. Only the mapping thread
   fills this table; workers start after all MAP_FIXED_NOREPLACE calls finish. */
static struct rebase_job { const uint8_t *file; const struct map_slide *map; int prot; } jobs[MAX_SLIDE_MAPS];
static uint64_t g_hdr_size;
static const struct image_info *g_images;
static uint32_t g_image_count;
static uint32_t *g_name_slots;   /* image index + 1; zero is an empty slot */
static uint32_t *g_address_slots;
static size_t g_name_mask;
static const uint8_t *g_path_trie;
static uint32_t g_path_trie_size;

static int load_header(const char *path, const uint8_t **out, uint64_t *size, long *fdout) {
    long fd = sys4(SYS_openat, AT_FDCWD, path, O_RDONLY, 0);
    if (fd < 0) return (int)fd;
    uint8_t st[128];
    sys2(SYS_fstat, fd, st);
    *size = *(uint64_t *)(st + 48);
    void *m = sys_mmap(0, *size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (MAP_FAILED_P(m)) die("mmap %s", path);
    *out = m;
    *fdout = fd;
    return 0;
}

static inline __attribute__((always_inline)) void rebase_v5(const uint8_t *file, const struct map_slide *m,
                                                            uint32_t first_page, uint32_t end_page,
                                                            int collect_samples, uint64_t *auth_count, uint64_t *plain_count) {
    const struct slide5 *si = (const void *)(file + m->slide_off);
    if (si->version != 5) die("slide info version %u (want 5) at 0x%lx", si->version, m->address);
    const uint32_t page_size = si->page_size;
    const uint32_t page_count = end_page < si->page_starts_count ? end_page : si->page_starts_count;
    const uint64_t base = m->address, value_add = si->value_add;
    uint64_t auth = *auth_count, plain = 0;
    uint64_t next_sample = dsc_nsamples < DSC_NSAMPLES ? (uint64_t)dsc_nsamples * 100003 : UINT64_MAX;
    for (uint32_t p = first_page; p < page_count; p++) {
        uint16_t start = si->page_starts[p];
        if (start == V5_NO_REBASE) continue;
        if (start > page_size - sizeof(uint64_t)) die("slide start leaves page");
        uint8_t *page = (uint8_t *)(base + (uint64_t)p * page_size);
        uint64_t off = start;
        for (;;) {
            uint64_t *loc = (uint64_t *)(page + off), raw = *loc, val;
            uint64_t next = (raw >> 52) & 0x7ff;
            uint64_t target = value_add + (raw & 0x3ffffffffull);   /* slide 0 */
            if (raw >> 63) {
                uint16_t div = (raw >> 34) & 0xffff;
                int addr_div = (raw >> 50) & 1, key_is_data = (raw >> 51) & 1;
                uint64_t d = pac_discriminator((uint64_t)loc, div, addr_div);
                val = pac_sign(target, key_is_data ? 2 : 0, d);
                if (collect_samples && auth == next_sample) {
                    dsc_samples[dsc_nsamples++] = (struct dsc_auth_sample){ (uint64_t)loc, target, d, key_is_data ? 2 : 0 };
                    next_sample = dsc_nsamples < DSC_NSAMPLES ? next_sample + 100003 : UINT64_MAX;
                }
                auth++;
            } else {
                val = target | (((raw >> 34) & 0xff) << 56);
                plain++;
            }
            *loc = val;
            if (!next) break;
            off += next * 8;
            if (off > page_size - sizeof(uint64_t)) die("slide chain leaves page at 0x%lx", (uint64_t)page);
        }
    }
    *auth_count = auth;
    *plain_count += plain;
}

static void rebase_mapping(const uint8_t *file, const struct map_slide *m) {
    /* Once the sample array is full, select a loop with no per-auth-slot
       sample test. A mapping that fills it partway retains ordinal checks. */
    if (dsc_nsamples < DSC_NSAMPLES) rebase_v5(file, m, 0, UINT32_MAX, 1, &dsc_stat_auth, &dsc_stat_plain);
    else rebase_v5(file, m, 0, UINT32_MAX, 0, &dsc_stat_auth, &dsc_stat_plain);
}

static void protect_job(const struct rebase_job *job) {
    if (job->prot != (PROT_READ | PROT_WRITE) &&
        sys3(SYS_mprotect, job->map->address, job->map->size, job->prot) < 0) die("mprotect cache");
}

/* Parallel rebase: slide pages are independent, so split every remaining
   mapping into fixed page chunks claimed by up to REBASE_THREADS threads
   (the caller plus workers). Protections are restored after the join. */
#define REBASE_CHUNK_PAGES 64
#define REBASE_THREADS 6
struct rebase_chunk { uint32_t job, first, end; };
static struct rebase_chunk *g_chunks;
static uint32_t g_nchunks, next_chunk;

struct rebase_counts { uint64_t auth, plain; int complete; };

static void *rebase_jobs(void *arg) {
    struct rebase_counts *counts = arg;
    for (;;) {
        uint32_t i = __atomic_fetch_add(&next_chunk, 1, __ATOMIC_RELAXED);
        if (i >= g_nchunks) break;
        const struct rebase_chunk *c = &g_chunks[i];
        rebase_v5(jobs[c->job].file, jobs[c->job].map, c->first, c->end, 0, &counts->auth, &counts->plain);
    }
    __atomic_store_n(&counts->complete, 1, __ATOMIC_RELEASE);
    return NULL;
}

#ifndef IOSWINE_LOADER_HOST_TEST
/* Raw arm64 clone(flags, sp, ptid, tls, ctid). The child must not return
   through a C frame from the parent stack. x5/x6 survive the syscall. */
extern long dsc_clone(long flags, void *sp, int *ptid, long tls, int *ctid,
                      void *(*fn)(void *), void *arg);
__asm__(".text\n.p2align 2\n.type dsc_clone,%function\ndsc_clone:\n"
        "mov x8,#220\nsvc #0\ncbnz x0,1f\nmov x0,x6\nblr x5\n"
        "mov x0,#0\nmov x8,#93\nsvc #0\nbrk #0\n1: ret\n");
#endif

/* CPUs this process may run on (the launcher places it in top-app first). */
static int rebase_cpu_count(void) {
#ifdef IOSWINE_LOADER_HOST_TEST
    return 4;
#else
    uint64_t mask[16] = {0};
    long r = sys3(123 /* sched_getaffinity */, 0, sizeof mask, (long)mask);
    if (r <= 0) return 2;
    int n = 0;
    for (long i = 0; i < r / 8; i++) n += __builtin_popcountll(mask[i]);
    return n > 0 ? n : 2;
#endif
}

/* Run fn(args[i]) on the caller (i = 0) and up to max-1 cloned workers;
   fn claims its work from a shared atomic counter. Returns after all exit. */
void loader_run_parallel(void *(*fn)(void *), void *const *args, int max) {
    int threads = rebase_cpu_count();
    if (threads > max) threads = max;
    if (threads > REBASE_THREADS) threads = REBASE_THREADS;
    if (threads < 1) threads = 1;
    int started[REBASE_THREADS - 1] = {0};
#ifdef IOSWINE_LOADER_HOST_TEST
    pthread_t thread[REBASE_THREADS - 1];
    for (int w = 0; w < threads - 1; w++) started[w] = !pthread_create(&thread[w], NULL, fn, args[w + 1]);
#else
    static _Alignas(16) char stack[REBASE_THREADS - 1][65536];
    static int tid[REBASE_THREADS - 1];
    for (int w = 0; w < threads - 1; w++) {
        tid[w] = 0;
        started[w] = dsc_clone(0x310900, stack[w] + sizeof stack[w], &tid[w], 0, &tid[w], fn, args[w + 1]) > 0;
    }
#endif
    fn(args[0]);
    for (int w = 0; w < threads - 1; w++) {
        if (!started[w]) continue;
#ifdef IOSWINE_LOADER_HOST_TEST
        if (pthread_join(thread[w], NULL)) die("parallel join");
#else
        int value;
        while ((value = __atomic_load_n(&tid[w], __ATOMIC_ACQUIRE)) != 0) {
            long r = sys4(SYS_futex, &tid[w], 0 /* FUTEX_WAIT */, value, 0);
            if (r < 0 && r != -4 && r != -11) die("parallel join: %ld", r);
        }
#endif
    }
}

static void rebase_all(int sample) {
    /* Preserve global PAC sample ordinals (including tiny synthetic caches).
       Once full, no worker needs to write shared samples or slot counters. */
    int first = 0;
    for (; sample && first < g_nsmaps && dsc_nsamples < DSC_NSAMPLES; ++first) {
        rebase_mapping(jobs[first].file, jobs[first].map);
        protect_job(&jobs[first]);
    }
    if (first == g_nsmaps) return;
    uint64_t total = 0;
    for (int j = first; j < g_nsmaps; j++) {
        const struct slide5 *si = (const void *)(jobs[j].file + jobs[j].map->slide_off);
        total += (si->page_starts_count + REBASE_CHUNK_PAGES - 1) / REBASE_CHUNK_PAGES;
    }
    size_t bytes = (total ? total : 1) * sizeof *g_chunks;
    g_chunks = sys_mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED_P(g_chunks)) die("rebase chunk mmap");
    g_nchunks = 0;
    next_chunk = 0;
    for (int j = first; j < g_nsmaps; j++) {
        const struct slide5 *si = (const void *)(jobs[j].file + jobs[j].map->slide_off);
        for (uint32_t p = 0; p < si->page_starts_count; p += REBASE_CHUNK_PAGES) {
            uint32_t e = si->page_starts_count - p > REBASE_CHUNK_PAGES ? p + REBASE_CHUNK_PAGES : si->page_starts_count;
            g_chunks[g_nchunks++] = (struct rebase_chunk){ (uint32_t)j, p, e };
        }
    }
    int threads = rebase_cpu_count();
    if (threads > REBASE_THREADS) threads = REBASE_THREADS;
    if ((uint32_t)threads > g_nchunks) threads = (int)g_nchunks;
    if (threads < 1) threads = 1;
    struct rebase_counts local = {0}, worker[REBASE_THREADS - 1] = {{0}};
    int started[REBASE_THREADS - 1] = {0};
#ifdef IOSWINE_LOADER_HOST_TEST
    pthread_t thread[REBASE_THREADS - 1];
    for (int w = 0; w < threads - 1; w++) started[w] = !pthread_create(&thread[w], NULL, rebase_jobs, &worker[w]);
#else
    static _Alignas(16) char stack[REBASE_THREADS - 1][65536];
    static int tid[REBASE_THREADS - 1];
    /* VM | SIGHAND | THREAD | PARENT_SETTID | CHILD_CLEARTID. Thread exit
       clears tid and issues a shared FUTEX_WAKE after the last stack access. */
    for (int w = 0; w < threads - 1; w++) {
        tid[w] = 0;
        started[w] = dsc_clone(0x310900, stack[w] + sizeof stack[w], &tid[w], 0, &tid[w], rebase_jobs, &worker[w]) > 0;
    }
#endif
    rebase_jobs(&local);
    for (int w = 0; w < threads - 1; w++) {
        if (!started[w]) continue;
#ifdef IOSWINE_LOADER_HOST_TEST
        if (pthread_join(thread[w], NULL)) die("rebase join");
#else
        int value;
        while ((value = __atomic_load_n(&tid[w], __ATOMIC_ACQUIRE)) != 0) {
            long r = sys4(SYS_futex, &tid[w], 0 /* FUTEX_WAIT */, value, 0);
            if (r < 0 && r != -4 && r != -11) die("rebase join: %ld", r);
        }
#endif
        if (!__atomic_load_n(&worker[w].complete, __ATOMIC_ACQUIRE)) die("rebase worker did not finish");
        dsc_stat_auth += worker[w].auth;
        dsc_stat_plain += worker[w].plain;
    }
    dsc_stat_auth += local.auth;
    dsc_stat_plain += local.plain;
    for (int j = first; j < g_nsmaps; j++) protect_job(&jobs[j]);
    sys2(SYS_munmap, g_chunks, bytes);
    g_chunks = 0;
    g_nchunks = 0;
}

static void map_file(const char *path, int is_main) {
    const uint8_t *f;
    uint64_t size;
    long fd;
    int r = load_header(path, &f, &size, &fd);
    if (r < 0) die("open %s: %d", path, r);
    if (is_main) { g_hdr = f; g_hdr_size = size; }
    uint64_t trie_va = *(const uint64_t *)(g_hdr + H_DYLIBS_TRIE_ADDR);
    uint64_t trie_size = *(const uint64_t *)(g_hdr + H_DYLIBS_TRIE_SIZE);
    uint32_t mo = *(const uint32_t *)(f + H_MAPSLIDE_OFF), mc = *(const uint32_t *)(f + H_MAPSLIDE_CNT);
    if (!mc) die("%s: no mapping_with_slide info", path);
    const struct map_slide *ms = (const void *)(f + mo);
    for (uint32_t i = 0; i < mc; i++) {
        const struct map_slide *m = &ms[i];
        if ((m->address | m->file_off | m->size) & (g_pagesize - 1)) die("unaligned cache mapping 0x%lx", m->address);
        if (m->file_off + m->size > size) die("cache mapping past EOF in %s", path);
        /* The path trie can live in a LINKEDIT subcache; the header stores a VA, not a file offset. */
        if (trie_size && trie_size <= UINT32_MAX && trie_size <= m->size &&
            trie_va >= m->address && trie_va - m->address <= m->size - trie_size) {
            g_path_trie = f + m->file_off + (trie_va - m->address);
            g_path_trie_size = (uint32_t)trie_size;
        }
        int prot = (m->initprot & 1 ? PROT_READ : 0) | (m->initprot & 2 ? PROT_WRITE : 0) | (m->initprot & 4 ? PROT_EXEC : 0);
        int mprot = m->slide_size ? PROT_READ | PROT_WRITE : prot;
        void *a = sys_mmap((void *)m->address, m->size, mprot, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, m->file_off);
        if (a != (void *)m->address) die("map cache 0x%lx+0x%lx from %s: %ld", m->address, m->size, path, (long)a);
        if (m->slide_size) {
            if (g_nsmaps == MAX_SLIDE_MAPS) die("too many slide mappings");
            if (m->slide_off > size || m->slide_size > size - m->slide_off) die("slide info past EOF in %s", path);
            /* page_starts is consumed in order. Hint only the slide-info file
               pages, not the entire subcache or its mutable live view. */
            uint64_t lo = m->slide_off & ~(g_pagesize - 1);
            (void)sys3(SYS_madvise, f + lo, m->slide_off - lo + m->slide_size, MADV_SEQUENTIAL);
            g_smaps[g_nsmaps].address = m->address;
            g_smaps[g_nsmaps].size = m->size;
            g_smaps[g_nsmaps].si = (const void *)(f + m->slide_off);
            g_smaps[g_nsmaps].orig = f + m->file_off;   /* unrebased bytes in the read-only file view */
            const struct slide5 *si = g_smaps[g_nsmaps].si;
            if (m->slide_size < sizeof *si || si->version != 5 || si->page_size < sizeof(uint64_t) ||
                si->page_starts_count > (m->slide_size - sizeof *si) / sizeof(uint16_t) ||
                si->page_starts_count > m->size / si->page_size) die("invalid slide range in %s", path);
            jobs[g_nsmaps++] = (struct rebase_job){f, m, prot};
        }
    }
    sys1(SYS_close, fd);
}

static uint32_t image_name_hash(const char *s, size_t limit) {
    uint32_t hash = 2166136261u;
    while (limit && *s) {
        hash = (hash ^ (uint8_t)*s++) * 16777619u;
        limit--;
    }
    if (!limit) die("unterminated cache image name");
    return hash;
}

/* Dependency closure, re-exports and runtime dlopen all use the same immutable
   name table. Insert in file order: the first duplicate still wins. */
static void index_image_names(void) {
    uint32_t off = *(const uint32_t *)(g_hdr + H_IMAGES_OFF);
    g_image_count = *(const uint32_t *)(g_hdr + H_IMAGES_CNT);
    if ((uint64_t)off + (uint64_t)g_image_count * sizeof *g_images > g_hdr_size)
        die("cache image table past EOF");
    g_images = (const void *)(g_hdr + off);
    size_t slots = 1;
    while (slots < (size_t)g_image_count * 2) slots *= 2;
    g_name_mask = slots - 1;
    size_t bytes = 2 * slots * sizeof *g_name_slots;
    g_name_slots = sys_mmap(0, bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (MAP_FAILED_P(g_name_slots)) die("cache image index mmap");
    g_address_slots = g_name_slots + slots;
    for (uint32_t i = 0; i < g_image_count; i++) {
        uint32_t path_off = g_images[i].path_off;
        if (path_off >= g_hdr_size) continue;
        size_t slot = image_name_hash((const char *)g_hdr + path_off, g_hdr_size - path_off) & g_name_mask;
        while (g_name_slots[slot]) slot = (slot + 1) & g_name_mask;
        g_name_slots[slot] = i + 1;

        slot = image_address_hash(g_images[i].address) & g_name_mask;
        while (g_address_slots[slot]) slot = (slot + 1) & g_name_mask;
        g_address_slots[slot] = i + 1;
    }
    if (sys3(SYS_mprotect, g_name_slots, bytes, PROT_READ) < 0)
        die("cache image index mprotect");
}

static void load_cache(const char *path, int sample) {
    map_file(path, 1);
    uint32_t so = *(const uint32_t *)(g_hdr + H_SUBCACHE_OFF), sc = *(const uint32_t *)(g_hdr + H_SUBCACHE_CNT);
    const struct subcache_entry *se = (const void *)(g_hdr + so);
    size_t pl = strlen(path);
    char sub[512];
    if (pl + 33 > sizeof sub) die("cache path too long");
    for (uint32_t i = 0; i < sc; i++) {
        memcpy(sub, path, pl);
        size_t k = 0;
        while (k < 31 && se[i].suffix[k]) { sub[pl + k] = se[i].suffix[k]; k++; }
        sub[pl + k] = 0;
        map_file(sub, 0);
    }
    cache_stage("cache_rebase");
    rebase_all(sample);
    cache_stage("cache_index");
    index_image_names();
    LOG("dsc: %u subcaches, %lu plain + %lu auth pointers rebased\n", sc, dsc_stat_plain, dsc_stat_auth);
}

void dsc_load(const char *path) { load_cache(path, 0); }
void dsc_load_with_samples(const char *path) { load_cache(path, 1); }

/* ---------- images and exports ---------- */

#define MAX_DSC_ALIASES 32
static struct dsc_alias_entry g_aliases[MAX_DSC_ALIASES];
static int g_naliases = 0;

int dsc_get_aliases(const struct dsc_alias_entry **out_entries, int *out_count) {
    if (out_entries) *out_entries = g_aliases;
    if (out_count) *out_count = g_naliases;
    return g_naliases;
}

static void record_alias(const char *from, const char *to) {
    for (int i = 0; i < g_naliases; i++) {
        if (!strcmp(g_aliases[i].from, from)) return;
    }
    if (g_naliases < MAX_DSC_ALIASES) {
        size_t lf = strlen(from), lt = strlen(to);
        if (lf < sizeof(g_aliases[0].from) && lt < sizeof(g_aliases[0].to)) {
            memcpy(g_aliases[g_naliases].from, from, lf + 1);
            memcpy(g_aliases[g_naliases].to, to, lt + 1);
            g_naliases++;
        }
    }
    ldprintf(2, "[dyld] alias: %s -> %s\n", from, to);
    LOG("alias: %s -> %s\n", from, to);
}

uint64_t dsc_image_raw(const char *name) {
    if (!g_name_slots || !name) return 0;
    size_t slot = image_name_hash(name, SIZE_MAX) & g_name_mask;
    while (g_name_slots[slot]) {
        const struct image_info *image = &g_images[g_name_slots[slot] - 1];
        if (!strcmp((const char *)g_hdr + image->path_off, name)) return image->address;
        slot = (slot + 1) & g_name_mask;
    }
    return 0;
}

/* dylibsTrie alternate install paths (libc++.dylib, libz.dylib, IOKit.framework/IOKit, ...). */
static uint64_t dsc_trie_image(const char *path) {
    uint32_t index = dsc_path_index(g_path_trie, g_path_trie_size, path);
    return index < g_image_count ? g_images[index].address : 0;
}

uint64_t dsc_cached_image(const char *path) { return dsc_image(path); }

const char *dsc_resolve_alias(const char *name) {
    if (!name) return 0;
    /* 1. Explicit aliases */
    if (!strcmp(name, "/usr/lib/swift/libswiftNetwork.dylib")) {
        const char *tgt = "/System/Library/Frameworks/Network.framework/Network";
        if (dsc_image_raw(tgt)) {
            record_alias(name, tgt);
            return tgt;
        }
    }
    if (!strcmp(name, "/usr/lib/swift/libswiftWebKit.dylib")) {
        const char *tgt = "/System/Library/Frameworks/WebKit.framework/WebKit";
        if (dsc_image_raw(tgt)) {
            record_alias(name, tgt);
            return tgt;
        }
    }
    /* 2. Generic rule: /usr/lib/swift/libswiftFoo.dylib -> /System/Library/Frameworks/Foo.framework/Foo */
    const char *pfx = "/usr/lib/swift/libswift";
    size_t lp = 23; /* strlen(pfx) */
    const char *sfx = ".dylib";
    size_t ls = 6;  /* strlen(sfx) */
    size_t l = strlen(name);
    if (l > lp + ls && !strncmp(name, pfx, lp) && !strcmp(name + l - ls, sfx)) {
        size_t flen = l - lp - ls;
        static char cand[256];
        const char *fwpfx = "/System/Library/Frameworks/";
        size_t lfp = 27; /* strlen(fwpfx) */
        if (lfp + flen + 11 + flen + 1 < sizeof(cand)) {
            memcpy(cand, fwpfx, lfp);
            memcpy(cand + lfp, name + lp, flen);
            memcpy(cand + lfp + flen, ".framework/", 11);
            memcpy(cand + lfp + flen + 11, name + lp, flen);
            cand[lfp + flen + 11 + flen] = '\0';
            if (dsc_image_raw(cand)) {
                record_alias(name, cand);
                return cand;
            }
        }
    }
    return 0;
}

/* Every cache-path resolution: canonical name, then the cache's own alias
   trie, then the Swift overlay folding (paths not in the trie). */
uint64_t dsc_image(const char *name) {
    if (!name) return 0;
    uint64_t a = dsc_image_raw(name);
    if (a) return a;
    if ((a = dsc_trie_image(name))) return a;
    const char *alt = dsc_resolve_alias(name);
    if (alt) return dsc_image_raw(alt);
    return 0;
}

static int export_uleb(const uint8_t **p, const uint8_t *end, uint64_t *v) {
    *v = 0;
    for (unsigned shift = 0; shift < 64 && *p < end; shift += 7) {
        uint8_t b = *(*p)++;
        if (shift == 63 && b > 1) break;
        *v |= (uint64_t)(b & 127) << shift;
        if (!(b & 128)) return 1;
    }
    return 0;
}

/* Returns the n-th (1-based) dependent dylib install name, counting all dylib load commands. */
const char *dsc_dep_name(uint64_t mh, uint64_t ordinal) {
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    uint64_t n = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        uint32_t c = ((const struct load_command *)cp)->cmd;
        if (c == LC_LOAD_DYLIB || c == LC_LOAD_WEAK_DYLIB || c == LC_REEXPORT_DYLIB ||
            c == LC_LOAD_UPWARD_DYLIB || c == LC_LAZY_LOAD_DYLIB)
            if (++n == ordinal) return (const char *)cp + ((const struct dylib_command *)cp)->name_off;
    }
    return 0;
}

static int lookup_depth(uint64_t mh, const char *sym, int depth, uint64_t *out);

/* Cache-only tools have no app dependency closure. dyld supplies this lookup
   for load commands in an already mapped application or embedded image. */
extern uint64_t dyld_loaded_reexport(const char *, uint64_t) __attribute__((weak));
static uint64_t reexport_image(const char *name, uint64_t parent) {
    if (!name) return 0;
    uint64_t mh = dsc_image(name);
    if (!mh && name[0] == '@' && dyld_loaded_reexport) mh = dyld_loaded_reexport(name, parent);
    return mh;
}

static int trie_lookup(uint64_t mh, const uint8_t *trie, uint32_t trie_size, const char *sym, int depth, uint64_t *out) {
    const uint8_t *p = trie, *end = trie + trie_size;
    const char *s = sym;
    unsigned empty_hops = 0;        /* consecutive "" edges; bounds cyclic tries */
    while (p < end) {
        uint64_t tsize, flags, v;
        if (!export_uleb(&p, end, &tsize) || tsize >= (size_t)(end-p)) return 0;
        const uint8_t *term_end = p + tsize;
        if (!*s && tsize) {
            if (!export_uleb(&p, term_end, &flags)) return 0;
            if (flags & 0x08) {                     /* EXPORT_SYMBOL_FLAGS_REEXPORT */
                uint64_t ord;
                if (!export_uleb(&p, term_end, &ord)) return 0;
                const char *imp = (const char *)p;
                while (p < term_end && *p) p++;
                if (p == term_end) return 0;
                const char *dn = dsc_dep_name(mh, ord);
                uint64_t dmh = reexport_image(dn, mh);
                if (!dmh) return 0;
                return lookup_depth(dmh, *imp ? imp : sym, depth + 1, out);
            }
            if (!export_uleb(&p, term_end, &v)) return 0;
            if (flags & 0x10) {
                *out = mh + v; /* stub-and-resolver: use the stub */
                return 1;
            }
            *out = (flags & 3) == 2 ? v : mh + v;   /* absolute or image-relative */
            return 1;
        }
        p += tsize;
        uint8_t nchild = *p++;
        const uint8_t *next = 0, *empty_next = 0;
        for (uint8_t c = 0; c < nchild; c++) {
            if (p >= end) return 0;
            const char *edge = (const char *)p;
            while (p < end && *p) p++;
            size_t el = p - (const uint8_t *)edge;
            if (p == end) return 0;
            p++;
            uint64_t child;
            if (!export_uleb(&p, end, &child) || child >= trie_size) return 0;
            if (!el) { if (!empty_next) empty_next = trie + child; continue; }
            if (!strncmp(s, edge, el)) { next = trie + child; s += el; break; }
        }
        if (next) empty_hops = 0;
        else if (empty_next && ++empty_hops <= 32) next = empty_next;
        else return 0;
        p = next;
    }
    return 0;
}

struct dsc_exports dsc_read_exports(uint64_t mh) {
    struct dsc_exports exports = {0};
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *cp = (const uint8_t *)(h + 1);
    uint64_t le_slide = 0;          /* linkedit runtime vmaddr - fileoff */
    int64_t slide = 0;              /* nonzero for images outside the cache (our dylib) */
    const struct linkedit_data_command *et = 0;
    const struct dyld_info_command *di = 0;
    for (uint32_t i = 0; i < h->ncmds; i++, cp += ((const struct load_command *)cp)->cmdsize) {
        const struct load_command *lc = (const void *)cp;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sc = (const void *)lc;
            if (!strcmp(sc->segname, "__TEXT")) slide = (int64_t)(mh - sc->vmaddr);
            if (!strcmp(sc->segname, "__LINKEDIT")) le_slide = sc->vmaddr - sc->fileoff;
        }
        else if (lc->cmd == LC_DYLD_EXPORTS_TRIE) et = (const void *)lc;
        else if (lc->cmd == LC_DYLD_INFO || lc->cmd == LC_DYLD_INFO_ONLY) di = (const void *)lc;
        else if (lc->cmd == LC_REEXPORT_DYLIB) {
            if (!exports.first_reexport) exports.first_reexport = cp;
            exports.end_reexports = cp + lc->cmdsize;
        }
    }
    le_slide += slide;   /* __TEXT precedes __LINKEDIT in every image */
    if (et && et->datasize) {
        exports.trie = (const uint8_t *)(le_slide + et->dataoff);
        exports.trie_size = et->datasize;
    } else if (di && di->export_size) {
        exports.trie = (const uint8_t *)(le_slide + di->export_off);
        exports.trie_size = di->export_size;
    }
    return exports;
}

static int lookup_exports(uint64_t mh, const struct dsc_exports *exports, const char *sym, int depth, uint64_t *out) {
    if (exports->trie_size) {
        if (trie_lookup(mh, exports->trie, exports->trie_size, sym, depth, out)) return 1;
    }
    /* umbrella re-exports (LC_REEXPORT_DYLIB) are not in the trie */
    for (const uint8_t *cp = exports->first_reexport; cp != exports->end_reexports;
         cp += ((const struct load_command *)cp)->cmdsize) {
        if (((const struct load_command *)cp)->cmd != LC_REEXPORT_DYLIB) continue;
        uint64_t dmh = reexport_image((const char *)cp + ((const struct dylib_command *)cp)->name_off, mh);
        if (dmh && lookup_depth(dmh, sym, depth + 1, out)) return 1;
    }
    return 0;
}

static int lookup_depth(uint64_t mh, const char *sym, int depth, uint64_t *out) {
    if (depth > 8) return 0;
    struct dsc_exports exports = dsc_read_exports(mh);
    return lookup_exports(mh, &exports, sym, depth, out);
}

int dsc_lookup_prepared_checked(uint64_t mh, const struct dsc_exports *exports, const char *sym, uint64_t *out) {
    uint64_t v = 0;
    if (!lookup_exports(mh, exports, sym, 0, &v)) return 0;
    if (out) *out = v;
    return 1;
}

int dsc_lookup_checked(uint64_t mh, const char *sym, uint64_t *out) {
    uint64_t v = 0;
    if (!lookup_depth(mh, sym, 0, &v)) return 0;
    if (out) *out = v;
    return 1;
}

uint64_t dsc_lookup_prepared(uint64_t mh, const struct dsc_exports *exports, const char *sym) {
    uint64_t v = 0;
    return dsc_lookup_prepared_checked(mh, exports, sym, &v) ? v : 0;
}

uint64_t dsc_lookup(uint64_t mh, const char *sym) {
    uint64_t v = 0;
    return dsc_lookup_checked(mh, sym, &v) ? v : 0;
}

/* Walk the original (unrebased) slide chain of the page containing addr; report the auth metadata of the
   pointer at addr. Returns 1 if it is an auth pointer, 0 otherwise. */
int dsc_auth_meta(uint64_t addr, uint16_t *div, int *addr_div, unsigned *key) {
    for (int i = 0; i < g_nsmaps; i++) {
        if (addr < g_smaps[i].address || addr >= g_smaps[i].address + g_smaps[i].size) continue;
        const struct slide5 *si = g_smaps[i].si;
        uint64_t pi = (addr - g_smaps[i].address) / si->page_size;
        if (pi >= si->page_starts_count) return 0;
        uint16_t start = si->page_starts[pi];
        if (start == V5_NO_REBASE) return 0;
        const uint8_t *page = g_smaps[i].orig + pi * si->page_size;
        uint64_t want = (addr - g_smaps[i].address) % si->page_size, off = start;
        for (;;) {
            uint64_t raw = *(const uint64_t *)(page + off);
            if (off == want) {
                if (!(raw >> 63)) return 0;
                *div = (raw >> 34) & 0xffff;
                *addr_div = (raw >> 50) & 1;
                *key = (raw >> 51) & 1 ? 2 : 0;
                return 1;
            }
            uint64_t next = (raw >> 52) & 0x7ff;
            if (!next || off > want) return 0;
            off += next * 8;
        }
    }
    return 0;
}

const char *dsc_image_path(uint64_t mh) {
    if (!g_address_slots) return 0;
    size_t slot = image_address_hash(mh) & g_name_mask;
    while (g_address_slots[slot]) {
        const struct image_info *image = &g_images[g_address_slots[slot] - 1];
        if (image->address == mh) return (const char *)g_hdr + image->path_off;
        slot = (slot + 1) & g_name_mask;
    }
    return 0;
}
