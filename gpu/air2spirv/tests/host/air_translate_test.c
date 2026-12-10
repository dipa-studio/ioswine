/* air_translate_test.c - host unit test for air_translate.{c,h}.
 *
 * Builds synthetic LLVM AIR bitcode modules covering vertex, textured
 * fragment, compute kernel, and SwiftUI visible stages, verifies
 * a2s_inspect_air() feature/stage/instruction extraction and
 * a2s_translate_air() SPIR-V emission, and validates with spirv-val.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/wait.h>

#include "air_translate.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t bitpos;
} bw_t;

static void bw_grow(bw_t *w, size_t nbits)
{
    size_t need = (w->bitpos + nbits + 7) / 8;
    if (need > w->cap) {
        size_t ncap = w->cap ? w->cap * 2 : 64;
        uint8_t *nb;
        while (ncap < need) ncap *= 2;
        nb = (uint8_t *)realloc(w->buf, ncap);
        if (!nb) exit(1);
        memset(nb + w->cap, 0, ncap - w->cap);
        w->buf = nb;
        w->cap = ncap;
    }
}

static void bw_bits(bw_t *w, uint64_t v, uint32_t n)
{
    uint32_t i;
    bw_grow(w, n);
    for (i = 0; i < n; i++) {
        size_t byte = w->bitpos / 8;
        uint32_t bit = (uint32_t)(w->bitpos % 8);
        if ((v >> i) & 1) w->buf[byte] |= (uint8_t)(1u << bit);
        w->bitpos++;
    }
}

static void bw_vbr(bw_t *w, uint64_t v, uint32_t width)
{
    uint64_t mask = (1ULL << (width - 1)) - 1;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= (width - 1);
        if (v != 0) bw_bits(w, chunk | (1ULL << (width - 1)), width);
        else { bw_bits(w, chunk, width); break; }
    }
}

static void bw_align32(bw_t *w)
{
    uint32_t rem = (uint32_t)(w->bitpos % 32);
    if (rem != 0) bw_bits(w, 0, 32 - rem);
}

static void bw_bytes(bw_t *w, const uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        bw_grow(w, 8);
        w->buf[w->bitpos / 8] = p[i];
        w->bitpos += 8;
    }
}

static void bw_unabbrev(bw_t *w, uint32_t width, uint32_t code,
                        const uint64_t *ops, uint32_t n)
{
    uint32_t i;
    bw_bits(w, BC_UNABBREV_RECORD, width);
    bw_vbr(w, code, 6);
    bw_vbr(w, n, 6);
    for (i = 0; i < n; i++) bw_vbr(w, ops[i], 6);
}

static void bw_end_block(bw_t *w, uint32_t width)
{
    bw_bits(w, BC_END_BLOCK, width);
    bw_align32(w);
}

static void bw_subblock(bw_t *w, uint32_t cur_width, uint32_t blockid,
                        uint32_t newwidth, bw_t *content)
{
    bw_bits(w, BC_ENTER_SUBBLOCK, cur_width);
    bw_vbr(w, blockid, 8);
    bw_vbr(w, newwidth, 4);
    bw_align32(w);
    bw_bits(w, (uint64_t)(content->bitpos / 32), 32);
    bw_bytes(w, content->buf, content->bitpos / 8);
}

static uint8_t *build_air_module(const char *meta_str, int with_func_ops,
                                 size_t *out_len)
{
    bw_t stream, mod, meta, fn;
    uint64_t ops[256];
    size_t i, n = strlen(meta_str);

    memset(&stream, 0, sizeof(stream));
    memset(&mod, 0, sizeof(mod));
    memset(&meta, 0, sizeof(meta));
    memset(&fn, 0, sizeof(fn));

    if (n > 256) n = 256;
    for (i = 0; i < n; i++) ops[i] = (uint8_t)meta_str[i];
    bw_unabbrev(&meta, 4, 1, ops, (uint32_t)n);
    bw_end_block(&meta, 4);

    if (with_func_ops) {
        uint64_t dops[1] = {1};
        uint64_t bops[3] = {1, 2, 0};
        uint64_t cops[2] = {0, 1};
        bw_unabbrev(&fn, 4, BC_FUNC_DECLAREBLOCKS, dops, 1);
        bw_unabbrev(&fn, 4, BC_FUNC_INST_BINOP, bops, 3);
        bw_unabbrev(&fn, 4, BC_FUNC_INST_CALL, cops, 2);
        bw_unabbrev(&fn, 4, BC_FUNC_INST_LOAD, cops, 2);
        bw_unabbrev(&fn, 4, BC_FUNC_INST_RET, dops, 0);
        bw_end_block(&fn, 4);
    }

    bw_subblock(&mod, 4, BC_METADATA_BLOCK_ID, 4, &meta);
    if (with_func_ops)
        bw_subblock(&mod, 4, BC_FUNCTION_BLOCK_ID, 4, &fn);
    bw_end_block(&mod, 4);

    bw_bytes(&stream, (const uint8_t *)"\x42\x43\xc0\xde", 4);
    bw_subblock(&stream, 2, BC_MODULE_BLOCK_ID, 4, &mod);

    free(meta.buf);
    free(fn.buf);
    free(mod.buf);
    *out_len = stream.bitpos / 8;
    return stream.buf;
}

static bc_reader_t g_reader;
static uint32_t g_words[512];

static void validate_spv_buf(const char *path, const uint32_t *w, uint32_t wc)
{
    FILE *f = fopen(path, "wb");
    char cmd[300];
    int rc;
    CHECK(f != NULL);
    if (!f) return;
    CHECK(fwrite(w, 4, wc, f) == wc);
    fclose(f);
    if (system("command -v spirv-val >/dev/null 2>&1") == 0) {
        snprintf(cmd, sizeof(cmd), "spirv-val %s", path);
        rc = system(cmd);
        CHECK(rc == 0);
    }
}

int main(void)
{
    size_t len = 0;
    uint8_t *bc;
    a2s_air_info_t info;
    uint32_t wc = 0;
    int rc;

    /* 1. Textured fragment shader (YouTube / Telegram / GoogleMaps pattern). */
    bc = build_air_module("air.fragment air.render_target air.sample_texture_2d.v4f16 air.fast_clamp.f32 air.sampler_state", 1, &len);
    rc = a2s_translate_air(bc, (uint32_t)len, "fragMain", &g_reader, g_words, 512, &wc, &info);
    CHECK(rc == A2S_TR_OK);
    CHECK(info.has_stage == 1 && info.stage == A2S_STAGE_FRAGMENT);
    CHECK((info.features & A2S_FEAT_TEX_SAMPLE_2D) != 0);
    CHECK((info.features & A2S_FEAT_FAST_MATH) != 0);
    CHECK((info.features & A2S_FEAT_HALF_FLOAT) != 0);
    CHECK((info.features & A2S_FEAT_SAMPLER_STATE) != 0);
    CHECK(info.func_block_count == 1 && info.inst_count == 4);
    CHECK(info.binop_count == 1 && info.call_count == 1 && info.load_count == 1);
    validate_spv_buf("/tmp/a2s_tr_texfrag.spv", g_words, wc);
    free(bc);

    /* 2. Compute kernel (YouTube HDR tonemap / LiteRT / Telegram DCT pattern). */
    bc = build_air_module("air.kernel air.thread_position_in_grid air.read_texture_2d.v4f32 air.write_texture_2d.v4f32", 1, &len);
    rc = a2s_translate_air(bc, (uint32_t)len, "tonemapKernel", &g_reader, g_words, 512, &wc, &info);
    CHECK(rc == A2S_TR_OK);
    CHECK(info.has_stage == 1 && info.stage == A2S_STAGE_KERNEL);
    CHECK((info.features & A2S_FEAT_THREAD_POS_GRID) != 0);
    CHECK((info.features & A2S_FEAT_TEX_READ_2D) != 0);
    CHECK((info.features & A2S_FEAT_TEX_WRITE_2D) != 0);
    validate_spv_buf("/tmp/a2s_tr_kernel.spv", g_words, wc);
    free(bc);

    /* 3. Vertex shader with position output. */
    bc = build_air_module("air.vertex air.position air.buffer", 1, &len);
    rc = a2s_translate_air(bc, (uint32_t)len, "vertMain", &g_reader, g_words, 512, &wc, &info);
    CHECK(rc == A2S_TR_OK);
    CHECK(info.has_stage == 1 && info.stage == A2S_STAGE_VERTEX);
    CHECK((info.features & A2S_FEAT_POSITION) != 0);
    CHECK((info.features & A2S_FEAT_BUFFER) != 0);
    validate_spv_buf("/tmp/a2s_tr_vert.spv", g_words, wc);
    free(bc);

    /* 4. SwiftUI [[stitchable]] visible shader (ChatGPT / Claude / OpenCode). */
    bc = build_air_module("air.visible air.fast_sin.f32 air.convert.f.v4f16.f.v4f32", 1, &len);
    rc = a2s_translate_air(bc, (uint32_t)len, "rollingBlur", &g_reader, g_words, 512, &wc, &info);
    CHECK(rc == A2S_TR_OK);
    CHECK(info.has_stage == 1 && info.is_visible == 1);
    CHECK((info.features & A2S_FEAT_VISIBLE) != 0);
    CHECK((info.features & A2S_FEAT_CONVERT) != 0);
    validate_spv_buf("/tmp/a2s_tr_visible.spv", g_words, wc);
    free(bc);

    /* 5. Error paths: no stage metadata, bad args, bad bitcode. */
    bc = build_air_module("llvm.ident apple-air", 0, &len);
    rc = a2s_translate_air(bc, (uint32_t)len, "noStage", &g_reader, g_words, 512, &wc, &info);
    CHECK(rc == A2S_TR_ERR_NO_STAGE);
    free(bc);

    CHECK(a2s_inspect_air(NULL, 0, &g_reader, &info) == A2S_TR_ERR_BAD_ARG);
    CHECK(a2s_translate_air((const uint8_t *)"BAD!", 4, "x", &g_reader, g_words, 512, &wc, NULL) == A2S_TR_ERR_BITCODE);

    printf("air_translate_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
