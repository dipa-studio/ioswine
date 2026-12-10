/* SPDX-License-Identifier: MIT
 * test_gles_helper.c — Real host EGL/GLES 2.0 end-to-end test suite for gles-helper.
 *
 * Exercises the live helper daemon over an AF_UNIX SOCK_STREAM socket:
 *   1. HELLO + GET_STRING(GL_VERSION) + GET_INTEGERV + solid CLEAR & scissor orientation
 *   2. GLSL ES 1.00 vertex/fragment compile/link + colored triangle + indexed blend draw
 *   3. 3-plane YUV420P (GL_LUMINANCE Y, U, V) -> BT.709 RGB shader into offscreen FBO
 *      verified against an independent C double-precision reference (<= 2 LSB),
 *      plus single-round-trip IWG_OP_BATCH video frame update + readback
 *   4. Batch error semantics, negative controls (invalid/deleted/cross-kind handles,
 *      non-VBO attrib, OOB draw/element indices, oversize uploads, bad shader log,
 *      malformed wire framing), multi-context switching, and abrupt EOF cleanup
 */
#define _POSIX_C_SOURCE 200809L

#include "gles_wire.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Minimal test harness & IWG1 wire client                                   */
/* ------------------------------------------------------------------------- */

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

typedef struct {
    uint8_t *data;
    size_t   size;
    size_t   cap;
} Buf;

static void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->size = 0;
    b->cap = 0;
}

static void buf_append(Buf *b, const void *p, size_t n) {
    if (n == 0)
        return;
    if (b->size + n > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 256;
        while (cap < b->size + n)
            cap *= 2;
        uint8_t *np = realloc(b->data, cap);
        CHECK(np != NULL);
        b->data = np;
        b->cap = cap;
    }
    memcpy(b->data + b->size, p, n);
    b->size += n;
}

static bool write_all(int fd, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = send(fd, b + sent, n - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (w == 0)
            return false;
        sent += (size_t)w;
    }
    return true;
}

static bool read_all(int fd, void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, b + got, n - got);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (r == 0)
            return false;
        got += (size_t)r;
    }
    return true;
}

static int connect_sock(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    CHECK(strlen(path) < sizeof(a.sun_path));
    memcpy(a.sun_path, path, strlen(path) + 1);
    for (int i = 0; i < 100; i++) {
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0)
            return fd;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000L };
        nanosleep(&ts, NULL);
    }
    fprintf(stderr, "FAIL: could not connect to %s (%s)\n", path, strerror(errno));
    close(fd);
    exit(1);
}

static IwgStatus rpc_raw(int fd, uint32_t op, const void *req, size_t req_len, Buf *rep) {
    rep->size = 0;
    IwgHeader hdr = {
        .magic   = IWG_MAGIC,
        .version = IWG_VERSION,
        .op      = op,
        .size    = (uint32_t)req_len,
        .status  = 0,
        .flags   = 0
    };
    CHECK(write_all(fd, &hdr, sizeof(hdr)));
    if (req_len > 0)
        CHECK(write_all(fd, req, req_len));

    IwgHeader rh;
    CHECK(read_all(fd, &rh, sizeof(rh)));
    CHECK(rh.magic == IWG_MAGIC);
    CHECK(rh.version == IWG_VERSION);
    CHECK(rh.op == op);
    CHECK(rh.size <= IWG_MAX_MESSAGE);

    if (rh.size > 0) {
        if ((size_t)rh.size + 1 > rep->cap) {
            uint8_t *np = realloc(rep->data, (size_t)rh.size + 1);
            CHECK(np != NULL);
            rep->data = np;
            rep->cap = (size_t)rh.size + 1;
        }
        CHECK(read_all(fd, rep->data, rh.size));
        rep->data[rh.size] = '\0';
        rep->size = rh.size;
    }
    return (IwgStatus)rh.status;
}

static void rpc_ok(int fd, uint32_t op, const void *req, size_t req_len, Buf *rep) {
    IwgStatus st = rpc_raw(fd, op, req, req_len, rep);
    if (st != IWG_OK) {
        fprintf(stderr, "FAIL: op=%u returned status=%u msg='%.*s'\n",
                op, (unsigned)st, (int)rep->size,
                rep->data ? (const char *)rep->data : "");
        exit(1);
    }
}

static uint32_t rpc_u32_out(int fd, uint32_t op, const void *req, size_t req_len) {
    Buf rep = {0};
    rpc_ok(fd, op, req, req_len, &rep);
    CHECK(rep.size == sizeof(IwgU32Reply));
    IwgU32Reply v;
    memcpy(&v, rep.data, sizeof(v));
    buf_free(&rep);
    return v.value;
}

static int32_t rpc_i32_out(int fd, uint32_t op, const void *req, size_t req_len) {
    Buf rep = {0};
    rpc_ok(fd, op, req, req_len, &rep);
    CHECK(rep.size == sizeof(IwgI32Reply));
    IwgI32Reply v;
    memcpy(&v, rep.data, sizeof(v));
    buf_free(&rep);
    return v.value;
}

static void rpc_void(int fd, uint32_t op, const void *req, size_t req_len) {
    Buf rep = {0};
    rpc_ok(fd, op, req, req_len, &rep);
    CHECK(rep.size == 0);
    buf_free(&rep);
}

static uint32_t gl_get_error(int fd) {
    return rpc_u32_out(fd, IWG_OP_GET_ERROR, NULL, 0);
}

static uint32_t create_and_compile_shader(int fd, uint32_t type, const char *src) {
    IwgU32Req treq = { type };
    uint32_t sh = rpc_u32_out(fd, IWG_OP_CREATE_SHADER, &treq, sizeof(treq));
    CHECK(sh != 0);

    size_t slen = strlen(src);
    Buf req = {0};
    IwgShaderSourceReq sreq = { .shader = sh, .length = (uint32_t)slen };
    buf_append(&req, &sreq, sizeof(sreq));
    buf_append(&req, src, slen);
    rpc_void(fd, IWG_OP_SHADER_SOURCE, req.data, req.size);
    buf_free(&req);

    IwgU32Req creq = { sh };
    rpc_void(fd, IWG_OP_COMPILE_SHADER, &creq, sizeof(creq));

    IwgObjParamReq ireq = { .object = sh, .pname = GL_COMPILE_STATUS };
    int32_t ok = rpc_i32_out(fd, IWG_OP_GET_SHADERIV, &ireq, sizeof(ireq));
    if (ok != 1) {
        Buf log = {0};
        rpc_ok(fd, IWG_OP_GET_SHADER_INFO_LOG, &creq, sizeof(creq), &log);
        fprintf(stderr, "Shader compile failed: %.*s\n", (int)log.size, (const char *)log.data);
        buf_free(&log);
        exit(1);
    }
    return sh;
}

static int32_t get_named_loc(int fd, uint32_t op, uint32_t prog, const char *name) {
    size_t nlen = strlen(name);
    Buf req = {0};
    IwgNamedObjReq nr = { .program = prog, .name_len = (uint32_t)nlen };
    buf_append(&req, &nr, sizeof(nr));
    buf_append(&req, name, nlen);
    int32_t loc = rpc_i32_out(fd, op, req.data, req.size);
    buf_free(&req);
    return loc;
}

static void bind_attrib_loc(int fd, uint32_t prog, uint32_t idx, const char *name) {
    size_t nlen = strlen(name);
    Buf req = {0};
    IwgBindAttribReq br = { .program = prog, .index = idx, .name_len = (uint32_t)nlen };
    buf_append(&req, &br, sizeof(br));
    buf_append(&req, name, nlen);
    rpc_void(fd, IWG_OP_BIND_ATTRIB_LOCATION, req.data, req.size);
    buf_free(&req);
}

static int abs_diff_u8(uint8_t a, uint8_t b) {
    return (a > b) ? (int)(a - b) : (int)(b - a);
}

/* Batch builder helper */
typedef struct {
    Buf      buf;
    uint32_t count;
} BatchBuilder;

static void batch_begin(BatchBuilder *bb, uint32_t flags) {
    memset(bb, 0, sizeof(*bb));
    IwgBatchReq hdr = { .count = 0, .flags = flags };
    buf_append(&bb->buf, &hdr, sizeof(hdr));
}

static void batch_add(BatchBuilder *bb, uint32_t op, const void *data, size_t len) {
    IwgBatchCmd cmd = { .op = op, .size = (uint32_t)len };
    buf_append(&bb->buf, &cmd, sizeof(cmd));
    buf_append(&bb->buf, data, len);
    bb->count++;
}

static void batch_finish_hdr(BatchBuilder *bb) {
    memcpy(bb->buf.data, &bb->count, sizeof(uint32_t));
}

static void batch_free(BatchBuilder *bb) {
    buf_free(&bb->buf);
    bb->count = 0;
}

/* ------------------------------------------------------------------------- */
/* Test 1: HELLO, GET_STRING(GL_VERSION), GET_INTEGERV, CLEAR & Orientation  */
/* ------------------------------------------------------------------------- */

