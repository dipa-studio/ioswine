/*
 * MIT License
 *
 * IOSwineGLEngine OpenGL ES 2.0 GLIFunctionDispatch implementation.
 * Preserves 100% Step 0 stub behavior when IOSWINE_GLES_HELPER_SOCK is unset,
 * and forwards core GLES 2.0 calls over IWG1 (batched into IWG_OP_BATCH) to
 * gpu/gles-helper when IOSWINE_GLES_HELPER_SOCK is set.
 *
 * Freestanding guest Mach-O code (no Apple SDK headers, only libSystem imports)
 * that also builds natively for host unit tests under IOSWINE_GLES_HOST_TEST.
 */
#include "gles_abi.h"
#include "gles_client.h"

#ifdef IOSWINE_GLES_HOST_TEST
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#else
extern void *calloc(size_t nmemb, size_t size);
extern void  free(void *ptr);
extern void *memset(void *s, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
extern size_t strlen(const char *s);
extern char *getenv(const char *name);
extern long write(int fd, const void *buf, size_t count);
#endif

static int g_trace_state = -1;

int ioswine_gles_trace_enabled(void) {
    if (g_trace_state < 0) {
        const char *v = getenv("IOSWINE_GLES_TRACE");
        g_trace_state = (v && v[0] == '1' && v[1] == '\0') ? 1 : 0;
    }
    return g_trace_state;
}

void ioswine_gles_set_trace(int on) {
    g_trace_state = on ? 1 : 0;
}

static size_t append_str(char *dst, size_t cap, size_t pos, const char *s) {
    if (!s) s = "(null)";
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    return pos;
}

static size_t append_hex(char *dst, size_t cap, size_t pos, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    char tmp[18];
    size_t n = 0;
    pos = append_str(dst, cap, pos, "0x");
    if (!v) return append_str(dst, cap, pos, "0");
    while (v && n < sizeof(tmp)) {
        tmp[n++] = hex[v & 0xfu];
        v >>= 4;
    }
    while (n && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

static size_t append_i32(char *dst, size_t cap, size_t pos, int32_t v) {
    char tmp[16];
    size_t n = 0;
    uint32_t u;
    if (v < 0) {
        if (pos + 1 < cap) dst[pos++] = '-';
        u = (uint32_t)(-(int64_t)v);
    } else {
        u = (uint32_t)v;
    }
    if (!u) return append_str(dst, cap, pos, "0");
    while (u && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (u % 10u));
        u /= 10u;
    }
    while (n && pos + 1 < cap) dst[pos++] = tmp[--n];
    return pos;
}

void ioswine_gles_diag_log(const char *msg) {
    if (!msg) return;
    char buf[320];
    size_t pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "[ioswine-gles] ");
    pos = append_str(buf, sizeof(buf), pos, msg);
    if (pos + 1 < sizeof(buf)) buf[pos++] = '\n';
    (void)write(2, buf, pos);
}

void ioswine_gles_trace_log(const char *msg) {
    if (!ioswine_gles_trace_enabled() || !msg) return;
    ioswine_gles_diag_log(msg);
}

static void trace_u32(const char *name, uint32_t a0) {
    if (!ioswine_gles_trace_enabled()) return;
    char buf[192];
    size_t pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "[ioswine-gles] ");
    pos = append_str(buf, sizeof(buf), pos, name);
    pos = append_str(buf, sizeof(buf), pos, "(");
    pos = append_hex(buf, sizeof(buf), pos, a0);
    pos = append_str(buf, sizeof(buf), pos, ")\n");
    (void)write(2, buf, pos);
}

static void trace_u32_2(const char *name, uint32_t a0, uint32_t a1) {
    if (!ioswine_gles_trace_enabled()) return;
    char buf[192];
    size_t pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "[ioswine-gles] ");
    pos = append_str(buf, sizeof(buf), pos, name);
    pos = append_str(buf, sizeof(buf), pos, "(");
    pos = append_hex(buf, sizeof(buf), pos, a0);
    pos = append_str(buf, sizeof(buf), pos, ", ");
    pos = append_hex(buf, sizeof(buf), pos, a1);
    pos = append_str(buf, sizeof(buf), pos, ")\n");
    (void)write(2, buf, pos);
}

static void trace_i32_4(const char *name, int32_t a0, int32_t a1, int32_t a2, int32_t a3) {
    if (!ioswine_gles_trace_enabled()) return;
    char buf[192];
    size_t pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "[ioswine-gles] ");
    pos = append_str(buf, sizeof(buf), pos, name);
    pos = append_str(buf, sizeof(buf), pos, "(");
    pos = append_i32(buf, sizeof(buf), pos, a0);
    pos = append_str(buf, sizeof(buf), pos, ", ");
    pos = append_i32(buf, sizeof(buf), pos, a1);
    pos = append_str(buf, sizeof(buf), pos, ", ");
    pos = append_i32(buf, sizeof(buf), pos, a2);
    pos = append_str(buf, sizeof(buf), pos, ", ");
    pos = append_i32(buf, sizeof(buf), pos, a3);
    pos = append_str(buf, sizeof(buf), pos, ")\n");
    (void)write(2, buf, pos);
}

static void trace_str_arg(const char *name, uint32_t a0, const char *s) {
    if (!ioswine_gles_trace_enabled()) return;
    char buf[256];
    size_t pos = 0;
    pos = append_str(buf, sizeof(buf), pos, "[ioswine-gles] ");
    pos = append_str(buf, sizeof(buf), pos, name);
    pos = append_str(buf, sizeof(buf), pos, "(");
    pos = append_hex(buf, sizeof(buf), pos, a0);
    pos = append_str(buf, sizeof(buf), pos, ", \"");
    pos = append_str(buf, sizeof(buf), pos, s);
    pos = append_str(buf, sizeof(buf), pos, "\")\n");
    (void)write(2, buf, pos);
}

static inline void note_call(GLIContext ctx) {
    if (ctx) ctx->gl_call_count++;
}

static inline void set_local_error(GLIContext ctx, GLenum err) {
    if (ctx && ctx->gl_error == IOSWINE_GL_NO_ERROR) ctx->gl_error = err;
}

static inline int is_remote(GLIContext ctx) {
    return ctx && ctx->remote != 0;
}

void ioswine_gles_init_context(IOSwineGLContext *ctx, uint32_t api_flags, void *shared_state) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->magic = IOSWINE_GL_CTX_MAGIC;
    ctx->api_flags = api_flags;
    ctx->shared_state = shared_state;
    ctx->gl_error = IOSWINE_GL_NO_ERROR;
    ctx->clear_depth = 1.0f;
    ctx->viewport[2] = 393;
    ctx->viewport[3] = 852;
    ctx->scissor[2] = 393;
    ctx->scissor[3] = 852;
    ctx->active_texture = IOSWINE_GL_TEXTURE0;
    ctx->rb_width = 393;
    ctx->rb_height = 852;
    ctx->rb_format = IOSWINE_GL_RGBA8;
    ctx->pack_alignment = 4;
    ctx->unpack_alignment = 4;
    ctx->color_mask[0] = 1;
    ctx->color_mask[1] = 1;
    ctx->color_mask[2] = 1;
    ctx->color_mask[3] = 1;
    ctx->depth_mask = 1;
    ctx->next_tex = 1;
    ctx->next_buf = 1;
    ctx->next_fbo = 1;
    ctx->next_rbo = 1;
    ctx->next_vao = 1;
    ctx->next_shader = 1;
    ctx->next_program = 1;
    ctx->next_query = 1;
}

/* ---------- FBO <-> COLOR_ATTACHMENT0 RBO mapping ---------- */

void ioswine_gles_record_fbo_rbo(IOSwineGLContext *ctx, GLuint fbo, GLuint rbo) {
    if (!ctx || fbo == 0) return;
    uint32_t free_idx = IOSWINE_FBO_RBO_MAP_CAP;
    for (uint32_t i = 0; i < IOSWINE_FBO_RBO_MAP_CAP; i++) {
        if (ctx->fbo_rbo_map[i].fbo == fbo) {
            ctx->fbo_rbo_map[i].color_rbo = rbo;
            if (rbo == 0) ctx->fbo_rbo_map[i].fbo = 0;
            return;
        }
        if (free_idx == IOSWINE_FBO_RBO_MAP_CAP && ctx->fbo_rbo_map[i].fbo == 0) {
            free_idx = i;
        }
    }
    if (rbo != 0 && free_idx < IOSWINE_FBO_RBO_MAP_CAP) {
        ctx->fbo_rbo_map[free_idx].fbo = fbo;
        ctx->fbo_rbo_map[free_idx].color_rbo = rbo;
    }
}

GLuint ioswine_gles_find_fbo_for_rbo(const IOSwineGLContext *ctx, GLuint rbo) {
    if (!ctx || rbo == 0) return 0;
    for (uint32_t i = 0; i < IOSWINE_FBO_RBO_MAP_CAP; i++) {
        if (ctx->fbo_rbo_map[i].fbo != 0 && ctx->fbo_rbo_map[i].color_rbo == rbo) {
            return ctx->fbo_rbo_map[i].fbo;
        }
    }
    return 0;
}

void ioswine_gles_forget_fbo(IOSwineGLContext *ctx, GLuint fbo) {
    if (!ctx || fbo == 0) return;
    for (uint32_t i = 0; i < IOSWINE_FBO_RBO_MAP_CAP; i++) {
        if (ctx->fbo_rbo_map[i].fbo == fbo) {
            ctx->fbo_rbo_map[i].fbo = 0;
            ctx->fbo_rbo_map[i].color_rbo = 0;
        }
    }
    if (ctx->view_fbo == fbo) ctx->view_fbo = 0;
}

void ioswine_gles_forget_rbo(IOSwineGLContext *ctx, GLuint rbo) {
    if (!ctx || rbo == 0) return;
    for (uint32_t i = 0; i < IOSWINE_FBO_RBO_MAP_CAP; i++) {
        if (ctx->fbo_rbo_map[i].color_rbo == rbo) {
            ctx->fbo_rbo_map[i].fbo = 0;
            ctx->fbo_rbo_map[i].color_rbo = 0;
        }
    }
    if (ctx->view_rbo == rbo) {
        /* Keep the generational drawable ID until unbind. A deleted color
         * renderbuffer is not a request to present the virtual default FBO. */
        ctx->view_fbo = 0;
    }
}

/* Sign dispatch entries with IA/0 so arm64e OpenGLES.framework braaz thunks
 * authenticate under both real arm64e and qemu-user (QEMU_CPU=max); when user
 * PAC keys are disabled for arm64 tasks on device, xpaci/paciza are NOPs. */
ioswine_gli_fn_t ioswine_gles_sign_function(ioswine_gli_fn_t fn) {
    if (!fn) return NULL;
#if defined(__aarch64__) && !defined(IOSWINE_GLES_HOST_TEST)
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)fn;
    __asm__ volatile(
        ".inst 0xdac143e0\n" /* xpaci x0 */
        ".inst 0xdac123e0\n" /* paciza x0 */
        : "+r"(x0)
    );
    return (ioswine_gli_fn_t)(uintptr_t)x0;
#else
    return fn;
#endif
}

/* ---------- Pixel sizing & object list helpers ---------- */

static uint32_t tex_format_bpp(GLenum format, GLenum type) {
    uint32_t comps = 0;
    switch (format) {
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_RED_EXT:
        comps = 1;
        break;
    case GL_LUMINANCE_ALPHA:
    case GL_RG_EXT:
        comps = 2;
        break;
    case GL_RGB:
    case GL_SRGB_EXT:
        comps = 3;
        break;
    case GL_RGBA:
    case GL_BGRA_EXT:
    case GL_SRGB_ALPHA_EXT:
        comps = 4;
        break;
    default:
        return 0;
    }

    switch (type) {
    case GL_UNSIGNED_BYTE:
        return comps;
    case GL_UNSIGNED_SHORT_5_6_5:
        return (format == GL_RGB) ? 2u : 0u;
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        return (format == GL_RGBA) ? 2u : 0u;
    case GL_HALF_FLOAT_OES:
    case GL_HALF_FLOAT:
        return comps * 2u;
    case GL_FLOAT:
        return comps * 4u;
    default:
        return 0;
    }
}

static int calc_tex_min_bytes(GLsizei width, GLsizei height, uint32_t bpp,
                              int32_t alignment, size_t *out_bytes) {
    if (width < 0 || height < 0 || bpp == 0) return -1;
    if (alignment != 1 && alignment != 2 && alignment != 4 && alignment != 8) alignment = 4;
    if (width == 0 || height == 0) {
        *out_bytes = 0;
        return 0;
    }
    uint64_t row = (uint64_t)width * (uint64_t)bpp;
    uint64_t a = (uint64_t)alignment;
    uint64_t aligned = (row + a - 1u) & ~(a - 1u);
    if (aligned < row) return -1;
    if ((uint64_t)(height - 1) > (IWG_MAX_MESSAGE / aligned)) return -1;
    uint64_t min_b = aligned * (uint64_t)(height - 1) + row;
    if (min_b > IWG_MAX_MESSAGE) return -1;
    *out_bytes = (size_t)min_b;
    return 0;
}

static void remote_gen_ids(GLIContext ctx, uint32_t op, GLsizei n, GLuint *ids) {
    if (n < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (!ids || n == 0) return;
    memset(ids, 0, (size_t)n * sizeof(GLuint));
    GLsizei done = 0;
    while (done < n) {
        uint32_t chunk = (uint32_t)(n - done);
        if (chunk > IWG_MAX_GEN_COUNT) chunk = IWG_MAX_GEN_COUNT;
        IwgU32Req req = { .value = chunk };
        size_t rlen = (size_t)chunk * sizeof(uint32_t);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, op, &req, sizeof(req),
                                    ids + done, &rlen, &st) != 0 ||
            st != IWG_OK || rlen != (size_t)chunk * sizeof(uint32_t)) {
            return;
        }
        done += (GLsizei)chunk;
    }
}

static void remote_delete_ids(GLIContext ctx, uint32_t op, GLsizei n, const GLuint *ids) {
    if (n < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (!ids || n == 0) return;
    GLsizei done = 0;
    while (done < n) {
        uint32_t chunk = (uint32_t)(n - done);
        if (chunk > IWG_MAX_GEN_COUNT) chunk = IWG_MAX_GEN_COUNT;
        IwgU32Req hdr = { .value = chunk };
        (void)ioswine_gles_client_enqueue2(ctx, op, &hdr, sizeof(hdr),
                                           ids + done, (size_t)chunk * sizeof(uint32_t));
        done += (GLsizei)chunk;
    }
}

/* ---------- Fallback no-op ---------- */

static void gl_noop_slot(GLIContext ctx) {
    note_call(ctx);
    ioswine_gles_trace_log("gl<unimplemented>()");
}

/* ---------- Queries & Core State ---------- */

void ioswine_gles_rebuild_ext_tokens(IOSwineGLContext *ctx) {
    if (!ctx) return;
    ctx->ext_token_count = 0;
    size_t n = strlen(ctx->extensions_str);
    if (n >= sizeof(ctx->ext_tokens_buf)) n = sizeof(ctx->ext_tokens_buf) - 1u;
    memcpy(ctx->ext_tokens_buf, ctx->extensions_str, n);
    ctx->ext_tokens_buf[n] = '\0';

    char *p = ctx->ext_tokens_buf;
    while (*p && ctx->ext_token_count < IOSWINE_MAX_EXT_TOKENS) {
        while (*p == ' ') p++;
        if (!*p) break;
        ctx->ext_tokens[ctx->ext_token_count++] = p;
        while (*p && *p != ' ') p++;
        if (*p == ' ') *p++ = '\0';
    }
}

void ioswine_gles_cleanup_mapped_bufs(IOSwineGLContext *ctx) {
    if (!ctx) return;
    for (size_t i = 0; i < IOSWINE_MAX_MAPPED_BUFS; i++) {
        if (ctx->mapped_bufs[i].data) {
            free(ctx->mapped_bufs[i].data);
            ctx->mapped_bufs[i].data = NULL;
        }
        ctx->mapped_bufs[i].target = 0;
        ctx->mapped_bufs[i].buf_id = 0;
        ctx->mapped_bufs[i].offset = 0;
        ctx->mapped_bufs[i].length = 0;
        ctx->mapped_bufs[i].access = 0;
    }
}

static const GLubyte *gl_get_string(GLIContext ctx, GLenum name) {
    note_call(ctx);
    trace_u32("glGetString", name);
    int es3 = (ctx && (ctx->is_es3 || (!ctx->remote && (ctx->api_flags & IOSWINE_GLI_CTX_FLAG_ES3)))) ? 1 : 0;
    switch (name) {
    case IOSWINE_GL_VENDOR:
        return (const GLubyte *)"IOSwine";
    case IOSWINE_GL_RENDERER:
        if (is_remote(ctx) && ctx->renderer_str[0]) {
            return (const GLubyte *)ctx->renderer_str;
        }
        return (const GLubyte *)(es3 ? "IOSwine GLES 3.0 Step0" : "IOSwine GLES 2.0 Step0");
    case IOSWINE_GL_VERSION:
        return (const GLubyte *)(es3 ? "OpenGL ES 3.0 IOSwine" : "OpenGL ES 2.0 IOSwine");
    case IOSWINE_GL_SHADING_LANGUAGE_VERSION:
        return (const GLubyte *)(es3 ? "OpenGL ES GLSL ES 3.00" : "OpenGL ES GLSL ES 1.00");
    case IOSWINE_GL_EXTENSIONS:
        if (is_remote(ctx)) {
            return (const GLubyte *)ctx->extensions_str;
        }
        return (const GLubyte *)"";
    default:
        if (is_remote(ctx)) {
            IwgU32Req req = { .value = name };
            (void)ioswine_gles_client_rpc(ctx, IWG_OP_GET_STRING, &req, sizeof(req),
                                          NULL, NULL, NULL);
        } else {
            set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
        }
        return NULL;
    }
}

static const GLubyte *gl_get_stringi(GLIContext ctx, GLenum name, GLuint index) {
    note_call(ctx);
    trace_u32_2("glGetStringi", name, index);
    if (name != IOSWINE_GL_EXTENSIONS) {
        set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
        return NULL;
    }
    if (!ctx || index >= ctx->ext_token_count) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return NULL;
    }
    return (const GLubyte *)ctx->ext_tokens[index];
}

