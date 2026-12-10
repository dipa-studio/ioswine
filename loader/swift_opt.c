/* 23G90 dyld SwiftOptimizationHeader v3 / SwiftHashTable (OptimizerSwift.h).
 * All table references are cache offsets or table-relative byte offsets, not
 * rebased pointers. Swift API version 1 is distinct from the format version. */
#include "swift_opt.h"
#include "objc_opt.h"
#include "rt.h"

#define REGION_SIZE 0x142544000ull
#define SWIFT_HEADER 0x77668000u
#define HEADER_INFO_RO 0x7a261658u
#define IMAGE_COUNT 3904u
#define OFFSET48 0xffffffffffffull

struct hash_table {
    uint32_t capacity, occupied, shift, mask, sentinel, tab_size;
    uint64_t salt;
    uint32_t scramble[256];
    uint8_t tab[];
};
struct row { uint64_t key, protocol, value; };
_Static_assert(sizeof(struct hash_table) == 1056 && sizeof(struct row) == 24, "23G90 table layout");
struct table_view {
    const struct hash_table *hash;
    const uint8_t *checks;
    const uint32_t *targets;
    uint32_t first_row, end;
};
enum table_kind { TYPE, OBJC, FOREIGN };
static struct table_view tables[3];
static const uint8_t *base;
static uint8_t loaded[IMAGE_COUNT];

/* These are the three table extents in the pinned read-only mapping.
 * Checking offsets before dereferencing also keeps an unexpected cache/layout
 * from activating version 1 (which makes Swift skip its cache sections). */
int swift_opt_init(const void *cache) {
    static const uint8_t uuid[] = {0xf2,0x16,0xd3,0xf4,0x70,0x64,0x33,0x59,
                                   0x88,0x40,0x41,0xc1,0xd1,0xa2,0xa7,0x2e};
    static const uint32_t offsets[] = {0x77668068, 0x78c2ca80, 0x78c51e70};
    static const uint32_t lengths[] = {0x14649d0, 0x225f0, 0xcaea0};
    const uint8_t *b = cache;
    if (!b || memcmp(b + 0x58, uuid, sizeof uuid) ||
        *(const uint64_t *)(b + 0xe8) != REGION_SIZE ||
        *(const uint64_t *)(b + 0x178) != SWIFT_HEADER || *(const uint64_t *)(b + 0x180) != 104 ||
        *(const uint64_t *)(b + 0x1d0) != 0x7a261610) return 0;
    const uint64_t *header = (const void *)(b + SWIFT_HEADER);
    const uint32_t *ro = (const void *)(b + HEADER_INFO_RO);
    if (header[0] != 3 || *(const uint64_t *)(b + 0x7a261618) != HEADER_INFO_RO ||
        ro[0] != IMAGE_COUNT || ro[1] != 24) return 0;
    for (unsigned i = TYPE; i <= FOREIGN; ++i) {
        if (header[i + 1] != offsets[i]) return 0;
        const struct hash_table *h = (const void *)(b + offsets[i]);
        uint64_t rows = sizeof *h + (uint64_t)h->tab_size + (uint64_t)h->capacity * 5;
        if (!h->occupied || h->occupied > h->capacity || h->shift > 64 ||
            h->mask >= h->tab_size || h->sentinel != UINT32_MAX ||
            rows > lengths[i] || (rows & 7) || (lengths[i] - rows) % sizeof(struct row)) return 0;
        const uint8_t *checks = h->tab + h->tab_size;
        tables[i] = (struct table_view){h, checks, (const void *)(checks + h->capacity),
                                        (uint32_t)rows, lengths[i]};
    }
    base = b;
    return 1;
}

unsigned swift_opt_version(void) { return base != NULL; }

/* Membership is the loader's dependency closure, not the entire mapped
 * cache. The RO ObjC owner index is ordered by self-relative Mach header.
 * Publish on add_image, including dlopen, independent of libobjc init timing. */
void swift_opt_add_image(uint64_t mh) {
    if (!base || mh - (uintptr_t)base >= REGION_SIZE) return;
    const uint8_t *entries = base + HEADER_INFO_RO + 8;
    unsigned lo = 0, hi = IMAGE_COUNT;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        const uint8_t *entry = entries + mid * 24;
        uint64_t owner = (uintptr_t)entry + *(const int64_t *)entry;
        if (mh == owner) {
            __atomic_store_n(&loaded[mid], 1, __ATOMIC_RELEASE);
            return;
        }
        if (owner < mh) lo = mid + 1;
        else hi = mid;
    }
}

static uint64_t lookup(enum table_kind kind, uint64_t protocol, uint64_t key,
                       const char *name, size_t size) {
    const struct table_view *t = &tables[kind];
    const struct hash_table *h = t->hash;
    const uint8_t *bytes = name ? (const uint8_t *)name : (const uint8_t *)&key;
    uint64_t hash = objc_opt_lookup8(bytes, size, h->salt) ^
                    objc_opt_lookup8((const uint8_t *)&protocol, sizeof protocol, h->salt);
    uint32_t slot = (h->shift == 64 ? 0 : (uint32_t)(hash >> h->shift)) ^ h->scramble[h->tab[hash & h->mask]];
    uint8_t check = ((bytes[0] & 7) << 5) | (name ? (size & 31) : 16);
    if (slot >= h->capacity || t->checks[slot] != check) return 0;
    uint32_t off = t->targets[slot];
    if (off < t->first_row || off > t->end - sizeof(struct row) ||
        (off - t->first_row) % sizeof(struct row)) return 0;
    const struct row *r = (const void *)((const uint8_t *)h + off);
    if (r->protocol != protocol) return 0;
    if (name) {
        uint64_t string = r->key & OFFSET48;
        if (r->key >> 48 != size || string > REGION_SIZE - size ||
            memcmp(base + string, name, size)) return 0;
    } else if (r->key != key) return 0;
    for (;;) {
        unsigned owner = r->value >> 48;
        uint64_t descriptor = (r->value & OFFSET48) >> 1;
        if (owner < IMAGE_COUNT && descriptor && descriptor < REGION_SIZE &&
            __atomic_load_n(&loaded[owner], __ATOMIC_ACQUIRE)) return (uintptr_t)base + descriptor;
        if (!(r->value & 1) || (off += sizeof *r) >= t->end) return 0;
        ++r;
    }
}

struct swift_opt_result swift_opt_find(uint64_t protocol, uint64_t metadata, uint64_t type) {
    protocol -= (uintptr_t)base;
    if (!base || protocol >= REGION_SIZE) return SWIFT_OPT_MISS;
    uint64_t descriptor = 0;
    type -= (uintptr_t)base;
    metadata -= (uintptr_t)base;
    if (type < REGION_SIZE) descriptor = lookup(TYPE, protocol, type, NULL, 8);
    if (!descriptor && metadata < REGION_SIZE) descriptor = lookup(OBJC, protocol, metadata, NULL, 8);
    return descriptor ? (struct swift_opt_result){0, descriptor} : SWIFT_OPT_MISS;
}

struct swift_opt_result swift_opt_find_foreign(uint64_t protocol, const char *identity, size_t size) {
    protocol -= (uintptr_t)base;
    if (!base || protocol >= REGION_SIZE || !identity || !size || size > UINT16_MAX) return SWIFT_OPT_MISS;
    uint64_t descriptor = lookup(FOREIGN, protocol, 0, identity, size);
    return descriptor ? (struct swift_opt_result){0, descriptor} : SWIFT_OPT_MISS;
}
