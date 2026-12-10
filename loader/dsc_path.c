/* dyld_cache_header.dylibsTrie: exact path -> ULEB128 image-table index.
   An index of zero is a valid image. This trie has no export flags or ordinals. */
#include "dsc.h"
#include <stddef.h>

static int read_uleb32(const uint8_t **cursor, const uint8_t *end, uint32_t *out) {
    uint32_t value = 0;
    for (unsigned shift = 0; shift <= 28 && *cursor < end; shift += 7) {
        uint8_t b = *(*cursor)++;
        if (shift == 28 && b > 15) return 0;
        value |= (uint32_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) { *out = value; return 1; }
    }
    return 0;
}

uint32_t dsc_path_index(const uint8_t *trie, uint32_t size, const char *path) {
    if (!trie || !path) return UINT32_MAX;
    const uint8_t *p = trie, *end = trie + size;
    while (p < end) {
        uint32_t length, image;
        if (!read_uleb32(&p, end, &length) || length >= (size_t)(end - p)) break;
        const uint8_t *children = p + length;
        if (!*path) {
            if (read_uleb32(&p, children, &image) && p == children) return image;
            break;
        }
        p = children + 1;
        const uint8_t *next = 0;
        for (unsigned i = 0; i < *children; i++) {
            const char *suffix = path;
            if (p == end || !*p) return UINT32_MAX;
            while (p < end && *p && *p == (uint8_t)*suffix) { p++; suffix++; }
            int match = p < end && !*p;
            while (p < end && *p) p++;
            if (p == end) return UINT32_MAX;
            p++;
            uint32_t child;
            if (!read_uleb32(&p, end, &child) || child >= size) return UINT32_MAX;
            if (match) { next = trie + child; path = suffix; break; }
        }
        if (!next) break;
        p = next;
    }
    return UINT32_MAX;
}