static GLenum gl_get_error(GLIContext ctx) {
    note_call(ctx);
    GLenum err = IOSWINE_GL_NO_ERROR;
    if (is_remote(ctx)) {
        if (ctx->gl_error != IOSWINE_GL_NO_ERROR) {
            err = ctx->gl_error;
            ctx->gl_error = IOSWINE_GL_NO_ERROR;
            (void)ioswine_gles_client_flush(ctx);
        } else {
            IwgU32Reply rep = { .value = IOSWINE_GL_NO_ERROR };
            size_t rlen = sizeof(rep);
            uint32_t st = IWG_ERR_PROTOCOL;
            if (ioswine_gles_client_rpc(ctx, IWG_OP_GET_ERROR, NULL, 0,
                                        &rep, &rlen, &st) == 0 &&
                st == IWG_OK && rlen == sizeof(rep)) {
                err = rep.value;
            }
        }
    } else {
        err = ctx ? ctx->gl_error : IOSWINE_GL_NO_ERROR;
        if (ctx) ctx->gl_error = IOSWINE_GL_NO_ERROR;
    }
    trace_u32("glGetError ->", err);
    return err;
}

static void gl_clear_color(GLIContext ctx, GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    note_call(ctx);
    if (ctx) {
        ctx->clear_color[0] = r;
        ctx->clear_color[1] = g;
        ctx->clear_color[2] = b;
        ctx->clear_color[3] = a;
    }
    ioswine_gles_trace_log("glClearColor");
    if (is_remote(ctx)) {
        IwgColor4fReq req = { .r = r, .g = g, .b = b, .a = a };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_COLOR, &req, sizeof(req));
    }
}

static void gl_clear_depthf(GLIContext ctx, GLclampf d) {
    note_call(ctx);
    if (ctx) ctx->clear_depth = d;
    if (is_remote(ctx)) {
        IwgF32Req req = { .value = d };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_DEPTHF, &req, sizeof(req));
    }
}

static void gl_clear_stencil(GLIContext ctx, GLint s) {
    note_call(ctx);
    if (ctx) ctx->clear_stencil = s;
    if (is_remote(ctx)) {
        IwgI32Req req = { .value = s };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_STENCIL, &req, sizeof(req));
    }
}

static void gl_clear(GLIContext ctx, GLbitfield mask) {
    note_call(ctx);
    trace_u32("glClear", mask);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = mask };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR, &req, sizeof(req));
    }
}

static void gl_viewport(GLIContext ctx, GLint x, GLint y, GLsizei w, GLsizei h) {
    note_call(ctx);
    trace_i32_4("glViewport", x, y, w, h);
    if (is_remote(ctx)) {
        IwgRectReq req = { .x = x, .y = y, .width = w, .height = h };
        if (w >= 0 && h >= 0) {
            ctx->viewport[0] = x;
            ctx->viewport[1] = y;
            ctx->viewport[2] = w;
            ctx->viewport[3] = h;
        }
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_VIEWPORT, &req, sizeof(req));
        return;
    }
    if (w < 0 || h < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (ctx) {
        ctx->viewport[0] = x;
        ctx->viewport[1] = y;
        ctx->viewport[2] = w;
        ctx->viewport[3] = h;
    }
}

static void gl_scissor(GLIContext ctx, GLint x, GLint y, GLsizei w, GLsizei h) {
    note_call(ctx);
    trace_i32_4("glScissor", x, y, w, h);
    if (is_remote(ctx)) {
        IwgRectReq req = { .x = x, .y = y, .width = w, .height = h };
        if (w >= 0 && h >= 0) {
            ctx->scissor[0] = x;
            ctx->scissor[1] = y;
            ctx->scissor[2] = w;
            ctx->scissor[3] = h;
        }
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_SCISSOR, &req, sizeof(req));
        return;
    }
    if (w < 0 || h < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (ctx) {
        ctx->scissor[0] = x;
        ctx->scissor[1] = y;
        ctx->scissor[2] = w;
        ctx->scissor[3] = h;
    }
}

static void gl_pixel_storei(GLIContext ctx, GLenum pname, GLint param) {
    note_call(ctx);
    trace_u32_2("glPixelStorei", pname, (uint32_t)param);
    if (!ctx) return;
    if (is_remote(ctx)) {
        if ((pname == IOSWINE_GL_PACK_ALIGNMENT || pname == IOSWINE_GL_UNPACK_ALIGNMENT) &&
            (param == 1 || param == 2 || param == 4 || param == 8)) {
            if (pname == IOSWINE_GL_PACK_ALIGNMENT) ctx->pack_alignment = param;
            else ctx->unpack_alignment = param;
        }
        IwgPixelStoreReq req = { .pname = pname, .param = param };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_PIXEL_STOREI, &req, sizeof(req));
        return;
    }
    if (pname == IOSWINE_GL_PACK_ALIGNMENT) ctx->pack_alignment = param;
    else if (pname == IOSWINE_GL_UNPACK_ALIGNMENT) ctx->unpack_alignment = param;
}

static void gl_get_integerv(GLIContext ctx, GLenum pname, GLint *params) {
    note_call(ctx);
    trace_u32("glGetIntegerv", pname);
    if (!params) return;

    if (is_remote(ctx)) {
        switch (pname) {
        case IOSWINE_GL_MAJOR_VERSION:
            params[0] = ctx->is_es3 ? 3 : 2;
            return;
        case IOSWINE_GL_MINOR_VERSION:
            params[0] = 0;
            return;
        case IOSWINE_GL_NUM_EXTENSIONS:
            params[0] = (GLint)ctx->ext_token_count;
            return;
        case GL_MAX_SAMPLES:
            params[0] = ctx->helper_max_samples;
            return;
        case IOSWINE_GL_COLOR_WRITEMASK:
            params[0] = ctx->color_mask[0];
            params[1] = ctx->color_mask[1];
            params[2] = ctx->color_mask[2];
            params[3] = ctx->color_mask[3];
            return;
        case IOSWINE_GL_DEPTH_WRITEMASK:
            params[0] = ctx->depth_mask;
            return;
        default:
            break;
        }

        IwgU32Req req = { .value = pname };
        uint8_t rbuf[sizeof(IwgIntvReply) + 4u * sizeof(int32_t)];
        size_t rlen = sizeof(rbuf);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_GET_INTEGERV, &req, sizeof(req),
                                    rbuf, &rlen, &st) == 0 &&
            st == IWG_OK && rlen >= sizeof(IwgIntvReply)) {
            IwgIntvReply hdr;
            memcpy(&hdr, rbuf, sizeof(hdr));
            if (hdr.count > 0 && hdr.count <= 4u &&
                rlen == sizeof(hdr) + (size_t)hdr.count * sizeof(int32_t)) {
                memcpy(params, rbuf + sizeof(hdr), (size_t)hdr.count * sizeof(int32_t));
                return;
            }
        }
        params[0] = 0;
        return;
    }

    switch (pname) {
    case IOSWINE_GL_MAJOR_VERSION:
        params[0] = (ctx && (ctx->api_flags & IOSWINE_GLI_CTX_FLAG_ES3)) ? 3 : 2;
        break;
    case IOSWINE_GL_MINOR_VERSION:
    case IOSWINE_GL_DEPTH_BITS:
    case IOSWINE_GL_STENCIL_BITS:
        params[0] = 0;
        break;
    case IOSWINE_GL_NUM_EXTENSIONS:
        params[0] = ctx ? (GLint)ctx->ext_token_count : 0;
        break;
    case GL_VERTEX_ARRAY_BINDING:
        params[0] = ctx ? (GLint)ctx->bound_vao : 0;
        break;
    case GL_READ_FRAMEBUFFER_BINDING:
        params[0] = ctx ? (GLint)ctx->bound_read_fbo : 0;
        break;
    case GL_MAX_SAMPLES:
        params[0] = 4;
        break;
    case IOSWINE_GL_RED_BITS:
    case IOSWINE_GL_GREEN_BITS:
    case IOSWINE_GL_BLUE_BITS:
    case IOSWINE_GL_ALPHA_BITS:
        params[0] = 8;
        break;
    case IOSWINE_GL_SUBPIXEL_BITS:
        params[0] = 4;
        break;
    case IOSWINE_GL_VIEWPORT:
        if (ctx) memcpy(params, ctx->viewport, sizeof(ctx->viewport));
        else memset(params, 0, 4 * sizeof(GLint));
        break;
    case IOSWINE_GL_SCISSOR_BOX:
        if (ctx) memcpy(params, ctx->scissor, sizeof(ctx->scissor));
        else memset(params, 0, 4 * sizeof(GLint));
        break;
    case IOSWINE_GL_FRAMEBUFFER_BINDING:
        params[0] = ctx ? (GLint)ctx->bound_fbo : 0;
        break;
    case IOSWINE_GL_RENDERBUFFER_BINDING:
        params[0] = ctx ? (GLint)ctx->bound_rbo : 0;
        break;
    case IOSWINE_GL_ARRAY_BUFFER_BINDING:
        params[0] = ctx ? (GLint)ctx->bound_array_buf : 0;
        break;
    case IOSWINE_GL_ELEMENT_ARRAY_BUFFER_BINDING:
        params[0] = ctx ? (GLint)ctx->bound_elem_buf : 0;
        break;
    case IOSWINE_GL_CURRENT_PROGRAM:
        params[0] = ctx ? (GLint)ctx->current_program : 0;
        break;
    case IOSWINE_GL_ACTIVE_TEXTURE:
        params[0] = ctx ? (GLint)ctx->active_texture : (GLint)IOSWINE_GL_TEXTURE0;
        break;
    case IOSWINE_GL_PACK_ALIGNMENT:
        params[0] = ctx ? ctx->pack_alignment : 4;
        break;
    case IOSWINE_GL_UNPACK_ALIGNMENT:
        params[0] = ctx ? ctx->unpack_alignment : 4;
        break;
    case IOSWINE_GL_MAX_TEXTURE_SIZE:
    case IOSWINE_GL_MAX_RENDERBUFFER_SIZE:
        params[0] = 4096;
        break;
    case IOSWINE_GL_MAX_VIEWPORT_DIMS:
        params[0] = 4096;
        params[1] = 4096;
        break;
    case IOSWINE_GL_MAX_VERTEX_ATTRIBS:
    case IOSWINE_GL_MAX_TEXTURE_IMAGE_UNITS:
    case IOSWINE_GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
        params[0] = 16;
        break;
    case IOSWINE_GL_MAX_COMBINED_TEX_IMAGE_UNITS:
        params[0] = 32;
        break;
    case IOSWINE_GL_MAX_VERTEX_UNIFORM_VECTORS:
        params[0] = 256;
        break;
    case IOSWINE_GL_MAX_VARYING_VECTORS:
        params[0] = 15;
        break;
    case IOSWINE_GL_MAX_FRAGMENT_UNIFORM_VECTORS:
        params[0] = 224;
        break;
    default:
        params[0] = 0;
        break;
    }
}

static void gl_get_booleanv(GLIContext ctx, GLenum pname, GLboolean *params) {
    if (!params) {
        note_call(ctx);
        return;
    }
    if (pname == IOSWINE_GL_COLOR_WRITEMASK && ctx) {
        note_call(ctx);
        for (int i = 0; i < 4; i++) {
            params[i] = ctx->color_mask[i] ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
        }
        return;
    }
    if (pname == IOSWINE_GL_DEPTH_WRITEMASK && ctx) {
        note_call(ctx);
        params[0] = ctx->depth_mask ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
        return;
    }
    GLint tmp[4] = {0, 0, 0, 0};
    gl_get_integerv(ctx, pname, tmp);
    params[0] = tmp[0] ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static void gl_get_floatv(GLIContext ctx, GLenum pname, GLfloat *params) {
    if (!params) {
        note_call(ctx);
        return;
    }
    if (pname == IOSWINE_GL_COLOR_CLEAR_VALUE && ctx) {
        note_call(ctx);
        for (int i = 0; i < 4; i++) params[i] = ctx->clear_color[i];
        return;
    }
    if (pname == IOSWINE_GL_DEPTH_CLEAR_VALUE && ctx) {
        note_call(ctx);
        params[0] = ctx->clear_depth;
        return;
    }
    GLint tmp[4] = {0, 0, 0, 0};
    gl_get_integerv(ctx, pname, tmp);
    if (pname == IOSWINE_GL_VIEWPORT || pname == IOSWINE_GL_SCISSOR_BOX) {
        for (int i = 0; i < 4; i++) params[i] = (GLfloat)tmp[i];
    } else if (pname == IOSWINE_GL_MAX_VIEWPORT_DIMS ||
               pname == GL_ALIASED_POINT_SIZE_RANGE ||
               pname == GL_ALIASED_LINE_WIDTH_RANGE) {
        params[0] = (GLfloat)tmp[0];
        params[1] = (GLfloat)tmp[1];
    } else {
        params[0] = (GLfloat)tmp[0];
    }
}

static void gl_enable(GLIContext ctx, GLenum cap) {
    note_call(ctx);
    trace_u32("glEnable", cap);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = cap };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_ENABLE, &req, sizeof(req));
    }
}

static void gl_disable(GLIContext ctx, GLenum cap) {
    note_call(ctx);
    trace_u32("glDisable", cap);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = cap };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DISABLE, &req, sizeof(req));
    }
}

static GLboolean gl_is_enabled(GLIContext ctx, GLenum cap) {
    (void)cap;
    note_call(ctx);
    return IOSWINE_GL_FALSE;
}

static void gl_flush(GLIContext ctx) {
    note_call(ctx);
    ioswine_gles_trace_log("glFlush");
    if (is_remote(ctx)) {
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_FLUSH, NULL, 0);
        (void)ioswine_gles_client_flush(ctx);
    }
}

static void gl_finish(GLIContext ctx) {
    note_call(ctx);
    ioswine_gles_trace_log("glFinish");
    if (is_remote(ctx)) {
        (void)ioswine_gles_client_rpc(ctx, IWG_OP_FINISH, NULL, 0, NULL, NULL, NULL);
    }
}

static void gl_hint(GLIContext ctx, GLenum target, GLenum mode) { (void)target; (void)mode; note_call(ctx); }
static void gl_line_width(GLIContext ctx, GLfloat w) { (void)w; note_call(ctx); }
static void gl_polygon_offset(GLIContext ctx, GLfloat f, GLfloat u) { (void)f; (void)u; note_call(ctx); }
static void gl_sample_coverage(GLIContext ctx, GLclampf v, GLboolean inv) { (void)v; (void)inv; note_call(ctx); }

static void gl_cull_face(GLIContext ctx, GLenum mode) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = mode };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CULL_FACE, &req, sizeof(req));
    }
}

static void gl_front_face(GLIContext ctx, GLenum mode) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = mode };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_FRONT_FACE, &req, sizeof(req));
    }
}

static void gl_depth_func(GLIContext ctx, GLenum func) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = func };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DEPTH_FUNC, &req, sizeof(req));
    }
}

static void gl_depth_mask(GLIContext ctx, GLboolean flag) {
    note_call(ctx);
    if (ctx) ctx->depth_mask = flag ? 1u : 0u;
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = flag ? 1u : 0u };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DEPTH_MASK, &req, sizeof(req));
    }
}

