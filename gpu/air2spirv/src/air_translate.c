/* air_translate.c - freestanding AIR bitcode inspector & SPIR-V translator.
 *
 * Walks real Apple AIR LLVM bitcode blobs via bitcode.c and lowers
 * recognized shader stages and interfaces to valid SPIR-V 1.0 via
 * air2spirv.c. No libc, no dynamic allocation.
 */
#include "air_translate.h"
#include "a2s_common.h"

/* Substring match on a bounded byte slice [hay, hay + hay_len). */
static int a2s_mem_contains(const uint8_t *hay, size_t hay_len,
                            const char *needle)
{
    size_t nlen = a2s_strlen(needle);
    size_t i;
    size_t j;

    if (nlen == 0 || nlen > hay_len)
        return 0;
    for (i = 0; i <= hay_len - nlen; i++) {
        if (hay[i] != (uint8_t)needle[0])
            continue;
        for (j = 1; j < nlen; j++) {
            if (hay[i + j] != (uint8_t)needle[j])
                break;
        }
        if (j == nlen)
            return 1;
    }
    return 0;
}

static void a2s_scan_air_bytes(const uint8_t *p, size_t len,
                               a2s_air_info_t *info)
{
    if (len < 8)
        return;
    if (!info->has_stage) {
        if (a2s_mem_contains(p, len, "air.vertex")) {
            info->stage = A2S_STAGE_VERTEX;
            info->has_stage = 1;
        } else if (a2s_mem_contains(p, len, "air.fragment")) {
            info->stage = A2S_STAGE_FRAGMENT;
            info->has_stage = 1;
        } else if (a2s_mem_contains(p, len, "air.kernel")) {
            info->stage = A2S_STAGE_KERNEL;
            info->has_stage = 1;
        } else if (a2s_mem_contains(p, len, "air.visible")) {
            info->stage = A2S_STAGE_FRAGMENT;
            info->has_stage = 1;
            info->is_visible = 1;
            info->features |= A2S_FEAT_VISIBLE;
        }
    } else if (a2s_mem_contains(p, len, "air.visible")) {
        info->is_visible = 1;
        info->features |= A2S_FEAT_VISIBLE;
    }

    if (a2s_mem_contains(p, len, "air.position"))
        info->features |= A2S_FEAT_POSITION;
    if (a2s_mem_contains(p, len, "air.render_target"))
        info->features |= A2S_FEAT_RENDER_TARGET;
    if (a2s_mem_contains(p, len, "air.buffer"))
        info->features |= A2S_FEAT_BUFFER;
    if (a2s_mem_contains(p, len, "air.texture"))
        info->features |= A2S_FEAT_TEXTURE;
    if (a2s_mem_contains(p, len, "air.sampler_state"))
        info->features |= A2S_FEAT_SAMPLER_STATE;
    if (a2s_mem_contains(p, len, "air.thread_position_in_grid"))
        info->features |= A2S_FEAT_THREAD_POS_GRID;
    if (a2s_mem_contains(p, len, "air.sample_texture_2d_array"))
        info->features |= A2S_FEAT_TEX_SAMPLE_ARR | A2S_FEAT_TEX_SAMPLE_2D;
    else if (a2s_mem_contains(p, len, "air.sample_texture_2d"))
        info->features |= A2S_FEAT_TEX_SAMPLE_2D;
    if (a2s_mem_contains(p, len, "air.read_texture_2d"))
        info->features |= A2S_FEAT_TEX_READ_2D;
    if (a2s_mem_contains(p, len, "air.write_texture_2d"))
        info->features |= A2S_FEAT_TEX_WRITE_2D;
    if (a2s_mem_contains(p, len, "air.fast_"))
        info->features |= A2S_FEAT_FAST_MATH;
    if (a2s_mem_contains(p, len, "f16") || a2s_mem_contains(p, len, "half"))
        info->features |= A2S_FEAT_HALF_FLOAT;
    if (a2s_mem_contains(p, len, "air.convert."))
        info->features |= A2S_FEAT_CONVERT;
    if (a2s_mem_contains(p, len, "air.compile.framebuffer_fetch_enable"))
        info->features |= A2S_FEAT_FB_FETCH_ENABLE;
}

/* ---- metadata reflection -------------------------------------------- */