static void test_hello_version_clear(const char *sock_path) {
    int fd = connect_sock(sock_path);
    Buf rep = {0};

    rpc_ok(fd, IWG_OP_HELLO, NULL, 0, &rep);
    CHECK(rep.size >= sizeof(IwgHelloReply));
    IwgHelloReply hello;
    memcpy(&hello, rep.data, sizeof(hello));
    CHECK(hello.version == IWG_VERSION);
    CHECK((hello.caps & IWG_CAP_BGRA_READBACK) != 0);
    CHECK((hello.caps & IWG_CAP_BATCH) != 0);
    CHECK(hello.max_tex_size >= 64);
    CHECK(rep.size == sizeof(hello) + hello.info_len);
    printf("  HELLO: caps=0x%x max_tex=%u info='%.*s'\n",
           hello.caps, hello.max_tex_size,
           (int)hello.info_len, (const char *)(rep.data + sizeof(hello)));

    uint32_t ctx_id = rpc_u32_out(fd, IWG_OP_CREATE_CONTEXT, NULL, 0);
    CHECK(ctx_id == 1);

    IwgU32Req sname = { GL_VERSION };
    rpc_ok(fd, IWG_OP_GET_STRING, &sname, sizeof(sname), &rep);
    CHECK(rep.size > 0);
    CHECK(strstr((const char *)rep.data, "OpenGL ES") != NULL);
    printf("  GL_VERSION: '%s'\n", (const char *)rep.data);

    sname.value = GL_SHADING_LANGUAGE_VERSION;
    rpc_ok(fd, IWG_OP_GET_STRING, &sname, sizeof(sname), &rep);
    CHECK(rep.size > 0);
    printf("  GL_SHADING_LANGUAGE_VERSION: '%s'\n", (const char *)rep.data);

    IwgSetSurfaceReq surf = {
        .width = 64, .height = 48,
        .flags = IWG_SURF_DEPTH | IWG_SURF_STENCIL
    };
    rpc_ok(fd, IWG_OP_SET_SURFACE, &surf, sizeof(surf), &rep);
    CHECK(rep.size == sizeof(IwgSetSurfaceReply));
    IwgSetSurfaceReply srep;
    memcpy(&srep, rep.data, sizeof(srep));
    CHECK(srep.width == 64 && srep.height == 48);

    /* Virtualized FBO binding must report 0 (not internal host FBO ID) */
    IwgU32Req pname = { GL_FRAMEBUFFER_BINDING };
    rpc_ok(fd, IWG_OP_GET_INTEGERV, &pname, sizeof(pname), &rep);
    CHECK(rep.size == sizeof(IwgIntvReply) + 4);
    int32_t fb_bind = -1;
    memcpy(&fb_bind, rep.data + sizeof(IwgIntvReply), 4);
    CHECK(fb_bind == 0);

    pname.value = GL_VIEWPORT;
    rpc_ok(fd, IWG_OP_GET_INTEGERV, &pname, sizeof(pname), &rep);
    CHECK(rep.size == sizeof(IwgIntvReply) + 16);
    int32_t vp[4];
    memcpy(vp, rep.data + sizeof(IwgIntvReply), 16);
    CHECK(vp[0] == 0 && vp[1] == 0 && vp[2] == 64 && vp[3] == 48);

    /* Solid clear -> exact BGRA pixels */
    IwgColor4fReq cc = { 0.25f, 0.50f, 0.75f, 1.0f };
    rpc_void(fd, IWG_OP_CLEAR_COLOR, &cc, sizeof(cc));
    IwgU32Req cm = { GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT };
    rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));
    CHECK(gl_get_error(fd) == GL_NO_ERROR);

    IwgReadbackReq rb = { 0 };
    rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
    CHECK(rep.size == 64u * 48u * 4u);
    for (size_t i = 0; i < 64u * 48u; i++) {
        const uint8_t *px = rep.data + i * 4;
        CHECK(abs_diff_u8(px[0], 191) <= 1); /* B */
        CHECK(abs_diff_u8(px[1], 128) <= 1); /* G */
        CHECK(abs_diff_u8(px[2], 64)  <= 1); /* R */
        CHECK(px[3] == 255);                 /* A */
    }

    /* Orientation check: clear black, scissor GL top-left (x=0..31, y_gl=24..47) red */
    IwgColor4fReq black = { 0.0f, 0.0f, 0.0f, 1.0f };
    rpc_void(fd, IWG_OP_CLEAR_COLOR, &black, sizeof(black));
    cm.value = GL_COLOR_BUFFER_BIT;
    rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));

    IwgU32Req cap = { GL_SCISSOR_TEST };
    rpc_void(fd, IWG_OP_ENABLE, &cap, sizeof(cap));
    IwgRectReq sc = { 0, 24, 32, 24 };
    rpc_void(fd, IWG_OP_SCISSOR, &sc, sizeof(sc));
    IwgColor4fReq red = { 1.0f, 0.0f, 0.0f, 1.0f };
    rpc_void(fd, IWG_OP_CLEAR_COLOR, &red, sizeof(red));
    rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));
    rpc_void(fd, IWG_OP_DISABLE, &cap, sizeof(cap));

    /* Top-down BGRA: row 10 col 10 must be RED (BGRA=[0,0,255,255]); row 38 col 10 BLACK */
    rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
    CHECK(rep.size == 64u * 48u * 4u);
    const uint8_t *tl = rep.data + (10u * 64u + 10u) * 4u;
    const uint8_t *bl = rep.data + (38u * 64u + 10u) * 4u;
    const uint8_t *tr = rep.data + (10u * 64u + 50u) * 4u;
    CHECK(tl[0] == 0 && tl[1] == 0 && tl[2] == 255 && tl[3] == 255);
    CHECK(bl[0] == 0 && bl[1] == 0 && bl[2] == 0   && bl[3] == 255);
    CHECK(tr[0] == 0 && tr[1] == 0 && tr[2] == 0   && tr[3] == 255);

    /* Bottom-up RGBA flag check */
    IwgReadbackReq rb_rgba_bu = { .flags = IWG_READBACK_BOTTOM_UP | IWG_READBACK_RGBA };
    rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb_rgba_bu, sizeof(rb_rgba_bu), &rep);
    const uint8_t *gl_top = rep.data + (38u * 64u + 10u) * 4u;
    CHECK(gl_top[0] == 255 && gl_top[1] == 0 && gl_top[2] == 0 && gl_top[3] == 255);

    /* Raw READ_PIXELS check */
    IwgReadPixelsReq rp = { 10, 38, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE };
    rpc_ok(fd, IWG_OP_READ_PIXELS, &rp, sizeof(rp), &rep);
    CHECK(rep.size == 4);
    CHECK(rep.data[0] == 255 && rep.data[1] == 0 && rep.data[2] == 0 && rep.data[3] == 255);

    /* Verify IWG_SURF_BGRA_COLOR also produces exact BGRA readback */
    {
        IwgSetSurfaceReq bgra_surf = { 16, 16, IWG_SURF_BGRA_COLOR };
        rpc_ok(fd, IWG_OP_SET_SURFACE, &bgra_surf, sizeof(bgra_surf), &rep);
        IwgColor4fReq c = { 0.2f, 0.4f, 0.8f, 1.0f };
        IwgU32Req cm2 = { GL_COLOR_BUFFER_BIT };
        rpc_void(fd, IWG_OP_CLEAR_COLOR, &c, sizeof(c));
        rpc_void(fd, IWG_OP_CLEAR, &cm2, sizeof(cm2));
        rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
        CHECK(rep.size == 16u * 16u * 4u);
        CHECK(abs_diff_u8(rep.data[0], 204) <= 1); /* B */
        CHECK(abs_diff_u8(rep.data[1], 102) <= 1); /* G */
        CHECK(abs_diff_u8(rep.data[2], 51)  <= 1); /* R */
        CHECK(rep.data[3] == 255);
    }

    CHECK(gl_get_error(fd) == GL_NO_ERROR);
    CHECK(hello.caps & IWG_CAP_RBO_READBACK);
    /* A presentation is allowed after the application's FBO is destroyed. */
    IwgU32Req one = { 1 };
    uint32_t color = rpc_u32_out(fd, IWG_OP_GEN_RENDERBUFFERS, &one, sizeof(one));
    uint32_t fb = rpc_u32_out(fd, IWG_OP_GEN_FRAMEBUFFERS, &one, sizeof(one));
    IwgBindTargetReq bind_rb = { GL_RENDERBUFFER, color }, bind_fb = { GL_FRAMEBUFFER, fb };
    rpc_void(fd, IWG_OP_BIND_RENDERBUFFER, &bind_rb, sizeof(bind_rb));
    IwgRboStorageReq storage = { GL_RENDERBUFFER, GL_RGBA8_OES, 9, 3 };
    rpc_void(fd, IWG_OP_RENDERBUFFER_STORAGE, &storage, sizeof(storage));
    rpc_void(fd, IWG_OP_BIND_FRAMEBUFFER, &bind_fb, sizeof(bind_fb));
    IwgFboRboReq attach = { GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color };
    rpc_void(fd, IWG_OP_FRAMEBUFFER_RENDERBUFFER, &attach, sizeof(attach));
    rpc_void(fd, IWG_OP_CLEAR_COLOR, &red, sizeof(red));
    rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));
    uint32_t del_fb[] = { 1, fb };
    rpc_void(fd, IWG_OP_DELETE_FRAMEBUFFERS, del_fb, sizeof(del_fb));
    IwgReadbackReq from_rb = { .fbo_id = color, .width = 9, .height = 3, .flags = IWG_READBACK_RBO };
    IwgTexParamIReq bad_filter = { GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, -1 };
    rpc_void(fd, IWG_OP_TEX_PARAMETERI, &bad_filter, sizeof(bad_filter));
    rpc_ok(fd, IWG_OP_READBACK_BGRA, &from_rb, sizeof(from_rb), &rep);
    CHECK(gl_get_error(fd) == GL_INVALID_ENUM); /* prior driver error survived a successful read */
    CHECK(rep.size == 9 * 3 * 4);
    for (size_t i = 0; i < rep.size; i += 4)
        CHECK(!rep.data[i] && !rep.data[i+1] && rep.data[i+2] == 255 && rep.data[i+3] == 255);
    from_rb.width++;
    CHECK(rpc_raw(fd, IWG_OP_READBACK_BGRA, &from_rb, sizeof(from_rb), &rep) == IWG_ERR_INVALID_VALUE);
    CHECK(gl_get_error(fd) == GL_INVALID_VALUE);
    from_rb.fbo_id = fb;
    CHECK(rpc_raw(fd, IWG_OP_READBACK_BGRA, &from_rb, sizeof(from_rb), &rep) == IWG_ERR_INVALID_HANDLE);
    CHECK(gl_get_error(fd) == GL_INVALID_OPERATION);
    /* Actual driver binding was restored too: the default surface is still blue. */
    IwgReadPixelsReq default_pixel = { 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE };
    rpc_ok(fd, IWG_OP_READ_PIXELS, &default_pixel, sizeof(default_pixel), &rep);
    CHECK(abs_diff_u8(rep.data[2], 204) <= 1);

    /* A depth-only FBO can be complete but has no readable color pixels.
     * A failed native read must never send the previous scratch image. */
    bind_fb.id = rpc_u32_out(fd, IWG_OP_GEN_FRAMEBUFFERS, &one, sizeof(one));
    rpc_void(fd, IWG_OP_BIND_FRAMEBUFFER, &bind_fb, sizeof(bind_fb));
    storage.internalformat = GL_DEPTH_COMPONENT16;
    rpc_void(fd, IWG_OP_RENDERBUFFER_STORAGE, &storage, sizeof(storage));
    attach.attachment = GL_DEPTH_ATTACHMENT;
    rpc_void(fd, IWG_OP_FRAMEBUFFER_RENDERBUFFER, &attach, sizeof(attach));
    IwgReadbackReq depth_only = { .fbo_id = bind_fb.id, .width = 9, .height = 3 };
    CHECK(rpc_raw(fd, IWG_OP_READBACK_BGRA, &depth_only, sizeof(depth_only), &rep) == IWG_ERR_INVALID_OP_GL);
    uint32_t err = gl_get_error(fd);
    CHECK(err == GL_INVALID_FRAMEBUFFER_OPERATION || err == GL_INVALID_OPERATION);
    rpc_void(fd, IWG_OP_DESTROY_CONTEXT, NULL, 0);
    buf_free(&rep);
    close(fd);
    printf("PASS test_hello_version_clear\n");
}