static void gl_depth_rangef(GLIContext ctx, GLclampf n, GLclampf f) { (void)n; (void)f; note_call(ctx); }

static void gl_color_mask(GLIContext ctx, GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    note_call(ctx);
    if (ctx) {
        ctx->color_mask[0] = r ? 1u : 0u;
        ctx->color_mask[1] = g ? 1u : 0u;
        ctx->color_mask[2] = b ? 1u : 0u;
        ctx->color_mask[3] = a ? 1u : 0u;
    }
    if (is_remote(ctx)) {
        IwgColorMaskReq req = {
            .r = r ? 1u : 0u,
            .g = g ? 1u : 0u,
            .b = b ? 1u : 0u,
            .a = a ? 1u : 0u,
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_COLOR_MASK, &req, sizeof(req));
    }
}

static void gl_blend_func_separate(GLIContext ctx, GLenum sr, GLenum dr, GLenum sa, GLenum da) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgBlendFuncReq req = {
            .src_rgb   = sr,
            .dst_rgb   = dr,
            .src_alpha = sa,
            .dst_alpha = da,
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BLEND_FUNC_SEPARATE, &req, sizeof(req));
    }
}

static void gl_blend_func(GLIContext ctx, GLenum s, GLenum d) {
    gl_blend_func_separate(ctx, s, d, s, d);
}

static void gl_blend_color(GLIContext ctx, GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgColor4fReq req = { .r = r, .g = g, .b = b, .a = a };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BLEND_COLOR, &req, sizeof(req));
    }
}

static void gl_blend_equation_separate(GLIContext ctx, GLenum mr, GLenum ma) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgBlendEqReq req = { .mode_rgb = mr, .mode_alpha = ma };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BLEND_EQUATION_SEPARATE, &req, sizeof(req));
    }
}

static void gl_blend_equation(GLIContext ctx, GLenum mode) {
    gl_blend_equation_separate(ctx, mode, mode);
}

static void gl_stencil_func(GLIContext ctx, GLenum f, GLint r, GLuint m) { (void)f; (void)r; (void)m; note_call(ctx); }
static void gl_stencil_func_separate(GLIContext ctx, GLenum face, GLenum f, GLint r, GLuint m) {
    (void)face; (void)f; (void)r; (void)m; note_call(ctx);
}
static void gl_stencil_mask(GLIContext ctx, GLuint m) { (void)m; note_call(ctx); }
static void gl_stencil_mask_separate(GLIContext ctx, GLenum face, GLuint m) { (void)face; (void)m; note_call(ctx); }
static void gl_stencil_op(GLIContext ctx, GLenum f, GLenum zf, GLenum zp) { (void)f; (void)zf; (void)zp; note_call(ctx); }
static void gl_stencil_op_separate(GLIContext ctx, GLenum face, GLenum f, GLenum zf, GLenum zp) {
    (void)face; (void)f; (void)zf; (void)zp; note_call(ctx);
}

/* ---------- Framebuffers & Renderbuffers ---------- */

static void gl_gen_framebuffers(GLIContext ctx, GLsizei n, GLuint *ids) {
    note_call(ctx);
    trace_u32("glGenFramebuffers", (uint32_t)n);
    if (is_remote(ctx)) {
        remote_gen_ids(ctx, IWG_OP_GEN_FRAMEBUFFERS, n, ids);
        return;
    }
    if (!ctx || !ids || n <= 0) return;
    for (GLsizei i = 0; i < n; i++) ids[i] = ctx->next_fbo++;
}

static void gl_bind_framebuffer(GLIContext ctx, GLenum target, GLuint fb) {
    note_call(ctx);
    trace_u32_2("glBindFramebuffer", target, fb);
    if (ctx) {
        if (target == IOSWINE_GL_FRAMEBUFFER) {
            ctx->bound_fbo = fb;
            ctx->bound_read_fbo = fb;
        } else if (target == GL_DRAW_FRAMEBUFFER) {
            ctx->bound_fbo = fb;
        } else if (target == GL_READ_FRAMEBUFFER) {
            ctx->bound_read_fbo = fb;
        }
    }
    if (is_remote(ctx)) {
        IwgBindTargetReq req = { .target = target, .id = fb };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_FRAMEBUFFER, &req, sizeof(req));
    }
}

static void gl_delete_framebuffers(GLIContext ctx, GLsizei n, const GLuint *ids) {
    note_call(ctx);
    trace_u32("glDeleteFramebuffers", (uint32_t)n);
    if (!ctx || !ids || n <= 0) {
        if (n < 0) set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        if (ids[i]) {
            if (ids[i] == ctx->bound_fbo) ctx->bound_fbo = 0;
            if (ids[i] == ctx->bound_read_fbo) ctx->bound_read_fbo = 0;
            ioswine_gles_forget_fbo(ctx, ids[i]);
        }
    }
    if (is_remote(ctx)) {
        remote_delete_ids(ctx, IWG_OP_DELETE_FRAMEBUFFERS, n, ids);
    }
}

static GLboolean gl_is_framebuffer(GLIContext ctx, GLuint fb) {
    note_call(ctx);
    if (is_remote(ctx)) return fb != 0 ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
    return (ctx && fb > 0 && fb < ctx->next_fbo) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static GLenum gl_check_framebuffer_status(GLIContext ctx, GLenum target) {
    note_call(ctx);
    trace_u32("glCheckFramebufferStatus", target);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = target };
        IwgU32Reply rep = { .value = 0u };
        size_t rlen = sizeof(rep);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_CHECK_FRAMEBUFFER_STATUS,
                                    &req, sizeof(req), &rep, &rlen, &st) == 0 &&
            st == IWG_OK && rlen == sizeof(rep)) {
            return rep.value;
        }
        return 0u;
    }
    return IOSWINE_GL_FRAMEBUFFER_COMPLETE;
}

static void gl_framebuffer_texture_2d(GLIContext ctx, GLenum target, GLenum attach,
                                      GLenum textarget, GLuint tex, GLint level) {
    note_call(ctx);
    trace_u32_2("glFramebufferTexture2D", target, tex);
    if (ctx && target == IOSWINE_GL_FRAMEBUFFER && attach == IOSWINE_GL_COLOR_ATTACHMENT0 &&
        ctx->bound_fbo != 0) {
        ioswine_gles_record_fbo_rbo(ctx, ctx->bound_fbo, 0);
        if (ctx->view_fbo == ctx->bound_fbo) ctx->view_fbo = 0;
    }
    if (is_remote(ctx)) {
        IwgFboTex2DReq req = {
            .target     = target,
            .attachment = attach,
            .textarget  = textarget,
            .texture    = tex,
            .level      = level,
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_FRAMEBUFFER_TEXTURE_2D, &req, sizeof(req));
    }
}

static void gl_framebuffer_renderbuffer(GLIContext ctx, GLenum target, GLenum attach,
                                        GLenum rbtarget, GLuint rb) {
    note_call(ctx);
    trace_u32_2("glFramebufferRenderbuffer", target, rb);
    if (ctx && target == IOSWINE_GL_FRAMEBUFFER && attach == IOSWINE_GL_COLOR_ATTACHMENT0 &&
        ctx->bound_fbo != 0) {
        ioswine_gles_record_fbo_rbo(ctx, ctx->bound_fbo, rb);
        if (rb != 0 && rb == ctx->view_rbo) {
            ctx->view_fbo = ctx->bound_fbo;
        } else if (ctx->view_fbo == ctx->bound_fbo) {
            ctx->view_fbo = 0;
        }
    }
    if (is_remote(ctx)) {
        IwgFboRboReq req = {
            .target             = target,
            .attachment         = attach,
            .renderbuffertarget = rbtarget,
            .renderbuffer       = rb,
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_FRAMEBUFFER_RENDERBUFFER, &req, sizeof(req));
    }
}

static void gl_get_framebuffer_attachment_parameteriv(GLIContext ctx, GLenum target,
                                                      GLenum attach, GLenum pname, GLint *params) {
    (void)target; (void)attach; (void)pname;
    note_call(ctx);
    if (params) *params = 0;
}

static void gl_discard_framebuffer(GLIContext ctx, GLenum target, GLsizei n, const GLenum *attachments) {
    note_call(ctx);
    trace_u32_2("glInvalidateFramebuffer", target, (uint32_t)n);
    if (n < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (!is_remote(ctx) || n == 0 || !attachments) return;
    uint32_t cnt = (uint32_t)n;
    if (cnt > 16u) cnt = 16u;
    IwgInvalidateFboReq req = { .target = target, .count = cnt };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_INVALIDATE_FRAMEBUFFER,
                                       &req, sizeof(req),
                                       attachments, (size_t)cnt * sizeof(uint32_t));
}

static void gl_blit_framebuffer(GLIContext ctx, GLint sx0, GLint sy0, GLint sx1, GLint sy1,
                                GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                                GLbitfield mask, GLenum filter) {
    note_call(ctx);
    trace_i32_4("glBlitFramebuffer", sx0, sy0, dx1, dy1);
    if (!is_remote(ctx)) return;
    IwgBlitFboReq req = {
        .sx0 = sx0, .sy0 = sy0, .sx1 = sx1, .sy1 = sy1,
        .dx0 = dx0, .dy0 = dy0, .dx1 = dx1, .dy1 = dy1,
        .mask = mask, .filter = filter,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BLIT_FRAMEBUFFER, &req, sizeof(req));
}

static void gl_gen_renderbuffers(GLIContext ctx, GLsizei n, GLuint *ids) {
    note_call(ctx);
    trace_u32("glGenRenderbuffers", (uint32_t)n);
    if (is_remote(ctx)) {
        remote_gen_ids(ctx, IWG_OP_GEN_RENDERBUFFERS, n, ids);
        return;
    }
    if (!ctx || !ids || n <= 0) return;
    for (GLsizei i = 0; i < n; i++) ids[i] = ctx->next_rbo++;
}

static void gl_bind_renderbuffer(GLIContext ctx, GLenum target, GLuint rb) {
    note_call(ctx);
    trace_u32_2("glBindRenderbuffer", target, rb);
    if (ctx && target == IOSWINE_GL_RENDERBUFFER) ctx->bound_rbo = rb;
    if (is_remote(ctx)) {
        IwgBindTargetReq req = { .target = target, .id = rb };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_RENDERBUFFER, &req, sizeof(req));
    }
}

static void gl_delete_renderbuffers(GLIContext ctx, GLsizei n, const GLuint *ids) {
    note_call(ctx);
    trace_u32("glDeleteRenderbuffers", (uint32_t)n);
    if (!ctx || !ids || n <= 0) {
        if (n < 0) set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        if (ids[i]) {
            if (ids[i] == ctx->bound_rbo) ctx->bound_rbo = 0;
            ioswine_gles_forget_rbo(ctx, ids[i]);
        }
    }
    if (is_remote(ctx)) {
        remote_delete_ids(ctx, IWG_OP_DELETE_RENDERBUFFERS, n, ids);
    }
}

static GLboolean gl_is_renderbuffer(GLIContext ctx, GLuint rb) {
    note_call(ctx);
    if (is_remote(ctx)) return rb != 0 ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
    return (ctx && rb > 0 && rb < ctx->next_rbo) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static void gl_renderbuffer_storage(GLIContext ctx, GLenum target, GLenum internalformat,
                                    GLsizei width, GLsizei height) {
    note_call(ctx);
    trace_i32_4("glRenderbufferStorage", (int32_t)target, (int32_t)internalformat, width, height);
    if (target != IOSWINE_GL_RENDERBUFFER) {
        set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
        return;
    }
    if (width < 0 || height < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (is_remote(ctx)) {
        if ((internalformat == IOSWINE_GL_DEPTH_COMPONENT24_OES &&
             !(ctx->helper_caps & IWG_CAP_DEPTH24)) ||
            (internalformat == IOSWINE_GL_DEPTH24_STENCIL8_OES &&
             !(ctx->helper_caps & IWG_CAP_DEPTH_STENCIL))) {
            set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
            return;
        }
        IwgRboStorageReq req = {
            .target         = target,
            .internalformat = internalformat,
            .width          = width,
            .height         = height,
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_RENDERBUFFER_STORAGE, &req, sizeof(req));
        ctx->rb_format = internalformat;
        ctx->rb_width = width;
        ctx->rb_height = height;
        return;
    }
    switch (internalformat) {
    case IOSWINE_GL_RGBA8:
    case 0x8051u /* GL_RGB8_OES */:
    case 0x8056u /* GL_RGBA4 */:
    case 0x8057u /* GL_RGB5_A1 */:
    case 0x8D62u /* GL_RGB565 */:
    case IOSWINE_GL_DEPTH_COMPONENT16:
    case 0x8D48u /* GL_STENCIL_INDEX8 */:
        break;
    default:
        set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
        return;
    }
    if (ctx) {
        ctx->rb_format = internalformat;
        ctx->rb_width = width;
        ctx->rb_height = height;
    }
}

static void gl_get_renderbuffer_parameteriv(GLIContext ctx, GLenum target, GLenum pname, GLint *params) {
    note_call(ctx);
    trace_u32("glGetRenderbufferParameteriv", pname);
    if (!params) return;

    if (is_remote(ctx)) {
        IwgObjParamReq req = { .object = target, .pname = pname };
        IwgI32Reply rep = { .value = 0 };
        size_t rlen = sizeof(rep);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_GET_RENDERBUFFER_PARAMETERIV,
                                    &req, sizeof(req), &rep, &rlen, &st) == 0 &&
            st == IWG_OK && rlen == sizeof(rep)) {
            *params = rep.value;
            return;
        }
        *params = 0;
        return;
    }

    (void)target;
    switch (pname) {
    case IOSWINE_GL_RENDERBUFFER_WIDTH:
        *params = ctx ? ctx->rb_width : 0;
        break;
    case IOSWINE_GL_RENDERBUFFER_HEIGHT:
        *params = ctx ? ctx->rb_height : 0;
        break;
    case IOSWINE_GL_RENDERBUFFER_INTERNAL_FORMAT:
        *params = ctx ? (GLint)ctx->rb_format : (GLint)IOSWINE_GL_RGBA8;
        break;
    case IOSWINE_GL_RENDERBUFFER_RED_SIZE:
    case IOSWINE_GL_RENDERBUFFER_GREEN_SIZE:
    case IOSWINE_GL_RENDERBUFFER_BLUE_SIZE:
    case IOSWINE_GL_RENDERBUFFER_ALPHA_SIZE:
        *params = 8;
        break;
    case IOSWINE_GL_RENDERBUFFER_DEPTH_SIZE:
    case IOSWINE_GL_RENDERBUFFER_STENCIL_SIZE:
    default:
        *params = 0;
        break;
    }
}

/* ---------- Textures ---------- */

static void gl_active_texture(GLIContext ctx, GLenum texture) {
    note_call(ctx);
    trace_u32("glActiveTexture", texture);
    if (ctx) ctx->active_texture = texture;
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = texture };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_ACTIVE_TEXTURE, &req, sizeof(req));
    }
}

static void gl_gen_textures(GLIContext ctx, GLsizei n, GLuint *ids) {
    note_call(ctx);
    trace_u32("glGenTextures", (uint32_t)n);
    if (is_remote(ctx)) {
        remote_gen_ids(ctx, IWG_OP_GEN_TEXTURES, n, ids);
        return;
    }
    if (!ctx || !ids || n <= 0) return;
    for (GLsizei i = 0; i < n; i++) ids[i] = ctx->next_tex++;
}

static void gl_bind_texture(GLIContext ctx, GLenum target, GLuint tex) {
    note_call(ctx);
    trace_u32_2("glBindTexture", target, tex);
    if (ctx && target == GL_TEXTURE_2D) ctx->bound_tex_2d = tex;
    if (is_remote(ctx)) {
        IwgBindTargetReq req = { .target = target, .id = tex };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_TEXTURE, &req, sizeof(req));
    }
}

static void gl_delete_textures(GLIContext ctx, GLsizei n, const GLuint *ids) {
    note_call(ctx);
    if (!ctx || !ids || n <= 0) {
        if (n < 0) set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        if (ids[i] && ids[i] == ctx->bound_tex_2d) ctx->bound_tex_2d = 0;
    }
    if (is_remote(ctx)) {
        remote_delete_ids(ctx, IWG_OP_DELETE_TEXTURES, n, ids);
    }
}