#define A2S_MD_MAX 16384u
enum { MD_OTHER = 0, MD_VALUE, MD_NODE, MD_S_RT, MD_S_ARGTYPE, MD_S_TYPE };

typedef struct {
    uint8_t kind[A2S_MD_MAX];
    uint8_t type_info[A2S_MD_MAX]; /* MD_S_TYPE: comps | 0x10 half | 0x20 int */
    uint64_t value[A2S_MD_MAX];    /* MD_VALUE: LLVM value id */
    uint32_t next;
} a2s_md_t;

static int a2s_streq(const uint8_t *p, uint32_t n, const char *lit)
{
    uint32_t i = 0;
    for (; lit[i]; i++)
        if (i >= n || p[i] != (uint8_t)lit[i])
            return 0;
    return i == n;
}

/* Classify one metadata string by content. */
static void a2s_md_string(a2s_md_t *md, const uint8_t *p, uint32_t n)
{
    uint32_t id = md->next++;
    if (id >= A2S_MD_MAX)
        return;
    md->kind[id] = MD_OTHER;
    if (a2s_streq(p, n, "air.render_target")) {
        md->kind[id] = MD_S_RT;
        return;
    }
    if (a2s_streq(p, n, "air.arg_type_name")) {
        md->kind[id] = MD_S_ARGTYPE;
        return;
    }
    {
        static const char *const names[] = {"float", "half", "int", "uint", "short", "ushort"};
        uint32_t k;
        for (k = 0; k < 6; k++) {
            uint32_t l = 0, c;
            while (names[k][l]) l++;
            if (n < l || n > l + 1)
                continue;
            for (c = 0; c < l && p[c] == (uint8_t)names[k][c]; c++) {}
            if (c != l)
                continue;
            c = n == l ? 1 : (uint32_t)(p[l] - '0');
            if (c < 1 || c > 4)
                continue;
            md->kind[id] = MD_S_TYPE;
            md->type_info[id] = (uint8_t)(c | (k == 1 ? 0x10 : 0) | (k >= 2 ? 0x20 : 0));
            return;
        }
    }
}

/* METADATA_STRINGS: [count, offset] blob = vbr6 lengths, then bytes. */
static void a2s_md_strings(a2s_md_t *md, const bc_event_t *ev)
{
    uint64_t count, off, bit = 0, pos;
    uint64_t i;
    if (ev->op_count < 2 || !ev->has_blob || !ev->blob)
        return;
    count = ev->ops[0];
    off = ev->ops[1];
    if (off > ev->blob_len)
        return;
    pos = off;
    for (i = 0; i < count; i++) {
        uint64_t len = 0, shift = 0;
        for (;;) {
            uint32_t chunk = 0, b;
            if (bit + 6 > off * 8 || shift > 30)
                return;
            for (b = 0; b < 6; b++, bit++)
                chunk |= (uint32_t)((ev->blob[bit >> 3] >> (bit & 7)) & 1u) << b;
            len |= (uint64_t)(chunk & 31u) << shift;
            shift += 5;
            if (!(chunk & 32u))
                break;
        }
        if (len > ev->blob_len - pos)
            return;
        a2s_md_string(md, ev->blob + pos, (uint32_t)len);
        pos += len;
    }
}

static uint8_t a2s_md_kind(const a2s_md_t *md, uint64_t ref)
{
    return ref == 0 || ref > md->next || ref > A2S_MD_MAX ? MD_OTHER : md->kind[ref - 1];
}

/* An argument node is {i32 argIndex, !"air.render_target", ...}; the
 * output (return) node starts directly with the string instead. */
static void a2s_md_node(a2s_md_t *md, const bc_event_t *ev, a2s_air_info_t *info)
{
    uint32_t id = md->next++;
    uint32_t i;
    info->metadata_nodes++;
    if (id < A2S_MD_MAX)
        md->kind[id] = MD_NODE;
    if (ev->op_count < 2 || a2s_md_kind(md, ev->ops[0]) != MD_VALUE ||
        a2s_md_kind(md, ev->ops[1]) != MD_S_RT)
        return;
    info->features |= A2S_FEAT_FB_FETCH;
    info->fb_fetch_count++;
    for (i = 2; i + 1 < ev->op_count; i++) {
        if (a2s_md_kind(md, ev->ops[i]) == MD_S_ARGTYPE &&
            a2s_md_kind(md, ev->ops[i + 1]) == MD_S_TYPE) {
            uint8_t t = md->type_info[ev->ops[i + 1] - 1];
            info->fb_fetch_components = t & 7u;
            info->fb_fetch_half = (t & 0x10) != 0;
            info->fb_fetch_int = (t & 0x20) != 0;
        }
    }
}

