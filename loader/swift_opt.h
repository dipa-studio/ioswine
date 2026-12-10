#pragma once
#include <stddef.h>
#include <stdint.h>

/* 23G90, unslid. Initialize once after mapping the cache, before add_image. */
int swift_opt_init(const void *cache);
void swift_opt_add_image(uint64_t mh);
unsigned swift_opt_version(void);

/* The arm64 result occupies x0 and x1. A miss is never definitive: Swift
 * must still consider non-cache sections, superclasses and later images. */
struct swift_opt_result { uint64_t kind, descriptor; };
#define SWIFT_OPT_MISS ((struct swift_opt_result){2, 0})
struct swift_opt_result swift_opt_find(uint64_t protocol, uint64_t metadata, uint64_t type);
struct swift_opt_result swift_opt_find_foreign(uint64_t protocol, const char *identity, size_t size);