static GLboolean gl_is_texture(GLIContext ctx, GLuint tex) {
    note_call(ctx);
    if (is_remote(ctx)) return tex != 0 ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
    return (ctx && tex > 0 && tex < ctx->next_tex) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

int ioswine_gles_upload_tex_image_2d(IOSwineGLContext *ctx, GLenum target, GLint level,
                                     GLint internalformat, GLsizei width, GLsizei height,
                                     GLenum format, GLenum type, const void *pixels) {
    if (!ctx) return -1;
    if (!is_remote(ctx)) return 0;

    /* Apple GL_APPLE_texture_format_BGRA8888 allows internalformat=GL_RGBA/GL_RGBA8
     * with format=GL_BGRA_EXT; normalize to GL_BGRA_EXT for EXT_texture_format_BGRA8888. */
    GLint wire_ifmt = internalformat;
    if (format == IOSWINE_GL_BGRA_EXT &&
        ((GLenum)wire_ifmt == IOSWINE_GL_RGBA || (GLenum)wire_ifmt == IOSWINE_GL_RGBA8)) {
        wire_ifmt = (GLint)IOSWINE_GL_BGRA_EXT;
    }

    size_t payload_bytes = 0;
    if (pixels != NULL) {
        uint32_t bpp = tex_format_bpp(format, type);
        if (bpp == 0) {
            set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
            return -1;
        }
        if (calc_tex_min_bytes(width, height, bpp, ctx->unpack_alignment, &payload_bytes) != 0) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return -1;
        }
    }

    IwgTexImage2DReq req = {
        .target         = target,
        .level          = level,
        .internalformat = wire_ifmt,
        .width          = width,
        .height         = height,
        .border         = 0,
        .format         = format,
        .type           = type,
        .has_data       = (pixels != NULL) ? 1u : 0u,
    };
    return ioswine_gles_client_enqueue2(ctx, IWG_OP_TEX_IMAGE_2D,
                                        &req, sizeof(req), pixels, payload_bytes);
}

static void gl_tex_image_2d(GLIContext ctx, GLenum target, GLint level, GLint internalformat,
                            GLsizei width, GLsizei height, GLint border,
                            GLenum format, GLenum type, const void *pixels) {
    note_call(ctx);
    trace_i32_4("glTexImage2D", internalformat, width, height, (int32_t)format);
    if (!is_remote(ctx)) return;
    if (border != 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    (void)ioswine_gles_upload_tex_image_2d(ctx, target, level, internalformat,
                                           width, height, format, type, pixels);
}

static void gl_tex_sub_image_2d(GLIContext ctx, GLenum target, GLint level, GLint xoff, GLint yoff,
                                GLsizei width, GLsizei height, GLenum format, GLenum type,
                                const void *pixels) {
    note_call(ctx);
    trace_i32_4("glTexSubImage2D", xoff, yoff, width, height);
    if (!is_remote(ctx)) return;

    size_t payload_bytes = 0;
    if (width > 0 && height > 0) {
        if (!pixels) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return;
        }
        uint32_t bpp = tex_format_bpp(format, type);
        if (bpp == 0) {
            set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
            return;
        }
        if (calc_tex_min_bytes(width, height, bpp, ctx->unpack_alignment, &payload_bytes) != 0) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return;
        }
    }

    IwgTexSubImage2DReq req = {
        .target  = target,
        .level   = level,
        .xoffset = xoff,
        .yoffset = yoff,
        .width   = width,
        .height  = height,
        .format  = format,
        .type    = type,
    };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_TEX_SUB_IMAGE_2D,
                                       &req, sizeof(req), pixels, payload_bytes);
}

static void gl_copy_tex_image_2d(GLIContext ctx, GLenum target, GLint level, GLenum internalformat,
                                 GLint x, GLint y, GLsizei w, GLsizei h, GLint border) {
    (void)target; (void)level; (void)internalformat; (void)x; (void)y; (void)w; (void)h; (void)border;
    note_call(ctx);
}

static void gl_copy_tex_sub_image_2d(GLIContext ctx, GLenum target, GLint level,
                                     GLint xoff, GLint yoff, GLint x, GLint y, GLsizei w, GLsizei h) {
    (void)target; (void)level; (void)xoff; (void)yoff; (void)x; (void)y; (void)w; (void)h;
    note_call(ctx);
}

static void gl_compressed_tex_image_2d(GLIContext ctx, GLenum target, GLint level, GLenum fmt,
                                       GLsizei w, GLsizei h, GLint border, GLsizei img_sz, const void *data) {
    (void)target; (void)level; (void)fmt; (void)w; (void)h; (void)border; (void)img_sz; (void)data;
    note_call(ctx);
}

static void gl_compressed_tex_sub_image_2d(GLIContext ctx, GLenum target, GLint level,
                                           GLint x, GLint y, GLsizei w, GLsizei h,
                                           GLenum fmt, GLsizei img_sz, const void *data) {
    (void)target; (void)level; (void)x; (void)y; (void)w; (void)h; (void)fmt; (void)img_sz; (void)data;
    note_call(ctx);
}

static void gl_tex_image_3d(GLIContext ctx, GLenum target, GLint level, GLint internalformat,
                            GLsizei w, GLsizei h, GLsizei d, GLint border,
                            GLenum format, GLenum type, const void *pixels) {
    (void)target; (void)level; (void)internalformat; (void)w; (void)h; (void)d;
    (void)border; (void)format; (void)type; (void)pixels;
    note_call(ctx);
}

static void gl_tex_parameteri(GLIContext ctx, GLenum target, GLenum pname, GLint param) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgTexParamIReq req = { .target = target, .pname = pname, .param = param };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_TEX_PARAMETERI, &req, sizeof(req));
    }
}

static void gl_tex_parameterf(GLIContext ctx, GLenum target, GLenum pname, GLfloat param) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgTexParamFReq req = { .target = target, .pname = pname, .param = param };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_TEX_PARAMETERF, &req, sizeof(req));
    }
}

static void gl_tex_parameteriv(GLIContext ctx, GLenum target, GLenum pname, const GLint *params) {
    if (params) gl_tex_parameteri(ctx, target, pname, params[0]);
    else note_call(ctx);
}

static void gl_tex_parameterfv(GLIContext ctx, GLenum target, GLenum pname, const GLfloat *params) {
    if (params) gl_tex_parameterf(ctx, target, pname, params[0]);
    else note_call(ctx);
}

static void gl_get_tex_parameteriv(GLIContext ctx, GLenum target, GLenum pname, GLint *params) {
    (void)target; (void)pname;
    note_call(ctx);
    if (params) *params = 0;
}
static void gl_get_tex_parameterfv(GLIContext ctx, GLenum target, GLenum pname, GLfloat *params) {
    (void)target; (void)pname;
    note_call(ctx);
    if (params) *params = 0.0f;
}
static void gl_get_tex_level_parameteriv(GLIContext ctx, GLenum target, GLint level, GLenum pname, GLint *params) {
    (void)target; (void)level; (void)pname;
    note_call(ctx);
    if (params) *params = 0;
}
static void gl_tex_storage_2d(GLIContext ctx, GLenum target, GLsizei levels,
                              GLenum internalformat, GLsizei width, GLsizei height) {
    note_call(ctx);
    trace_i32_4("glTexStorage2D", (int32_t)internalformat, levels, width, height);
    if (!is_remote(ctx)) return;
    IwgTexStorage2DReq req = {
        .target         = target,
        .levels         = levels,
        .internalformat = internalformat,
        .width          = width,
        .height         = height,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_TEX_STORAGE_2D, &req, sizeof(req));
}

static void gl_generate_mipmap(GLIContext ctx, GLenum target) {
    note_call(ctx);
    trace_u32("glGenerateMipmap", target);
    if (!is_remote(ctx)) return;
    IwgU32Req req = { .value = target };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_GENERATE_MIPMAP, &req, sizeof(req));
}

/* ---------- Shaders & Programs ---------- */

static GLuint gl_create_shader(GLIContext ctx, GLenum type) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = type };
        IwgU32Reply rep = { .value = 0u };
        size_t rlen = sizeof(rep);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_CREATE_SHADER, &req, sizeof(req),
                                    &rep, &rlen, &st) == 0 &&
            st == IWG_OK && rlen == sizeof(rep) && rep.value != 0) {
            ioswine_gles_client_track_obj(rep.value, IOSWINE_OBJ_SHADER);
            trace_u32_2("glCreateShader", type, rep.value);
            return rep.value;
        }
        return 0u;
    }
    GLuint id = ctx ? ctx->next_shader++ : 1u;
    trace_u32_2("glCreateShader", type, id);
    return id;
}

static void gl_shader_source(GLIContext ctx, GLuint shader, GLsizei count,
                             const GLchar *const *string, const GLint *length) {
    note_call(ctx);
    trace_u32_2("glShaderSource", shader, (uint32_t)count);
    if (!is_remote(ctx)) return;

    if (count < 0 || (count > 0 && !string)) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }

    if (count == 0) {
        IwgShaderSourceReq req = { .shader = shader, .length = 0u };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_SHADER_SOURCE, &req, sizeof(req));
        return;
    }

    if (count == 1) {
        const char *s = string[0] ? string[0] : "";
        size_t slen = (length && length[0] >= 0) ? (size_t)length[0] : strlen(s);
        if (slen > IWG_MAX_SHADER_SOURCE) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return;
        }
        IwgShaderSourceReq req = { .shader = shader, .length = (uint32_t)slen };
        (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_SHADER_SOURCE, &req, sizeof(req), s, slen);
        return;
    }

    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) {
        const char *s = string[i] ? string[i] : "";
        size_t slen = (length && length[i] >= 0) ? (size_t)length[i] : strlen(s);
        if (slen > IWG_MAX_SHADER_SOURCE - total) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return;
        }
        total += slen;
    }

    char *joined = (char *)calloc(1, total ? total : 1u);
    if (!joined) {
        set_local_error(ctx, IOSWINE_GL_OUT_OF_MEMORY);
        return;
    }
    size_t off = 0;
    for (GLsizei i = 0; i < count; i++) {
        const char *s = string[i] ? string[i] : "";
        size_t slen = (length && length[i] >= 0) ? (size_t)length[i] : strlen(s);
        if (slen > 0) {
            memcpy(joined + off, s, slen);
            off += slen;
        }
    }

    IwgShaderSourceReq req = { .shader = shader, .length = (uint32_t)total };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_SHADER_SOURCE, &req, sizeof(req), joined, total);
    free(joined);
}

static void gl_compile_shader(GLIContext ctx, GLuint shader) {
    note_call(ctx);
    trace_u32("glCompileShader", shader);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = shader };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_COMPILE_SHADER, &req, sizeof(req));
    }
}

/* 23G90 OpenGLES.framework routes both glDeleteShader and glDeleteProgram to slot 591. */
static void gl_delete_object_arb(GLIContext ctx, GLuint obj) {
    note_call(ctx);
    trace_u32("glDeleteShader/Program", obj);
    if (ctx && obj && ctx->current_program == obj) ctx->current_program = 0;
    if (is_remote(ctx) && obj != 0) {
        uint8_t kind = ioswine_gles_client_lookup_obj(obj, 1);
        IwgU32Req req = { .value = obj };
        if (kind == IOSWINE_OBJ_SHADER) {
            (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DELETE_SHADER, &req, sizeof(req));
        } else if (kind == IOSWINE_OBJ_PROGRAM) {
            (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DELETE_PROGRAM, &req, sizeof(req));
        } else {
            /* Unknown handle: forward DELETE_SHADER so helper records GL_INVALID_VALUE. */
            (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DELETE_SHADER, &req, sizeof(req));
        }
    }
}

static GLboolean gl_is_shader(GLIContext ctx, GLuint shader) {
    note_call(ctx);
    if (is_remote(ctx)) {
        return (ioswine_gles_client_lookup_obj(shader, 0) == IOSWINE_OBJ_SHADER)
                   ? IOSWINE_GL_TRUE
                   : IOSWINE_GL_FALSE;
    }
    return (ctx && shader > 0 && shader < ctx->next_shader) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static void gl_get_shaderiv(GLIContext ctx, GLuint shader, GLenum pname, GLint *params) {
    note_call(ctx);
    trace_u32_2("glGetShaderiv", shader, pname);
    if (!params) return;

    if (is_remote(ctx)) {
        IwgObjParamReq req = { .object = shader, .pname = pname };
        IwgI32Reply rep = { .value = 0 };
        size_t rlen = sizeof(rep);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_GET_SHADERIV, &req, sizeof(req),
                                    &rep, &rlen, &st) == 0 &&
            st == IWG_OK && rlen == sizeof(rep)) {
            *params = rep.value;
            return;
        }
        *params = 0;
        return;
    }

    switch (pname) {
    case IOSWINE_GL_COMPILE_STATUS:
        *params = IOSWINE_GL_TRUE;
        break;
    case IOSWINE_GL_DELETE_STATUS:
    case IOSWINE_GL_INFO_LOG_LENGTH:
    case IOSWINE_GL_SHADER_SOURCE_LENGTH:
    default:
        *params = 0;
        break;
    }
}

static void remote_get_info_log(GLIContext ctx, uint32_t op, GLuint obj,
                                GLsizei max_len, GLsizei *length, GLchar *log) {
    if (length) *length = 0;
    if (log && max_len > 0) log[0] = '\0';
    if (max_len <= 0) return;

    IwgU32Req req = { .value = obj };
    size_t want = (size_t)max_len;
    if (want > IWG_MAX_INFO_LOG) want = IWG_MAX_INFO_LOG;

    char stack_buf[512];
    char *dst = (want <= sizeof(stack_buf)) ? stack_buf : (char *)calloc(1, want);
    if (!dst) return;

    size_t rlen = want;
    uint32_t st = IWG_ERR_PROTOCOL;
    if (ioswine_gles_client_rpc(ctx, op, &req, sizeof(req), dst, &rlen, &st) == 0 &&
        st == IWG_OK) {
        size_t copy = rlen;
        if (copy >= (size_t)max_len) copy = (size_t)max_len - 1u;
        if (copy > want) copy = want;
        if (log) {
            if (copy > 0) memcpy(log, dst, copy);
            log[copy] = '\0';
        }
        if (length) *length = (GLsizei)copy;
    }

    if (dst != stack_buf) free(dst);
}

static void gl_get_shader_info_log(GLIContext ctx, GLuint shader, GLsizei max_len,
                                   GLsizei *length, GLchar *log) {
    note_call(ctx);
    if (is_remote(ctx)) {
        remote_get_info_log(ctx, IWG_OP_GET_SHADER_INFO_LOG, shader, max_len, length, log);
        return;
    }
    (void)shader;
    if (length) *length = 0;
    if (log && max_len > 0) log[0] = '\0';
}

static void gl_get_shader_source(GLIContext ctx, GLuint shader, GLsizei buf_size,
                                 GLsizei *length, GLchar *source) {
    (void)shader;
    note_call(ctx);
    if (length) *length = 0;
    if (source && buf_size > 0) source[0] = '\0';
}

static void gl_get_shader_precision_format(GLIContext ctx, GLenum shader_type, GLenum precision_type,
                                           GLint *range, GLint *precision) {
    (void)shader_type; (void)precision_type;
    note_call(ctx);
    if (range) {
        range[0] = 127;
        range[1] = 127;
    }
    if (precision) *precision = 23;
}

static void gl_release_shader_compiler(GLIContext ctx) { note_call(ctx); }
static void gl_shader_binary(GLIContext ctx, GLsizei n, const GLuint *shaders,
                             GLenum fmt, const void *bin, GLsizei len) {
    (void)n; (void)shaders; (void)fmt; (void)bin; (void)len;
    note_call(ctx);
}

static GLuint gl_create_program(GLIContext ctx) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgU32Reply rep = { .value = 0u };
        size_t rlen = sizeof(rep);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_CREATE_PROGRAM, NULL, 0,
                                    &rep, &rlen, &st) == 0 &&
            st == IWG_OK && rlen == sizeof(rep) && rep.value != 0) {
            ioswine_gles_client_track_obj(rep.value, IOSWINE_OBJ_PROGRAM);
            trace_u32("glCreateProgram ->", rep.value);
            return rep.value;
        }
        return 0u;
    }
    GLuint id = ctx ? ctx->next_program++ : 1u;
    trace_u32("glCreateProgram ->", id);
    return id;
}

static void gl_attach_shader(GLIContext ctx, GLuint program, GLuint shader) {
    note_call(ctx);
    trace_u32_2("glAttachShader", program, shader);
    if (is_remote(ctx)) {
        IwgProgramShaderReq req = { .program = program, .shader = shader };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_ATTACH_SHADER, &req, sizeof(req));
    }
}

static void gl_detach_shader(GLIContext ctx, GLuint program, GLuint shader) {
    note_call(ctx);
    if (is_remote(ctx)) {
        IwgProgramShaderReq req = { .program = program, .shader = shader };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DETACH_SHADER, &req, sizeof(req));
    }
}

