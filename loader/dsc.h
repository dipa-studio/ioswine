/* dyld shared cache mapping, slide info v5 + PAC re-signing, image/export lookup.
   Orchestrator-owned (ARCHITECTURE.md §8, §12). */
#pragma once
#include <stdint.h>

/* Map the main cache file and all subcaches at their unslid addresses and apply slide info.
   path = main cache file (subcaches are path + suffix). Dies on error. */
void dsc_load(const char *path);

/* Mach header address of a cache image by install name, 0 if absent. */
uint64_t dsc_image(const char *install_name);

/* Look up an exported symbol (Mach-O name, with leading '_') in image mh, following re-exports.
   Returns the address (unsigned, unauthenticated), 0 if not found. */
uint64_t dsc_lookup(uint64_t mh, const char *sym);
/* Same as dsc_lookup, distinguishing found absolute-0 symbols (e.g. __objc_empty_vtable)
   from missing symbols. Returns 1 and writes *out when found, 0 when absent. */
int dsc_lookup_checked(uint64_t mh, const char *sym, uint64_t *out);

/* Load commands and export tries stay mapped for the lifetime of an image. */
struct dsc_exports {
    const uint8_t *trie;
    uint32_t trie_size;
    const uint8_t *first_reexport, *end_reexports;
};
struct dsc_exports dsc_read_exports(uint64_t mh);
uint64_t dsc_lookup_prepared(uint64_t mh, const struct dsc_exports *exports, const char *sym);
int dsc_lookup_prepared_checked(uint64_t mh, const struct dsc_exports *exports, const char *sym, uint64_t *out);

/* Run fn(args[i]) on the caller (args[0]) and up to max-1 loader worker threads,
   all before any guest code; fn claims work from a shared atomic counter. */
void loader_run_parallel(void *(*fn)(void *), void *const *args, int max);
#define LOADER_MAX_THREADS 6

/* Statistics from the last dsc_load. */
extern uint64_t dsc_stat_plain, dsc_stat_auth;
/* A few signed pointers recorded during rebase, for the self-test. */
#define DSC_NSAMPLES 16
struct dsc_auth_sample { uint64_t loc, target, disc; unsigned key; };
extern struct dsc_auth_sample dsc_samples[DSC_NSAMPLES];
extern int dsc_nsamples;

/* n-th (1-based) dependent dylib install name of image mh, 0 if none. */
const char *dsc_dep_name(uint64_t mh, uint64_t ordinal);
/* PAC metadata of the cache auth pointer stored at addr (from slide info). 1 = auth pointer found. */
int dsc_auth_meta(uint64_t addr, uint16_t *div, int *addr_div, unsigned *key);
/* Install name of the cache image whose mach header is at mh, 0 if none. */
const char *dsc_image_path(uint64_t mh);

/* Mix page-aligned Mach header addresses before masking into a power-of-two table. */
static inline uint64_t image_address_hash(uint64_t mh) {
    mh ^= mh >> 33;
    mh *= UINT64_C(0xff51afd7ed558ccd);
    return mh ^ (mh >> 33);
}

/* Lookup without alias fallback. */
uint64_t dsc_image_raw(const char *name);

/* Dynamic lookups accept exact canonical names and alternate paths recorded by dyld. */
uint64_t dsc_cached_image(const char *path);
/* UINT32_MAX if path has no valid terminal. */
uint32_t dsc_path_index(const uint8_t *trie, uint32_t size, const char *path);

struct dsc_alias_entry {
    char from[128];
    char to[128];
};
int dsc_get_aliases(const struct dsc_alias_entry **out_entries, int *out_count);
const char *dsc_resolve_alias(const char *name);