/* ------------------------------------------------------------------------- */
/* Test 2: GLSL ES 1.00 Shader + Colored Triangle + Indexed Blended Draw     */
/* ------------------------------------------------------------------------- */

static void test_shader_triangle_and_blend(const char *sock_path) {
    int fd = connect_sock(sock_path);
    Buf rep = {0};

    (void)rpc_u32_out(fd, IWG_OP_CREATE_CONTEXT, NULL, 0);
    IwgSetSurfaceReq surf = { .width = 64, .height = 64, .flags = 0 };
    rpc_ok(fd, IWG_OP_SET_SURFACE, &surf, sizeof(surf), &rep);

    static const char *vs_src =
        "attribute vec2 a_pos;\n"
        "attribute vec4 a_col;\n"
        "uniform mat2 u_rot;\n"
        "varying vec4 v_col;\n"
        "void main() {\n"
        "    v_col = a_col;\n"
        "    gl_Position = vec4(u_rot * a_pos, 0.0, 1.0);\n"
        "}\n";
    static const char *fs_src =
        "precision mediump float;\n"
        "uniform vec4 u_mul;\n"
        "varying vec4 v_col;\n"
        "void main() {\n"
        "    gl_FragColor = v_col * u_mul;\n"
        "}\n";

    uint32_t vs = create_and_compile_shader(fd, GL_VERTEX_SHADER, vs_src);
    uint32_t fs = create_and_compile_shader(fd, GL_FRAGMENT_SHADER, fs_src);
    uint32_t prog = rpc_u32_out(fd, IWG_OP_CREATE_PROGRAM, NULL, 0);

    IwgProgramShaderReq as = { prog, vs };
    rpc_void(fd, IWG_OP_ATTACH_SHADER, &as, sizeof(as));
    as.shader = fs;
    rpc_void(fd, IWG_OP_ATTACH_SHADER, &as, sizeof(as));

    bind_attrib_loc(fd, prog, 0, "a_pos");
    bind_attrib_loc(fd, prog, 1, "a_col");

    IwgU32Req preq = { prog };
    rpc_void(fd, IWG_OP_LINK_PROGRAM, &preq, sizeof(preq));
    IwgObjParamReq lq = { prog, GL_LINK_STATUS };
    CHECK(rpc_i32_out(fd, IWG_OP_GET_PROGRAMIV, &lq, sizeof(lq)) == 1);

    CHECK(get_named_loc(fd, IWG_OP_GET_ATTRIB_LOCATION, prog, "a_pos") == 0);
    CHECK(get_named_loc(fd, IWG_OP_GET_ATTRIB_LOCATION, prog, "a_col") == 1);
    int32_t loc_rot = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_rot");
    int32_t loc_mul = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_mul");
    CHECK(loc_rot >= 0 && loc_mul >= 0);

    rpc_void(fd, IWG_OP_USE_PROGRAM, &preq, sizeof(preq));

    /* Set identity mat2 and u_mul = (1,1,1,1) */
    {
        Buf ureq = {0};
        IwgUniformReq u = { .location = loc_rot, .dim = 2, .count = 1, .transpose = 0 };
        float mat2[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        buf_append(&ureq, &u, sizeof(u));
        buf_append(&ureq, mat2, sizeof(mat2));
        rpc_void(fd, IWG_OP_UNIFORM_MATRIX_FV, ureq.data, ureq.size);
        buf_free(&ureq);
    }
    {
        Buf ureq = {0};
        IwgUniformReq u = { .location = loc_mul, .dim = 4, .count = 1, .transpose = 0 };
        float mul[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        buf_append(&ureq, &u, sizeof(u));
        buf_append(&ureq, mul, sizeof(mul));
        rpc_void(fd, IWG_OP_UNIFORM_FV, ureq.data, ureq.size);
        buf_free(&ureq);
    }

    /* Allocate 2 buffers (VBO + EBO) */
    IwgU32Req gcnt = { 2 };
    rpc_ok(fd, IWG_OP_GEN_BUFFERS, &gcnt, sizeof(gcnt), &rep);
    CHECK(rep.size == 8);
    uint32_t bufs[2];
    memcpy(bufs, rep.data, 8);
    uint32_t vbo = bufs[0], ebo = bufs[1];

    /* Large triangle covering bottom-left + center, NOT top-right corner */
    float verts[3 * 6] = {
        /* x,     y,     r,    g,    b,    a */
        -0.9f, -0.9f,   0.0f, 0.0f, 0.0f, 1.0f, /* updated below via BUFFER_SUB_DATA */
         0.9f, -0.9f,   0.2f, 0.8f, 0.4f, 1.0f,
        -0.9f,  0.9f,   0.2f, 0.8f, 0.4f, 1.0f,
    };

    IwgBindTargetReq bb = { GL_ARRAY_BUFFER, vbo };
    rpc_void(fd, IWG_OP_BIND_BUFFER, &bb, sizeof(bb));
    {
        Buf dreq = {0};
        IwgBufferDataReq bd = { GL_ARRAY_BUFFER, sizeof(verts), GL_DYNAMIC_DRAW, 1 };
        buf_append(&dreq, &bd, sizeof(bd));
        buf_append(&dreq, verts, sizeof(verts));
        rpc_void(fd, IWG_OP_BUFFER_DATA, dreq.data, dreq.size);
        buf_free(&dreq);
    }
    /* Patch vertex 0 color via BUFFER_SUB_DATA to match (0.2, 0.8, 0.4, 1.0) */
    {
        float c0[4] = { 0.2f, 0.8f, 0.4f, 1.0f };
        Buf sreq = {0};
        IwgBufferSubDataReq bsd = { GL_ARRAY_BUFFER, 2 * sizeof(float), sizeof(c0) };
        buf_append(&sreq, &bsd, sizeof(bsd));
        buf_append(&sreq, c0, sizeof(c0));
        rpc_void(fd, IWG_OP_BUFFER_SUB_DATA, sreq.data, sreq.size);
        buf_free(&sreq);
    }

    IwgU32Req ai = { 0 };
    rpc_void(fd, IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY, &ai, sizeof(ai));
    ai.value = 1;
    rpc_void(fd, IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY, &ai, sizeof(ai));

    IwgVertexAttribPtrReq ap0 = { 0, 2, GL_FLOAT, 0, 6 * (int32_t)sizeof(float), 0, 0 };
    IwgVertexAttribPtrReq ap1 = { 1, 4, GL_FLOAT, 0, 6 * (int32_t)sizeof(float), 0, 2 * sizeof(float) };
    rpc_void(fd, IWG_OP_VERTEX_ATTRIB_POINTER, &ap0, sizeof(ap0));
    rpc_void(fd, IWG_OP_VERTEX_ATTRIB_POINTER, &ap1, sizeof(ap1));

    /* Clear to dark blue (0, 0, 100/255, 1) and draw triangle */
    IwgColor4fReq bg = { 0.0f, 0.0f, 100.0f / 255.0f, 1.0f };
    rpc_void(fd, IWG_OP_CLEAR_COLOR, &bg, sizeof(bg));
    IwgU32Req cm = { GL_COLOR_BUFFER_BIT };
    rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));

    IwgDrawArraysReq da = { GL_TRIANGLES, 0, 3 };
    rpc_void(fd, IWG_OP_DRAW_ARRAYS, &da, sizeof(da));

    IwgReadbackReq rb = { 0 };
    rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
    CHECK(rep.size == 64u * 64u * 4u);

    /* Inside triangle: bottom-left (x=16, y_top=48 -> NDC (-0.5, -0.5)) */
    const uint8_t *in_px = rep.data + (48u * 64u + 16u) * 4u;
    /* Expected RGB=(51, 204, 102) -> BGRA=(102, 204, 51, 255) */
    CHECK(abs_diff_u8(in_px[0], 102) <= 1);
    CHECK(abs_diff_u8(in_px[1], 204) <= 1);
    CHECK(abs_diff_u8(in_px[2], 51)  <= 1);
    CHECK(in_px[3] == 255);

    /* Outside triangle: top-right (x=54, y_top=10 -> NDC (+0.7, +0.7)) */
    const uint8_t *out_px = rep.data + (10u * 64u + 54u) * 4u;
    CHECK(abs_diff_u8(out_px[0], 100) <= 1);
    CHECK(out_px[1] == 0 && out_px[2] == 0 && out_px[3] == 255);

    /* Now test indexed DRAW_ELEMENTS with alpha blending + COLOR_MASK */
    uint16_t indices[3] = { 0, 1, 2 };
    IwgBindTargetReq bbe = { GL_ELEMENT_ARRAY_BUFFER, ebo };
    rpc_void(fd, IWG_OP_BIND_BUFFER, &bbe, sizeof(bbe));
    {
        Buf dreq = {0};
        IwgBufferDataReq bd = { GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), GL_STATIC_DRAW, 1 };
        buf_append(&dreq, &bd, sizeof(bd));
        buf_append(&dreq, indices, sizeof(indices));
        rpc_void(fd, IWG_OP_BUFFER_DATA, dreq.data, dreq.size);
        buf_free(&dreq);
    }

    /* Draw red at alpha=0.5 over the triangle using SRC_ALPHA / ONE_MINUS_SRC_ALPHA */
    {
        Buf ureq = {0};
        IwgUniformReq u = { .location = loc_mul, .dim = 4, .count = 1, .transpose = 0 };
        float mul[4] = { 5.0f, 0.0f, 0.0f, 0.5f }; /* v_col=(0.2,0.8,0.4,1) * mul -> (1.0, 0.0, 0.0, 0.5) */
        buf_append(&ureq, &u, sizeof(u));
        buf_append(&ureq, mul, sizeof(mul));
        rpc_void(fd, IWG_OP_UNIFORM_FV, ureq.data, ureq.size);
        buf_free(&ureq);
    }
    IwgU32Req bcap = { GL_BLEND };
    rpc_void(fd, IWG_OP_ENABLE, &bcap, sizeof(bcap));
    IwgBlendFuncReq bf = { GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO };
    rpc_void(fd, IWG_OP_BLEND_FUNC_SEPARATE, &bf, sizeof(bf));
    IwgBlendEqReq be = { GL_FUNC_ADD, GL_FUNC_ADD };
    rpc_void(fd, IWG_OP_BLEND_EQUATION_SEPARATE, &be, sizeof(be));
    IwgColorMaskReq cmask = { 1, 1, 1, 1 };
    rpc_void(fd, IWG_OP_COLOR_MASK, &cmask, sizeof(cmask));

    IwgDrawElementsReq de = { GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 0, 0 };
    rpc_void(fd, IWG_OP_DRAW_ELEMENTS, &de, sizeof(de));

    rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
    in_px = rep.data + (48u * 64u + 16u) * 4u;
    /* Blend: 0.5 * (255, 0, 0) + 0.5 * (51, 204, 102) = (153, 102, 51) -> BGRA=(51, 102, 153) */
    CHECK(abs_diff_u8(in_px[0], 51)  <= 2);
    CHECK(abs_diff_u8(in_px[1], 102) <= 2);
    CHECK(abs_diff_u8(in_px[2], 153) <= 2);

    /* Cleanup resources */
    ai.value = 0; rpc_void(fd, IWG_OP_DISABLE_VERTEX_ATTRIB_ARRAY, &ai, sizeof(ai));
    ai.value = 1; rpc_void(fd, IWG_OP_DISABLE_VERTEX_ATTRIB_ARRAY, &ai, sizeof(ai));
    {
        Buf dreq = {0};
        IwgU32Req cnt = { 2 };
        buf_append(&dreq, &cnt, sizeof(cnt));
        buf_append(&dreq, bufs, sizeof(bufs));
        rpc_void(fd, IWG_OP_DELETE_BUFFERS, dreq.data, dreq.size);
        buf_free(&dreq);
    }
    rpc_void(fd, IWG_OP_DELETE_PROGRAM, &preq, sizeof(preq));
    IwgU32Req dsh = { vs }; rpc_void(fd, IWG_OP_DELETE_SHADER, &dsh, sizeof(dsh));
    dsh.value = fs;         rpc_void(fd, IWG_OP_DELETE_SHADER, &dsh, sizeof(dsh));

    CHECK(gl_get_error(fd) == GL_NO_ERROR);
    buf_free(&rep);
    close(fd);
    printf("PASS test_shader_triangle_and_blend\n");
}