static void gl_bind_attrib_location(GLIContext ctx, GLuint program, GLuint index, const GLchar *name) {
    note_call(ctx);
    trace_str_arg("glBindAttribLocation", program, name);
    if (!is_remote(ctx) || !name) return;
    size_t nlen = strlen(name);
    if (nlen == 0 || nlen > IWG_MAX_NAME_LEN) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    IwgBindAttribReq req = { .program = program, .index = index, .name_len = (uint32_t)nlen };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BIND_ATTRIB_LOCATION,
                                       &req, sizeof(req), name, nlen);
}

static void gl_link_program(GLIContext ctx, GLuint program) {
    note_call(ctx);
    trace_u32("glLinkProgram", program);
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = program };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_LINK_PROGRAM, &req, sizeof(req));
    }
}

static void gl_validate_program(GLIContext ctx, GLuint program) {
    note_call(ctx);
    trace_u32("glValidateProgram", program);
}

static void gl_use_program(GLIContext ctx, GLuint program) {
    note_call(ctx);
    trace_u32("glUseProgram", program);
    if (ctx) ctx->current_program = program;
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = program };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_USE_PROGRAM, &req, sizeof(req));
    }
}

static GLboolean gl_is_program(GLIContext ctx, GLuint program) {
    note_call(ctx);
    if (is_remote(ctx)) {
        return (ioswine_gles_client_lookup_obj(program, 0) == IOSWINE_OBJ_PROGRAM)
                   ? IOSWINE_GL_TRUE
                   : IOSWINE_GL_FALSE;
    }
    return (ctx && program > 0 && program < ctx->next_program) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static void gl_get_programiv(GLIContext ctx, GLuint program, GLenum pname, GLint *params) {
    note_call(ctx);
    trace_u32_2("glGetProgramiv", program, pname);
    if (!params) return;

    if (is_remote(ctx)) {
        IwgObjParamReq req = { .object = program, .pname = pname };
        IwgI32Reply rep = { .value = 0 };
        size_t rlen = sizeof(rep);
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_GET_PROGRAMIV, &req, sizeof(req),
                                    &rep, &rlen, &st) == 0 &&
            st == IWG_OK && rlen == sizeof(rep)) {
            *params = rep.value;
            return;
        }
        *params = 0;
        return;
    }

    switch (pname) {
    case IOSWINE_GL_LINK_STATUS:
    case IOSWINE_GL_VALIDATE_STATUS:
        *params = IOSWINE_GL_TRUE;
        break;
    case IOSWINE_GL_ATTACHED_SHADERS:
        *params = 2;
        break;
    case IOSWINE_GL_DELETE_STATUS:
    case IOSWINE_GL_INFO_LOG_LENGTH:
    case IOSWINE_GL_ACTIVE_UNIFORMS:
    case IOSWINE_GL_ACTIVE_UNIFORM_MAX_LENGTH:
    case IOSWINE_GL_ACTIVE_ATTRIBUTES:
    case IOSWINE_GL_ACTIVE_ATTRIBUTE_MAX_LENGTH:
    default:
        *params = 0;
        break;
    }
}

static void gl_get_program_info_log(GLIContext ctx, GLuint program, GLsizei max_len,
                                    GLsizei *length, GLchar *log) {
    note_call(ctx);
    if (is_remote(ctx)) {
        remote_get_info_log(ctx, IWG_OP_GET_PROGRAM_INFO_LOG, program, max_len, length, log);
        return;
    }
    (void)program;
    if (length) *length = 0;
    if (log && max_len > 0) log[0] = '\0';
}

static void gl_get_attached_shaders(GLIContext ctx, GLuint program, GLsizei max_count,
                                    GLsizei *count, GLuint *shaders) {
    (void)program; (void)max_count; (void)shaders;
    note_call(ctx);
    if (count) *count = 0;
}

static GLint remote_get_named_location(GLIContext ctx, uint32_t op, GLuint program, const GLchar *name) {
    if (!name || !name[0]) return -1;
    size_t nlen = strlen(name);
    if (nlen > IWG_MAX_NAME_LEN) return -1;
    IwgNamedObjReq req = { .program = program, .name_len = (uint32_t)nlen };
    IwgI32Reply rep = { .value = -1 };
    size_t rlen = sizeof(rep);
    uint32_t st = IWG_ERR_PROTOCOL;
    if (ioswine_gles_client_rpc2(ctx, op, &req, sizeof(req), name, nlen,
                                 &rep, &rlen, &st) == 0 &&
        st == IWG_OK && rlen == sizeof(rep)) {
        return rep.value;
    }
    return -1;
}

static GLint gl_get_uniform_location(GLIContext ctx, GLuint program, const GLchar *name) {
    note_call(ctx);
    trace_str_arg("glGetUniformLocation", program, name);
    if (is_remote(ctx)) {
        return remote_get_named_location(ctx, IWG_OP_GET_UNIFORM_LOCATION, program, name);
    }
    return (program && name && name[0]) ? 0 : -1;
}

static GLint gl_get_attrib_location(GLIContext ctx, GLuint program, const GLchar *name) {
    note_call(ctx);
    trace_str_arg("glGetAttribLocation", program, name);
    if (is_remote(ctx)) {
        return remote_get_named_location(ctx, IWG_OP_GET_ATTRIB_LOCATION, program, name);
    }
    return (program && name && name[0]) ? 0 : -1;
}

static void gl_get_active_uniform(GLIContext ctx, GLuint prog, GLuint idx, GLsizei buf_sz,
                                  GLsizei *len, GLint *size, GLenum *type, GLchar *name) {
    (void)prog; (void)idx;
    note_call(ctx);
    if (len) *len = 0;
    if (size) *size = 0;
    if (type) *type = 0;
    if (name && buf_sz > 0) name[0] = '\0';
}

static void gl_get_active_attrib(GLIContext ctx, GLuint prog, GLuint idx, GLsizei buf_sz,
                                 GLsizei *len, GLint *size, GLenum *type, GLchar *name) {
    (void)prog; (void)idx;
    note_call(ctx);
    if (len) *len = 0;
    if (size) *size = 0;
    if (type) *type = 0;
    if (name && buf_sz > 0) name[0] = '\0';
}

static void gl_get_uniformfv(GLIContext ctx, GLuint prog, GLint loc, GLfloat *params) {
    (void)prog; (void)loc;
    note_call(ctx);
    if (params) *params = 0.0f;
}

static void gl_get_uniformiv(GLIContext ctx, GLuint prog, GLint loc, GLint *params) {
    (void)prog; (void)loc;
    note_call(ctx);
    if (params) *params = 0;
}

static void gl_get_program_binary(GLIContext ctx, GLuint prog, GLsizei buf_sz,
                                  GLsizei *len, GLenum *fmt, void *bin) {
    (void)prog; (void)buf_sz; (void)bin;
    note_call(ctx);
    if (len) *len = 0;
    if (fmt) *fmt = 0;
}

static void gl_program_binary(GLIContext ctx, GLuint prog, GLenum fmt, const void *bin, GLsizei len) {
    (void)prog; (void)fmt; (void)bin; (void)len;
    note_call(ctx);
}

static void remote_uniform_vec(GLIContext ctx, uint32_t op, GLint loc, uint32_t dim,
                               GLsizei count, const void *vals) {
    if (!is_remote(ctx)) return;
    if (count < 0 || (count > 0 && !vals)) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (loc == -1 || count == 0) return;
    if ((uint32_t)count > IWG_MAX_UNIFORM_COUNT) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    IwgUniformReq req = {
        .location  = loc,
        .dim       = dim,
        .count     = (uint32_t)count,
        .transpose = 0u,
    };
    (void)ioswine_gles_client_enqueue2(ctx, op, &req, sizeof(req),
                                       vals, (size_t)dim * (size_t)count * 4u);
}

static void remote_uniform_mat(GLIContext ctx, GLint loc, uint32_t dim, GLsizei count,
                               GLboolean transpose, const GLfloat *vals) {
    if (!is_remote(ctx)) return;
    if (count < 0 || transpose != 0 || (count > 0 && !vals)) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (loc == -1 || count == 0) return;
    if ((uint32_t)count > IWG_MAX_UNIFORM_COUNT) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    IwgUniformReq req = {
        .location  = loc,
        .dim       = dim,
        .count     = (uint32_t)count,
        .transpose = 0u,
    };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_UNIFORM_MATRIX_FV, &req, sizeof(req),
                                       vals, (size_t)dim * (size_t)dim * (size_t)count * sizeof(GLfloat));
}

static void gl_uniform_1f(GLIContext ctx, GLint loc, GLfloat v0) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 1u, 1, &v0);
}
static void gl_uniform_2f(GLIContext ctx, GLint loc, GLfloat v0, GLfloat v1) {
    note_call(ctx);
    GLfloat v[2] = { v0, v1 };
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 2u, 1, v);
}
static void gl_uniform_3f(GLIContext ctx, GLint loc, GLfloat v0, GLfloat v1, GLfloat v2) {
    note_call(ctx);
    GLfloat v[3] = { v0, v1, v2 };
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 3u, 1, v);
}
static void gl_uniform_4f(GLIContext ctx, GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    note_call(ctx);
    GLfloat v[4] = { v0, v1, v2, v3 };
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 4u, 1, v);
}
static void gl_uniform_1i(GLIContext ctx, GLint loc, GLint v0) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 1u, 1, &v0);
}
static void gl_uniform_2i(GLIContext ctx, GLint loc, GLint v0, GLint v1) {
    note_call(ctx);
    GLint v[2] = { v0, v1 };
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 2u, 1, v);
}
static void gl_uniform_3i(GLIContext ctx, GLint loc, GLint v0, GLint v1, GLint v2) {
    note_call(ctx);
    GLint v[3] = { v0, v1, v2 };
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 3u, 1, v);
}
static void gl_uniform_4i(GLIContext ctx, GLint loc, GLint v0, GLint v1, GLint v2, GLint v3) {
    note_call(ctx);
    GLint v[4] = { v0, v1, v2, v3 };
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 4u, 1, v);
}
static void gl_uniform_1fv(GLIContext ctx, GLint loc, GLsizei count, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 1u, count, v);
}
static void gl_uniform_2fv(GLIContext ctx, GLint loc, GLsizei count, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 2u, count, v);
}
static void gl_uniform_3fv(GLIContext ctx, GLint loc, GLsizei count, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 3u, count, v);
}
static void gl_uniform_4fv(GLIContext ctx, GLint loc, GLsizei count, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_FV, loc, 4u, count, v);
}
static void gl_uniform_1iv(GLIContext ctx, GLint loc, GLsizei count, const GLint *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 1u, count, v);
}
static void gl_uniform_2iv(GLIContext ctx, GLint loc, GLsizei count, const GLint *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 2u, count, v);
}
static void gl_uniform_3iv(GLIContext ctx, GLint loc, GLsizei count, const GLint *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 3u, count, v);
}
static void gl_uniform_4iv(GLIContext ctx, GLint loc, GLsizei count, const GLint *v) {
    note_call(ctx);
    remote_uniform_vec(ctx, IWG_OP_UNIFORM_IV, loc, 4u, count, v);
}
static void gl_uniform_matrix_2fv(GLIContext ctx, GLint loc, GLsizei count,
                                  GLboolean transpose, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_mat(ctx, loc, 2u, count, transpose, v);
}
static void gl_uniform_matrix_3fv(GLIContext ctx, GLint loc, GLsizei count,
                                  GLboolean transpose, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_mat(ctx, loc, 3u, count, transpose, v);
}
static void gl_uniform_matrix_4fv(GLIContext ctx, GLint loc, GLsizei count,
                                  GLboolean transpose, const GLfloat *v) {
    note_call(ctx);
    remote_uniform_mat(ctx, loc, 4u, count, transpose, v);
}

/* ---------- Buffers, Vertex Attribs, Draw, Readback ---------- */

static void gl_gen_buffers(GLIContext ctx, GLsizei n, GLuint *ids) {
    note_call(ctx);
    trace_u32("glGenBuffers", (uint32_t)n);
    if (is_remote(ctx)) {
        remote_gen_ids(ctx, IWG_OP_GEN_BUFFERS, n, ids);
        return;
    }
    if (!ctx || !ids || n <= 0) return;
    for (GLsizei i = 0; i < n; i++) ids[i] = ctx->next_buf++;
}

static GLuint *ctx_bound_buf_ptr(IOSwineGLContext *ctx, GLenum target) {
    if (!ctx) return NULL;
    switch (target) {
    case IOSWINE_GL_ARRAY_BUFFER:         return &ctx->bound_array_buf;
    case IOSWINE_GL_ELEMENT_ARRAY_BUFFER: return &ctx->bound_elem_buf;
    case GL_COPY_READ_BUFFER:             return &ctx->bound_copy_read_buf;
    case GL_COPY_WRITE_BUFFER:            return &ctx->bound_copy_write_buf;
    case GL_UNIFORM_BUFFER:               return &ctx->bound_uniform_buf;
    case GL_PIXEL_PACK_BUFFER:            return &ctx->bound_pixel_pack_buf;
    case GL_PIXEL_UNPACK_BUFFER:          return &ctx->bound_pixel_unpack_buf;
    default:                              return NULL;
    }
}

static void gl_bind_buffer(GLIContext ctx, GLenum target, GLuint buf) {
    note_call(ctx);
    trace_u32_2("glBindBuffer", target, buf);
    if (!ctx) return;
    GLuint *slot = ctx_bound_buf_ptr(ctx, target);
    if (slot) *slot = buf;
    if (is_remote(ctx)) {
        IwgBindTargetReq req = { .target = target, .id = buf };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_BUFFER, &req, sizeof(req));
    }
}

static void gl_delete_buffers(GLIContext ctx, GLsizei n, const GLuint *ids) {
    note_call(ctx);
    if (!ctx || !ids || n <= 0) {
        if (n < 0) set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        GLuint id = ids[i];
        if (!id) continue;
        if (id == ctx->bound_array_buf) ctx->bound_array_buf = 0;
        if (id == ctx->bound_elem_buf) ctx->bound_elem_buf = 0;
        if (id == ctx->bound_copy_read_buf) ctx->bound_copy_read_buf = 0;
        if (id == ctx->bound_copy_write_buf) ctx->bound_copy_write_buf = 0;
        if (id == ctx->bound_uniform_buf) ctx->bound_uniform_buf = 0;
        if (id == ctx->bound_pixel_pack_buf) ctx->bound_pixel_pack_buf = 0;
        if (id == ctx->bound_pixel_unpack_buf) ctx->bound_pixel_unpack_buf = 0;
        for (size_t m = 0; m < IOSWINE_MAX_MAPPED_BUFS; m++) {
            if (ctx->mapped_bufs[m].buf_id == id && ctx->mapped_bufs[m].data) {
                free(ctx->mapped_bufs[m].data);
                memset(&ctx->mapped_bufs[m], 0, sizeof(ctx->mapped_bufs[m]));
            }
        }
    }
    if (is_remote(ctx)) {
        remote_delete_ids(ctx, IWG_OP_DELETE_BUFFERS, n, ids);
    }
}

static GLboolean gl_is_buffer(GLIContext ctx, GLuint buf) {
    note_call(ctx);
    if (is_remote(ctx)) return buf != 0 ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
    return (ctx && buf > 0 && buf < ctx->next_buf) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static void gl_buffer_data(GLIContext ctx, GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    note_call(ctx);
    trace_u32_2("glBufferData", target, (uint32_t)size);
    if (!is_remote(ctx)) return;
    if (size < 0 || (uint64_t)size > IWG_MAX_BUFFER_SIZE) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    IwgBufferDataReq req = {
        .target   = target,
        .size     = (uint32_t)size,
        .usage    = usage,
        .has_data = (data != NULL) ? 1u : 0u,
    };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BUFFER_DATA,
                                       &req, sizeof(req),
                                       data, (data != NULL) ? (size_t)size : 0u);
}

static void gl_buffer_sub_data(GLIContext ctx, GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    note_call(ctx);
    trace_u32_2("glBufferSubData", target, (uint32_t)size);
    if (!is_remote(ctx)) return;
    if (offset < 0 || size < 0 || (uint64_t)offset > IWG_MAX_BUFFER_SIZE ||
        (uint64_t)size > IWG_MAX_BUFFER_SIZE || (size > 0 && !data)) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    IwgBufferSubDataReq req = {
        .target = target,
        .offset = (uint32_t)offset,
        .size   = (uint32_t)size,
    };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BUFFER_SUB_DATA,
                                       &req, sizeof(req), data, (size_t)size);
}

static void gl_bind_buffer_base(GLIContext ctx, GLenum target, GLuint index, GLuint buf) {
    (void)target; (void)index; (void)buf;
    note_call(ctx);
}

