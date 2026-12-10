/* air_translate.h - freestanding AIR bitcode inspector & SPIR-V translator.
 *
 * Bridges bitcode.h (LLVM bitstream walker) and air2spirv.h (SPIR-V
 * emitter) to inspect real Apple AIR bitcode blobs extracted from
 * .metallib containers and emit valid SPIR-V 1.0 modules.
 *
 * No libc, no allocation: caller provides bc_reader_t and output buffer.
 */
#ifndef IOSWINE_AIR_TRANSLATE_H
#define IOSWINE_AIR_TRANSLATE_H

#include <stdint.h>
#include <stddef.h>
#include "bitcode.h"
#include "air2spirv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* AIR feature / intrinsic flags discovered during bitcode inspection. */
#define A2S_FEAT_POSITION        (1u << 0)
#define A2S_FEAT_RENDER_TARGET   (1u << 1)
#define A2S_FEAT_BUFFER          (1u << 2)
#define A2S_FEAT_TEXTURE         (1u << 3)
#define A2S_FEAT_SAMPLER_STATE   (1u << 4)
#define A2S_FEAT_THREAD_POS_GRID (1u << 5)
#define A2S_FEAT_TEX_SAMPLE_2D   (1u << 6)
#define A2S_FEAT_TEX_SAMPLE_ARR  (1u << 7)
#define A2S_FEAT_TEX_READ_2D     (1u << 8)
#define A2S_FEAT_TEX_WRITE_2D    (1u << 9)
#define A2S_FEAT_FAST_MATH       (1u << 10)
#define A2S_FEAT_HALF_FLOAT      (1u << 11)
#define A2S_FEAT_CONVERT         (1u << 12)
#define A2S_FEAT_VISIBLE         (1u << 13)
/* air.compile.framebuffer_fetch_enable: permission only, not a read. */
#define A2S_FEAT_FB_FETCH_ENABLE (1u << 14)
/* An entry argument carries air.render_target, i.e. a consumed
 * [[color(n)]] input (Impeller advanced blends). */
#define A2S_FEAT_FB_FETCH        (1u << 15)

/* Return codes for a2s_inspect_air / a2s_translate_air. */
#define A2S_TR_OK 0
#define A2S_TR_ERR_BAD_ARG -1
#define A2S_TR_ERR_BITCODE -2
#define A2S_TR_ERR_NO_STAGE -3
#define A2S_TR_ERR_EMIT -4
/* Typed reject: the entry reads its render target ([[color(n)]]). The
 * template emitter cannot preserve the blend arithmetic, so it refuses
 * instead of substituting a texture/constant shader. See
 * a2s_emit_subpass_fetch_fragment for the SPIR-V input-attachment form. */
#define A2S_TR_ERR_UNSUPPORTED -5

typedef struct {
    a2s_stage_t stage;
    uint8_t has_stage;
    uint8_t is_visible;
    uint32_t features;          /* bitmask of A2S_FEAT_* */
    uint32_t block_count;       /* total subblocks walked */
    uint32_t func_block_count;  /* FUNCTION (12) subblocks walked */
    uint32_t inst_count;        /* total instruction records in FUNCTION blocks */
    uint32_t binop_count;
    uint32_t call_count;
    uint32_t load_count;
    uint32_t store_count;
    uint32_t gep_count;
    uint32_t truncated_records; /* records exceeding BC_MAX_OPERANDS */
    /* Framebuffer fetch reflection from per-argument AIR metadata. */
    uint32_t fb_fetch_count;      /* argument nodes tagged air.render_target */
    uint32_t fb_fetch_index;      /* color index (0 when not a literal) */
    uint32_t fb_fetch_components; /* 1..4 from air.arg_type_name, 0 unknown */
    uint8_t fb_fetch_half;        /* half-precision component type */
    uint8_t fb_fetch_int;         /* integer component type (unsupported) */
    uint32_t metadata_nodes;      /* METADATA NODE records seen */
} a2s_air_info_t;

const char *a2s_translate_error_string(int err);

/* Walk a real AIR bitcode blob (wrapped 0x0b17c0de or raw BC\xc0\xde)
 * and fill *info with its shader stage, AIR feature flags, and
 * instruction counts. Caller supplies a static/heap bc_reader_t. */
int a2s_inspect_air(const uint8_t *bc, uint32_t bc_size,
                    bc_reader_t *reader, a2s_air_info_t *info);

/* Inspect a real AIR bitcode blob and emit a valid SPIR-V 1.0 module
 * matching its stage and interface into words[0..capacity).
 * entry_hint is used as the SPIR-V OpEntryPoint name (defaults to
 * "main" if NULL or empty). If out_info is non-NULL, it receives the
 * inspection summary. */
int a2s_translate_air(const uint8_t *bc, uint32_t bc_size,
                      const char *entry_hint, bc_reader_t *reader,
                      uint32_t *words, uint32_t capacity,
                      uint32_t *out_count, a2s_air_info_t *out_info);

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_AIR_TRANSLATE_H */