/* ------------------------------------------------------------------------- */
/* Test 3: Real 3-Plane YUV420P -> BT.709 RGB Shader into Offscreen FBO      */
/*         + Single-Round-Trip IWG_OP_BATCH Video Frame #2                   */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint8_t y, u, v;
} YuvTuple;

static void bt709_limited_ref_bgra(YuvTuple yuv, uint8_t out_bgra[4]) {
    double y = ((double)yuv.y / 255.0 - 16.0 / 255.0) * (255.0 / 219.0);
    double u = ((double)yuv.u / 255.0 - 128.0 / 255.0) * (255.0 / 224.0);
    double v = ((double)yuv.v / 255.0 - 128.0 / 255.0) * (255.0 / 224.0);

    double r = y + 1.5748 * v;
    double g = y - 0.187324 * u - 0.468124 * v;
    double b = y + 1.8556 * u;

    if (r < 0.0) r = 0.0; else if (r > 1.0) r = 1.0;
    if (g < 0.0) g = 0.0; else if (g > 1.0) g = 1.0;
    if (b < 0.0) b = 0.0; else if (b > 1.0) b = 1.0;

    out_bgra[0] = (uint8_t)lrint(b * 255.0);
    out_bgra[1] = (uint8_t)lrint(g * 255.0);
    out_bgra[2] = (uint8_t)lrint(r * 255.0);
    out_bgra[3] = 255;
}

static void fill_yuv420p_quadrants(uint8_t *y_plane, uint8_t *u_plane, uint8_t *v_plane,
                                   int w, int h, const YuvTuple q[4]) {
    /* q[0]=top-left, q[1]=top-right, q[2]=bottom-left, q[3]=bottom-right */
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int qi = (y >= h / 2 ? 2 : 0) + (x >= w / 2 ? 1 : 0);
            y_plane[y * w + x] = q[qi].y;
        }
    }
    int cw = w / 2, ch = h / 2;
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            int qi = (y >= ch / 2 ? 2 : 0) + (x >= cw / 2 ? 1 : 0);
            u_plane[y * cw + x] = q[qi].u;
            v_plane[y * cw + x] = q[qi].v;
        }
    }
}

static int verify_yuv_quadrants(const uint8_t *bgra, int w, int h, const YuvTuple q[4]) {
    uint8_t ref[4][4];
    for (int i = 0; i < 4; i++)
        bt709_limited_ref_bgra(q[i], ref[i]);

    int max_err = 0;
    /* Check all interior pixels (2px margin around quadrant borders for linear filtering) */
    for (int y = 2; y < h - 2; y++) {
        if (abs(y - h / 2) <= 2)
            continue;
        for (int x = 2; x < w - 2; x++) {
            if (abs(x - w / 2) <= 2)
                continue;
            int qi = (y >= h / 2 ? 2 : 0) + (x >= w / 2 ? 1 : 0);
            const uint8_t *px = bgra + ((size_t)y * (size_t)w + (size_t)x) * 4u;
            for (int c = 0; c < 4; c++) {
                int d = abs_diff_u8(px[c], ref[qi][c]);
                if (d > max_err)
                    max_err = d;
                if (d > 2) {
                    fprintf(stderr,
                            "FAIL YUV pixel (%d,%d) q=%d ch=%d got=%u ref=%u (diff=%d)\n",
                            x, y, qi, c, px[c], ref[qi][c], d);
                    exit(1);
                }
            }
        }
    }
    return max_err;
}