static void gl_copy_buffer_sub_data(GLIContext ctx, GLenum read_target, GLenum write_target,
                                    GLintptr read_offset, GLintptr write_offset, GLsizeiptr size) {
    note_call(ctx);
    if (!is_remote(ctx)) return;
    if (read_offset < 0 || write_offset < 0 || size < 0 ||
        (uint64_t)read_offset > IWG_MAX_BUFFER_SIZE ||
        (uint64_t)write_offset > IWG_MAX_BUFFER_SIZE ||
        (uint64_t)size > IWG_MAX_BUFFER_SIZE) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    IwgCopyBufSubDataReq req = {
        .read_target  = read_target,
        .write_target = write_target,
        .read_offset  = (uint32_t)read_offset,
        .write_offset = (uint32_t)write_offset,
        .size         = (uint32_t)size,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_COPY_BUFFER_SUB_DATA, &req, sizeof(req));
}

static IOSwineMappedBuf *find_mapped_buf(IOSwineGLContext *ctx, GLuint buf_id) {
    if (!ctx || !buf_id) return NULL;
    for (size_t i = 0; i < IOSWINE_MAX_MAPPED_BUFS; i++) {
        if (ctx->mapped_bufs[i].data && ctx->mapped_bufs[i].buf_id == buf_id) {
            return &ctx->mapped_bufs[i];
        }
    }
    return NULL;
}

static void *gl_map_buffer_range(GLIContext ctx, GLenum target, GLintptr off, GLsizeiptr len, GLbitfield access) {
    note_call(ctx);
    trace_u32_2("glMapBufferRange", target, (uint32_t)len);
    if (!ctx) return NULL;
    GLuint *slot_ptr = ctx_bound_buf_ptr(ctx, target);
    if (!slot_ptr) {
        set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
        return NULL;
    }
    GLuint buf_id = *slot_ptr;
    if (buf_id == 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return NULL;
    }
    if (off < 0 || len <= 0 || (uint64_t)off > IWG_MAX_BUFFER_SIZE ||
        (uint64_t)len > IWG_MAX_BUFFER_SIZE) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return NULL;
    }
    if ((access & (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT)) == 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return NULL;
    }
    if (find_mapped_buf(ctx, buf_id) != NULL) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return NULL;
    }

    IOSwineMappedBuf *mb = NULL;
    for (size_t i = 0; i < IOSWINE_MAX_MAPPED_BUFS; i++) {
        if (!ctx->mapped_bufs[i].data) {
            mb = &ctx->mapped_bufs[i];
            break;
        }
    }
    if (!mb) {
        set_local_error(ctx, IOSWINE_GL_OUT_OF_MEMORY);
        return NULL;
    }

    uint8_t *staging = (uint8_t *)calloc(1, (size_t)len);
    if (!staging) {
        set_local_error(ctx, IOSWINE_GL_OUT_OF_MEMORY);
        return NULL;
    }

    if (is_remote(ctx) && (access & GL_MAP_READ_BIT) &&
        !(access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT))) {
        IwgGetBufSubDataReq req = {
            .target = target,
            .offset = (uint32_t)off,
            .size   = (uint32_t)len,
        };
        size_t rlen = (size_t)len;
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_GET_BUFFER_SUB_DATA, &req, sizeof(req),
                                    staging, &rlen, &st) != 0 ||
            st != IWG_OK || rlen != (size_t)len) {
            free(staging);
            set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
            return NULL;
        }
    }

    mb->target = target;
    mb->buf_id = buf_id;
    mb->offset = (uint32_t)off;
    mb->length = (uint32_t)len;
    mb->access = access;
    mb->data   = staging;
    return staging;
}

static void gl_flush_mapped_buffer_range(GLIContext ctx, GLenum target, GLintptr off, GLsizeiptr len) {
    note_call(ctx);
    if (!ctx) return;
    GLuint *slot_ptr = ctx_bound_buf_ptr(ctx, target);
    if (!slot_ptr || *slot_ptr == 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return;
    }
    IOSwineMappedBuf *mb = find_mapped_buf(ctx, *slot_ptr);
    if (!mb || !(mb->access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return;
    }
    if (off < 0 || len < 0 || (uint64_t)off > mb->length ||
        (uint64_t)len > (uint64_t)mb->length - (uint64_t)off) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (len > 0 && is_remote(ctx)) {
        IwgBufferSubDataReq req = {
            .target = target,
            .offset = mb->offset + (uint32_t)off,
            .size   = (uint32_t)len,
        };
        (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BUFFER_SUB_DATA,
                                           &req, sizeof(req),
                                           mb->data + (size_t)off, (size_t)len);
    }
}

static GLboolean gl_unmap_buffer(GLIContext ctx, GLenum target) {
    note_call(ctx);
    if (!ctx) return IOSWINE_GL_FALSE;
    GLuint *slot_ptr = ctx_bound_buf_ptr(ctx, target);
    if (!slot_ptr || *slot_ptr == 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return IOSWINE_GL_FALSE;
    }
    IOSwineMappedBuf *mb = find_mapped_buf(ctx, *slot_ptr);
    if (!mb) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return IOSWINE_GL_FALSE;
    }
    if (is_remote(ctx) && (mb->access & GL_MAP_WRITE_BIT) &&
        !(mb->access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
        IwgBufferSubDataReq req = {
            .target = target,
            .offset = mb->offset,
            .size   = mb->length,
        };
        (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BUFFER_SUB_DATA,
                                           &req, sizeof(req),
                                           mb->data, (size_t)mb->length);
    }
    free(mb->data);
    memset(mb, 0, sizeof(*mb));
    return IOSWINE_GL_TRUE;
}

static void gl_get_buffer_parameteriv(GLIContext ctx, GLenum target, GLenum pname, GLint *params) {
    (void)target; (void)pname;
    note_call(ctx);
    if (params) *params = 0;
}

static void gl_vertex_attrib_1f(GLIContext ctx, GLuint idx, GLfloat x) { (void)idx; (void)x; note_call(ctx); }
static void gl_vertex_attrib_2f(GLIContext ctx, GLuint idx, GLfloat x, GLfloat y) {
    (void)idx; (void)x; (void)y; note_call(ctx);
}
static void gl_vertex_attrib_3f(GLIContext ctx, GLuint idx, GLfloat x, GLfloat y, GLfloat z) {
    (void)idx; (void)x; (void)y; (void)z; note_call(ctx);
}
static void gl_vertex_attrib_4f(GLIContext ctx, GLuint idx, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    (void)idx; (void)x; (void)y; (void)z; (void)w; note_call(ctx);
}
static void gl_vertex_attrib_fv(GLIContext ctx, GLuint idx, const GLfloat *v) { (void)idx; (void)v; note_call(ctx); }

static uint32_t client_attrib_type_bytes(GLenum type) {
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:  return 1u;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
    case GL_HALF_FLOAT_OES:
    case GL_HALF_FLOAT:     return 2u;
    case GL_FLOAT:          return 4u;
    default:                return 0u;
    }
}

static void gl_vertex_attrib_pointer(GLIContext ctx, GLuint idx, GLint size, GLenum type,
                                     GLboolean norm, GLsizei stride, const void *ptr) {
    note_call(ctx);
    trace_u32_2("glVertexAttribPointer", idx, (uint32_t)size);
    if (!is_remote(ctx)) return;

    if (ctx->bound_array_buf == 0) {
        if (idx < IOSWINE_MAX_CLIENT_ATTRIBS) {
            ctx->client_attribs[idx].is_client = 1u;
            ctx->client_attribs[idx].normalized = norm ? 1u : 0u;
            ctx->client_attribs[idx].size = (int16_t)size;
            ctx->client_attribs[idx].type = type;
            ctx->client_attribs[idx].stride = stride;
            ctx->client_attribs[idx].ptr = ptr;
        }
        return;
    }

    if (idx < IOSWINE_MAX_CLIENT_ATTRIBS) {
        ctx->client_attribs[idx].is_client = 0u;
    }
    IwgVertexAttribPtrReq req = {
        .index      = idx,
        .size       = size,
        .type       = type,
        .normalized = norm ? 1u : 0u,
        .stride     = stride,
        .reserved   = 0u,
        .offset     = (uint64_t)(uintptr_t)ptr,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_VERTEX_ATTRIB_POINTER, &req, sizeof(req));
}

static void gl_enable_vertex_attrib_array(GLIContext ctx, GLuint idx) {
    note_call(ctx);
    trace_u32("glEnableVertexAttribArray", idx);
    if (ctx && idx < IOSWINE_MAX_CLIENT_ATTRIBS) {
        ctx->attrib_enabled_mask |= (1u << idx);
    }
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = idx };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY, &req, sizeof(req));
    }
}

static void gl_disable_vertex_attrib_array(GLIContext ctx, GLuint idx) {
    note_call(ctx);
    trace_u32("glDisableVertexAttribArray", idx);
    if (ctx && idx < IOSWINE_MAX_CLIENT_ATTRIBS) {
        ctx->attrib_enabled_mask &= ~(1u << idx);
    }
    if (is_remote(ctx)) {
        IwgU32Req req = { .value = idx };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DISABLE_VERTEX_ATTRIB_ARRAY, &req, sizeof(req));
    }
}

static void gl_get_vertex_attribfv(GLIContext ctx, GLuint idx, GLenum pname, GLfloat *params) {
    (void)idx; (void)pname; note_call(ctx);
    if (params) *params = 0.0f;
}

static void gl_get_vertex_attribiv(GLIContext ctx, GLuint idx, GLenum pname, GLint *params) {
    (void)idx; (void)pname; note_call(ctx);
    if (params) *params = 0;
}

static void gl_get_vertex_attrib_pointerv(GLIContext ctx, GLuint idx, GLenum pname, void **ptr) {
    (void)idx; (void)pname; note_call(ctx);
    if (ptr) *ptr = NULL;
}

static int has_enabled_client_attribs(const IOSwineGLContext *ctx) {
    uint32_t m = ctx->attrib_enabled_mask;
    while (m) {
        uint32_t i = (uint32_t)__builtin_ctz(m);
        m &= (m - 1u);
        if (ctx->client_attribs[i].is_client) return 1;
    }
    return 0;
}

/* Pack client-memory vertex attributes into an internal scratch VBO so callers
 * using GLES 2.0 client arrays (bound_array_buf == 0) work against gles-helper. */
static int upload_client_attribs_for_draw(IOSwineGLContext *ctx, uint64_t max_vertex) {
    uint32_t mask = ctx->attrib_enabled_mask;
    size_t offsets[IOSWINE_MAX_CLIENT_ATTRIBS];
    size_t spans[IOSWINE_MAX_CLIENT_ATTRIBS];
    size_t total = 0;

    for (uint32_t i = 0; i < IOSWINE_MAX_CLIENT_ATTRIBS; i++) {
        offsets[i] = 0;
        spans[i] = 0;
        if (!(mask & (1u << i)) || !ctx->client_attribs[i].is_client) continue;
        const IOSwineClientAttrib *a = &ctx->client_attribs[i];
        uint32_t tb = client_attrib_type_bytes(a->type);
        if (!a->ptr || a->size < 1 || a->size > 4 || a->stride < 0 || tb == 0) {
            set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
            return -1;
        }
        uint64_t elem_bytes = (uint64_t)a->size * (uint64_t)tb;
        uint64_t eff_stride = (a->stride == 0) ? elem_bytes : (uint64_t)a->stride;
        if (max_vertex > (IWG_MAX_BUFFER_SIZE - elem_bytes) / eff_stride) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return -1;
        }
        size_t span = (size_t)(max_vertex * eff_stride + elem_bytes);
        total = (total + 15u) & ~(size_t)15u;
        if (span > IWG_MAX_BUFFER_SIZE - total) {
            set_local_error(ctx, IOSWINE_GL_OUT_OF_MEMORY);
            return -1;
        }
        offsets[i] = total;
        spans[i] = span;
        total += span;
    }

    if (total == 0) return 0;

    if (ctx->scratch_vbo == 0) {
        remote_gen_ids(ctx, IWG_OP_GEN_BUFFERS, 1, &ctx->scratch_vbo);
        if (ctx->scratch_vbo == 0) return -1;
    }

    uint8_t *staged = (uint8_t *)calloc(1, total);
    if (!staged) {
        set_local_error(ctx, IOSWINE_GL_OUT_OF_MEMORY);
        return -1;
    }
    for (uint32_t i = 0; i < IOSWINE_MAX_CLIENT_ATTRIBS; i++) {
        if (spans[i] > 0) {
            memcpy(staged + offsets[i], ctx->client_attribs[i].ptr, spans[i]);
        }
    }

    IwgBindTargetReq bind_scratch = { .target = GL_ARRAY_BUFFER, .id = ctx->scratch_vbo };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_BUFFER, &bind_scratch, sizeof(bind_scratch));

    IwgBufferDataReq bdata = {
        .target   = GL_ARRAY_BUFFER,
        .size     = (uint32_t)total,
        .usage    = GL_STREAM_DRAW,
        .has_data = 1u,
    };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BUFFER_DATA, &bdata, sizeof(bdata), staged, total);
    free(staged);

    for (uint32_t i = 0; i < IOSWINE_MAX_CLIENT_ATTRIBS; i++) {
        if (spans[i] == 0) continue;
        const IOSwineClientAttrib *a = &ctx->client_attribs[i];
        IwgVertexAttribPtrReq ap = {
            .index      = i,
            .size       = a->size,
            .type       = a->type,
            .normalized = a->normalized,
            .stride     = a->stride,
            .reserved   = 0u,
            .offset     = (uint64_t)offsets[i],
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_VERTEX_ATTRIB_POINTER, &ap, sizeof(ap));
    }

    IwgBindTargetReq restore = { .target = GL_ARRAY_BUFFER, .id = ctx->bound_array_buf };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_BUFFER, &restore, sizeof(restore));
    return 0;
}

static void gl_draw_arrays(GLIContext ctx, GLenum mode, GLint first, GLsizei count) {
    note_call(ctx);
    trace_u32_2("glDrawArrays", mode, (uint32_t)count);
    if (!is_remote(ctx)) return;

    if (first >= 0 && count > 0 && has_enabled_client_attribs(ctx)) {
        uint64_t max_vtx = (uint64_t)first + (uint64_t)count - 1u;
        if (upload_client_attribs_for_draw(ctx, max_vtx) != 0) return;
    }

    IwgDrawArraysReq req = { .mode = mode, .first = first, .count = count };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DRAW_ARRAYS, &req, sizeof(req));
}

static void gl_draw_elements(GLIContext ctx, GLenum mode, GLsizei count, GLenum type, const void *indices) {
    note_call(ctx);
    trace_u32_2("glDrawElements", mode, (uint32_t)count);
    if (!is_remote(ctx)) return;

    int client_idx = (ctx->bound_elem_buf == 0 && count > 0 && indices != NULL);
    int client_vtx = (count > 0 && has_enabled_client_attribs(ctx));

    uint64_t indices_off = (uint64_t)(uintptr_t)indices;
    if (client_idx) {
        uint32_t idx_size = 0;
        if (type == GL_UNSIGNED_BYTE) idx_size = 1u;
        else if (type == GL_UNSIGNED_SHORT) idx_size = 2u;
        else if (type == GL_UNSIGNED_INT) idx_size = 4u;
        else {
            set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
            return;
        }
        uint64_t bytes = (uint64_t)count * (uint64_t)idx_size;
        if (bytes > IWG_MAX_BUFFER_SIZE) {
            set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return;
        }
        if (client_vtx) {
            uint64_t max_vtx = 0;
            const uint8_t *p = (const uint8_t *)indices;
            for (GLsizei i = 0; i < count; i++) {
                uint64_t v = 0;
                if (idx_size == 1u) v = p[i];
                else if (idx_size == 2u) {
                    uint16_t u16 = 0;
                    memcpy(&u16, p + (size_t)i * 2u, 2u);
                    v = u16;
                } else {
                    uint32_t u32 = 0;
                    memcpy(&u32, p + (size_t)i * 4u, 4u);
                    v = u32;
                }
                if (v > max_vtx) max_vtx = v;
            }
            if (upload_client_attribs_for_draw(ctx, max_vtx) != 0) return;
        }
        if (ctx->scratch_ebo == 0) {
            remote_gen_ids(ctx, IWG_OP_GEN_BUFFERS, 1, &ctx->scratch_ebo);
            if (ctx->scratch_ebo == 0) return;
        }
        IwgBindTargetReq bind_ebo = { .target = GL_ELEMENT_ARRAY_BUFFER, .id = ctx->scratch_ebo };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_BUFFER, &bind_ebo, sizeof(bind_ebo));
        IwgBufferDataReq edata = {
            .target   = GL_ELEMENT_ARRAY_BUFFER,
            .size     = (uint32_t)bytes,
            .usage    = GL_STREAM_DRAW,
            .has_data = 1u,
        };
        (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_BUFFER_DATA,
                                           &edata, sizeof(edata), indices, (size_t)bytes);
        indices_off = 0u;
    }

    IwgDrawElementsReq req = {
        .mode           = mode,
        .count          = count,
        .type           = type,
        .reserved       = 0u,
        .indices_offset = indices_off,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DRAW_ELEMENTS, &req, sizeof(req));

    if (client_idx) {
        IwgBindTargetReq restore_ebo = { .target = GL_ELEMENT_ARRAY_BUFFER, .id = 0u };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_BUFFER, &restore_ebo, sizeof(restore_ebo));
    }
}