static void a2s_md_record(a2s_md_t *md, const bc_event_t *ev, a2s_air_info_t *info)
{
    switch (ev->code) {
    case 1: /* STRING_OLD */
        if (ev->has_blob && ev->blob)
            a2s_md_string(md, ev->blob, ev->blob_len);
        else {
            uint8_t tmp[BC_MAX_OPERANDS];
            uint32_t i;
            for (i = 0; i < ev->op_count; i++)
                tmp[i] = (uint8_t)ev->ops[i];
            a2s_md_string(md, tmp, ev->op_count);
        }
        return;
    case 35: /* STRINGS */
        a2s_md_strings(md, ev);
        return;
    case 2: /* VALUE */
        if (md->next < A2S_MD_MAX) {
            md->kind[md->next] = MD_VALUE;
            md->value[md->next] = ev->op_count > 1 ? ev->ops[1] : 0;
        }
        md->next++;
        return;
    case 3: case 5: /* NODE, DISTINCT_NODE */
        a2s_md_node(md, ev, info);
        return;
    case 4: case 6: case 10: case 36: case 37: case 38: case 39:
        /* NAME, KIND, NAMED_NODE, GLOBAL_DECL_ATTACHMENT, ...: no id */
        return;
    default:
        if (md->next < A2S_MD_MAX)
            md->kind[md->next] = MD_OTHER;
        md->next++;
        return;
    }
}

int a2s_inspect_air(const uint8_t *bc, uint32_t bc_size,
                    bc_reader_t *reader, a2s_air_info_t *info)
{
    uint32_t block_stack[BC_MAX_DEPTH];
    uint32_t depth = 0;
    bc_event_t ev;
    int rc;
    static a2s_md_t md; /* not reentrant; single-threaded compiler path */

    if (!bc || bc_size == 0 || !reader || !info)
        return A2S_TR_ERR_BAD_ARG;
    a2s_memset(info, 0, sizeof(*info));
    md.next = 0;

    rc = bc_open(bc, bc_size, reader);
    if (rc != BC_OK)
        return A2S_TR_ERR_BITCODE;

    for (;;) {
        rc = bc_next(reader, &ev);
        if (rc != BC_OK)
            return A2S_TR_ERR_BITCODE;
        if (ev.kind == BC_EV_EOF)
            break;
        if (ev.kind == BC_EV_BLOCK_ENTER) {
            info->block_count++;
            if (ev.block_id == BC_FUNCTION_BLOCK_ID)
                info->func_block_count++;
            if (depth < BC_MAX_DEPTH)
                block_stack[depth] = ev.block_id;
            depth++;
            continue;
        }
        if (ev.kind == BC_EV_BLOCK_END) {
            if (depth > 0)
                depth--;
            continue;
        }
        if (ev.kind == BC_EV_RECORD) {
            uint32_t cur_block = (depth > 0 && depth <= BC_MAX_DEPTH)
                                     ? block_stack[depth - 1]
                                     : 0u;
            if (ev.ops_truncated)
                info->truncated_records++;
            if (cur_block == BC_METADATA_BLOCK_ID)
                a2s_md_record(&md, &ev, info);
            if (ev.has_blob && ev.blob != NULL && ev.blob_len > 0) {
                a2s_scan_air_bytes(ev.blob, ev.blob_len, info);
            } else if ((cur_block == BC_METADATA_BLOCK_ID ||
                        cur_block == BC_VALUE_SYMTAB_BLOCK_ID ||
                        cur_block == BC_STRTAB_BLOCK_ID) &&
                       ev.op_count >= 4) {
                uint8_t tmp[BC_MAX_OPERANDS];
                uint32_t i;
                uint32_t n = 0;
                for (i = 0; i < ev.op_count; i++) {
                    uint64_t v = ev.ops[i];
                    if (v >= 32u && v <= 126u)
                        tmp[n++] = (uint8_t)v;
                }
                if (n >= 8)
                    a2s_scan_air_bytes(tmp, n, info);
            }
            if (cur_block == BC_FUNCTION_BLOCK_ID &&
                ev.code != BC_FUNC_DECLAREBLOCKS) {
                info->inst_count++;
                if (ev.code == BC_FUNC_INST_BINOP)
                    info->binop_count++;
                else if (ev.code == BC_FUNC_INST_CALL)
                    info->call_count++;
                else if (ev.code == BC_FUNC_INST_LOAD)
                    info->load_count++;
                else if (ev.code == BC_FUNC_INST_STORE)
                    info->store_count++;
                else if (ev.code == BC_FUNC_INST_GEP)
                    info->gep_count++;
            }
        }
    }

    return A2S_TR_OK;
}