static void test_yuv420p_bt709_fbo_and_batch(const char *sock_path) {
    const int W = 64, H = 48;
    const int CW = W / 2, CH = H / 2;

    int fd = connect_sock(sock_path);
    Buf rep = {0};

    (void)rpc_u32_out(fd, IWG_OP_CREATE_CONTEXT, NULL, 0);
    IwgSetSurfaceReq surf = { .width = (uint32_t)W, .height = (uint32_t)H, .flags = 0 };
    rpc_ok(fd, IWG_OP_SET_SURFACE, &surf, sizeof(surf), &rep);

    /* GLSL ES 1.00 3-plane YUV420P -> BT.709 RGB shader matching libmpv ra_gl */
    static const char *vs_src =
        "attribute vec2 a_pos;\n"
        "attribute vec2 a_uv;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "    v_uv = a_uv;\n"
        "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    static const char *fs_src =
        "precision mediump float;\n"
        "uniform sampler2D u_tex_y;\n"
        "uniform sampler2D u_tex_u;\n"
        "uniform sampler2D u_tex_v;\n"
        "uniform mat3 u_cmat;\n"
        "uniform vec3 u_coff;\n"
        "varying vec2 v_uv;\n"
        "void main() {\n"
        "    vec3 yuv = vec3(\n"
        "        texture2D(u_tex_y, v_uv).r,\n"
        "        texture2D(u_tex_u, v_uv).r,\n"
        "        texture2D(u_tex_v, v_uv).r\n"
        "    );\n"
        "    vec3 rgb = clamp(u_cmat * yuv + u_coff, 0.0, 1.0);\n"
        "    gl_FragColor = vec4(rgb, 1.0);\n"
        "}\n";

    uint32_t vs = create_and_compile_shader(fd, GL_VERTEX_SHADER, vs_src);
    uint32_t fs = create_and_compile_shader(fd, GL_FRAGMENT_SHADER, fs_src);
    uint32_t prog = rpc_u32_out(fd, IWG_OP_CREATE_PROGRAM, NULL, 0);

    IwgProgramShaderReq as = { prog, vs };
    rpc_void(fd, IWG_OP_ATTACH_SHADER, &as, sizeof(as));
    as.shader = fs;
    rpc_void(fd, IWG_OP_ATTACH_SHADER, &as, sizeof(as));
    bind_attrib_loc(fd, prog, 0, "a_pos");
    bind_attrib_loc(fd, prog, 1, "a_uv");

    IwgU32Req preq = { prog };
    rpc_void(fd, IWG_OP_LINK_PROGRAM, &preq, sizeof(preq));
    IwgObjParamReq lq = { prog, GL_LINK_STATUS };
    CHECK(rpc_i32_out(fd, IWG_OP_GET_PROGRAMIV, &lq, sizeof(lq)) == 1);
    rpc_void(fd, IWG_OP_USE_PROGRAM, &preq, sizeof(preq));

    int32_t loc_y = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_tex_y");
    int32_t loc_u = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_tex_u");
    int32_t loc_v = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_tex_v");
    int32_t loc_cmat = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_cmat");
    int32_t loc_coff = get_named_loc(fd, IWG_OP_GET_UNIFORM_LOCATION, prog, "u_coff");
    CHECK(loc_y >= 0 && loc_u >= 0 && loc_v >= 0 && loc_cmat >= 0 && loc_coff >= 0);

    /* Upload sampler units 0, 1, 2 */
    for (int unit = 0; unit < 3; unit++) {
        int32_t loc = (unit == 0) ? loc_y : (unit == 1 ? loc_u : loc_v);
        Buf ureq = {0};
        IwgUniformReq ur = { .location = loc, .dim = 1, .count = 1, .transpose = 0 };
        int32_t v = unit;
        buf_append(&ureq, &ur, sizeof(ur));
        buf_append(&ureq, &v, sizeof(v));
        rpc_void(fd, IWG_OP_UNIFORM_IV, ureq.data, ureq.size);
        buf_free(&ureq);
    }

    /* BT.709 limited-range column-major mat3 + offset */
    const float sy = 255.0f / 219.0f;
    const float sc = 255.0f / 224.0f;
    float cmat[9] = {
        /* col 0 (Y) */ sy,              sy,                 sy,
        /* col 1 (U) */ 0.0f,           -0.187324f * sc,     1.8556f * sc,
        /* col 2 (V) */ 1.5748f * sc,   -0.468124f * sc,     0.0f
    };
    const float oy = 16.0f / 255.0f;
    const float oc = 128.0f / 255.0f;
    float coff[3] = {
        -(cmat[0] * oy + cmat[3] * oc + cmat[6] * oc),
        -(cmat[1] * oy + cmat[4] * oc + cmat[7] * oc),
        -(cmat[2] * oy + cmat[5] * oc + cmat[8] * oc)
    };

    {
        Buf ureq = {0};
        IwgUniformReq ur = { .location = loc_cmat, .dim = 3, .count = 1, .transpose = 0 };
        buf_append(&ureq, &ur, sizeof(ur));
        buf_append(&ureq, cmat, sizeof(cmat));
        rpc_void(fd, IWG_OP_UNIFORM_MATRIX_FV, ureq.data, ureq.size);
        buf_free(&ureq);
    }
    {
        Buf ureq = {0};
        IwgUniformReq ur = { .location = loc_coff, .dim = 3, .count = 1, .transpose = 0 };
        buf_append(&ureq, &ur, sizeof(ur));
        buf_append(&ureq, coff, sizeof(coff));
        rpc_void(fd, IWG_OP_UNIFORM_FV, ureq.data, ureq.size);
        buf_free(&ureq);
    }

    /* Fullscreen quad VBO (flipped v so top of video texture row 0 renders at GL top y=+1) */
    IwgU32Req one = { 1 };
    uint32_t vbo = rpc_u32_out(fd, IWG_OP_GEN_BUFFERS, &one, sizeof(one));
    IwgBindTargetReq bv = { GL_ARRAY_BUFFER, vbo };
    rpc_void(fd, IWG_OP_BIND_BUFFER, &bv, sizeof(bv));
    float quad[4 * 4] = {
        /* pos x, y,   uv u, v */
        -1.0f, -1.0f,  0.0f, 1.0f, /* GL bottom-left -> bottom of video (v=1) */
         1.0f, -1.0f,  1.0f, 1.0f, /* GL bottom-right */
        -1.0f,  1.0f,  0.0f, 0.0f, /* GL top-left -> top of video (v=0) */
         1.0f,  1.0f,  1.0f, 0.0f  /* GL top-right */
    };
    {
        Buf dreq = {0};
        IwgBufferDataReq bd = { GL_ARRAY_BUFFER, sizeof(quad), GL_STATIC_DRAW, 1 };
        buf_append(&dreq, &bd, sizeof(bd));
        buf_append(&dreq, quad, sizeof(quad));
        rpc_void(fd, IWG_OP_BUFFER_DATA, dreq.data, dreq.size);
        buf_free(&dreq);
    }
    IwgU32Req ai0 = { 0 }, ai1 = { 1 };
    rpc_void(fd, IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY, &ai0, sizeof(ai0));
    rpc_void(fd, IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY, &ai1, sizeof(ai1));
    IwgVertexAttribPtrReq ap0 = { 0, 2, GL_FLOAT, 0, 4 * (int32_t)sizeof(float), 0, 0 };
    IwgVertexAttribPtrReq ap1 = { 1, 2, GL_FLOAT, 0, 4 * (int32_t)sizeof(float), 0, 2 * sizeof(float) };
    rpc_void(fd, IWG_OP_VERTEX_ATTRIB_POINTER, &ap0, sizeof(ap0));
    rpc_void(fd, IWG_OP_VERTEX_ATTRIB_POINTER, &ap1, sizeof(ap1));

    /* Allocate 4 textures: Y, U, V + offscreen FBO color target */
    IwgU32Req four = { 4 };
    rpc_ok(fd, IWG_OP_GEN_TEXTURES, &four, sizeof(four), &rep);
    CHECK(rep.size == 16);
    uint32_t tex[4];
    memcpy(tex, rep.data, 16);
    uint32_t tex_y = tex[0], tex_u = tex[1], tex_v = tex[2], tex_fbo = tex[3];

    /* Allocate user offscreen FBO + depth RBO to also verify renderbuffer opcodes */
    uint32_t fbo = rpc_u32_out(fd, IWG_OP_GEN_FRAMEBUFFERS, &one, sizeof(one));
    uint32_t rbo = rpc_u32_out(fd, IWG_OP_GEN_RENDERBUFFERS, &one, sizeof(one));

    IwgBindTargetReq bt = { GL_TEXTURE_2D, tex_fbo };
    rpc_void(fd, IWG_OP_BIND_TEXTURE, &bt, sizeof(bt));
    IwgTexParamIReq tp = { GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR };
    rpc_void(fd, IWG_OP_TEX_PARAMETERI, &tp, sizeof(tp));
    IwgTexParamFReq tpf = { GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (float)GL_LINEAR };
    rpc_void(fd, IWG_OP_TEX_PARAMETERF, &tpf, sizeof(tpf));
    IwgTexImage2DReq ft = { GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0 };
    rpc_void(fd, IWG_OP_TEX_IMAGE_2D, &ft, sizeof(ft));

    IwgBindTargetReq brb = { GL_RENDERBUFFER, rbo };
    rpc_void(fd, IWG_OP_BIND_RENDERBUFFER, &brb, sizeof(brb));
    IwgRboStorageReq rbs = { GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, W, H };
    rpc_void(fd, IWG_OP_RENDERBUFFER_STORAGE, &rbs, sizeof(rbs));
    IwgObjParamReq rbp = { GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH };
    CHECK(rpc_i32_out(fd, IWG_OP_GET_RENDERBUFFER_PARAMETERIV, &rbp, sizeof(rbp)) == W);

    /* Check real GL_DEPTH_COMPONENT24_OES support gated by IWG_CAP_DEPTH24, and reject unsupported 0x81A7. */
    rpc_ok(fd, IWG_OP_HELLO, NULL, 0, &rep);
    IwgHelloReply hrep;
    memcpy(&hrep, rep.data, sizeof(hrep));
    IwgRboStorageReq rbs_bad = { GL_RENDERBUFFER, 0x81A7u /* GL_DEPTH_COMPONENT32_OES */, W, H };
    CHECK(rpc_raw(fd, IWG_OP_RENDERBUFFER_STORAGE, &rbs_bad, sizeof(rbs_bad), &rep) == IWG_ERR_INVALID_ENUM);
    CHECK(rpc_u32_out(fd, IWG_OP_GET_ERROR, NULL, 0) == GL_INVALID_ENUM);
    if (hrep.caps & IWG_CAP_DEPTH24) {
        IwgRboStorageReq rbs24 = { GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, W, H };
        rpc_void(fd, IWG_OP_RENDERBUFFER_STORAGE, &rbs24, sizeof(rbs24));
        IwgObjParamReq rb_db = { GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE };
        CHECK(rpc_i32_out(fd, IWG_OP_GET_RENDERBUFFER_PARAMETERIV, &rb_db, sizeof(rb_db)) >= 24);
        IwgObjParamReq rb_fmt = { GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT };
        CHECK((uint32_t)rpc_i32_out(fd, IWG_OP_GET_RENDERBUFFER_PARAMETERIV, &rb_fmt, sizeof(rb_fmt)) ==
              GL_DEPTH_COMPONENT24_OES);
    } else {
        IwgRboStorageReq rbs24 = { GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, W, H };
        CHECK(rpc_raw(fd, IWG_OP_RENDERBUFFER_STORAGE, &rbs24, sizeof(rbs24), &rep) == IWG_ERR_INVALID_ENUM);
        CHECK(rpc_u32_out(fd, IWG_OP_GET_ERROR, NULL, 0) == GL_INVALID_ENUM);
    }

    IwgBindTargetReq bfbo = { GL_FRAMEBUFFER, fbo };
    rpc_void(fd, IWG_OP_BIND_FRAMEBUFFER, &bfbo, sizeof(bfbo));
    IwgFboTex2DReq fbt = { GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_fbo, 0 };
    rpc_void(fd, IWG_OP_FRAMEBUFFER_TEXTURE_2D, &fbt, sizeof(fbt));
    IwgFboRboReq fbr = { GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rbo };
    rpc_void(fd, IWG_OP_FRAMEBUFFER_RENDERBUFFER, &fbr, sizeof(fbr));

    IwgU32Req ftarget = { GL_FRAMEBUFFER };
    CHECK(rpc_u32_out(fd, IWG_OP_CHECK_FRAMEBUFFER_STATUS, &ftarget, sizeof(ftarget)) ==
          GL_FRAMEBUFFER_COMPLETE);

    /* Verify GET_INTEGERV(GL_FRAMEBUFFER_BINDING) returns guest FBO handle */
    IwgU32Req fq = { GL_FRAMEBUFFER_BINDING };
    rpc_ok(fd, IWG_OP_GET_INTEGERV, &fq, sizeof(fq), &rep);
    int32_t cur_fb = 0;
    memcpy(&cur_fb, rep.data + sizeof(IwgIntvReply), 4);
    CHECK((uint32_t)cur_fb == fbo);

    /* Frame #1 YUV420P data (BT.709 limited-range: Red, Green, Blue, Yellow-Gold) */
    const YuvTuple q1[4] = {
        {  63, 102, 240 }, /* TL: Red */
        { 173,  42,  26 }, /* TR: Green */
        {  32, 240, 118 }, /* BL: Blue */
        { 210,  30, 150 }  /* BR: Yellow-Gold */
    };
    uint8_t y_plane[64 * 48];
    uint8_t u_plane[32 * 24];
    uint8_t v_plane[32 * 24];
    fill_yuv420p_quadrants(y_plane, u_plane, v_plane, W, H, q1);

    /* Set GL_UNPACK_ALIGNMENT = 1 just like libmpv */
    IwgPixelStoreReq ps = { GL_UNPACK_ALIGNMENT, 1 };
    rpc_void(fd, IWG_OP_PIXEL_STOREI, &ps, sizeof(ps));

    /* Upload Y, U, V planes to texture units 0, 1, 2 */
    const uint32_t plane_tex[3] = { tex_y, tex_u, tex_v };
    const uint8_t *plane_ptr[3] = { y_plane, u_plane, v_plane };
    const int      plane_w[3]   = { W, CW, CW };
    const int      plane_h[3]   = { H, CH, CH };

    for (int i = 0; i < 3; i++) {
        IwgU32Req au = { GL_TEXTURE0 + (uint32_t)i };
        rpc_void(fd, IWG_OP_ACTIVE_TEXTURE, &au, sizeof(au));
        IwgBindTargetReq b = { GL_TEXTURE_2D, plane_tex[i] };
        rpc_void(fd, IWG_OP_BIND_TEXTURE, &b, sizeof(b));
        IwgTexParamIReq p1 = { GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR };
        IwgTexParamIReq p2 = { GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR };
        IwgTexParamIReq p3 = { GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE };
        IwgTexParamIReq p4 = { GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE };
        rpc_void(fd, IWG_OP_TEX_PARAMETERI, &p1, sizeof(p1));
        rpc_void(fd, IWG_OP_TEX_PARAMETERI, &p2, sizeof(p2));
        rpc_void(fd, IWG_OP_TEX_PARAMETERI, &p3, sizeof(p3));
        rpc_void(fd, IWG_OP_TEX_PARAMETERI, &p4, sizeof(p4));

        Buf treq = {0};
        IwgTexImage2DReq ti = {
            GL_TEXTURE_2D, 0, GL_LUMINANCE, plane_w[i], plane_h[i], 0,
            GL_LUMINANCE, GL_UNSIGNED_BYTE, 1
        };
        buf_append(&treq, &ti, sizeof(ti));
        buf_append(&treq, plane_ptr[i], (size_t)plane_w[i] * (size_t)plane_h[i]);
        rpc_void(fd, IWG_OP_TEX_IMAGE_2D, treq.data, treq.size);
        buf_free(&treq);
    }

    /* Draw frame #1 into user offscreen FBO and read back */
    IwgRectReq vp = { 0, 0, W, H };
    rpc_void(fd, IWG_OP_VIEWPORT, &vp, sizeof(vp));
    IwgDrawArraysReq da = { GL_TRIANGLE_STRIP, 0, 4 };
    rpc_void(fd, IWG_OP_DRAW_ARRAYS, &da, sizeof(da));
    rpc_void(fd, IWG_OP_FLUSH, NULL, 0);
    rpc_void(fd, IWG_OP_FINISH, NULL, 0);

    IwgReadbackReq rb = { .fbo_id = fbo, .x = 0, .y = 0, .width = (uint32_t)W, .height = (uint32_t)H, .flags = 0 };
    rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
    CHECK(rep.size == (size_t)W * (size_t)H * 4u);
    int max_err1 = verify_yuv_quadrants(rep.data, W, H, q1);
    CHECK(gl_get_error(fd) == GL_NO_ERROR);
    printf("  YUV420P->BT.709 Frame #1 offscreen FBO: max_abs_err=%d LSB (limit <= 2)\n", max_err1);

    /* Frame #2: rotate quadrants & execute upload + draw + readback in ONE IWG_OP_BATCH! */
    const YuvTuple q2[4] = { q1[3], q1[0], q1[1], q1[2] };
    fill_yuv420p_quadrants(y_plane, u_plane, v_plane, W, H, q2);

    BatchBuilder bb;
    batch_begin(&bb, IWG_BATCH_STOP_ON_ERROR);

    for (int i = 0; i < 3; i++) {
        IwgU32Req au = { GL_TEXTURE0 + (uint32_t)i };
        batch_add(&bb, IWG_OP_ACTIVE_TEXTURE, &au, sizeof(au));
        IwgBindTargetReq b = { GL_TEXTURE_2D, plane_tex[i] };
        batch_add(&bb, IWG_OP_BIND_TEXTURE, &b, sizeof(b));

        Buf sub = {0};
        IwgTexSubImage2DReq ts = {
            GL_TEXTURE_2D, 0, 0, 0, plane_w[i], plane_h[i], GL_LUMINANCE, GL_UNSIGNED_BYTE
        };
        buf_append(&sub, &ts, sizeof(ts));
        buf_append(&sub, plane_ptr[i], (size_t)plane_w[i] * (size_t)plane_h[i]);
        batch_add(&bb, IWG_OP_TEX_SUB_IMAGE_2D, sub.data, sub.size);
        buf_free(&sub);
    }

    batch_add(&bb, IWG_OP_BIND_FRAMEBUFFER, &bfbo, sizeof(bfbo));
    batch_add(&bb, IWG_OP_VIEWPORT, &vp, sizeof(vp));
    batch_add(&bb, IWG_OP_USE_PROGRAM, &preq, sizeof(preq));
    batch_add(&bb, IWG_OP_DRAW_ARRAYS, &da, sizeof(da));
    batch_add(&bb, IWG_OP_READBACK_BGRA, &rb, sizeof(rb));
    batch_finish_hdr(&bb);

    /* Single socket round-trip for the entire 14-op video frame! */
    rpc_ok(fd, IWG_OP_BATCH, bb.buf.data, bb.buf.size, &rep);
    CHECK(rep.size >= sizeof(IwgBatchReply));
    IwgBatchReply brep;
    memcpy(&brep, rep.data, sizeof(brep));
    CHECK(brep.executed == bb.count);

    /* Walk sub-replies and extract the READBACK_BGRA payload from the last op */
    size_t off = sizeof(brep);
    const uint8_t *frame2_bgra = NULL;
    size_t frame2_len = 0;
    for (uint32_t i = 0; i < brep.executed; i++) {
        CHECK(rep.size - off >= sizeof(IwgBatchSubReply));
        IwgBatchSubReply sr;
        memcpy(&sr, rep.data + off, sizeof(sr));
        off += sizeof(sr);
        CHECK(sr.status == IWG_OK);
        CHECK(rep.size - off >= sr.size);
        if (sr.op == IWG_OP_READBACK_BGRA) {
            frame2_bgra = rep.data + off;
            frame2_len = sr.size;
        }
        off += sr.size;
    }
    CHECK(off == rep.size);
    CHECK(frame2_bgra != NULL && frame2_len == (size_t)W * (size_t)H * 4u);

    int max_err2 = verify_yuv_quadrants(frame2_bgra, W, H, q2);
    printf("  YUV420P->BT.709 Frame #2 single-RTT BATCH (%u ops): max_abs_err=%d LSB (limit <= 2)\n",
           brep.executed, max_err2);

    /* Clean deletion of FBO, RBO, textures */
    {
        Buf dreq = {0};
        IwgU32Req cnt = { 1 };
        buf_append(&dreq, &cnt, sizeof(cnt));
        buf_append(&dreq, &fbo, sizeof(fbo));
        rpc_void(fd, IWG_OP_DELETE_FRAMEBUFFERS, dreq.data, dreq.size);
        buf_free(&dreq);
    }
    /* Deleting currently bound user FBO must cleanly restore default surface FBO (binding 0) */
    rpc_ok(fd, IWG_OP_GET_INTEGERV, &fq, sizeof(fq), &rep);
    memcpy(&cur_fb, rep.data + sizeof(IwgIntvReply), 4);
    CHECK(cur_fb == 0);

    {
        Buf dreq = {0};
        IwgU32Req cnt = { 1 };
        buf_append(&dreq, &cnt, sizeof(cnt));
        buf_append(&dreq, &rbo, sizeof(rbo));
        rpc_void(fd, IWG_OP_DELETE_RENDERBUFFERS, dreq.data, dreq.size);
        buf_free(&dreq);
    }
    {
        Buf dreq = {0};
        IwgU32Req cnt = { 4 };
        buf_append(&dreq, &cnt, sizeof(cnt));
        buf_append(&dreq, tex, sizeof(tex));
        rpc_void(fd, IWG_OP_DELETE_TEXTURES, dreq.data, dreq.size);
        buf_free(&dreq);
    }

    batch_free(&bb);
    buf_free(&rep);
    close(fd);
    printf("PASS test_yuv420p_bt709_fbo_and_batch\n");
}