static void gl_read_buffer(GLIContext ctx, GLenum mode) {
    note_call(ctx);
    if (!is_remote(ctx)) return;
    IwgU32Req req = { .value = mode };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_READ_BUFFER, &req, sizeof(req));
}

static void gl_draw_buffers(GLIContext ctx, GLsizei n, const GLenum *bufs) {
    note_call(ctx);
    if (n < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (!is_remote(ctx) || !bufs) return;
    uint32_t cnt = (uint32_t)n;
    if (cnt > 16u) cnt = 16u;
    IwgU32Req hdr = { .value = cnt };
    (void)ioswine_gles_client_enqueue2(ctx, IWG_OP_DRAW_BUFFERS,
                                       &hdr, sizeof(hdr),
                                       bufs, (size_t)cnt * sizeof(uint32_t));
}

static void gl_clear_buffer_fv(GLIContext ctx, GLenum buffer, GLint drawbuffer, const GLfloat *value) {
    note_call(ctx);
    if (!is_remote(ctx) || !value) return;
    IwgClearBufReq req;
    memset(&req, 0, sizeof(req));
    req.buffer = buffer;
    req.drawbuffer = drawbuffer;
    size_t n = (buffer == GL_COLOR) ? 4u : 1u;
    memcpy(req.v, value, n * sizeof(GLfloat));
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_BUFFER_FV, &req, sizeof(req));
}

static void gl_clear_buffer_iv(GLIContext ctx, GLenum buffer, GLint drawbuffer, const GLint *value) {
    note_call(ctx);
    if (!is_remote(ctx) || !value) return;
    IwgClearBufReq req;
    memset(&req, 0, sizeof(req));
    req.buffer = buffer;
    req.drawbuffer = drawbuffer;
    size_t n = (buffer == GL_COLOR) ? 4u : 1u;
    memcpy(req.v, value, n * sizeof(GLint));
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_BUFFER_IV, &req, sizeof(req));
}

static void gl_clear_buffer_uiv(GLIContext ctx, GLenum buffer, GLint drawbuffer, const GLuint *value) {
    note_call(ctx);
    if (!is_remote(ctx) || !value) return;
    IwgClearBufReq req;
    memset(&req, 0, sizeof(req));
    req.buffer = buffer;
    req.drawbuffer = drawbuffer;
    size_t n = (buffer == GL_COLOR) ? 4u : 1u;
    memcpy(req.v, value, n * sizeof(GLuint));
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_BUFFER_UIV, &req, sizeof(req));
}

static void gl_clear_buffer_fi(GLIContext ctx, GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) {
    note_call(ctx);
    if (!is_remote(ctx)) return;
    IwgClearBufReq req;
    memset(&req, 0, sizeof(req));
    req.buffer = buffer;
    req.drawbuffer = drawbuffer;
    memcpy(&req.v[0], &depth, sizeof(depth));
    memcpy(&req.v[1], &stencil, sizeof(stencil));
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_CLEAR_BUFFER_FI, &req, sizeof(req));
}

static void gl_vertex_attrib_divisor(GLIContext ctx, GLuint index, GLuint divisor) {
    note_call(ctx);
    if (!is_remote(ctx)) return;
    IwgVertexAttribDivisorReq req = { .index = index, .divisor = divisor };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_VERTEX_ATTRIB_DIVISOR, &req, sizeof(req));
}

static void gl_draw_arrays_instanced(GLIContext ctx, GLenum mode, GLint first,
                                     GLsizei count, GLsizei instance_count) {
    note_call(ctx);
    if (!is_remote(ctx)) return;
    IwgDrawArraysInstancedReq req = {
        .mode           = mode,
        .first          = first,
        .count          = count,
        .instance_count = instance_count,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DRAW_ARRAYS_INSTANCED, &req, sizeof(req));
}

static void gl_draw_elements_instanced(GLIContext ctx, GLenum mode, GLsizei count,
                                       GLenum type, const void *indices, GLsizei instance_count) {
    note_call(ctx);
    if (!is_remote(ctx)) return;
    IwgDrawElementsInstancedReq req = {
        .mode           = mode,
        .count          = count,
        .type           = type,
        .instance_count = instance_count,
        .indices_offset = (uint64_t)(uintptr_t)indices,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_DRAW_ELEMENTS_INSTANCED, &req, sizeof(req));
}

static void gl_read_pixels(GLIContext ctx, GLint x, GLint y, GLsizei w, GLsizei h,
                           GLenum format, GLenum type, void *pixels) {
    note_call(ctx);
    trace_i32_4("glReadPixels", x, y, w, h);
    if (is_remote(ctx)) {
        if (!pixels || w <= 0 || h <= 0) {
            if (w < 0 || h < 0) set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
            return;
        }
        (void)ioswine_gles_client_read_pixels(ctx, x, y, w, h, format, type, pixels);
        return;
    }
    (void)format; (void)type;
    if (pixels && w > 0 && h > 0) {
        size_t bytes = (size_t)w * (size_t)h * 4u;
        memset(pixels, 0, bytes);
    }
}

/* ---------- VAOs, Queries, Sync ---------- */