int a2s_translate_air(const uint8_t *bc, uint32_t bc_size,
                      const char *entry_hint, bc_reader_t *reader,
                      uint32_t *words, uint32_t capacity,
                      uint32_t *out_count, a2s_air_info_t *out_info)
{
    a2s_air_info_t info;
    const char *name = (entry_hint && entry_hint[0] != '\0') ? entry_hint : "main";
    int rc;

    if (!bc || bc_size == 0 || !reader || !words || !out_count)
        return A2S_TR_ERR_BAD_ARG;

    rc = a2s_inspect_air(bc, bc_size, reader, &info);
    if (rc != A2S_TR_OK)
        return rc;
    if (out_info)
        a2s_memcpy(out_info, &info, sizeof(info));
    if (!info.has_stage)
        return A2S_TR_ERR_NO_STAGE;
    /* Never replace a consumed [[color(n)]] read by a template. */
    if (info.stage == A2S_STAGE_FRAGMENT && (info.features & A2S_FEAT_FB_FETCH))
        return A2S_TR_ERR_UNSUPPORTED;

    if (info.stage == A2S_STAGE_VERTEX) {
        if ((info.features & (A2S_FEAT_TEXTURE | A2S_FEAT_TEX_SAMPLE_2D)) != 0) {
            rc = a2s_emit_textured_vertex(name, words, capacity, out_count);
        } else {
            a2s_function_t fn;
            a2s_memset(&fn, 0, sizeof(fn));
            fn.entry_name = name;
            fn.stage = A2S_STAGE_VERTEX;
            fn.in_location = 0;
            rc = a2s_emit(&fn, words, capacity, out_count);
        }
    } else if (info.stage == A2S_STAGE_FRAGMENT) {
        if ((info.features & (A2S_FEAT_TEX_SAMPLE_2D | A2S_FEAT_TEX_READ_2D |
                              A2S_FEAT_TEXTURE)) != 0) {
            rc = a2s_emit_textured_fragment(name, words, capacity, out_count);
        } else {
            a2s_function_t fn;
            a2s_memset(&fn, 0, sizeof(fn));
            fn.entry_name = name;
            fn.stage = A2S_STAGE_FRAGMENT;
            fn.color[0] = 1.0f;
            fn.color[1] = 1.0f;
            fn.color[2] = 1.0f;
            fn.color[3] = 1.0f;
            rc = a2s_emit(&fn, words, capacity, out_count);
        }
    } else if (info.stage == A2S_STAGE_KERNEL) {
        rc = a2s_emit_compute_kernel(name, 1, 1, 1, words, capacity, out_count);
    } else {
        return A2S_TR_ERR_NO_STAGE;
    }

    return rc == A2S_OK ? A2S_TR_OK : A2S_TR_ERR_EMIT;
}

const char *a2s_translate_error_string(int err)
{
    switch (err) {
    case A2S_TR_OK: return "ok";
    case A2S_TR_ERR_BAD_ARG: return "bad argument";
    case A2S_TR_ERR_BITCODE: return "bitcode walk failed";
    case A2S_TR_ERR_NO_STAGE: return "no shader stage";
    case A2S_TR_ERR_EMIT: return "SPIR-V emission failed";
    case A2S_TR_ERR_UNSUPPORTED: return "framebuffer fetch requires the real compiler path";
    default: return "unknown error";
    }
}