/* ------------------------------------------------------------------------- */
/* Test 4: Negative Controls, Batch Errors, Multi-Context & Abrupt EOF       */
/* ------------------------------------------------------------------------- */

static void test_negative_controls_and_eof(const char *sock_path) {
    int fd = connect_sock(sock_path);
    Buf rep = {0};

    /* Command before CREATE_CONTEXT -> IWG_ERR_NO_CONTEXT */
    IwgU32Req gs = { GL_VERSION };
    CHECK(rpc_raw(fd, IWG_OP_GET_STRING, &gs, sizeof(gs), &rep) == IWG_ERR_NO_CONTEXT);

    uint32_t ctx1 = rpc_u32_out(fd, IWG_OP_CREATE_CONTEXT, NULL, 0);
    IwgSetSurfaceReq surf = { 16, 16, 0 };
    rpc_ok(fd, IWG_OP_SET_SURFACE, &surf, sizeof(surf), &rep);

    /* 1. Invalid handles across every object kind */
    IwgU32Req bad_u32 = { 0xDEADBEEFu };
    CHECK(rpc_raw(fd, IWG_OP_COMPILE_SHADER, &bad_u32, sizeof(bad_u32), &rep) == IWG_ERR_INVALID_HANDLE);
    CHECK(rpc_raw(fd, IWG_OP_USE_PROGRAM, &bad_u32, sizeof(bad_u32), &rep) == IWG_ERR_INVALID_HANDLE);
    IwgBindTargetReq bad_bind = { GL_TEXTURE_2D, 77777u };
    CHECK(rpc_raw(fd, IWG_OP_BIND_TEXTURE, &bad_bind, sizeof(bad_bind), &rep) == IWG_ERR_INVALID_HANDLE);
    bad_bind.target = GL_ARRAY_BUFFER;
    CHECK(rpc_raw(fd, IWG_OP_BIND_BUFFER, &bad_bind, sizeof(bad_bind), &rep) == IWG_ERR_INVALID_HANDLE);
    bad_bind.target = GL_FRAMEBUFFER;
    CHECK(rpc_raw(fd, IWG_OP_BIND_FRAMEBUFFER, &bad_bind, sizeof(bad_bind), &rep) == IWG_ERR_INVALID_HANDLE);

    /* Cross-kind handle rejection (texture passed to USE_PROGRAM) & use-after-delete */
    IwgU32Req one = { 1 };
    uint32_t tex = rpc_u32_out(fd, IWG_OP_GEN_TEXTURES, &one, sizeof(one));
    IwgU32Req cross = { tex };
    CHECK(rpc_raw(fd, IWG_OP_USE_PROGRAM, &cross, sizeof(cross), &rep) == IWG_ERR_INVALID_HANDLE);
    {
        Buf dreq = {0};
        buf_append(&dreq, &one, sizeof(one));
        buf_append(&dreq, &tex, sizeof(tex));
        rpc_void(fd, IWG_OP_DELETE_TEXTURES, dreq.data, dreq.size);
        buf_free(&dreq);
    }
    IwgBindTargetReq stale_tex = { GL_TEXTURE_2D, tex };
    CHECK(rpc_raw(fd, IWG_OP_BIND_TEXTURE, &stale_tex, sizeof(stale_tex), &rep) == IWG_ERR_INVALID_HANDLE);

    /* 2. Mutating default FBO 0 must be rejected */
    IwgFboTex2DReq mut0 = { GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0 };
    CHECK(rpc_raw(fd, IWG_OP_FRAMEBUFFER_TEXTURE_2D, &mut0, sizeof(mut0), &rep) == IWG_ERR_INVALID_OP_GL);

    /* 3. Non-VBO VERTEX_ATTRIB_POINTER must be rejected */
    IwgVertexAttribPtrReq non_vbo = { 0, 2, GL_FLOAT, 0, 0, 0, 0x1234 };
    CHECK(rpc_raw(fd, IWG_OP_VERTEX_ATTRIB_POINTER, &non_vbo, sizeof(non_vbo), &rep) == IWG_ERR_INVALID_OP_GL);

    /* 4. Out-of-bounds DRAW_ARRAYS & DRAW_ELEMENTS with bad index inside EBO */
    {
        uint32_t vs = create_and_compile_shader(
            fd, GL_VERTEX_SHADER,
            "attribute vec2 p; void main(){ gl_Position=vec4(p,0.0,1.0); }");
        uint32_t fs = create_and_compile_shader(
            fd, GL_FRAGMENT_SHADER,
            "precision mediump float; void main(){ gl_FragColor=vec4(1.0); }");
        uint32_t prog = rpc_u32_out(fd, IWG_OP_CREATE_PROGRAM, NULL, 0);
        IwgProgramShaderReq as = { prog, vs };
        rpc_void(fd, IWG_OP_ATTACH_SHADER, &as, sizeof(as));
        as.shader = fs;
        rpc_void(fd, IWG_OP_ATTACH_SHADER, &as, sizeof(as));
        bind_attrib_loc(fd, prog, 0, "p");
        IwgU32Req pr = { prog };
        rpc_void(fd, IWG_OP_LINK_PROGRAM, &pr, sizeof(pr));
        rpc_void(fd, IWG_OP_USE_PROGRAM, &pr, sizeof(pr));

        IwgU32Req two = { 2 };
        rpc_ok(fd, IWG_OP_GEN_BUFFERS, &two, sizeof(two), &rep);
        uint32_t bufs[2];
        memcpy(bufs, rep.data, 8);

        /* VBO has only 3 vertices */
        float tiny_v[6] = { 0, 0, 1, 0, 0, 1 };
        IwgBindTargetReq bb = { GL_ARRAY_BUFFER, bufs[0] };
        rpc_void(fd, IWG_OP_BIND_BUFFER, &bb, sizeof(bb));
        Buf dreq = {0};
        IwgBufferDataReq bd = { GL_ARRAY_BUFFER, sizeof(tiny_v), GL_STATIC_DRAW, 1 };
        buf_append(&dreq, &bd, sizeof(bd));
        buf_append(&dreq, tiny_v, sizeof(tiny_v));
        rpc_void(fd, IWG_OP_BUFFER_DATA, dreq.data, dreq.size);
        buf_free(&dreq);

        IwgU32Req ai0 = { 0 };
        rpc_void(fd, IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY, &ai0, sizeof(ai0));
        IwgVertexAttribPtrReq ap0 = { 0, 2, GL_FLOAT, 0, 0, 0, 0 };
        rpc_void(fd, IWG_OP_VERTEX_ATTRIB_POINTER, &ap0, sizeof(ap0));

        /* Count=100 exceeds 3-vertex VBO -> rejected cleanly */
        IwgDrawArraysReq oob_da = { GL_TRIANGLES, 0, 100 };
        CHECK(rpc_raw(fd, IWG_OP_DRAW_ARRAYS, &oob_da, sizeof(oob_da), &rep) == IWG_ERR_INVALID_VALUE);

        /* EBO containing malicious index 999 -> rejected cleanly */
        uint16_t bad_idx[3] = { 0, 1, 999 };
        bb.target = GL_ELEMENT_ARRAY_BUFFER;
        bb.id = bufs[1];
        rpc_void(fd, IWG_OP_BIND_BUFFER, &bb, sizeof(bb));
        IwgBufferDataReq ebd = { GL_ELEMENT_ARRAY_BUFFER, sizeof(bad_idx), GL_STATIC_DRAW, 1 };
        buf_append(&dreq, &ebd, sizeof(ebd));
        buf_append(&dreq, bad_idx, sizeof(bad_idx));
        rpc_void(fd, IWG_OP_BUFFER_DATA, dreq.data, dreq.size);
        buf_free(&dreq);

        IwgDrawElementsReq oob_de = { GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 0, 0 };
        CHECK(rpc_raw(fd, IWG_OP_DRAW_ELEMENTS, &oob_de, sizeof(oob_de), &rep) == IWG_ERR_INVALID_VALUE);

        rpc_void(fd, IWG_OP_DISABLE_VERTEX_ATTRIB_ARRAY, &ai0, sizeof(ai0));
    }

    /* 5. Oversize uploads & mismatched pixel sizes */
    {
        IwgSetSurfaceReq bad_s0 = { 0, 64, 0 };
        CHECK(rpc_raw(fd, IWG_OP_SET_SURFACE, &bad_s0, sizeof(bad_s0), &rep) == IWG_ERR_INVALID_VALUE);
        IwgSetSurfaceReq bad_sbig = { 20000, 20000, 0 };
        CHECK(rpc_raw(fd, IWG_OP_SET_SURFACE, &bad_sbig, sizeof(bad_sbig), &rep) == IWG_ERR_INVALID_VALUE);

        IwgTexImage2DReq big_tex = {
            GL_TEXTURE_2D, 0, GL_RGBA, 65536, 65536, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0
        };
        CHECK(rpc_raw(fd, IWG_OP_TEX_IMAGE_2D, &big_tex, sizeof(big_tex), &rep) == IWG_ERR_INVALID_VALUE);

        /* Mismatched pixel byte length (64x64 RGBA needs 16384 bytes, send 16) */
        Buf treq = {0};
        IwgTexImage2DReq short_tex = {
            GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, 1
        };
        uint8_t junk[16] = {0};
        buf_append(&treq, &short_tex, sizeof(short_tex));
        buf_append(&treq, junk, sizeof(junk));
        CHECK(rpc_raw(fd, IWG_OP_TEX_IMAGE_2D, treq.data, treq.size, &rep) == IWG_ERR_INVALID_VALUE);
        buf_free(&treq);

        /* Oversize BUFFER_DATA */
        IwgBufferDataReq big_buf = { GL_ARRAY_BUFFER, IWG_MAX_BUFFER_SIZE + 4u, GL_STATIC_DRAW, 0 };
        CHECK(rpc_raw(fd, IWG_OP_BUFFER_DATA, &big_buf, sizeof(big_buf), &rep) == IWG_ERR_LIMIT);
    }

    /* 6. Bad GLSL shader returns compile status 0 + non-empty info log cleanly */
    {
        IwgU32Req fs_type = { GL_FRAGMENT_SHADER };
        uint32_t bad_sh = rpc_u32_out(fd, IWG_OP_CREATE_SHADER, &fs_type, sizeof(fs_type));
        const char *bad_glsl = "precision mediump float; void main() { NOT_VALID_SYNTAX(@@@); }";
        Buf sreq = {0};
        IwgShaderSourceReq sh = { bad_sh, (uint32_t)strlen(bad_glsl) };
        buf_append(&sreq, &sh, sizeof(sh));
        buf_append(&sreq, bad_glsl, strlen(bad_glsl));
        rpc_void(fd, IWG_OP_SHADER_SOURCE, sreq.data, sreq.size);
        buf_free(&sreq);

        IwgU32Req idr = { bad_sh };
        rpc_void(fd, IWG_OP_COMPILE_SHADER, &idr, sizeof(idr));
        IwgObjParamReq cq = { bad_sh, GL_COMPILE_STATUS };
        CHECK(rpc_i32_out(fd, IWG_OP_GET_SHADERIV, &cq, sizeof(cq)) == 0);

        rpc_ok(fd, IWG_OP_GET_SHADER_INFO_LOG, &idr, sizeof(idr), &rep);
        CHECK(rep.size > 0);
        printf("  Bad shader info log (%zu bytes): '%.60s%s'\n",
               rep.size, (const char *)rep.data, rep.size > 60 ? "..." : "");
        rpc_void(fd, IWG_OP_DELETE_SHADER, &idr, sizeof(idr));
    }

    /* 7. Batch error semantics: stop-on-error, continue-on-error, nested BATCH rejected */
    {
        /* Initialize surface to pure green */
        IwgColor4fReq green = { 0.0f, 1.0f, 0.0f, 1.0f };
        IwgU32Req cm = { GL_COLOR_BUFFER_BIT };
        rpc_void(fd, IWG_OP_CLEAR_COLOR, &green, sizeof(green));
        rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));

        /* Stop-on-error: op0 sets clear color red, op1 fails on bad shader, op2 would clear red */
        BatchBuilder bb;
        batch_begin(&bb, IWG_BATCH_STOP_ON_ERROR);
        IwgColor4fReq red = { 1.0f, 0.0f, 0.0f, 1.0f };
        batch_add(&bb, IWG_OP_CLEAR_COLOR, &red, sizeof(red));
        batch_add(&bb, IWG_OP_COMPILE_SHADER, &bad_u32, sizeof(bad_u32));
        batch_add(&bb, IWG_OP_CLEAR, &cm, sizeof(cm));
        batch_finish_hdr(&bb);
        CHECK(rpc_raw(fd, IWG_OP_BATCH, bb.buf.data, bb.buf.size, &rep) == IWG_ERR_INVALID_HANDLE);
        CHECK(strstr((const char *)rep.data, "batch[1]") != NULL);
        batch_free(&bb);

        /* Surface must still be GREEN (op2 did NOT run) */
        IwgReadbackReq rb = { 0 };
        rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
        CHECK(rep.data[0] == 0 && rep.data[1] == 255 && rep.data[2] == 0 && rep.data[3] == 255);

        /* Continue-on-error: op2 DOES run and clears surface RED */
        batch_begin(&bb, IWG_BATCH_CONTINUE_ON_ERROR);
        batch_add(&bb, IWG_OP_CLEAR_COLOR, &red, sizeof(red));
        batch_add(&bb, IWG_OP_COMPILE_SHADER, &bad_u32, sizeof(bad_u32));
        batch_add(&bb, IWG_OP_CLEAR, &cm, sizeof(cm));
        batch_finish_hdr(&bb);
        rpc_ok(fd, IWG_OP_BATCH, bb.buf.data, bb.buf.size, &rep);
        IwgBatchReply br;
        memcpy(&br, rep.data, sizeof(br));
        CHECK(br.executed == 3);
        batch_free(&bb);

        rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
        CHECK(rep.data[0] == 0 && rep.data[1] == 0 && rep.data[2] == 255 && rep.data[3] == 255);

        /* Nested BATCH must be rejected */
        batch_begin(&bb, IWG_BATCH_STOP_ON_ERROR);
        IwgBatchReq inner = { 0, 0 };
        batch_add(&bb, IWG_OP_BATCH, &inner, sizeof(inner));
        batch_finish_hdr(&bb);
        CHECK(rpc_raw(fd, IWG_OP_BATCH, bb.buf.data, bb.buf.size, &rep) == IWG_ERR_INVALID_OP);
        batch_free(&bb);
    }

    /* 8. Multi-context switching + share_ctx_id validation on one connection */
    {
        IwgCreateContextReq bad_sh = { .share_ctx_id = 9999u, .flags = 0 };
        CHECK(rpc_raw(fd, IWG_OP_CREATE_CONTEXT, &bad_sh, sizeof(bad_sh), &rep) == IWG_ERR_INVALID_HANDLE);

        IwgCreateContextReq good_sh = { .share_ctx_id = ctx1, .flags = 0 };
        uint32_t ctx2 = rpc_u32_out(fd, IWG_OP_CREATE_CONTEXT, &good_sh, sizeof(good_sh));
        CHECK(ctx2 != ctx1);
        IwgSetSurfaceReq s2 = { 8, 8, 0 };
        rpc_ok(fd, IWG_OP_SET_SURFACE, &s2, sizeof(s2), &rep);
        IwgColor4fReq blue = { 0.0f, 0.0f, 1.0f, 1.0f };
        IwgU32Req cm = { GL_COLOR_BUFFER_BIT };
        rpc_void(fd, IWG_OP_CLEAR_COLOR, &blue, sizeof(blue));
        rpc_void(fd, IWG_OP_CLEAR, &cm, sizeof(cm));

        /* Also test GL_UNPACK_ALIGNMENT=4 with odd-width 13x7 GL_LUMINANCE upload
         * (strict spec min_bytes = 16*6 + 13 = 109 bytes) and has_data=0 BUFFER_DATA */
        IwgPixelStoreReq ps4 = { GL_UNPACK_ALIGNMENT, 4 };
        rpc_void(fd, IWG_OP_PIXEL_STOREI, &ps4, sizeof(ps4));
        uint32_t odd_tex = rpc_u32_out(fd, IWG_OP_GEN_TEXTURES, &one, sizeof(one));
        IwgBindTargetReq bot = { GL_TEXTURE_2D, odd_tex };
        rpc_void(fd, IWG_OP_BIND_TEXTURE, &bot, sizeof(bot));
        {
            Buf treq = {0};
            IwgTexImage2DReq ti = { GL_TEXTURE_2D, 0, GL_LUMINANCE, 13, 7, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, 1 };
            uint8_t min_pix[109];
            memset(min_pix, 0x7F, sizeof(min_pix));
            buf_append(&treq, &ti, sizeof(ti));
            buf_append(&treq, min_pix, sizeof(min_pix));
            rpc_void(fd, IWG_OP_TEX_IMAGE_2D, treq.data, treq.size);
            buf_free(&treq);
        }
        uint32_t null_buf = rpc_u32_out(fd, IWG_OP_GEN_BUFFERS, &one, sizeof(one));
        IwgBindTargetReq bnb = { GL_ARRAY_BUFFER, null_buf };
        rpc_void(fd, IWG_OP_BIND_BUFFER, &bnb, sizeof(bnb));
        IwgBufferDataReq bd0 = { GL_ARRAY_BUFFER, 64, GL_DYNAMIC_DRAW, 0 };
        rpc_void(fd, IWG_OP_BUFFER_DATA, &bd0, sizeof(bd0));
        {
            Buf sreq = {0};
            IwgBufferSubDataReq bsd = { GL_ARRAY_BUFFER, 16, 16 };
            uint8_t patch[16] = { 1, 2, 3, 4 };
            buf_append(&sreq, &bsd, sizeof(bsd));
            buf_append(&sreq, patch, sizeof(patch));
            rpc_void(fd, IWG_OP_BUFFER_SUB_DATA, sreq.data, sreq.size);
            buf_free(&sreq);
        }
        CHECK(gl_get_error(fd) == GL_NO_ERROR);

        /* Switch back to ctx1 -> still 16x16 red! */
        IwgU32Req mc = { ctx1 };
        rpc_void(fd, IWG_OP_MAKE_CURRENT, &mc, sizeof(mc));
        IwgReadbackReq rb = { 0 };
        rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
        CHECK(rep.size == 16u * 16u * 4u);
        CHECK(rep.data[0] == 0 && rep.data[1] == 0 && rep.data[2] == 255);

        /* Switch to ctx2 -> still 8x8 blue! */
        mc.value = ctx2;
        rpc_void(fd, IWG_OP_MAKE_CURRENT, &mc, sizeof(mc));
        rpc_ok(fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
        CHECK(rep.size == 8u * 8u * 4u);
        CHECK(rep.data[0] == 255 && rep.data[1] == 0 && rep.data[2] == 0);
    }

    /* 9. Abrupt EOF without calling DESTROY_CONTEXT or DELETE_* */
    close(fd);

    /* 10. Malformed wire framing on separate connections: oversize message + bad magic */
    {
        int bad_fd = connect_sock(sock_path);
        IwgHeader big_hdr = {
            .magic = IWG_MAGIC, .version = IWG_VERSION,
            .op = IWG_OP_HELLO, .size = IWG_MAX_MESSAGE + 1u, .status = 0, .flags = 0
        };
        CHECK(write_all(bad_fd, &big_hdr, sizeof(big_hdr)));
        IwgHeader rh;
        CHECK(read_all(bad_fd, &rh, sizeof(rh)));
        CHECK(rh.status == IWG_ERR_LIMIT);
        close(bad_fd);
    }
    {
        int bad_fd = connect_sock(sock_path);
        IwgHeader bad_hdr = {
            .magic = 0x12345678u, .version = IWG_VERSION,
            .op = IWG_OP_HELLO, .size = 0, .status = 0, .flags = 0
        };
        CHECK(write_all(bad_fd, &bad_hdr, sizeof(bad_hdr)));
        IwgHeader rh;
        CHECK(read_all(bad_fd, &rh, sizeof(rh)));
        CHECK(rh.status == IWG_ERR_PROTOCOL);
        close(bad_fd);
    }

    /* 11. Fresh connection proves helper is completely healthy after all negative controls & EOF */
    {
        int ok_fd = connect_sock(sock_path);
        rpc_ok(ok_fd, IWG_OP_HELLO, NULL, 0, &rep);
        (void)rpc_u32_out(ok_fd, IWG_OP_CREATE_CONTEXT, NULL, 0);
        IwgSetSurfaceReq s = { 8, 8, 0 };
        rpc_ok(ok_fd, IWG_OP_SET_SURFACE, &s, sizeof(s), &rep);
        IwgColor4fReq white = { 1.0f, 1.0f, 1.0f, 1.0f };
        IwgU32Req cm = { GL_COLOR_BUFFER_BIT };
        rpc_void(ok_fd, IWG_OP_CLEAR_COLOR, &white, sizeof(white));
        rpc_void(ok_fd, IWG_OP_CLEAR, &cm, sizeof(cm));
        IwgReadbackReq rb = { 0 };
        rpc_ok(ok_fd, IWG_OP_READBACK_BGRA, &rb, sizeof(rb), &rep);
        CHECK(rep.size == 8u * 8u * 4u);
        CHECK(rep.data[0] == 255 && rep.data[1] == 255 && rep.data[2] == 255 && rep.data[3] == 255);
        close(ok_fd);
    }

    buf_free(&rep);
    printf("PASS test_negative_controls_and_eof\n");
}

