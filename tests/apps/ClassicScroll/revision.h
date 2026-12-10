/* Test-only, shared across the freestanding guest and the helper. Never accepts
 * a pixel buffer for a scene; only immutable op10 uploads are inspected once.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* Reserved test-only diagnostic IWM2 opcodes (kept off production opcodes
 * such as 20 = IW_LAYER_SCENE and 21 = IW_VIBRANT_MATRIX). */
#define IW_SCROLL_TAGGED_SCENE 0x7f000001u
#define IW_SCROLL_SESSION 0x7f000002u

typedef struct {
    uint8_t sha[32];
    uint32_t width, height, flags;
} scroll_image;
typedef struct {
    uint32_t id;
    scroll_image image;
} scroll_binding;
typedef void (*scroll_hash)(const uint8_t *, uint32_t, uint8_t *);

/* Bit 0: dark ink and light/transparent space; bit 1: opaque white texels.
 * Zero flags cannot attest row motion. */
void scroll_image_id(const uint8_t *bgra, size_t bytes, uint32_t w, uint32_t h, scroll_hash sha256,
                     scroll_image *out);
/* Bindings may be in any order. Returns zero for unsupported/no observation. */
uint64_t scroll_rows_id(const void *op20, size_t bytes, const scroll_binding *bindings, size_t n,
                        const uint8_t run[16], scroll_hash sha256);