static void gl_gen_vertex_arrays(GLIContext ctx, GLsizei n, GLuint *ids) {
    note_call(ctx);
    trace_u32("glGenVertexArrays", (uint32_t)n);
    if (is_remote(ctx) && (ctx->helper_caps & IWG_CAP_VAO)) {
        remote_gen_ids(ctx, IWG_OP_GEN_VERTEX_ARRAYS, n, ids);
        return;
    }
    if (!ctx || !ids || n <= 0) return;
    for (GLsizei i = 0; i < n; i++) ids[i] = ctx->next_vao++;
}
static void gl_bind_vertex_array(GLIContext ctx, GLuint vao) {
    note_call(ctx);
    trace_u32("glBindVertexArray", vao);
    if (ctx) ctx->bound_vao = vao;
    if (is_remote(ctx) && (ctx->helper_caps & IWG_CAP_VAO)) {
        IwgU32Req req = { .value = vao };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BIND_VERTEX_ARRAY, &req, sizeof(req));
    }
}
static void gl_delete_vertex_arrays(GLIContext ctx, GLsizei n, const GLuint *ids) {
    note_call(ctx);
    trace_u32("glDeleteVertexArrays", (uint32_t)n);
    if (!ctx || !ids || n <= 0) {
        if (n < 0) set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    for (GLsizei i = 0; i < n; i++) {
        if (ids[i] && ids[i] == ctx->bound_vao) ctx->bound_vao = 0;
    }
    if (is_remote(ctx) && (ctx->helper_caps & IWG_CAP_VAO)) {
        remote_delete_ids(ctx, IWG_OP_DELETE_VERTEX_ARRAYS, n, ids);
    }
}
static GLboolean gl_is_vertex_array(GLIContext ctx, GLuint vao) {
    note_call(ctx);
    if (is_remote(ctx)) return vao != 0 ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
    return (ctx && vao > 0 && vao < ctx->next_vao) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}

static void gl_gen_queries(GLIContext ctx, GLsizei n, GLuint *ids) {
    note_call(ctx);
    if (!ctx || !ids || n <= 0) return;
    for (GLsizei i = 0; i < n; i++) ids[i] = ctx->next_query++;
}
static void gl_delete_queries(GLIContext ctx, GLsizei n, const GLuint *ids) { (void)n; (void)ids; note_call(ctx); }
static GLboolean gl_is_query(GLIContext ctx, GLuint q) {
    note_call(ctx);
    return (ctx && q > 0 && q < ctx->next_query) ? IOSWINE_GL_TRUE : IOSWINE_GL_FALSE;
}
static void gl_begin_query(GLIContext ctx, GLenum target, GLuint id) { (void)target; (void)id; note_call(ctx); }
static void gl_end_query(GLIContext ctx, GLenum target) { (void)target; note_call(ctx); }
static void gl_get_query_objectiv(GLIContext ctx, GLuint id, GLenum pname, GLint *params) {
    (void)id; (void)pname; note_call(ctx);
    if (params) *params = 1;
}
static void gl_get_query_objectuiv(GLIContext ctx, GLuint id, GLenum pname, GLuint *params) {
    (void)id; (void)pname; note_call(ctx);
    if (params) *params = 1;
}

static void *gl_fence_sync(GLIContext ctx, GLenum cond, GLbitfield flags) {
    (void)cond; (void)flags;
    note_call(ctx);
    return (void *)(uintptr_t)1u;
}
static void gl_delete_sync(GLIContext ctx, void *sync) { (void)sync; note_call(ctx); }
static GLenum gl_client_wait_sync(GLIContext ctx, void *sync, GLbitfield flags, uint64_t timeout) {
    (void)sync; (void)flags; (void)timeout;
    note_call(ctx);
    return 0x911Au; /* GL_ALREADY_SIGNALED */
}

/* ---------- EXT_debug_marker / EXT_debug_label / APPLE_framebuffer_multisample ---------- */

/* Explicit-length EXT_debug_label/marker inputs may not be NUL-terminated; never read or log
 * their string payloads, only trace metadata. */
static void gl_label_object_ext(GLIContext ctx, GLenum type, GLuint object,
                                GLsizei length, const GLchar *label) {
    note_call(ctx);
    trace_i32_4("glLabelObjectEXT", (int32_t)type, (int32_t)object, length, label ? 1 : 0);
    if (length < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
    }
}

static void gl_get_object_label_ext(GLIContext ctx, GLenum type, GLuint object,
                                    GLsizei buf_size, GLsizei *length, GLchar *label) {
    note_call(ctx);
    trace_i32_4("glGetObjectLabelEXT", (int32_t)type, (int32_t)object, buf_size, label ? 1 : 0);
    if (buf_size < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (length) *length = 0;
    if (label && buf_size > 0) label[0] = '\0';
}

static void gl_insert_event_marker_ext(GLIContext ctx, GLsizei length, const GLchar *marker) {
    note_call(ctx);
    trace_u32_2("glInsertEventMarkerEXT", (uint32_t)length, marker ? 1u : 0u);
    if (length < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
    }
}

static void gl_push_group_marker_ext(GLIContext ctx, GLsizei length, const GLchar *marker) {
    note_call(ctx);
    trace_u32_2("glPushGroupMarkerEXT", (uint32_t)length, marker ? 1u : 0u);
    if (length < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
    }
}

static void gl_pop_group_marker_ext(GLIContext ctx) {
    note_call(ctx);
    ioswine_gles_trace_log("glPopGroupMarkerEXT");
}

/* Shared 23G90 slot 756: glRenderbufferStorageMultisample & glRenderbufferStorageMultisampleAPPLE. */
static void gl_renderbuffer_storage_multisample_apple(GLIContext ctx, GLenum target,
                                                      GLsizei samples, GLenum internalformat,
                                                      GLsizei width, GLsizei height) {
    note_call(ctx);
    trace_i32_4("glRenderbufferStorageMultisample", (int32_t)target, samples, width, height);
    if (target != IOSWINE_GL_RENDERBUFFER) {
        set_local_error(ctx, IOSWINE_GL_INVALID_ENUM);
        return;
    }
    if (samples < 0 || width < 0 || height < 0) {
        set_local_error(ctx, IOSWINE_GL_INVALID_VALUE);
        return;
    }
    if (is_remote(ctx)) {
        if (!(ctx->helper_caps & IWG_CAP_MULTISAMPLE)) {
            set_local_error(ctx, (samples != 0) ? IOSWINE_GL_INVALID_VALUE : IOSWINE_GL_INVALID_OPERATION);
            return;
        }
        ctx->rb_width = width;
        ctx->rb_height = height;
        ctx->rb_format = internalformat;
        IwgRboStorageMsReq req = {
            .target         = target,
            .samples        = samples,
            .internalformat = internalformat,
            .width          = width,
            .height         = height,
        };
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_RENDERBUFFER_STORAGE_MS, &req, sizeof(req));
        return;
    }
    /* Step 0 stub advertises no extensions: reject MSAA with spec GL errors. */
    set_local_error(ctx, (samples != 0) ? IOSWINE_GL_INVALID_VALUE : IOSWINE_GL_INVALID_OPERATION);
}

static void gl_resolve_multisample_framebuffer_apple(GLIContext ctx) {
    note_call(ctx);
    ioswine_gles_trace_log("glResolveMultisampleFramebufferAPPLE");
    if (!is_remote(ctx) || !(ctx->helper_caps & IWG_CAP_MULTISAMPLE)) {
        set_local_error(ctx, IOSWINE_GL_INVALID_OPERATION);
        return;
    }
    GLint w = ctx->surface_w ? (GLint)ctx->surface_w : ctx->rb_width;
    GLint h = ctx->surface_h ? (GLint)ctx->surface_h : ctx->rb_height;
    if (w <= 0 || h <= 0) return;
    IwgBlitFboReq req = {
        .sx0 = 0, .sy0 = 0, .sx1 = w, .sy1 = h,
        .dx0 = 0, .dy0 = 0, .dx1 = w, .dy1 = h,
        .mask = GL_COLOR_BUFFER_BIT,
        .filter = GL_NEAREST,
    };
    (void)ioswine_gles_client_enqueue(ctx, IWG_OP_BLIT_FRAMEBUFFER, &req, sizeof(req));
}

/* ---------- Dispatch table population ---------- */

#define SET_SLOT(disp, slot, fn) \
    ((disp)->slots[(slot)] = ioswine_gles_sign_function((ioswine_gli_fn_t)(void (*)(void))(fn)))

void ioswine_gles_populate_dispatch(GLIFunctionDispatch *disp) {
    if (!disp) return;
    ioswine_gli_fn_t noop = ioswine_gles_sign_function((ioswine_gli_fn_t)(void (*)(void))gl_noop_slot);
    for (uint32_t i = 0; i < IOSWINE_GLI_DISPATCH_COUNT; i++) {
        disp->slots[i] = noop;
    }

    SET_SLOT(disp, GLI_SLOT_BIND_TEXTURE, gl_bind_texture);
    SET_SLOT(disp, GLI_SLOT_BLEND_FUNC, gl_blend_func);
    SET_SLOT(disp, GLI_SLOT_CLEAR, gl_clear);
    SET_SLOT(disp, GLI_SLOT_CLEAR_COLOR, gl_clear_color);
    SET_SLOT(disp, GLI_SLOT_CLEAR_STENCIL, gl_clear_stencil);
    SET_SLOT(disp, GLI_SLOT_COLOR_MASK, gl_color_mask);
    SET_SLOT(disp, GLI_SLOT_COPY_TEX_IMAGE_2D, gl_copy_tex_image_2d);
    SET_SLOT(disp, GLI_SLOT_COPY_TEX_SUB_IMAGE_2D, gl_copy_tex_sub_image_2d);
    SET_SLOT(disp, GLI_SLOT_CULL_FACE, gl_cull_face);
    SET_SLOT(disp, GLI_SLOT_DELETE_TEXTURES, gl_delete_textures);
    SET_SLOT(disp, GLI_SLOT_DEPTH_FUNC, gl_depth_func);
    SET_SLOT(disp, GLI_SLOT_DEPTH_MASK, gl_depth_mask);
    SET_SLOT(disp, GLI_SLOT_DISABLE, gl_disable);
    SET_SLOT(disp, GLI_SLOT_DRAW_ARRAYS, gl_draw_arrays);
    SET_SLOT(disp, GLI_SLOT_DRAW_ELEMENTS, gl_draw_elements);
    SET_SLOT(disp, GLI_SLOT_ENABLE, gl_enable);
    SET_SLOT(disp, GLI_SLOT_FINISH, gl_finish);
    SET_SLOT(disp, GLI_SLOT_FLUSH, gl_flush);
    SET_SLOT(disp, GLI_SLOT_FRONT_FACE, gl_front_face);
    SET_SLOT(disp, GLI_SLOT_GEN_TEXTURES, gl_gen_textures);
    SET_SLOT(disp, GLI_SLOT_GET_BOOLEANV, gl_get_booleanv);
    SET_SLOT(disp, GLI_SLOT_GET_ERROR, gl_get_error);
    SET_SLOT(disp, GLI_SLOT_GET_FLOATV, gl_get_floatv);
    SET_SLOT(disp, GLI_SLOT_GET_INTEGERV, gl_get_integerv);
    SET_SLOT(disp, GLI_SLOT_GET_STRING, gl_get_string);
    SET_SLOT(disp, GLI_SLOT_GET_TEX_LEVEL_PARAMETERIV, gl_get_tex_level_parameteriv);
    SET_SLOT(disp, GLI_SLOT_GET_TEX_PARAMETERFV, gl_get_tex_parameterfv);
    SET_SLOT(disp, GLI_SLOT_GET_TEX_PARAMETERIV, gl_get_tex_parameteriv);
    SET_SLOT(disp, GLI_SLOT_HINT, gl_hint);
    SET_SLOT(disp, GLI_SLOT_IS_ENABLED, gl_is_enabled);
    SET_SLOT(disp, GLI_SLOT_IS_TEXTURE, gl_is_texture);
    SET_SLOT(disp, GLI_SLOT_LINE_WIDTH, gl_line_width);
    SET_SLOT(disp, GLI_SLOT_PIXEL_STOREI, gl_pixel_storei);
    SET_SLOT(disp, GLI_SLOT_POLYGON_OFFSET, gl_polygon_offset);
    SET_SLOT(disp, GLI_SLOT_READ_BUFFER, gl_read_buffer);
    SET_SLOT(disp, GLI_SLOT_READ_PIXELS, gl_read_pixels);
    SET_SLOT(disp, GLI_SLOT_SCISSOR, gl_scissor);
    SET_SLOT(disp, GLI_SLOT_STENCIL_FUNC, gl_stencil_func);
    SET_SLOT(disp, GLI_SLOT_STENCIL_MASK, gl_stencil_mask);
    SET_SLOT(disp, GLI_SLOT_STENCIL_OP, gl_stencil_op);
    SET_SLOT(disp, GLI_SLOT_TEX_IMAGE_2D, gl_tex_image_2d);
    SET_SLOT(disp, GLI_SLOT_TEX_PARAMETERF, gl_tex_parameterf);
    SET_SLOT(disp, GLI_SLOT_TEX_PARAMETERFV, gl_tex_parameterfv);
    SET_SLOT(disp, GLI_SLOT_TEX_PARAMETERI, gl_tex_parameteri);
    SET_SLOT(disp, GLI_SLOT_TEX_PARAMETERIV, gl_tex_parameteriv);
    SET_SLOT(disp, GLI_SLOT_TEX_SUB_IMAGE_2D, gl_tex_sub_image_2d);
    SET_SLOT(disp, GLI_SLOT_VIEWPORT, gl_viewport);
    SET_SLOT(disp, GLI_SLOT_BLEND_FUNC_SEPARATE, gl_blend_func_separate);
    SET_SLOT(disp, GLI_SLOT_BLEND_COLOR, gl_blend_color);
    SET_SLOT(disp, GLI_SLOT_BLEND_EQUATION, gl_blend_equation);
    SET_SLOT(disp, GLI_SLOT_ACTIVE_TEXTURE, gl_active_texture);
    SET_SLOT(disp, GLI_SLOT_COMPRESSED_TEX_IMAGE_2D, gl_compressed_tex_image_2d);
    SET_SLOT(disp, GLI_SLOT_COMPRESSED_TEX_SUB_IMAGE_2D, gl_compressed_tex_sub_image_2d);
    SET_SLOT(disp, GLI_SLOT_TEX_IMAGE_3D, gl_tex_image_3d);
    SET_SLOT(disp, GLI_SLOT_BLEND_EQUATION_SEPARATE, gl_blend_equation_separate);
    SET_SLOT(disp, GLI_SLOT_SAMPLE_COVERAGE, gl_sample_coverage);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_1F, gl_vertex_attrib_1f);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_2F, gl_vertex_attrib_2f);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_3F, gl_vertex_attrib_3f);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_4F, gl_vertex_attrib_4f);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_1FV, gl_vertex_attrib_fv);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_2FV, gl_vertex_attrib_fv);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_3FV, gl_vertex_attrib_fv);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_4FV, gl_vertex_attrib_fv);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_POINTER, gl_vertex_attrib_pointer);
    SET_SLOT(disp, GLI_SLOT_ENABLE_VERTEX_ATTRIB_ARRAY, gl_enable_vertex_attrib_array);
    SET_SLOT(disp, GLI_SLOT_DISABLE_VERTEX_ATTRIB_ARRAY, gl_disable_vertex_attrib_array);
    SET_SLOT(disp, GLI_SLOT_GET_VERTEX_ATTRIBFV, gl_get_vertex_attribfv);
    SET_SLOT(disp, GLI_SLOT_GET_VERTEX_ATTRIBIV, gl_get_vertex_attribiv);
    SET_SLOT(disp, GLI_SLOT_GET_VERTEX_ATTRIB_POINTERV, gl_get_vertex_attrib_pointerv);
    SET_SLOT(disp, GLI_SLOT_STENCIL_OP_SEPARATE, gl_stencil_op_separate);
    SET_SLOT(disp, GLI_SLOT_DELETE_OBJECT_ARB, gl_delete_object_arb);
    SET_SLOT(disp, GLI_SLOT_DETACH_SHADER, gl_detach_shader);
    SET_SLOT(disp, GLI_SLOT_CREATE_SHADER, gl_create_shader);
    SET_SLOT(disp, GLI_SLOT_SHADER_SOURCE, gl_shader_source);
    SET_SLOT(disp, GLI_SLOT_COMPILE_SHADER, gl_compile_shader);
    SET_SLOT(disp, GLI_SLOT_CREATE_PROGRAM, gl_create_program);
    SET_SLOT(disp, GLI_SLOT_ATTACH_SHADER, gl_attach_shader);
    SET_SLOT(disp, GLI_SLOT_LINK_PROGRAM, gl_link_program);
    SET_SLOT(disp, GLI_SLOT_USE_PROGRAM, gl_use_program);
    SET_SLOT(disp, GLI_SLOT_VALIDATE_PROGRAM, gl_validate_program);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_1F, gl_uniform_1f);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_2F, gl_uniform_2f);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_3F, gl_uniform_3f);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_4F, gl_uniform_4f);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_1I, gl_uniform_1i);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_2I, gl_uniform_2i);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_3I, gl_uniform_3i);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_4I, gl_uniform_4i);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_1FV, gl_uniform_1fv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_2FV, gl_uniform_2fv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_3FV, gl_uniform_3fv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_4FV, gl_uniform_4fv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_1IV, gl_uniform_1iv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_2IV, gl_uniform_2iv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_3IV, gl_uniform_3iv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_4IV, gl_uniform_4iv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_MATRIX_2FV, gl_uniform_matrix_2fv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_MATRIX_3FV, gl_uniform_matrix_3fv);
    SET_SLOT(disp, GLI_SLOT_UNIFORM_MATRIX_4FV, gl_uniform_matrix_4fv);
    SET_SLOT(disp, GLI_SLOT_GET_UNIFORM_LOCATION, gl_get_uniform_location);
    SET_SLOT(disp, GLI_SLOT_GET_ACTIVE_UNIFORM, gl_get_active_uniform);
    SET_SLOT(disp, GLI_SLOT_GET_UNIFORMFV, gl_get_uniformfv);
    SET_SLOT(disp, GLI_SLOT_GET_UNIFORMIV, gl_get_uniformiv);
    SET_SLOT(disp, GLI_SLOT_GET_SHADER_SOURCE, gl_get_shader_source);
    SET_SLOT(disp, GLI_SLOT_BIND_ATTRIB_LOCATION, gl_bind_attrib_location);
    SET_SLOT(disp, GLI_SLOT_GET_ACTIVE_ATTRIB, gl_get_active_attrib);
    SET_SLOT(disp, GLI_SLOT_GET_ATTRIB_LOCATION, gl_get_attrib_location);
    SET_SLOT(disp, GLI_SLOT_GEN_QUERIES, gl_gen_queries);
    SET_SLOT(disp, GLI_SLOT_DELETE_QUERIES, gl_delete_queries);
    SET_SLOT(disp, GLI_SLOT_IS_QUERY, gl_is_query);
    SET_SLOT(disp, GLI_SLOT_BEGIN_QUERY, gl_begin_query);
    SET_SLOT(disp, GLI_SLOT_END_QUERY, gl_end_query);
    SET_SLOT(disp, GLI_SLOT_GET_QUERY_OBJECTIV, gl_get_query_objectiv);
    SET_SLOT(disp, GLI_SLOT_GET_QUERY_OBJECTUIV, gl_get_query_objectuiv);
    SET_SLOT(disp, GLI_SLOT_BIND_BUFFER, gl_bind_buffer);
    SET_SLOT(disp, GLI_SLOT_DELETE_BUFFERS, gl_delete_buffers);
    SET_SLOT(disp, GLI_SLOT_GEN_BUFFERS, gl_gen_buffers);
    SET_SLOT(disp, GLI_SLOT_IS_BUFFER, gl_is_buffer);
    SET_SLOT(disp, GLI_SLOT_BUFFER_DATA, gl_buffer_data);
    SET_SLOT(disp, GLI_SLOT_BUFFER_SUB_DATA, gl_buffer_sub_data);
    SET_SLOT(disp, GLI_SLOT_UNMAP_BUFFER, gl_unmap_buffer);
    SET_SLOT(disp, GLI_SLOT_GET_BUFFER_PARAMETERIV, gl_get_buffer_parameteriv);
    SET_SLOT(disp, GLI_SLOT_DRAW_BUFFERS, gl_draw_buffers);
    SET_SLOT(disp, GLI_SLOT_IS_SHADER, gl_is_shader);
    SET_SLOT(disp, GLI_SLOT_IS_PROGRAM, gl_is_program);
    SET_SLOT(disp, GLI_SLOT_GET_SHADERIV, gl_get_shaderiv);
    SET_SLOT(disp, GLI_SLOT_GET_PROGRAMIV, gl_get_programiv);
    SET_SLOT(disp, GLI_SLOT_GET_SHADER_INFO_LOG, gl_get_shader_info_log);
    SET_SLOT(disp, GLI_SLOT_GET_PROGRAM_INFO_LOG, gl_get_program_info_log);
    SET_SLOT(disp, GLI_SLOT_STENCIL_FUNC_SEPARATE, gl_stencil_func_separate);
    SET_SLOT(disp, GLI_SLOT_STENCIL_MASK_SEPARATE, gl_stencil_mask_separate);
    SET_SLOT(disp, GLI_SLOT_IS_RENDERBUFFER, gl_is_renderbuffer);
    SET_SLOT(disp, GLI_SLOT_BIND_RENDERBUFFER, gl_bind_renderbuffer);
    SET_SLOT(disp, GLI_SLOT_DELETE_RENDERBUFFERS, gl_delete_renderbuffers);
    SET_SLOT(disp, GLI_SLOT_GEN_RENDERBUFFERS, gl_gen_renderbuffers);
    SET_SLOT(disp, GLI_SLOT_RENDERBUFFER_STORAGE, gl_renderbuffer_storage);
    SET_SLOT(disp, GLI_SLOT_GET_RENDERBUFFER_PARAMETERIV, gl_get_renderbuffer_parameteriv);
    SET_SLOT(disp, GLI_SLOT_IS_FRAMEBUFFER, gl_is_framebuffer);
    SET_SLOT(disp, GLI_SLOT_BIND_FRAMEBUFFER, gl_bind_framebuffer);
    SET_SLOT(disp, GLI_SLOT_DELETE_FRAMEBUFFERS, gl_delete_framebuffers);
    SET_SLOT(disp, GLI_SLOT_GEN_FRAMEBUFFERS, gl_gen_framebuffers);
    SET_SLOT(disp, GLI_SLOT_CHECK_FRAMEBUFFER_STATUS, gl_check_framebuffer_status);
    SET_SLOT(disp, GLI_SLOT_FRAMEBUFFER_TEXTURE_2D, gl_framebuffer_texture_2d);
    SET_SLOT(disp, GLI_SLOT_FRAMEBUFFER_RENDERBUFFER, gl_framebuffer_renderbuffer);
    SET_SLOT(disp, GLI_SLOT_GET_FRAMEBUFFER_ATTACHMENT_PARAMETERIV, gl_get_framebuffer_attachment_parameteriv);
    SET_SLOT(disp, GLI_SLOT_GENERATE_MIPMAP, gl_generate_mipmap);
    SET_SLOT(disp, GLI_SLOT_BIND_BUFFER_BASE, gl_bind_buffer_base);
    SET_SLOT(disp, GLI_SLOT_BLIT_FRAMEBUFFER, gl_blit_framebuffer);
    SET_SLOT(disp, GLI_SLOT_RENDERBUFFER_STORAGE_MULTISAMPLE_APPLE, gl_renderbuffer_storage_multisample_apple);
    SET_SLOT(disp, GLI_SLOT_GET_ATTACHED_SHADERS, gl_get_attached_shaders);
    SET_SLOT(disp, GLI_SLOT_VERTEX_ATTRIB_DIVISOR, gl_vertex_attrib_divisor);
    SET_SLOT(disp, GLI_SLOT_DRAW_ARRAYS_INSTANCED, gl_draw_arrays_instanced);
    SET_SLOT(disp, GLI_SLOT_DRAW_ELEMENTS_INSTANCED, gl_draw_elements_instanced);
    SET_SLOT(disp, GLI_SLOT_BIND_VERTEX_ARRAY, gl_bind_vertex_array);
    SET_SLOT(disp, GLI_SLOT_DELETE_VERTEX_ARRAYS, gl_delete_vertex_arrays);
    SET_SLOT(disp, GLI_SLOT_GEN_VERTEX_ARRAYS, gl_gen_vertex_arrays);
    SET_SLOT(disp, GLI_SLOT_IS_VERTEX_ARRAY, gl_is_vertex_array);
    SET_SLOT(disp, GLI_SLOT_CLEAR_BUFFER_IV, gl_clear_buffer_iv);
    SET_SLOT(disp, GLI_SLOT_CLEAR_BUFFER_UIV, gl_clear_buffer_uiv);
    SET_SLOT(disp, GLI_SLOT_CLEAR_BUFFER_FV, gl_clear_buffer_fv);
    SET_SLOT(disp, GLI_SLOT_CLEAR_BUFFER_FI, gl_clear_buffer_fi);
    SET_SLOT(disp, GLI_SLOT_GET_STRINGI, gl_get_stringi);
    SET_SLOT(disp, GLI_SLOT_FENCE_SYNC, gl_fence_sync);
    SET_SLOT(disp, GLI_SLOT_DELETE_SYNC, gl_delete_sync);
    SET_SLOT(disp, GLI_SLOT_CLIENT_WAIT_SYNC, gl_client_wait_sync);
    SET_SLOT(disp, GLI_SLOT_COPY_BUFFER_SUB_DATA, gl_copy_buffer_sub_data);
    SET_SLOT(disp, GLI_SLOT_MAP_BUFFER_RANGE, gl_map_buffer_range);
    SET_SLOT(disp, GLI_SLOT_FLUSH_MAPPED_BUFFER_RANGE, gl_flush_mapped_buffer_range);
    SET_SLOT(disp, GLI_SLOT_LABEL_OBJECT_EXT, gl_label_object_ext);
    SET_SLOT(disp, GLI_SLOT_GET_OBJECT_LABEL_EXT, gl_get_object_label_ext);
    SET_SLOT(disp, GLI_SLOT_INSERT_EVENT_MARKER_EXT, gl_insert_event_marker_ext);
    SET_SLOT(disp, GLI_SLOT_PUSH_GROUP_MARKER_EXT, gl_push_group_marker_ext);
    SET_SLOT(disp, GLI_SLOT_POP_GROUP_MARKER_EXT, gl_pop_group_marker_ext);
    SET_SLOT(disp, GLI_SLOT_RELEASE_SHADER_COMPILER, gl_release_shader_compiler);
    SET_SLOT(disp, GLI_SLOT_SHADER_BINARY, gl_shader_binary);
    SET_SLOT(disp, GLI_SLOT_GET_SHADER_PRECISION_FORMAT, gl_get_shader_precision_format);
    SET_SLOT(disp, GLI_SLOT_DEPTH_RANGEF, gl_depth_rangef);
    SET_SLOT(disp, GLI_SLOT_CLEAR_DEPTHF, gl_clear_depthf);
    SET_SLOT(disp, GLI_SLOT_GET_PROGRAM_BINARY, gl_get_program_binary);
    SET_SLOT(disp, GLI_SLOT_PROGRAM_BINARY, gl_program_binary);
    SET_SLOT(disp, GLI_SLOT_DISCARD_FRAMEBUFFER, gl_discard_framebuffer);
    SET_SLOT(disp, GLI_SLOT_RESOLVE_MULTISAMPLE_FRAMEBUFFER_APPLE, gl_resolve_multisample_framebuffer_apple);
    SET_SLOT(disp, GLI_SLOT_TEX_STORAGE_2D, gl_tex_storage_2d);
}