/* ------------------------------------------------------------------------- */
/* Process spawning & --once EOF leak-check test                             */
/* ------------------------------------------------------------------------- */

static pid_t spawn_helper(const char *helper_bin, const char *sock_path, bool once) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (once) {
            execl(helper_bin, helper_bin, "--serve", sock_path, "--once", "--quiet", (char *)NULL);
        } else {
            execl(helper_bin, helper_bin, "--serve", sock_path, "--quiet", (char *)NULL);
        }
        perror("execl");
        _exit(127);
    }
    return pid;
}

static void stop_helper(pid_t pid) {
    kill(pid, SIGTERM);
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void test_once_abrupt_eof_exit(const char *helper_bin, const char *sock_path) {
    pid_t pid = spawn_helper(helper_bin, sock_path, true);
    int fd = connect_sock(sock_path);
    Buf rep = {0};

    (void)rpc_u32_out(fd, IWG_OP_CREATE_CONTEXT, NULL, 0);
    IwgSetSurfaceReq s = { 16, 16, IWG_SURF_DEPTH };
    rpc_ok(fd, IWG_OP_SET_SURFACE, &s, sizeof(s), &rep);
    IwgU32Req two = { 2 };
    rpc_ok(fd, IWG_OP_GEN_TEXTURES, &two, sizeof(two), &rep);
    rpc_ok(fd, IWG_OP_GEN_BUFFERS, &two, sizeof(two), &rep);
    rpc_ok(fd, IWG_OP_GEN_FRAMEBUFFERS, &two, sizeof(two), &rep);
    (void)create_and_compile_shader(
        fd, GL_FRAGMENT_SHADER,
        "precision mediump float; void main(){ gl_FragColor=vec4(1.0); }");

    /* Abruptly drop socket without freeing any GL object -> --once must clean up & exit 0 */
    close(fd);
    buf_free(&rep);

    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    printf("PASS test_once_abrupt_eof_exit\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <gles-helper-binary> [socket-dir]\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);

    const char *helper_bin = argv[1];
    const char *sock_dir = (argc >= 3) ? argv[2] : ".";

    char sock_path[108];
    int sn = snprintf(sock_path, sizeof(sock_path), "%s/g%ld.sock", sock_dir, (long)getpid());
    CHECK(sn > 0 && (size_t)sn < sizeof(sock_path));
    (void)unlink(sock_path);

    /* Run --probe first */
    {
        pid_t p = fork();
        CHECK(p >= 0);
        if (p == 0) {
            execl(helper_bin, helper_bin, "--probe", (char *)NULL);
            perror("execl");
            _exit(127);
        }
        int st = 0;
        CHECK(waitpid(p, &st, 0) == p);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }

    /* Start persistent daemon for tests 1..4 */
    pid_t daemon = spawn_helper(helper_bin, sock_path, false);

    test_hello_version_clear(sock_path);
    test_shader_triangle_and_blend(sock_path);
    test_yuv420p_bt709_fbo_and_batch(sock_path);
    test_negative_controls_and_eof(sock_path);

    stop_helper(daemon);
    (void)unlink(sock_path);

    /* Dedicated --once abrupt EOF teardown check */
    test_once_abrupt_eof_exit(helper_bin, sock_path);
    (void)unlink(sock_path);

    printf("ALL GLES HELPER TESTS PASSED\n");
    return 0;
}
