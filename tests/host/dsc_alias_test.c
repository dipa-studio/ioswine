/*
 * tests/host/dsc_alias_test.c - Cache images resolved by any of their paths.
 * dsc_image() (dependency closure, binds, re-exports) must accept the cache's
 * dylibsTrie alternate paths (/usr/lib/libz.dylib, /usr/lib/libc++.dylib,
 * IOKit.framework/IOKit, ...) and dsc_cached_image() (dlopen, contains_path)
 * must accept the Swift overlay folding. Synthetic header, no Apple cache.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../loader/dsc.c"

int rt_log_enabled;
uint64_t g_pagesize = 4096;
int ldprintf(int fd, const char *fmt, ...) { (void)fd; (void)fmt; return 0; }
void die(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    abort();
}
uint64_t pac_sign(uint64_t value, unsigned key, uint64_t disc) { (void)key; (void)disc; return value; }
uint64_t pac_auth(uint64_t value, unsigned key, uint64_t disc) { (void)key; (void)disc; return value; }
uint64_t pac_strip_code(uint64_t value) { return value; }

static const char *const k_paths[] = {
    "/usr/lib/libz.1.dylib",
    "/usr/lib/libc++.1.dylib",
    "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit",
    "/System/Library/Frameworks/Foo.framework/Foo",
};
#define NPATHS (sizeof k_paths / sizeof k_paths[0])

static uint8_t g_cache[8192];
static uint8_t g_trie[256];

/* Root node with one full-path edge per alias, each to a terminal node. */
static uint32_t build_trie(const char *const *alias, const uint32_t *index, unsigned n) {
    uint32_t p = 0, fix[8];
    g_trie[p++] = 0;
    g_trie[p++] = (uint8_t)n;
    for (unsigned i = 0; i < n; i++) {
        size_t l = strlen(alias[i]) + 1;
        memcpy(g_trie + p, alias[i], l);
        p += (uint32_t)l;
        fix[i] = p++;
    }
    for (unsigned i = 0; i < n; i++) {
        assert(p < 128);
        g_trie[fix[i]] = (uint8_t)p;
        g_trie[p++] = 1;
        g_trie[p++] = (uint8_t)index[i];
        g_trie[p++] = 0;
    }
    return p;
}

int main(void) {
    uint32_t images_off = 0x200, strings = 0x400;
    *(uint32_t *)(g_cache + H_IMAGES_OFF) = images_off;
    *(uint32_t *)(g_cache + H_IMAGES_CNT) = NPATHS;
    struct image_info *info = (void *)(g_cache + images_off);
    for (unsigned i = 0; i < NPATHS; i++) {
        info[i].address = 0x180000000ull + 0x100000ull * (i + 1);
        info[i].path_off = strings;
        strcpy((char *)g_cache + strings, k_paths[i]);
        strings += (uint32_t)strlen(k_paths[i]) + 1;
    }
    g_hdr = g_cache;
    g_hdr_size = sizeof g_cache;
    index_image_names();
    static const char *const alias[] = {
        "/usr/lib/libz.dylib",
        "/usr/lib/libc++.dylib",
        "/System/Library/Frameworks/IOKit.framework/IOKit",
    };
    static const uint32_t index[] = {0, 1, 2};
    g_path_trie_size = build_trie(alias, index, 3);
    g_path_trie = g_trie;

    for (unsigned i = 0; i < NPATHS; i++) {
        assert(dsc_image(k_paths[i]) == info[i].address);
        assert(dsc_cached_image(k_paths[i]) == info[i].address);
    }
    for (unsigned i = 0; i < 3; i++) {
        assert(dsc_image(alias[i]) == info[index[i]].address);          /* was 0 */
        assert(dsc_cached_image(alias[i]) == info[index[i]].address);
    }
    assert(dsc_image("/usr/lib/swift/libswiftFoo.dylib") == info[3].address);
    assert(dsc_cached_image("/usr/lib/swift/libswiftFoo.dylib") == info[3].address);   /* was 0 */
    assert(!dsc_image("/usr/lib/libmissing.dylib") && !dsc_cached_image("/usr/lib/libmissing.dylib"));
    assert(!dsc_image("/usr/lib/libz") && !dsc_image("/usr/lib/libz.dylibX"));
    assert(!strcmp(dsc_image_path(dsc_image(alias[2])), k_paths[2]));   /* canonical path kept */
    printf("dsc_alias: trie aliases and Swift overlay paths resolve in both lookups\n");
    return 0;
}
