/*
 * MIT License
 *
 * Host unit & live E2E tests for IOSwineGLEngine (Step 0 + Step 2 IWG1 wire):
 *   1. Pinned 23G90 OpenGLES.framework GLIFunctionDispatch slot offsets.
 *   2. Step 0 stub gli* + gld* lifecycle & IOSWINE_GLES_TRACE=1 (helper unset).
 *   3. Live AF_UNIX IWG1 E2E against spawned gles-helper:
 *      - Unreachable socket error handling.
 *      - GLSL ES 1.00 RGB triangle + VBO + batching check + glReadPixels +
 *        gliBindViewES/gliPresentViewES top-down BGRA8 padded-stride readback.
 *      - Client-side vertex & index array fallback (bound VBO/EBO == 0).
 *      - 3-plane YUV420P (GL_LUMINANCE + GL_UNPACK_ALIGNMENT=1 + glTexSubImage2D
 *        + BT.709 mat3 uniform) verified pixel-by-pixel against double-precision
 *        BT.709 reference, plus GL_EXT_texture_rg & Apple BGRA texture normalization.
 *      - Shader compile error logs, GL_INVALID_ENUM + batch continue-on-error,
 *        shared slot 591 glDeleteShader/glDeleteProgram disambiguation, and
 *        multi-context switching + sharegroup sharing.
 *      - Abrupt helper SIGKILL disconnect + leak-free cleanup.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gles_abi.h"
#include "gles_client.h"

/* Extra exports implemented in IOSwineGLEngine.c for 23G90 libGFXShared. */
extern void gldInitializeLibrary(const uint32_t *services, const uint8_t *flags,
                                 uint32_t mask, void *cb1, void *cb2, uint32_t os_flags);
extern void gldTerminateLibrary(void);
extern int  gldGetVersion(int *major, int *minor, int *patch, int *driver_id);
extern int  gldCreateDevice(void **out_dev, uint32_t display_mask, void *caps);
extern int  gldDestroyDevice(void *dev);
extern int  gldPopulateRendererInfo(void *dev, GLIRendererInfo *info);
extern int  gldCreateShareGroup(void *dev, void **out_share, uint32_t version);
extern int  gldDestroyShareGroup(void *share);
extern const char *gldGetDeviceString(void *dev, int kind);

/* Mock libGFXShared entry points called by gliInitializeLibrary / gliTerminateLibrary. */
static int g_gfx_init_calls;
static int g_gfx_release_calls;
static uint32_t g_gfx_last_service;
static uint32_t g_gfx_last_count;
static uint32_t g_gfx_last_os_flags;

void gfxInitializeLibrary(const uint32_t *services, const uint8_t *flags, uint32_t count,
                          void *cb_alloc, void *cb_free, void *mem_func, uint32_t os_flags) {
    (void)flags; (void)cb_alloc; (void)cb_free; (void)mem_func;
    g_gfx_init_calls++;
    g_gfx_last_service = (services && count) ? services[0] : 0;
    g_gfx_last_count = count;
    g_gfx_last_os_flags = os_flags;
}

void gfxReleaseLibrary(void) {
    g_gfx_release_calls++;
}

/* Dispatch function pointer typedefs for clean slot calls. */
typedef const GLubyte *(*fn_get_string)(GLIContext, GLenum);
typedef GLenum (*fn_get_error)(GLIContext);
typedef void (*fn_clear_color)(GLIContext, GLclampf, GLclampf, GLclampf, GLclampf);
typedef void (*fn_clear)(GLIContext, GLbitfield);
typedef void (*fn_viewport)(GLIContext, GLint, GLint, GLsizei, GLsizei);
typedef void (*fn_scissor)(GLIContext, GLint, GLint, GLsizei, GLsizei);
typedef void (*fn_cap)(GLIContext, GLenum);
typedef void (*fn_pixel_storei)(GLIContext, GLenum, GLint);
typedef void (*fn_get_intv)(GLIContext, GLenum, GLint *);
typedef void (*fn_gen_ids)(GLIContext, GLsizei, GLuint *);
typedef void (*fn_del_ids)(GLIContext, GLsizei, const GLuint *);
typedef void (*fn_bind_id)(GLIContext, GLenum, GLuint);
typedef GLenum (*fn_check_fb)(GLIContext, GLenum);
typedef void (*fn_fb_rbo)(GLIContext, GLenum, GLenum, GLenum, GLuint);
typedef void (*fn_rb_storage)(GLIContext, GLenum, GLenum, GLsizei, GLsizei);
typedef void (*fn_rb_param)(GLIContext, GLenum, GLenum, GLint *);
typedef GLuint (*fn_create_shader)(GLIContext, GLenum);
typedef void (*fn_shader_source)(GLIContext, GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (*fn_u32_obj)(GLIContext, GLuint);
typedef GLboolean (*fn_is_obj)(GLIContext, GLuint);
typedef void (*fn_get_iv)(GLIContext, GLuint, GLenum, GLint *);
typedef void (*fn_get_log)(GLIContext, GLuint, GLsizei, GLsizei *, GLchar *);
typedef GLuint (*fn_create_program)(GLIContext);
typedef void (*fn_prog_shader)(GLIContext, GLuint, GLuint);
typedef void (*fn_bind_attrib)(GLIContext, GLuint, GLuint, const GLchar *);
typedef GLint (*fn_get_loc)(GLIContext, GLuint, const GLchar *);
typedef void (*fn_uniform_1i)(GLIContext, GLint, GLint);
typedef void (*fn_uniform_3f)(GLIContext, GLint, GLfloat, GLfloat, GLfloat);
typedef void (*fn_uniform_mat3)(GLIContext, GLint, GLsizei, GLboolean, const GLfloat *);
typedef void (*fn_buffer_data)(GLIContext, GLenum, GLsizeiptr, const void *, GLenum);
typedef void (*fn_buffer_sub)(GLIContext, GLenum, GLintptr, GLsizeiptr, const void *);
typedef void (*fn_attrib_ptr)(GLIContext, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (*fn_draw_arrays)(GLIContext, GLenum, GLint, GLsizei);
typedef void (*fn_draw_elements)(GLIContext, GLenum, GLsizei, GLenum, const void *);
typedef void (*fn_read_pixels)(GLIContext, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*fn_active_tex)(GLIContext, GLenum);
typedef void (*fn_tex_parami)(GLIContext, GLenum, GLenum, GLint);
typedef void (*fn_tex_image_2d)(GLIContext, GLenum, GLint, GLint, GLsizei, GLsizei, GLint,
                                GLenum, GLenum, const void *);
typedef void (*fn_tex_sub_2d)(GLIContext, GLenum, GLint, GLint, GLint, GLsizei, GLsizei,
                              GLenum, GLenum, const void *);
typedef void (*fn_void)(GLIContext);

static size_t priv_off(uint32_t slot) {
    return (size_t)IOSWINE_EAGL_PRIV_FRONT_DISP_OFF + (size_t)slot * sizeof(ioswine_gli_fn_t);
}

/* ================================================================== */
/* Step 0 tests (IOSWINE_GLES_HELPER_SOCK unset)                      */
/* ================================================================== */

static void test_slot_offsets(void) {
    assert(sizeof(GLIFunctionDispatch) == 8288u);
    assert(IOSWINE_EAGL_PRIV_FRONT_DISP_OFF + sizeof(GLIFunctionDispatch) == IOSWINE_EAGL_PRIV_BACK_DISP_OFF);
    assert(IOSWINE_EAGL_PRIV_BACK_DISP_OFF + sizeof(GLIFunctionDispatch) == IOSWINE_EAGL_PRIV_SIZE);

    /* Exact byte offsets verified from 23G90 OpenGLES.framework _gl* thunks. */
    assert(priv_off(GLI_SLOT_BIND_TEXTURE) == 0x50u);
    assert(priv_off(GLI_SLOT_BLEND_FUNC) == 0x60u);
    assert(priv_off(GLI_SLOT_CLEAR) == 0x78u);
    assert(priv_off(GLI_SLOT_CLEAR_COLOR) == 0x88u);
    assert(priv_off(GLI_SLOT_DRAW_ARRAYS) == 0x230u);
    assert(priv_off(GLI_SLOT_DRAW_ELEMENTS) == 0x240u);
    assert(priv_off(GLI_SLOT_FINISH) == 0x2f0u);
    assert(priv_off(GLI_SLOT_FLUSH) == 0x2f8u);
    assert(priv_off(GLI_SLOT_GEN_TEXTURES) == 0x338u);
    assert(priv_off(GLI_SLOT_GET_ERROR) == 0x358u);
    assert(priv_off(GLI_SLOT_GET_INTEGERV) == 0x368u);
    assert(priv_off(GLI_SLOT_GET_STRING) == 0x3d0u);
    assert(priv_off(GLI_SLOT_PIXEL_STOREI) == 0x640u);
    assert(priv_off(GLI_SLOT_READ_PIXELS) == 0x790u);
    assert(priv_off(GLI_SLOT_SCISSOR) == 0x800u);
    assert(priv_off(GLI_SLOT_TEX_IMAGE_2D) == 0x990u);
    assert(priv_off(GLI_SLOT_TEX_PARAMETERI) == 0x9a8u);
    assert(priv_off(GLI_SLOT_TEX_SUB_IMAGE_2D) == 0x9c0u);
    assert(priv_off(GLI_SLOT_VIEWPORT) == 0xaa0u);
    assert(priv_off(GLI_SLOT_DRAW_BUFFERS) == 0x1498u);
    assert(priv_off(GLI_SLOT_VERTEX_ATTRIB_DIVISOR) == 0x17f0u);
    assert(priv_off(GLI_SLOT_DRAW_ARRAYS_INSTANCED) == 0x17f8u);
    assert(priv_off(GLI_SLOT_DRAW_ELEMENTS_INSTANCED) == 0x1800u);
    assert(priv_off(GLI_SLOT_CLEAR_BUFFER_IV) == 0x1858u);
    assert(priv_off(GLI_SLOT_CLEAR_BUFFER_UIV) == 0x1860u);
    assert(priv_off(GLI_SLOT_CLEAR_BUFFER_FV) == 0x1868u);
    assert(priv_off(GLI_SLOT_CLEAR_BUFFER_FI) == 0x1870u);
    assert(priv_off(GLI_SLOT_COPY_BUFFER_SUB_DATA) == 0x18e0u);
    assert(priv_off(GLI_SLOT_FLUSH_MAPPED_BUFFER_RANGE) == 0x1908u);
    assert(priv_off(GLI_SLOT_TEX_STORAGE_2D) == 0x2060u);
    assert(priv_off(GLI_SLOT_BLEND_FUNC_SEPARATE) == 0xaa8u);
    assert(priv_off(GLI_SLOT_ACTIVE_TEXTURE) == 0xad8u);
    assert(priv_off(GLI_SLOT_VERTEX_ATTRIB_POINTER) == 0x1020u);
    assert(priv_off(GLI_SLOT_ENABLE_VERTEX_ATTRIB_ARRAY) == 0x1028u);
    assert(priv_off(GLI_SLOT_DELETE_OBJECT_ARB) == 0x12a0u);
    assert(priv_off(GLI_SLOT_CREATE_SHADER) == 0x12b8u);
    assert(priv_off(GLI_SLOT_SHADER_SOURCE) == 0x12c0u);
    assert(priv_off(GLI_SLOT_COMPILE_SHADER) == 0x12c8u);
    assert(priv_off(GLI_SLOT_CREATE_PROGRAM) == 0x12d0u);
    assert(priv_off(GLI_SLOT_ATTACH_SHADER) == 0x12d8u);
    assert(priv_off(GLI_SLOT_LINK_PROGRAM) == 0x12e0u);
    assert(priv_off(GLI_SLOT_USE_PROGRAM) == 0x12e8u);
    assert(priv_off(GLI_SLOT_GET_UNIFORM_LOCATION) == 0x13b0u);
    assert(priv_off(GLI_SLOT_BIND_ATTRIB_LOCATION) == 0x13d8u);
    assert(priv_off(GLI_SLOT_GET_ATTRIB_LOCATION) == 0x13e8u);
    assert(priv_off(GLI_SLOT_BIND_BUFFER) == 0x1438u);
    assert(priv_off(GLI_SLOT_GEN_BUFFERS) == 0x1448u);
    assert(priv_off(GLI_SLOT_BUFFER_DATA) == 0x1458u);
    assert(priv_off(GLI_SLOT_GET_SHADERIV) == 0x14b0u);
    assert(priv_off(GLI_SLOT_GET_PROGRAMIV) == 0x14b8u);
    assert(priv_off(GLI_SLOT_BIND_RENDERBUFFER) == 0x14f8u);
    assert(priv_off(GLI_SLOT_GEN_RENDERBUFFERS) == 0x1508u);
    assert(priv_off(GLI_SLOT_RENDERBUFFER_STORAGE) == 0x1510u);
    assert(priv_off(GLI_SLOT_GET_RENDERBUFFER_PARAMETERIV) == 0x1518u);
    assert(priv_off(GLI_SLOT_BIND_FRAMEBUFFER) == 0x1528u);
    assert(priv_off(GLI_SLOT_GEN_FRAMEBUFFERS) == 0x1538u);
    assert(priv_off(GLI_SLOT_CHECK_FRAMEBUFFER_STATUS) == 0x1540u);
    assert(priv_off(GLI_SLOT_FRAMEBUFFER_TEXTURE_2D) == 0x1550u);
    assert(priv_off(GLI_SLOT_FRAMEBUFFER_RENDERBUFFER) == 0x1560u);
    assert(priv_off(GLI_SLOT_RENDERBUFFER_STORAGE_MULTISAMPLE_APPLE) == 0x17c8u);
    assert(priv_off(GLI_SLOT_LABEL_OBJECT_EXT) == 0x1998u);
    assert(priv_off(GLI_SLOT_GET_OBJECT_LABEL_EXT) == 0x19a0u);
    assert(priv_off(GLI_SLOT_INSERT_EVENT_MARKER_EXT) == 0x19a8u);
    assert(priv_off(GLI_SLOT_PUSH_GROUP_MARKER_EXT) == 0x19b0u);
    assert(priv_off(GLI_SLOT_POP_GROUP_MARKER_EXT) == 0x19b8u);
    assert(priv_off(GLI_SLOT_DISCARD_FRAMEBUFFER) == 0x2020u);
    assert(priv_off(GLI_SLOT_RESOLVE_MULTISAMPLE_FRAMEBUFFER_APPLE) == 0x2038u);
}

static void test_gli_and_gld_lifecycle(void) {
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    ioswine_gles_set_trace(0);

    uint32_t svc = 0x1234u;
    uint8_t flag = 0;
    gliInitializeLibrary(&svc, &flag, 1, NULL, 0x40000000u);
    assert(g_gfx_init_calls == 1);
    assert(g_gfx_last_service == 0x1234u);
    assert(g_gfx_last_count == 1u);
    assert(g_gfx_last_os_flags == 0x40000000u);

    /* Verify libGFXShared gld* handshake contract (23G90). */
    gldInitializeLibrary(&svc, &flag, 1u, NULL, NULL, 0x40000000u);
    int gld_maj = 0, gld_min = 0, gld_patch = 0, gld_drv = 0;
    assert(gldGetVersion(&gld_maj, &gld_min, &gld_patch, &gld_drv) != 0);
    assert(gld_maj == 4 && gld_min == 1 && gld_patch == 16);
    assert((gld_drv & 0xffff00ffu) == 0u);
    assert(((uint32_t)gld_drv | 0x20000u) == IOSWINE_GLD_DRIVER_ID);
    assert((((uint32_t)gld_drv | 0x20000u) | (1u << 24)) == IOSWINE_GLD_RENDERER_ID);

    void *dev = NULL;
    uint8_t caps[64];
    assert(gldCreateDevice(&dev, 1u, caps) == 0 && dev != NULL);
    GLIRendererInfo ri;
    assert(gldPopulateRendererInfo(dev, &ri) == 0);
    assert(ri.renderer_id == IOSWINE_GLD_RENDERER_ID && ri.os_support == IOSWINE_GLI_OS_SUPPORT_ES3);
    assert(strcmp(gldGetDeviceString(dev, 0), "IOSwine GLES 2.0 Step0") == 0);

    void *sg = NULL;
    assert(gldCreateShareGroup(dev, &sg, 4u) == 0 && sg != NULL);

    /* Verify gliGetVersion returns non-zero (checked by 23G90 _eagl_init). */
    int maj = 0, min = 0, feat = 0;
    assert(gliGetVersion(&maj, &min, &feat) != 0);
    assert(maj == 2 && min == 3 && feat == 0x20000);

    /* Verify pixel format & 23G90 EAGLSharegroup API mask checks (ES2 + ES3). */
    GLIPixelFormat *pf = NULL;
    assert(gliChoosePixelFormat(NULL, NULL) != 0);
    assert(gliChoosePixelFormat(&pf, NULL) == 0 && pf != NULL);
    assert(pf->next == NULL);
    assert(pf->renderer_id == IOSWINE_GLD_RENDERER_ID);
    assert(pf->os_support == IOSWINE_GLI_OS_SUPPORT_ES3);
    assert((pf->os_support & 0x100u) != 0u);                  /* ES 1/2 required bit 8 */
    assert((pf->os_support & 0x20000u) != 0u);                /* ES 3 required bit 17 */
    assert((pf->os_support | 0xffffffffu) == 0xffffffffu);    /* API 2 passes */
    assert((pf->os_support | 0xfffdffffu) == 0xffffffffu);    /* API 3 passes (086 ES3) */

    GLIRendererInfo *info = NULL;
    assert(gliQueryRendererInfo(&info, 1u) == 0 && info != NULL);
    assert(info->renderer_id == IOSWINE_GLD_RENDERER_ID);
    assert(info->os_support == IOSWINE_GLI_OS_SUPPORT_ES3);
    assert(gliDestroyRendererInfo(info) == 0);

    /* Create context + shared context and check both dispatch tables. */
    GLIFunctionDispatch front, back;
    memset(&front, 0, sizeof(front));
    memset(&back, 0, sizeof(back));
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(NULL, pf, sg, &front, &back, 0x20u) != 0);
    assert(gliCreateContextWithShared(&ctx, pf, sg, &front, &back, 0x20u) == 0 && ctx != NULL);
    assert(ctx->magic == IOSWINE_GL_CTX_MAGIC && ctx->shared_state == sg && ctx->remote == 0);
    for (uint32_t i = 0; i < IOSWINE_GLI_DISPATCH_COUNT; i++) {
        assert(front.slots[i] != NULL);
        assert(back.slots[i] != NULL);
    }

    fn_get_string p_get_string = (fn_get_string)front.slots[GLI_SLOT_GET_STRING];
    fn_get_error p_get_error = (fn_get_error)front.slots[GLI_SLOT_GET_ERROR];
    fn_clear_color p_clear_color = (fn_clear_color)front.slots[GLI_SLOT_CLEAR_COLOR];
    fn_clear p_clear = (fn_clear)front.slots[GLI_SLOT_CLEAR];
    fn_viewport p_viewport = (fn_viewport)front.slots[GLI_SLOT_VIEWPORT];
    fn_get_intv p_get_intv = (fn_get_intv)front.slots[GLI_SLOT_GET_INTEGERV];
    fn_gen_ids p_gen_fb = (fn_gen_ids)front.slots[GLI_SLOT_GEN_FRAMEBUFFERS];
    fn_bind_id p_bind_fb = (fn_bind_id)front.slots[GLI_SLOT_BIND_FRAMEBUFFER];
    fn_check_fb p_check_fb = (fn_check_fb)front.slots[GLI_SLOT_CHECK_FRAMEBUFFER_STATUS];
    fn_gen_ids p_gen_rb = (fn_gen_ids)front.slots[GLI_SLOT_GEN_RENDERBUFFERS];
    fn_bind_id p_bind_rb = (fn_bind_id)front.slots[GLI_SLOT_BIND_RENDERBUFFER];
    fn_rb_storage p_rb_storage = (fn_rb_storage)front.slots[GLI_SLOT_RENDERBUFFER_STORAGE];
    fn_rb_param p_rb_param = (fn_rb_param)front.slots[GLI_SLOT_GET_RENDERBUFFER_PARAMETERIV];
    fn_create_shader p_create_shader = (fn_create_shader)front.slots[GLI_SLOT_CREATE_SHADER];
    fn_get_iv p_get_shaderiv = (fn_get_iv)front.slots[GLI_SLOT_GET_SHADERIV];
    fn_create_program p_create_program = (fn_create_program)front.slots[GLI_SLOT_CREATE_PROGRAM];
    fn_get_iv p_get_programiv = (fn_get_iv)front.slots[GLI_SLOT_GET_PROGRAMIV];
    fn_get_loc p_get_uniform = (fn_get_loc)front.slots[GLI_SLOT_GET_UNIFORM_LOCATION];
    fn_get_loc p_get_attrib = (fn_get_loc)front.slots[GLI_SLOT_GET_ATTRIB_LOCATION];
    fn_read_pixels p_read_pixels = (fn_read_pixels)front.slots[GLI_SLOT_READ_PIXELS];

    assert(strcmp((const char *)p_get_string(ctx, IOSWINE_GL_VERSION), "OpenGL ES 2.0 IOSwine") == 0);
    assert(strcmp((const char *)p_get_string(ctx, IOSWINE_GL_SHADING_LANGUAGE_VERSION),
                  "OpenGL ES GLSL ES 1.00") == 0);
    assert(strcmp((const char *)p_get_string(ctx, IOSWINE_GL_VENDOR), "IOSwine") == 0);
    assert(strcmp((const char *)p_get_string(ctx, IOSWINE_GL_EXTENSIONS), "") == 0);
    assert(p_get_error(ctx) == IOSWINE_GL_NO_ERROR);

    /* Invalid enum sets error once, then clears. */
    assert(p_get_string(ctx, 0xdeadbeefu) == NULL);
    assert(p_get_error(ctx) == IOSWINE_GL_INVALID_ENUM);
    assert(p_get_error(ctx) == IOSWINE_GL_NO_ERROR);

    p_clear_color(ctx, 0.1f, 0.2f, 0.3f, 1.0f);
    p_clear(ctx, 0x4000u);
    p_viewport(ctx, 4, 8, 320, 240);
    GLint vp[4] = {0};
    p_get_intv(ctx, IOSWINE_GL_VIEWPORT, vp);
    assert(vp[0] == 4 && vp[1] == 8 && vp[2] == 320 && vp[3] == 240);

    GLuint fbo = 0, rbo = 0;
    p_gen_fb(ctx, 1, &fbo);
    p_bind_fb(ctx, IOSWINE_GL_FRAMEBUFFER, fbo);
    assert(fbo == 1u);
    GLint bound_fb = 0;
    p_get_intv(ctx, IOSWINE_GL_FRAMEBUFFER_BINDING, &bound_fb);
    assert(bound_fb == 1);
    assert(p_check_fb(ctx, IOSWINE_GL_FRAMEBUFFER) == IOSWINE_GL_FRAMEBUFFER_COMPLETE);

    p_gen_rb(ctx, 1, &rbo);
    p_bind_rb(ctx, IOSWINE_GL_RENDERBUFFER, rbo);
    p_rb_storage(ctx, IOSWINE_GL_RENDERBUFFER, IOSWINE_GL_RGBA8, 128, 96);
    GLint rbw = 0, rbh = 0;
    p_rb_param(ctx, IOSWINE_GL_RENDERBUFFER, IOSWINE_GL_RENDERBUFFER_WIDTH, &rbw);
    p_rb_param(ctx, IOSWINE_GL_RENDERBUFFER, IOSWINE_GL_RENDERBUFFER_HEIGHT, &rbh);
    assert(rbw == 128 && rbh == 96);

    /* Step 0 stub advertises no extensions: unsupported depth24 / MSAA / resolve report GL errors. */
    typedef void (*fn_rb_msaa_stub)(GLIContext, GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    fn_rb_msaa_stub p_rb_msaa_stub =
        (fn_rb_msaa_stub)front.slots[GLI_SLOT_RENDERBUFFER_STORAGE_MULTISAMPLE_APPLE];
    fn_void p_res_msaa_stub =
        (fn_void)front.slots[GLI_SLOT_RESOLVE_MULTISAMPLE_FRAMEBUFFER_APPLE];
    p_rb_storage(ctx, IOSWINE_GL_RENDERBUFFER, IOSWINE_GL_DEPTH_COMPONENT24_OES, 64, 64);
    assert(p_get_error(ctx) == IOSWINE_GL_INVALID_ENUM);
    p_rb_msaa_stub(ctx, IOSWINE_GL_RENDERBUFFER, 4, IOSWINE_GL_RGBA8, 64, 64);
    assert(p_get_error(ctx) == IOSWINE_GL_INVALID_VALUE);
    p_res_msaa_stub(ctx);
    assert(p_get_error(ctx) == IOSWINE_GL_INVALID_OPERATION);

    GLuint sh = p_create_shader(ctx, 0x8B31u);
    GLint status = 0;
    p_get_shaderiv(ctx, sh, IOSWINE_GL_COMPILE_STATUS, &status);
    assert(sh == 1u && status == 1);
    GLuint prog = p_create_program(ctx);
    status = 0;
    p_get_programiv(ctx, prog, IOSWINE_GL_LINK_STATUS, &status);
    assert(prog == 1u && status == 1);
    assert(p_get_uniform(ctx, prog, "u_tex") >= 0);
    assert(p_get_attrib(ctx, prog, "a_pos") >= 0);

    uint8_t px[16];
    memset(px, 0xaa, sizeof(px));
    p_read_pixels(ctx, 0, 0, 2, 2, 0x1908u, 0x1401u, px);
    for (size_t i = 0; i < sizeof(px); i++) assert(px[i] == 0);

    /* Unimplemented slot safely hits no-op without faulting. */
    uint64_t before = ctx->gl_call_count;
    ((void (*)(GLIContext))front.slots[0])(ctx);
    assert(ctx->gl_call_count == before + 1);

    /* Integer params, view binding, and presentation. */
    int mt = 1, mt_out = 0;
    assert(gliSetInteger(ctx, 313, &mt) == 0);
    assert(gliGetInteger(ctx, 313, &mt_out) == 0 && mt_out == 1);
    int fake_win = 42;
    assert(gliBindViewES(NULL, &fake_win, 0, IOSWINE_GL_RGBA8) == 0);
    assert(gliBindViewES(ctx, &fake_win, 0, IOSWINE_GL_RGBA8) == 1);
    assert(ctx->bound_window == &fake_win);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1 && ctx->present_count == 1u);
    assert(gliBindViewES(ctx, NULL, 0, 0) == 1 && ctx->bound_window == NULL);

    /* Shared context via gliCreateContext inherits shared_state. */
    GLIContext ctx2 = NULL;
    assert(gliCreateContext(&ctx2, pf, ctx, NULL, NULL, 0x20u) == 0 && ctx2 != NULL);
    assert(ctx2->shared_state == sg);
    assert(gliDestroyContext(ctx2) == 0);
    assert(gliDestroyContext(ctx) == 0);
    assert(gliDestroyPixelFormat(pf) == 0);
    assert(gldDestroyShareGroup(sg) == 0);
    assert(gldDestroyDevice(dev) == 0);
    gldTerminateLibrary();
    gliTerminateLibrary();
    assert(g_gfx_release_calls == 1);
}

static void test_trace_logging(void) {
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    int fds[2];
    assert(pipe(fds) == 0);
    int saved_err = dup(2);
    assert(saved_err >= 0);
    assert(dup2(fds[1], 2) == 2);
    close(fds[1]);

    ioswine_gles_set_trace(1);
    assert(ioswine_gles_trace_enabled() == 1);

    GLIFunctionDispatch disp;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &disp, NULL, 0x20u) == 0);
    (void)((fn_get_string)disp.slots[GLI_SLOT_GET_STRING])(ctx, IOSWINE_GL_VERSION);
    ((fn_clear)disp.slots[GLI_SLOT_CLEAR])(ctx, 0x4000u);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1);
    assert(gliDestroyContext(ctx) == 0);
    ioswine_gles_set_trace(0);

    assert(dup2(saved_err, 2) == 2);
    close(saved_err);

    char buf[2048];
    ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
    close(fds[0]);
    assert(n > 0);
    buf[n] = '\0';
    assert(strstr(buf, "[ioswine-gles] gliCreateContextWithShared") != NULL);
    assert(strstr(buf, "[ioswine-gles] glGetString(0x1f02)") != NULL);
    assert(strstr(buf, "[ioswine-gles] glClear(0x4000)") != NULL);
    assert(strstr(buf, "[ioswine-gles] gliPresentViewES") != NULL);
}

/* ================================================================== */
/* Step 2 live gles-helper E2E tests                                  */
/* ================================================================== */

static void sleep_ms(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static int probe_socket_ready(const char *sock_path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) return 0;
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    int ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    close(fd);
    return ok;
}

static pid_t spawn_helper(const char *helper_bin, const char *sock_path) {
    (void)unlink(sock_path);
#ifdef __linux__
    pid_t parent = getpid();
#endif
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
#ifdef __linux__
        /* Don't keep the suite's output pipe open after an assertion or timeout.
         * The parent may have already exited between fork and prctl. */
        if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) < 0 || getppid() != parent)
            _exit(1);
#endif
        execl(helper_bin, helper_bin, "--serve", sock_path, "--quiet", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 200; i++) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        assert(w == 0);
        if (probe_socket_ready(sock_path)) return pid;
        sleep_ms(25);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    fprintf(stderr, "FAIL: helper did not start on %s\n", sock_path);
    abort();
}

static void stop_helper(pid_t pid, const char *sock_path) {
    if (pid > 0) {
        kill(pid, SIGTERM);
        int st = 0;
        waitpid(pid, &st, 0);
    }
    if (sock_path) (void)unlink(sock_path);
}

static uint8_t clamp_u8_d(double v) {
    if (v <= 0.0) return 0;
    if (v >= 255.0) return 255;
    return (uint8_t)floor(v + 0.5);
}

static void bt709_ref_rgb(uint8_t y_byte, uint8_t u_byte, uint8_t v_byte,
                          uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    /* Limited-range BT.709 (identical to libmpv/FFmpeg video BT.709 conversion):
     *   Y' = (Y - 16/255) * 1.16438356
     *   U' = U - 128/255
     *   V' = V - 128/255
     *   R = Y' + 1.79274107 * V'
     *   G = Y' - 0.21324861 * U' - 0.53290933 * V'
     *   B = Y' + 2.11240179 * U'
     */
    double y = ((double)y_byte / 255.0 - 16.0 / 255.0) * 1.16438356;
    double u = (double)u_byte / 255.0 - 128.0 / 255.0;
    double v = (double)v_byte / 255.0 - 128.0 / 255.0;
    *out_r = clamp_u8_d((y + 1.79274107 * v) * 255.0);
    *out_g = clamp_u8_d((y - 0.21324861 * u - 0.53290933 * v) * 255.0);
    *out_b = clamp_u8_d((y + 2.11240179 * u) * 255.0);
}

static void make_abs_sock_path(char *dst, size_t cap, const char *dir, const char *tag) {
    char cwd[1024];
    int n;
    if (dir && dir[0] == '/') {
        n = snprintf(dst, cap, "%s/%s-%d.sock", dir, tag, (int)getpid());
    } else {
        assert(getcwd(cwd, sizeof(cwd)) != NULL);
        n = snprintf(dst, cap, "%s/%s/%s-%d.sock", cwd, dir ? dir : ".", tag, (int)getpid());
    }
    if (n <= 0 || (size_t)n >= cap) {
        n = snprintf(dst, cap, "/tmp/opencode/%s-%d.sock", tag, (int)getpid());
    }
    assert(n > 0 && (size_t)n < cap && dst[0] == '/');
}

static void test_helper_unreachable(const char *tmp_dir) {
    char bad_sock[104];
    make_abs_sock_path(bad_sock, sizeof(bad_sock), tmp_dir, "gu");
    (void)unlink(bad_sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", bad_sock, 1) == 0);

    GLIFunctionDispatch disp;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &disp, NULL, 0x20u) != 0);
    assert(ctx == NULL);

    IOSwineGlesClientStats stats;
    ioswine_gles_client_get_stats(&stats);
    assert(stats.connected == 0 && stats.active_contexts == 0);
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
}

static void test_helper_triangle_and_client_arrays(const char *helper_bin, const char *tmp_dir) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "gt");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    GLIFunctionDispatch d;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &d, NULL, 0x20u) == 0 && ctx != NULL);
    assert(ctx->remote == 1 && ctx->helper_ctx_id != 0);

    fn_get_string   p_get_string    = (fn_get_string)d.slots[GLI_SLOT_GET_STRING];
    fn_get_error    p_get_error     = (fn_get_error)d.slots[GLI_SLOT_GET_ERROR];
    fn_get_intv     p_get_intv      = (fn_get_intv)d.slots[GLI_SLOT_GET_INTEGERV];
    fn_clear_color  p_clear_color   = (fn_clear_color)d.slots[GLI_SLOT_CLEAR_COLOR];
    fn_clear        p_clear         = (fn_clear)d.slots[GLI_SLOT_CLEAR];
    fn_viewport     p_viewport      = (fn_viewport)d.slots[GLI_SLOT_VIEWPORT];
    fn_scissor      p_scissor       = (fn_scissor)d.slots[GLI_SLOT_SCISSOR];
    fn_cap          p_enable        = (fn_cap)d.slots[GLI_SLOT_ENABLE];
    fn_cap          p_disable       = (fn_cap)d.slots[GLI_SLOT_DISABLE];
    fn_gen_ids      p_gen_fb        = (fn_gen_ids)d.slots[GLI_SLOT_GEN_FRAMEBUFFERS];
    fn_del_ids      p_del_fb        = (fn_del_ids)d.slots[GLI_SLOT_DELETE_FRAMEBUFFERS];
    fn_bind_id      p_bind_fb       = (fn_bind_id)d.slots[GLI_SLOT_BIND_FRAMEBUFFER];
    fn_check_fb     p_check_fb      = (fn_check_fb)d.slots[GLI_SLOT_CHECK_FRAMEBUFFER_STATUS];
    fn_fb_rbo       p_fb_rbo        = (fn_fb_rbo)d.slots[GLI_SLOT_FRAMEBUFFER_RENDERBUFFER];
    fn_gen_ids      p_gen_rb        = (fn_gen_ids)d.slots[GLI_SLOT_GEN_RENDERBUFFERS];
    fn_del_ids      p_del_rb        = (fn_del_ids)d.slots[GLI_SLOT_DELETE_RENDERBUFFERS];
    fn_bind_id      p_bind_rb       = (fn_bind_id)d.slots[GLI_SLOT_BIND_RENDERBUFFER];
    fn_rb_param     p_rb_param      = (fn_rb_param)d.slots[GLI_SLOT_GET_RENDERBUFFER_PARAMETERIV];
    fn_create_shader p_create_sh    = (fn_create_shader)d.slots[GLI_SLOT_CREATE_SHADER];
    fn_shader_source p_shader_src   = (fn_shader_source)d.slots[GLI_SLOT_SHADER_SOURCE];
    fn_u32_obj      p_compile_sh    = (fn_u32_obj)d.slots[GLI_SLOT_COMPILE_SHADER];
    fn_get_iv       p_get_shiv      = (fn_get_iv)d.slots[GLI_SLOT_GET_SHADERIV];
    fn_create_program p_create_prog = (fn_create_program)d.slots[GLI_SLOT_CREATE_PROGRAM];
    fn_prog_shader  p_attach_sh     = (fn_prog_shader)d.slots[GLI_SLOT_ATTACH_SHADER];
    fn_bind_attrib  p_bind_attr     = (fn_bind_attrib)d.slots[GLI_SLOT_BIND_ATTRIB_LOCATION];
    fn_u32_obj      p_link_prog     = (fn_u32_obj)d.slots[GLI_SLOT_LINK_PROGRAM];
    fn_get_iv       p_get_progiv    = (fn_get_iv)d.slots[GLI_SLOT_GET_PROGRAMIV];
    fn_u32_obj      p_use_prog      = (fn_u32_obj)d.slots[GLI_SLOT_USE_PROGRAM];
    fn_u32_obj      p_del_obj       = (fn_u32_obj)d.slots[GLI_SLOT_DELETE_OBJECT_ARB];
    fn_gen_ids      p_gen_buf       = (fn_gen_ids)d.slots[GLI_SLOT_GEN_BUFFERS];
    fn_del_ids      p_del_buf       = (fn_del_ids)d.slots[GLI_SLOT_DELETE_BUFFERS];
    fn_bind_id      p_bind_buf      = (fn_bind_id)d.slots[GLI_SLOT_BIND_BUFFER];
    fn_buffer_data  p_buf_data      = (fn_buffer_data)d.slots[GLI_SLOT_BUFFER_DATA];
    fn_u32_obj      p_en_attr       = (fn_u32_obj)d.slots[GLI_SLOT_ENABLE_VERTEX_ATTRIB_ARRAY];
    fn_u32_obj      p_dis_attr      = (fn_u32_obj)d.slots[GLI_SLOT_DISABLE_VERTEX_ATTRIB_ARRAY];
    fn_attrib_ptr   p_attr_ptr      = (fn_attrib_ptr)d.slots[GLI_SLOT_VERTEX_ATTRIB_POINTER];
    fn_draw_arrays  p_draw_arrays   = (fn_draw_arrays)d.slots[GLI_SLOT_DRAW_ARRAYS];
    fn_draw_elements p_draw_elems   = (fn_draw_elements)d.slots[GLI_SLOT_DRAW_ELEMENTS];
    fn_read_pixels  p_read_pixels   = (fn_read_pixels)d.slots[GLI_SLOT_READ_PIXELS];

    /* Verify ES 2.0 profile strings & capabilities. */
    assert(strcmp((const char *)p_get_string(ctx, IOSWINE_GL_VERSION), "OpenGL ES 2.0 IOSwine") == 0);
    assert(strcmp((const char *)p_get_string(ctx, IOSWINE_GL_SHADING_LANGUAGE_VERSION),
                  "OpenGL ES GLSL ES 1.00") == 0);
    const char *rend = (const char *)p_get_string(ctx, IOSWINE_GL_RENDERER);
    assert(rend && strstr(rend, "IOSwine GLES 2.0 (") != NULL);
    const char *exts = (const char *)p_get_string(ctx, IOSWINE_GL_EXTENSIONS);
    assert(exts && strstr(exts, "GL_OES_rgb8_rgba8") != NULL);
    assert(strstr(exts, "GL_EXT_unpack_subimage") == NULL);

    GLint max_tex = 0, maj_v = 0, min_v = 0;
    p_get_intv(ctx, IOSWINE_GL_MAX_TEXTURE_SIZE, &max_tex);
    p_get_intv(ctx, IOSWINE_GL_MAJOR_VERSION, &maj_v);
    p_get_intv(ctx, IOSWINE_GL_MINOR_VERSION, &min_v);
    assert(max_tex >= 64 && maj_v == 2 && min_v == 0);

    /* Attach mock IOSurface with 64-byte padded stride (320 > 64*4 = 256). */
    const uint32_t W = 64, H = 64, STRIDE = 320;
    uint8_t *surf_mem = (uint8_t *)malloc((size_t)H * STRIDE);
    assert(surf_mem != NULL);
    memset(surf_mem, 0xEE, (size_t)H * STRIDE);
    IOSwineHostSurface hs = {
        .magic         = IOSWINE_HOST_SURFACE_MAGIC,
        .width         = W,
        .height        = H,
        .bytes_per_row = STRIDE,
        .seed          = 0,
        .pixels        = surf_mem,
    };

    GLuint fbo = 0, rbo = 0;
    p_gen_fb(ctx, 1, &fbo);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo);
    p_gen_rb(ctx, 1, &rbo);
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo);
    assert(gliBindViewES(ctx, &hs, 0, IOSWINE_GL_RGBA8) == 1);
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    GLint rbw = 0, rbh = 0;
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &rbw);
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &rbh);
    assert(rbw == (GLint)W && rbh == (GLint)H);

    /* Compile multi-chunk GLSL ES 1.00 RGB triangle shaders. */
    const char *vs_parts[2] = {
        "attribute vec2 a_pos; attribute vec3 a_col;\n",
        "varying vec3 v_col; void main(){ v_col=a_col; gl_Position=vec4(a_pos,0.0,1.0); }\n"
    };
    GLint vs_lens[2] = { (GLint)strlen(vs_parts[0]), -1 };
    const char *fs_src =
        "precision mediump float; varying vec3 v_col;\n"
        "void main(){ gl_FragColor = vec4(v_col, 1.0); }\n";

    GLuint vs = p_create_sh(ctx, GL_VERTEX_SHADER);
    GLuint fs = p_create_sh(ctx, GL_FRAGMENT_SHADER);
    p_shader_src(ctx, vs, 2, vs_parts, vs_lens);
    p_compile_sh(ctx, vs);
    p_shader_src(ctx, fs, 1, &fs_src, NULL);
    p_compile_sh(ctx, fs);
    GLint ok = 0;
    p_get_shiv(ctx, vs, GL_COMPILE_STATUS, &ok); assert(ok == 1);
    p_get_shiv(ctx, fs, GL_COMPILE_STATUS, &ok); assert(ok == 1);

    GLuint prog = p_create_prog(ctx);
    p_attach_sh(ctx, prog, vs);
    p_attach_sh(ctx, prog, fs);
    p_bind_attr(ctx, prog, 0, "a_pos");
    p_bind_attr(ctx, prog, 1, "a_col");
    p_link_prog(ctx, prog);
    p_get_progiv(ctx, prog, GL_LINK_STATUS, &ok); assert(ok == 1);

    static const GLfloat tri[15] = {
        -0.80f, -0.75f,  1.0f, 0.0f, 0.0f,
         0.80f, -0.75f,  0.0f, 1.0f, 0.0f,
         0.00f,  0.85f,  0.0f, 0.0f, 1.0f,
    };
    GLuint vbo = 0;
    p_gen_buf(ctx, 1, &vbo);

    /* Verify batching: 11 state/upload/draw calls queue with ZERO premature flushes. */
    ioswine_gles_client_reset_stats();
    p_bind_buf(ctx, GL_ARRAY_BUFFER, vbo);
    p_buf_data(ctx, GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(tri), tri, GL_STATIC_DRAW);
    p_viewport(ctx, 0, 0, (GLsizei)W, (GLsizei)H);
    p_clear_color(ctx, 32.0f / 255.0f, 64.0f / 255.0f, 128.0f / 255.0f, 1.0f);
    p_clear(ctx, GL_COLOR_BUFFER_BIT);
    p_use_prog(ctx, prog);
    p_en_attr(ctx, 0);
    p_en_attr(ctx, 1);
    p_attr_ptr(ctx, 0, 2, GL_FLOAT, 0, 5 * (GLsizei)sizeof(GLfloat), (const void *)0);
    p_attr_ptr(ctx, 1, 3, GL_FLOAT, 0, 5 * (GLsizei)sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));
    p_draw_arrays(ctx, GL_TRIANGLES, 0, 3);

    IOSwineGlesClientStats st_before;
    ioswine_gles_client_get_stats(&st_before);
    assert(st_before.batch_flushes == 0 && st_before.batched_cmds >= 11);

    /* Read back via glReadPixels (bottom-up RGBA) and present to host_surf (top-down BGRA). */
    uint8_t rgba[64 * 64 * 4];
    memset(rgba, 0xcd, sizeof(rgba));
    p_read_pixels(ctx, 0, 0, (GLsizei)W, (GLsizei)H, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

    IOSwineGlesClientStats st_after;
    ioswine_gles_client_get_stats(&st_after);
    assert(st_after.batch_flushes == 1);

    assert(gliPresentViewES(ctx, 0, 0.0) == 1);
    assert(hs.seed == 1u);
    assert(p_get_error(ctx) == GL_NO_ERROR);

    /* Verify RGB apex colors + background in RGBA readback. */
    const uint8_t *bg  = rgba + (61 * W + 2) * 4;
    const uint8_t *top = rgba + (54 * W + 32) * 4;
    const uint8_t *bl  = rgba + (12 * W + 14) * 4;
    const uint8_t *br  = rgba + (12 * W + 50) * 4;
    assert(abs((int)bg[0] - 32) <= 2 && abs((int)bg[1] - 64) <= 2 && abs((int)bg[2] - 128) <= 2 && bg[3] == 255);
    assert(top[2] > 180 && top[0] < 60 && top[1] < 60 && top[3] == 255);
    assert(bl[0] > 180 && bl[1] < 60 && bl[2] < 60 && bl[3] == 255);
    assert(br[1] > 180 && br[0] < 60 && br[2] < 60 && br[3] == 255);

    /* Verify 100% of 4096 IOSurface BGRA8 pixels match flipped RGBA + stride padding untouched. */
    for (uint32_t y = 0; y < H; y++) {
        const uint8_t *srow = surf_mem + (size_t)y * STRIDE;
        const uint8_t *grow = rgba + (size_t)(H - 1u - y) * W * 4u;
        for (uint32_t x = 0; x < W; x++) {
            assert(srow[x * 4 + 0] == grow[x * 4 + 2]);
            assert(srow[x * 4 + 1] == grow[x * 4 + 1]);
            assert(srow[x * 4 + 2] == grow[x * 4 + 0]);
            assert(srow[x * 4 + 3] == grow[x * 4 + 3]);
        }
        for (uint32_t pad = W * 4u; pad < STRIDE; pad++) {
            assert(srow[pad] == 0xEE);
        }
    }

    /* Exercise client-side vertex array + client-side index array fallback (bound VBO/EBO == 0)
     * with scissor drawing a solid yellow box in bottom-left [0..16, 0..16]. */
    static const GLfloat quad_client[20] = {
        -1.0f, -1.0f,  1.0f, 1.0f, 0.0f,
         1.0f, -1.0f,  1.0f, 1.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f,  1.0f, 1.0f, 0.0f,
    };
    static const uint16_t quad_idx[6] = { 0, 1, 2, 0, 2, 3 };
    p_bind_buf(ctx, GL_ARRAY_BUFFER, 0);
    p_bind_buf(ctx, GL_ELEMENT_ARRAY_BUFFER, 0);
    p_attr_ptr(ctx, 0, 2, GL_FLOAT, 0, 5 * (GLsizei)sizeof(GLfloat), quad_client);
    p_attr_ptr(ctx, 1, 3, GL_FLOAT, 0, 5 * (GLsizei)sizeof(GLfloat), quad_client + 2);
    p_enable(ctx, GL_SCISSOR_TEST);
    p_scissor(ctx, 0, 0, 16, 16);
    p_draw_elems(ctx, GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, quad_idx);
    p_disable(ctx, GL_SCISSOR_TEST);
    p_dis_attr(ctx, 1);
    p_dis_attr(ctx, 0);

    assert(gliPresentViewES(ctx, 0, 0.0) == 1);
    assert(hs.seed == 2u);
    assert(p_get_error(ctx) == GL_NO_ERROR);
    /* GL bottom-left (4, 4) -> top-down row (63 - 4) = 59, col 4 -> BGRA yellow [0, 255, 255, 255]. */
    const uint8_t *yel = surf_mem + (size_t)59 * STRIDE + 4 * 4;
    assert(yel[0] == 0 && yel[1] == 255 && yel[2] == 255 && yel[3] == 255);

    /* Verify gliPresentViewES still reads view_fbo even if guest bound FBO 0 before present. */
    p_bind_fb(ctx, GL_FRAMEBUFFER, 0);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1);
    assert(hs.seed == 3u);
    assert(yel[0] == 0 && yel[1] == 255 && yel[2] == 255 && yel[3] == 255);

    /* Verify drawable resize on the SAME bound RBO/FBO without re-attaching FBO. */
    const uint32_t RW = 32, RH = 24, RSTRIDE = 192;
    uint8_t *rsurf_mem = (uint8_t *)malloc((size_t)RH * RSTRIDE);
    assert(rsurf_mem != NULL);
    memset(rsurf_mem, 0xCC, (size_t)RH * RSTRIDE);
    IOSwineHostSurface rhs = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = RW, .height = RH,
        .bytes_per_row = RSTRIDE, .seed = 0, .pixels = rsurf_mem,
    };
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo);
    assert(gliBindViewES(ctx, &rhs, 0, IOSWINE_GL_RGBA8) == 1);
    assert(ctx->view_fbo == fbo);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &rbw);
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &rbh);
    assert(rbw == (GLint)RW && rbh == (GLint)RH);
    p_viewport(ctx, 0, 0, (GLsizei)RW, (GLsizei)RH);
    p_clear_color(ctx, 0.0f, 1.0f, 1.0f, 1.0f); /* Cyan -> BGRA [255, 255, 0, 255] */
    p_clear(ctx, GL_COLOR_BUFFER_BIT);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1 && rhs.seed == 1u);
    assert(rsurf_mem[0] == 255 && rsurf_mem[1] == 255 && rsurf_mem[2] == 0 && rsurf_mem[3] == 255);
    assert(rsurf_mem[RW * 4u] == 0xCC);
    free(rsurf_mem);

    assert(gliBindViewES(ctx, NULL, 0, 0) == 1);
    p_del_buf(ctx, 1, &vbo);
    p_del_obj(ctx, prog);
    p_del_obj(ctx, vs);
    p_del_obj(ctx, fs);
    p_del_rb(ctx, 1, &rbo);
    p_del_fb(ctx, 1, &fbo);
    assert(p_get_error(ctx) == GL_NO_ERROR);

    assert(gliDestroyContext(ctx) == 0);
    free(surf_mem);
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    stop_helper(hpid, sock);
}

void test_video_present(GLIContext ctx, const GLIFunctionDispatch *d, GLuint fbo, GLuint rbo,
                        IOSwineHostSurface *surface);

static void test_helper_yuv420p_and_extensions(const char *helper_bin, const char *tmp_dir, int biplanar) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "gy");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    GLIFunctionDispatch d;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &d, NULL, 0x20u) == 0 && ctx != NULL);

    fn_get_string    p_get_string  = (fn_get_string)d.slots[GLI_SLOT_GET_STRING];
    fn_get_error     p_get_error   = (fn_get_error)d.slots[GLI_SLOT_GET_ERROR];
    fn_viewport      p_viewport    = (fn_viewport)d.slots[GLI_SLOT_VIEWPORT];
    fn_pixel_storei  p_pstore      = (fn_pixel_storei)d.slots[GLI_SLOT_PIXEL_STOREI];
    fn_gen_ids       p_gen_fb      = (fn_gen_ids)d.slots[GLI_SLOT_GEN_FRAMEBUFFERS];
    fn_bind_id       p_bind_fb     = (fn_bind_id)d.slots[GLI_SLOT_BIND_FRAMEBUFFER];
    fn_fb_rbo        p_fb_rbo      = (fn_fb_rbo)d.slots[GLI_SLOT_FRAMEBUFFER_RENDERBUFFER];
    fn_gen_ids       p_gen_rb      = (fn_gen_ids)d.slots[GLI_SLOT_GEN_RENDERBUFFERS];
    fn_bind_id       p_bind_rb     = (fn_bind_id)d.slots[GLI_SLOT_BIND_RENDERBUFFER];
    fn_check_fb      p_check_fb    = (fn_check_fb)d.slots[GLI_SLOT_CHECK_FRAMEBUFFER_STATUS];
    fn_gen_ids       p_gen_tex     = (fn_gen_ids)d.slots[GLI_SLOT_GEN_TEXTURES];
    fn_del_ids       p_del_tex     = (fn_del_ids)d.slots[GLI_SLOT_DELETE_TEXTURES];
    fn_bind_id       p_bind_tex    = (fn_bind_id)d.slots[GLI_SLOT_BIND_TEXTURE];
    fn_active_tex    p_active_tex  = (fn_active_tex)d.slots[GLI_SLOT_ACTIVE_TEXTURE];
    fn_tex_parami    p_tex_pi      = (fn_tex_parami)d.slots[GLI_SLOT_TEX_PARAMETERI];
    fn_tex_image_2d  p_tex_img     = (fn_tex_image_2d)d.slots[GLI_SLOT_TEX_IMAGE_2D];
    fn_tex_sub_2d    p_tex_sub     = (fn_tex_sub_2d)d.slots[GLI_SLOT_TEX_SUB_IMAGE_2D];
    fn_create_shader p_create_sh   = (fn_create_shader)d.slots[GLI_SLOT_CREATE_SHADER];
    fn_shader_source p_shader_src  = (fn_shader_source)d.slots[GLI_SLOT_SHADER_SOURCE];
    fn_u32_obj       p_compile_sh  = (fn_u32_obj)d.slots[GLI_SLOT_COMPILE_SHADER];
    fn_get_iv        p_get_shiv    = (fn_get_iv)d.slots[GLI_SLOT_GET_SHADERIV];
    fn_create_program p_create_prg = (fn_create_program)d.slots[GLI_SLOT_CREATE_PROGRAM];
    fn_prog_shader   p_attach_sh   = (fn_prog_shader)d.slots[GLI_SLOT_ATTACH_SHADER];
    fn_bind_attrib   p_bind_attr   = (fn_bind_attrib)d.slots[GLI_SLOT_BIND_ATTRIB_LOCATION];
    fn_u32_obj       p_link_prog   = (fn_u32_obj)d.slots[GLI_SLOT_LINK_PROGRAM];
    fn_get_iv        p_get_progiv  = (fn_get_iv)d.slots[GLI_SLOT_GET_PROGRAMIV];
    fn_u32_obj       p_use_prog    = (fn_u32_obj)d.slots[GLI_SLOT_USE_PROGRAM];
    fn_get_loc       p_get_uni     = (fn_get_loc)d.slots[GLI_SLOT_GET_UNIFORM_LOCATION];
    fn_uniform_1i    p_uni1i       = (fn_uniform_1i)d.slots[GLI_SLOT_UNIFORM_1I];
    fn_uniform_3f    p_uni3f       = (fn_uniform_3f)d.slots[GLI_SLOT_UNIFORM_3F];
    fn_uniform_mat3  p_unimat3     = (fn_uniform_mat3)d.slots[GLI_SLOT_UNIFORM_MATRIX_3FV];
    fn_gen_ids       p_gen_buf     = (fn_gen_ids)d.slots[GLI_SLOT_GEN_BUFFERS];
    fn_bind_id       p_bind_buf    = (fn_bind_id)d.slots[GLI_SLOT_BIND_BUFFER];
    fn_buffer_data   p_buf_data    = (fn_buffer_data)d.slots[GLI_SLOT_BUFFER_DATA];
    fn_u32_obj       p_en_attr     = (fn_u32_obj)d.slots[GLI_SLOT_ENABLE_VERTEX_ATTRIB_ARRAY];
    fn_attrib_ptr    p_attr_ptr    = (fn_attrib_ptr)d.slots[GLI_SLOT_VERTEX_ATTRIB_POINTER];
    fn_draw_arrays   p_draw_arrays = (fn_draw_arrays)d.slots[GLI_SLOT_DRAW_ARRAYS];

    const uint32_t W = 64, H = 48, CW = 32, CH = 24;
    const uint32_t STRIDE = W * 4u;
    uint8_t *surf_mem = (uint8_t *)calloc(H, STRIDE);
    assert(surf_mem != NULL);
    IOSwineHostSurface hs = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = W, .height = H,
        .bytes_per_row = STRIDE, .seed = 0, .pixels = surf_mem,
    };

    GLuint fbo = 0, rbo = 0;
    p_gen_fb(ctx, 1, &fbo);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo);
    p_gen_rb(ctx, 1, &rbo);
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo);
    assert(gliBindViewES(ctx, &hs, 0, IOSWINE_GL_RGBA8) == 1);
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    /* GLSL ES 1.00 3-plane YUV420P -> BT.709 RGB shader matching libmpv ra_gl style. */
    const char *vs_src =
        "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv;\n"
        "void main(){ v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
    const char *fs_src =
        "precision highp float;\n"
        "varying vec2 v_uv;\n"
        "uniform sampler2D tex_y; uniform sampler2D tex_u; uniform sampler2D tex_v;\n"
        "uniform mat3 cmatrix; uniform vec3 coffset;\n"
        "void main(){\n"
        "  vec3 yuv = vec3(texture2D(tex_y, v_uv).r,\n"
        "                  texture2D(tex_u, v_uv).r,\n"
        "                  texture2D(tex_v, v_uv).V_CHANNEL);\n"
        "  vec3 rgb = clamp(cmatrix * yuv + coffset, 0.0, 1.0);\n"
        "  gl_FragColor = vec4(rgb, 1.0);\n"
        "}\n";

    GLuint vs = p_create_sh(ctx, GL_VERTEX_SHADER);
    GLuint fs = p_create_sh(ctx, GL_FRAGMENT_SHADER);
    p_shader_src(ctx, vs, 1, &vs_src, NULL); p_compile_sh(ctx, vs);
    const char *fs_parts[] = { biplanar ? "#define V_CHANNEL a\n" : "#define V_CHANNEL r\n", fs_src };
    p_shader_src(ctx, fs, 2, fs_parts, NULL); p_compile_sh(ctx, fs);
    GLint ok = 0;
    p_get_shiv(ctx, vs, GL_COMPILE_STATUS, &ok); assert(ok == 1);
    p_get_shiv(ctx, fs, GL_COMPILE_STATUS, &ok); assert(ok == 1);

    GLuint prog = p_create_prg(ctx);
    p_attach_sh(ctx, prog, vs);
    p_attach_sh(ctx, prog, fs);
    p_bind_attr(ctx, prog, 0, "a_pos");
    p_bind_attr(ctx, prog, 1, "a_uv");
    p_link_prog(ctx, prog);
    p_get_progiv(ctx, prog, GL_LINK_STATUS, &ok); assert(ok == 1);

    GLint loc_y = p_get_uni(ctx, prog, "tex_y");
    GLint loc_u = p_get_uni(ctx, prog, "tex_u");
    GLint loc_v = p_get_uni(ctx, prog, "tex_v");
    GLint loc_m = p_get_uni(ctx, prog, "cmatrix");
    GLint loc_o = p_get_uni(ctx, prog, "coffset");
    assert(loc_y >= 0 && loc_u >= 0 && loc_v >= 0 && loc_m >= 0 && loc_o >= 0);

    /* Fullscreen quad with flip_y=1 (top of video v=0 maps to GL top y=+1,
     * so top-down IOSurface row 0 matches source video row 0!). */
    static const GLfloat quad[16] = {
        -1.0f, -1.0f,  0.0f, 1.0f,
         1.0f, -1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 0.0f,
    };
    GLuint vbo = 0;
    p_gen_buf(ctx, 1, &vbo);
    p_bind_buf(ctx, GL_ARRAY_BUFFER, vbo);
    p_buf_data(ctx, GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(quad), quad, GL_STATIC_DRAW);

    GLuint tex[3] = {0, 0, 0};
    p_gen_tex(ctx, 3, tex);
    assert(tex[0] && tex[1] && tex[2]);

    /* Column-major BT.709 limited-range matrix matching bt709_ref_rgb(). */
    const float kY = 1.16438356f;
    const float mat_bt709[9] = {
        kY,           kY,           kY,           /* col 0 (Y) */
        0.0f,        -0.21324861f,  2.11240179f,  /* col 1 (U) */
        1.79274107f, -0.53290933f,  0.0f,         /* col 2 (V) */
    };
    const float off_r = -kY * (16.0f / 255.0f) - 1.79274107f * (128.0f / 255.0f);
    const float off_g = -kY * (16.0f / 255.0f) + (0.21324861f + 0.53290933f) * (128.0f / 255.0f);
    const float off_b = -kY * (16.0f / 255.0f) - 2.11240179f * (128.0f / 255.0f);

    /* Generate 2x2 color-bar YUV420P planes for Frame 1 & Frame 2. */
    uint8_t y1[64 * 48], u1[32 * 24], v1[32 * 24];
    uint8_t y2[64 * 48], u2[32 * 24], v2[32 * 24];
    for (uint32_t cy = 0; cy < CH; cy++) {
        for (uint32_t cx = 0; cx < CW; cx++) {
            int q = (cy >= CH / 2 ? 2 : 0) + (cx >= CW / 2 ? 1 : 0);
            /* Frame 1: 4 distinct BT.709 video colors */
            static const uint8_t Y1[4] = { 180, 145, 76, 210 };
            static const uint8_t U1[4] = {  44,  54, 240, 128 };
            static const uint8_t V1[4] = { 212,  34,  90, 128 };
            u1[cy * CW + cx] = U1[q];
            v1[cy * CW + cx] = V1[q];
            /* Frame 2: rotated colors */
            int q2 = (q + 1) & 3;
            u2[cy * CW + cx] = U1[q2];
            v2[cy * CW + cx] = V1[q2];
            for (uint32_t dy = 0; dy < 2; dy++) {
                for (uint32_t dx = 0; dx < 2; dx++) {
                    y1[(cy * 2 + dy) * W + (cx * 2 + dx)] = Y1[q];
                    y2[(cy * 2 + dy) * W + (cx * 2 + dx)] = Y1[q2];
                }
            }
        }
    }

    p_pstore(ctx, GL_UNPACK_ALIGNMENT, 1);
    uint8_t uv1[sizeof(u1) * 2], uv2[sizeof(u2) * 2];
    for (size_t i = 0; i < sizeof(u1); i++) {
        uv1[2*i] = u1[i]; uv1[2*i+1] = v1[i];
        uv2[2*i] = u2[i]; uv2[2*i+1] = v2[i];
    }
    const int plane_count = biplanar ? 2 : 3;
    const GLenum formats[] = { GL_LUMINANCE, biplanar ? GL_LUMINANCE_ALPHA : GL_LUMINANCE, GL_LUMINANCE };
    const uint8_t *planes1[3] = { y1, biplanar ? uv1 : u1, v1 };
    const GLsizei pw[3] = { (GLsizei)W, (GLsizei)CW, (GLsizei)CW };
    const GLsizei ph[3] = { (GLsizei)H, (GLsizei)CH, (GLsizei)CH };
    for (int i = 0; i < plane_count; i++) {
        p_active_tex(ctx, GL_TEXTURE0 + (GLenum)i);
        p_bind_tex(ctx, GL_TEXTURE_2D, tex[i]);
        p_tex_pi(ctx, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_tex_pi(ctx, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_tex_pi(ctx, GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_tex_pi(ctx, GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p_tex_img(ctx, GL_TEXTURE_2D, 0, formats[i], pw[i], ph[i], 0,
                  formats[i], GL_UNSIGNED_BYTE, planes1[i]);
    }

    p_viewport(ctx, 0, 0, (GLsizei)W, (GLsizei)H);
    p_use_prog(ctx, prog);
    p_uni1i(ctx, loc_y, 0);
    p_uni1i(ctx, loc_u, 1);
    p_uni1i(ctx, loc_v, biplanar ? 1 : 2);
    p_unimat3(ctx, loc_m, 1, 0, mat_bt709);
    p_uni3f(ctx, loc_o, off_r, off_g, off_b);
    p_en_attr(ctx, 0);
    p_en_attr(ctx, 1);
    p_attr_ptr(ctx, 0, 2, GL_FLOAT, 0, 4 * (GLsizei)sizeof(GLfloat), (const void *)0);
    p_attr_ptr(ctx, 1, 2, GL_FLOAT, 0, 4 * (GLsizei)sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));
    p_draw_arrays(ctx, GL_TRIANGLE_STRIP, 0, 4);

    assert(gliPresentViewES(ctx, 0, 0.0) == 1);
    assert(hs.seed == 1u);
    assert(p_get_error(ctx) == GL_NO_ERROR);

    int max_err1 = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint8_t er = 0, eg = 0, eb = 0;
            bt709_ref_rgb(y1[y * W + x], u1[(y / 2) * CW + (x / 2)], v1[(y / 2) * CW + (x / 2)],
                          &er, &eg, &eb);
            const uint8_t *px = surf_mem + (size_t)y * STRIDE + (size_t)x * 4u;
            int db = abs((int)px[0] - (int)eb);
            int dg = abs((int)px[1] - (int)eg);
            int dr = abs((int)px[2] - (int)er);
            if (db > max_err1) max_err1 = db;
            if (dg > max_err1) max_err1 = dg;
            if (dr > max_err1) max_err1 = dr;
            assert(px[3] == 255);
        }
    }
    assert(max_err1 <= 2);

    /* Frame 2: single-batch TexSubImage2D + draw + present (exact per-frame video loop). */
    ioswine_gles_client_reset_stats();
    const uint8_t *planes2[3] = { y2, biplanar ? uv2 : u2, v2 };
    for (int i = 0; i < plane_count; i++) {
        p_active_tex(ctx, GL_TEXTURE0 + (GLenum)i);
        p_bind_tex(ctx, GL_TEXTURE_2D, tex[i]);
        p_tex_sub(ctx, GL_TEXTURE_2D, 0, 0, 0, pw[i], ph[i], formats[i], GL_UNSIGNED_BYTE, planes2[i]);
    }
    p_draw_arrays(ctx, GL_TRIANGLE_STRIP, 0, 4);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1);
    assert(hs.seed == 2u);

    IOSwineGlesClientStats f2_stats;
    ioswine_gles_client_get_stats(&f2_stats);
    assert(f2_stats.batch_flushes == 1 && f2_stats.batched_cmds == (unsigned)(3 * plane_count + 1));

    int max_err2 = 0;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            uint8_t er = 0, eg = 0, eb = 0;
            bt709_ref_rgb(y2[y * W + x], u2[(y / 2) * CW + (x / 2)], v2[(y / 2) * CW + (x / 2)],
                          &er, &eg, &eb);
            const uint8_t *px = surf_mem + (size_t)y * STRIDE + (size_t)x * 4u;
            int db = abs((int)px[0] - (int)eb);
            int dg = abs((int)px[1] - (int)eg);
            int dr = abs((int)px[2] - (int)er);
            if (db > max_err2) max_err2 = db;
            if (dg > max_err2) max_err2 = dg;
            if (dr > max_err2) max_err2 = dr;
            assert(px[3] == 255);
        }
    }
    assert(max_err2 <= 2);
    test_video_present(ctx, &d, fbo, rbo, &hs);

    /* Exercise GL_EXT_texture_rg (R8/RG8) and Apple BGRA texture normalization if supported. */
    const char *exts = (const char *)p_get_string(ctx, IOSWINE_GL_EXTENSIONS);
    GLuint ext_tex = 0;
    p_gen_tex(ctx, 1, &ext_tex);
    p_active_tex(ctx, GL_TEXTURE0);
    p_bind_tex(ctx, GL_TEXTURE_2D, ext_tex);
    if (exts && strstr(exts, "GL_EXT_texture_rg")) {
        uint8_t rg_px[4 * 4 * 2];
        memset(rg_px, 0x80, sizeof(rg_px));
        p_tex_img(ctx, GL_TEXTURE_2D, 0, GL_RG_EXT, 4, 4, 0, GL_RG_EXT, GL_UNSIGNED_BYTE, rg_px);
        assert(p_get_error(ctx) == GL_NO_ERROR);
    }
    if (exts && strstr(exts, "GL_EXT_texture_format_BGRA8888")) {
        uint8_t bgra_px[4 * 4 * 4];
        memset(bgra_px, 0x55, sizeof(bgra_px));
        /* Apple iOS GL_APPLE_texture_format_BGRA8888 passes internalformat=GL_RGBA with format=GL_BGRA_EXT. */
        p_tex_img(ctx, GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, bgra_px);
        assert(p_get_error(ctx) == GL_NO_ERROR);
    }
    p_del_tex(ctx, 1, &ext_tex);
    p_del_tex(ctx, 3, tex);
    assert(gliBindViewES(ctx, NULL, 0, 0) == 1);
    assert(gliDestroyContext(ctx) == 0);
    free(surf_mem);

    printf("  %s BT.709 E2E OK (frame1 max_err=%d LSB, frame2 max_err=%d LSB)\n",
           biplanar ? "NV12" : "YUV420P", max_err1, max_err2);

    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    stop_helper(hpid, sock);
}

static void test_helper_errors_multictx_and_disconnect(const char *helper_bin, const char *tmp_dir) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "ge");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    void *dev = NULL, *sg = NULL;
    assert(gldCreateDevice(&dev, 1u, NULL) == 0);
    assert(gldCreateShareGroup(dev, &sg, 4u) == 0);

    GLIFunctionDispatch d1, d2;
    GLIContext ctx1 = NULL, ctx2 = NULL;
    assert(gliCreateContextWithShared(&ctx1, NULL, sg, &d1, NULL, 0x20u) == 0 && ctx1 != NULL);
    assert(gliCreateContextWithShared(&ctx2, NULL, sg, &d2, NULL, 0x20u) == 0 && ctx2 != NULL);
    assert(ctx1->helper_ctx_id != ctx2->helper_ctx_id);

    fn_create_shader p_create_sh  = (fn_create_shader)d1.slots[GLI_SLOT_CREATE_SHADER];
    fn_shader_source p_shader_src = (fn_shader_source)d1.slots[GLI_SLOT_SHADER_SOURCE];
    fn_u32_obj       p_compile_sh = (fn_u32_obj)d1.slots[GLI_SLOT_COMPILE_SHADER];
    fn_get_iv        p_get_shiv   = (fn_get_iv)d1.slots[GLI_SLOT_GET_SHADERIV];
    fn_get_log       p_get_shlog  = (fn_get_log)d1.slots[GLI_SLOT_GET_SHADER_INFO_LOG];
    fn_create_program p_create_pr = (fn_create_program)d1.slots[GLI_SLOT_CREATE_PROGRAM];
    fn_is_obj        p_is_sh      = (fn_is_obj)d1.slots[GLI_SLOT_IS_SHADER];
    fn_is_obj        p_is_pr      = (fn_is_obj)d1.slots[GLI_SLOT_IS_PROGRAM];
    fn_u32_obj       p_del_obj    = (fn_u32_obj)d1.slots[GLI_SLOT_DELETE_OBJECT_ARB];
    fn_cap           p_enable     = (fn_cap)d1.slots[GLI_SLOT_ENABLE];
    fn_clear_color   p_clear_col  = (fn_clear_color)d1.slots[GLI_SLOT_CLEAR_COLOR];
    fn_clear         p_clear      = (fn_clear)d1.slots[GLI_SLOT_CLEAR];
    fn_get_error     p_get_error  = (fn_get_error)d1.slots[GLI_SLOT_GET_ERROR];
    fn_read_pixels   p_read_px    = (fn_read_pixels)d1.slots[GLI_SLOT_READ_PIXELS];
    fn_void          p_flush      = (fn_void)d1.slots[GLI_SLOT_FLUSH];

    /* 1. Bad GLSL compile error log + slot 591 shader vs program deletion. */
    const char *bad_src = "void main() { THIS_IS_NOT_VALID_GLSL; }\n";
    GLuint bad_sh = p_create_sh(ctx1, GL_VERTEX_SHADER);
    GLuint dummy_pr = p_create_pr(ctx1);
    assert(p_is_sh(ctx1, bad_sh) == IOSWINE_GL_TRUE && p_is_pr(ctx1, bad_sh) == IOSWINE_GL_FALSE);
    assert(p_is_pr(ctx1, dummy_pr) == IOSWINE_GL_TRUE && p_is_sh(ctx1, dummy_pr) == IOSWINE_GL_FALSE);

    p_shader_src(ctx1, bad_sh, 1, &bad_src, NULL);
    p_compile_sh(ctx1, bad_sh);
    GLint compiled = 1, log_len = 0;
    p_get_shiv(ctx1, bad_sh, GL_COMPILE_STATUS, &compiled);
    p_get_shiv(ctx1, bad_sh, GL_INFO_LOG_LENGTH, &log_len);
    assert(compiled == 0 && log_len > 0);

    char log_buf[512];
    GLsizei written = 0;
    p_get_shlog(ctx1, bad_sh, (GLsizei)sizeof(log_buf), &written, log_buf);
    assert(written > 0 && log_buf[written] == '\0');

    p_del_obj(ctx1, bad_sh);
    p_del_obj(ctx1, dummy_pr);
    assert(p_is_sh(ctx1, bad_sh) == IOSWINE_GL_FALSE);
    assert(p_is_pr(ctx1, dummy_pr) == IOSWINE_GL_FALSE);
    assert(p_get_error(ctx1) == GL_NO_ERROR);

    /* 2. Invalid GL call inside a batch sets GL_INVALID_ENUM AND subsequent valid clear executes. */
    p_enable(ctx1, 0xDEADBEEFu);
    p_clear_col(ctx1, 1.0f, 0.0f, 0.0f, 1.0f);
    p_clear(ctx1, GL_COLOR_BUFFER_BIT);
    assert(p_get_error(ctx1) == GL_INVALID_ENUM);
    assert(p_get_error(ctx1) == GL_NO_ERROR);

    /* 2b. Direct flush distinguishes non-fatal GL errors (1) from fatal errors (-1),
     *     and a failed batched MAKE_CURRENT is never cached as current_ctx_id. */
    p_enable(ctx1, 0xDEADBEEFu);
    assert(ioswine_gles_client_flush(ctx1) == 1);
    assert(p_get_error(ctx1) == GL_INVALID_ENUM);
    assert(p_get_error(ctx1) == GL_NO_ERROR);
    {
        uint32_t saved_id = ctx1->helper_ctx_id;
        ctx1->helper_ctx_id = 0xDEADBEEFu;
        IwgU32Req clr = { .value = GL_COLOR_BUFFER_BIT };
        assert(ioswine_gles_client_enqueue(ctx1, IWG_OP_CLEAR, &clr, sizeof(clr)) == 0);
        assert(ioswine_gles_client_flush(ctx1) < 0);
        IOSwineGlesClientStats mc_stats;
        ioswine_gles_client_get_stats(&mc_stats);
        assert(mc_stats.current_ctx_id == 0u);
        ctx1->helper_ctx_id = saved_id;
        /* Restore valid context and confirm normal rendering continues cleanly. */
        p_clear_col(ctx1, 1.0f, 0.0f, 0.0f, 1.0f);
        p_clear(ctx1, GL_COLOR_BUFFER_BIT);
        assert(ioswine_gles_client_flush(ctx1) == 0);
        assert(p_get_error(ctx1) == GL_NO_ERROR);
    }

    /* 3. Multi-context switching: ctx1 cleared red, ctx2 clears green; verify both independently. */
    p_clear_col(ctx2, 0.0f, 1.0f, 0.0f, 1.0f);
    p_clear(ctx2, GL_COLOR_BUFFER_BIT);

    uint8_t px1[4] = {0}, px2[4] = {0};
    p_read_px(ctx1, 4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px1);
    p_read_px(ctx2, 4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px2);
    assert(px1[0] == 255 && px1[1] == 0 && px1[2] == 0 && px1[3] == 255);
    assert(px2[0] == 0 && px2[1] == 255 && px2[2] == 0 && px2[3] == 255);

    assert(gliDestroyContext(ctx2) == 0);

    /* 4. Abrupt helper disconnect (SIGKILL mid-batch) must fail gracefully without crash or leak. */
    uint8_t surf_mem[16 * 16 * 4];
    memset(surf_mem, 0, sizeof(surf_mem));
    IOSwineHostSurface hs = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = 16, .height = 16,
        .bytes_per_row = 16 * 4, .seed = 0, .pixels = surf_mem,
    };
    assert(gliBindViewES(ctx1, &hs, 0, IOSWINE_GL_RGBA8) == 1);
    assert(gliPresentViewES(ctx1, 0, 0.0) == 1 && hs.seed == 1u);

    /* 3b. A non-fatal GL error inside the frame batch must NOT drop gliPresentViewES. */
    p_enable(ctx1, 0xDEADBEEFu);
    p_clear_col(ctx1, 0.0f, 1.0f, 0.0f, 1.0f);
    p_clear(ctx1, GL_COLOR_BUFFER_BIT);
    assert(gliPresentViewES(ctx1, 0, 0.0) == 1 && hs.seed == 2u);
    assert(surf_mem[0] == 0 && surf_mem[1] == 255 && surf_mem[2] == 0 && surf_mem[3] == 255);
    assert(p_get_error(ctx1) == GL_INVALID_ENUM);
    assert(p_get_error(ctx1) == GL_NO_ERROR);

    kill(hpid, SIGKILL);
    waitpid(hpid, NULL, 0);
    hpid = -1;

    p_clear_col(ctx1, 0.0f, 0.0f, 1.0f, 1.0f);
    p_clear(ctx1, GL_COLOR_BUFFER_BIT);
    p_flush(ctx1);
    assert(gliPresentViewES(ctx1, 0, 0.0) == 0);
    (void)p_get_error(ctx1);
    p_read_px(ctx1, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px1);

    assert(gliDestroyContext(ctx1) == 0);
    gliTerminateLibrary();
    assert(gldDestroyShareGroup(sg) == 0);
    assert(gldDestroyDevice(dev) == 0);

    IOSwineGlesClientStats stats;
    ioswine_gles_client_get_stats(&stats);
    assert(stats.connected == 0 && stats.active_contexts == 0);

    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    (void)unlink(sock);
}

typedef struct PresentRaceArg {
    GLIContext ctx;
    volatile int stop;
    volatile int calls;
} PresentRaceArg;

static void *present_race_thread(void *arg) {
    PresentRaceArg *pa = (PresentRaceArg *)arg;
    while (!__atomic_load_n(&pa->stop, __ATOMIC_ACQUIRE)) {
        (void)gliPresentViewES(pa->ctx, 0, 0.0);
        __atomic_fetch_add(&pa->calls, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* Regression mirroring real 23G90 GLKView lifecycle observed in Yattee MPVOGLView:
 *   1. Zero-size initial bindDrawable (0x0) -> returns 0 with reason=zero-size
 *      diagnostic, leaves published=0 (no fake frame), rb=0x0, status=0x8cd6,
 *      FBO 0 viewport=0x0 + scissor=0x0 + clear OK, present without drawable returns 0.
 *   2. First real layout (96x64) + GL_DEPTH_COMPONENT24_OES + unrelated offscreen
 *      16x16 RBO (must not clobber drawable present dims) -> 96x64 BGRA8 verified.
 *   3. Layout resize (64x48) with GLKView delete+recreate -> unbinds old surface,
 *      publishes resized 64x48 BGRA8 verified.
 *   4. Collapse back to 0x0 on bound RBO -> returns 0, unpublishes old surface,
 *      deallocates bound RBO storage to 0x0 (status=0x8cd6).
 *   5. Concurrent render-thread gliPresentViewES vs main-thread gliBindViewES resize. */
static void test_helper_glkview_lifecycle(const char *helper_bin, const char *tmp_dir) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "glk");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    GLIFunctionDispatch d;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &d, NULL, 0x20u) == 0 && ctx != NULL);

    typedef void (*fn_push_marker)(GLIContext, GLsizei, const GLchar *);
    typedef void (*fn_label_obj)(GLIContext, GLenum, GLuint, GLsizei, const GLchar *);
    typedef void (*fn_get_label)(GLIContext, GLenum, GLuint, GLsizei, GLsizei *, GLchar *);
    typedef void (*fn_rb_msaa)(GLIContext, GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    fn_get_string  p_get_str   = (fn_get_string)d.slots[GLI_SLOT_GET_STRING];
    fn_push_marker p_push_mk   = (fn_push_marker)d.slots[GLI_SLOT_PUSH_GROUP_MARKER_EXT];
    fn_push_marker p_ins_mk    = (fn_push_marker)d.slots[GLI_SLOT_INSERT_EVENT_MARKER_EXT];
    fn_void        p_pop_mk    = (fn_void)d.slots[GLI_SLOT_POP_GROUP_MARKER_EXT];
    fn_label_obj   p_label_obj = (fn_label_obj)d.slots[GLI_SLOT_LABEL_OBJECT_EXT];
    fn_get_label   p_get_label = (fn_get_label)d.slots[GLI_SLOT_GET_OBJECT_LABEL_EXT];
    fn_rb_msaa     p_rb_msaa   = (fn_rb_msaa)d.slots[GLI_SLOT_RENDERBUFFER_STORAGE_MULTISAMPLE_APPLE];
    fn_void        p_res_msaa  = (fn_void)d.slots[GLI_SLOT_RESOLVE_MULTISAMPLE_FRAMEBUFFER_APPLE];
    fn_gen_ids     p_gen_fb    = (fn_gen_ids)d.slots[GLI_SLOT_GEN_FRAMEBUFFERS];
    fn_del_ids     p_del_fb    = (fn_del_ids)d.slots[GLI_SLOT_DELETE_FRAMEBUFFERS];
    fn_bind_id     p_bind_fb   = (fn_bind_id)d.slots[GLI_SLOT_BIND_FRAMEBUFFER];
    fn_check_fb    p_check_fb  = (fn_check_fb)d.slots[GLI_SLOT_CHECK_FRAMEBUFFER_STATUS];
    fn_fb_rbo      p_fb_rbo    = (fn_fb_rbo)d.slots[GLI_SLOT_FRAMEBUFFER_RENDERBUFFER];
    fn_gen_ids     p_gen_rb    = (fn_gen_ids)d.slots[GLI_SLOT_GEN_RENDERBUFFERS];
    fn_del_ids     p_del_rb    = (fn_del_ids)d.slots[GLI_SLOT_DELETE_RENDERBUFFERS];
    fn_bind_id     p_bind_rb   = (fn_bind_id)d.slots[GLI_SLOT_BIND_RENDERBUFFER];
    fn_rb_storage  p_rb_stor   = (fn_rb_storage)d.slots[GLI_SLOT_RENDERBUFFER_STORAGE];
    fn_rb_param    p_rb_param  = (fn_rb_param)d.slots[GLI_SLOT_GET_RENDERBUFFER_PARAMETERIV];
    fn_viewport    p_viewport  = (fn_viewport)d.slots[GLI_SLOT_VIEWPORT];
    fn_scissor     p_scissor   = (fn_scissor)d.slots[GLI_SLOT_SCISSOR];
    fn_cap         p_enable    = (fn_cap)d.slots[GLI_SLOT_ENABLE];
    fn_cap         p_disable   = (fn_cap)d.slots[GLI_SLOT_DISABLE];
    fn_clear_color p_clear_col = (fn_clear_color)d.slots[GLI_SLOT_CLEAR_COLOR];
    fn_clear       p_clear     = (fn_clear)d.slots[GLI_SLOT_CLEAR];
    fn_get_error   p_get_error = (fn_get_error)d.slots[GLI_SLOT_GET_ERROR];

    /* Phase 1: zero-size initial GLKView bindDrawable (capture stderr to verify diagnostic). */
    IOSwineHostSurface hs_zero = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = 0, .height = 0,
        .bytes_per_row = 0, .seed = 0, .pixels = NULL,
    };

    int pipefd[2];
    assert(pipe(pipefd) == 0);
    int saved_err = dup(2);
    assert(saved_err >= 0 && dup2(pipefd[1], 2) == 2);
    close(pipefd[1]);

    p_push_mk(ctx, 0, "GLKView._createFramebuffer");
    GLuint fbo0 = 0, rbo0 = 0;
    p_gen_fb(ctx, 1, &fbo0);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo0);
    p_gen_rb(ctx, 1, &rbo0);
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo0);
    assert(gliBindViewES(ctx, NULL, 0, 0) == 1);
    assert(gliBindViewES(ctx, &hs_zero, 0, IOSWINE_GL_RGBA8) == 0);

    assert(dup2(saved_err, 2) == 2);
    close(saved_err);
    char diag[512];
    ssize_t dn = read(pipefd[0], diag, sizeof(diag) - 1);
    close(pipefd[0]);
    assert(dn > 0);
    diag[dn] = '\0';
    assert(strstr(diag, "gliBindViewES FAIL reason=zero-size") != NULL);
    assert(hs_zero.published == 0 && hs_zero.bind_count == 0 && hs_zero.seed == 0);

    GLint w0 = -1, h0 = -1;
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w0);
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h0);
    assert(w0 == 0 && h0 == 0);
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo0);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == 0x8CD6u); /* GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT */
    p_del_fb(ctx, 1, &fbo0);
    p_del_rb(ctx, 1, &rbo0);
    p_pop_mk(ctx);

    p_bind_fb(ctx, GL_FRAMEBUFFER, 0);
    p_viewport(ctx, 0, 0, 0, 0);
    p_scissor(ctx, 0, 0, 0, 0);
    p_enable(ctx, GL_SCISSOR_TEST);
    p_clear_col(ctx, 0.0f, 0.0f, 0.0f, 0.0f);
    p_clear(ctx, GL_COLOR_BUFFER_BIT);
    p_disable(ctx, GL_SCISSOR_TEST);
    p_bind_rb(ctx, GL_RENDERBUFFER, 0);
    assert(gliPresentViewES(ctx, 0, 0.0) == 0); /* no bound drawable -> deferred cleanly */
    assert(p_get_error(ctx) == GL_NO_ERROR);

    /* Phase 2: first real layout (96x64) + GL_DEPTH_COMPONENT24_OES + unrelated 16x16 offscreen RBO. */
    const uint32_t W1 = 96, H1 = 64, S1 = 448; /* padded stride > 96*4=384 */
    uint8_t *buf1 = (uint8_t *)malloc((size_t)H1 * S1);
    assert(buf1 != NULL);
    memset(buf1, 0xAA, (size_t)H1 * S1);
    IOSwineHostSurface hs1 = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = W1, .height = H1,
        .bytes_per_row = S1, .seed = 0, .pixels = buf1,
    };

    GLuint fbo1 = 0, rbo1 = 0, depth1 = 0, off_rb = 0;
    p_gen_fb(ctx, 1, &fbo1);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo1);
    p_gen_rb(ctx, 1, &rbo1);
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo1);
    assert(gliBindViewES(ctx, NULL, 0, 0) == 1);
    assert(gliBindViewES(ctx, &hs1, 0, 0x1234u /* unsupported format */) == 0);
    assert(!hs1.published);
    assert(gliBindViewES(ctx, &hs1, 0, IOSWINE_GL_RGBA8) == 1);
    assert(hs1.published == 1 && hs1.bind_count == 1);
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo1);

    /* Verify real depth24/msaa capability vs extension advertisement, depth-size/format query,
     * and that unsupported depth formats & disabled MSAA/resolve report spec GL errors. */
    const char *exts = (const char *)p_get_str(ctx, IOSWINE_GL_EXTENSIONS);
    assert(exts != NULL);
    int has_d24 = (ctx->helper_caps & IWG_CAP_DEPTH24) != 0;
    int has_msaa = (ctx->helper_caps & IWG_CAP_MULTISAMPLE) != 0;
    assert((strstr(exts, "GL_OES_depth24") != NULL) == has_d24);
    assert((strstr(exts, "GL_APPLE_framebuffer_multisample") != NULL) == has_msaa);

    /* Unsupported depth32 & disabled MSAA/resolve on a dedicated probe FBO/RBO. */
    GLuint probe_fb = 0, probe_rb = 0;
    p_gen_fb(ctx, 1, &probe_fb);
    p_bind_fb(ctx, GL_FRAMEBUFFER, probe_fb);
    p_gen_rb(ctx, 1, &probe_rb);
    p_bind_rb(ctx, GL_RENDERBUFFER, probe_rb);
    p_rb_stor(ctx, GL_RENDERBUFFER, 0x81A7u /* GL_DEPTH_COMPONENT32_OES */, (GLsizei)W1, (GLsizei)H1);
    assert(p_get_error(ctx) == GL_INVALID_ENUM);
    uint32_t saved_caps = ctx->helper_caps;
    ctx->helper_caps &= ~IWG_CAP_MULTISAMPLE;
    p_rb_msaa(ctx, GL_RENDERBUFFER, 4, GL_RGBA8_OES, (GLsizei)W1, (GLsizei)H1);
    assert(p_get_error(ctx) == GL_INVALID_VALUE);
    p_rb_msaa(ctx, GL_RENDERBUFFER, -1, GL_RGBA8_OES, (GLsizei)W1, (GLsizei)H1);
    assert(p_get_error(ctx) == GL_INVALID_VALUE);
    p_rb_msaa(ctx, GL_RENDERBUFFER, 0, GL_RGBA8_OES, (GLsizei)W1, (GLsizei)H1);
    assert(p_get_error(ctx) == GL_INVALID_OPERATION);
    GLint prb_w = -1, prb_d = -1;
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &prb_w);
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &prb_d);
    assert(prb_w == 0 && prb_d == 0);
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, probe_rb);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == 0x8CD6u);
    p_res_msaa(ctx);
    assert(p_get_error(ctx) == GL_INVALID_OPERATION);

    /* Simulate driver without IWG_CAP_DEPTH24: DEPTH_COMPONENT24_OES must fail with GL_INVALID_ENUM
     * rather than silently downgrading to 16-bit depth. */
    ctx->helper_caps = saved_caps & ~IWG_CAP_DEPTH24;
    p_rb_stor(ctx, GL_RENDERBUFFER, IOSWINE_GL_DEPTH_COMPONENT24_OES, (GLsizei)W1, (GLsizei)H1);
    assert(p_get_error(ctx) == GL_INVALID_ENUM);
    prb_d = -1;
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &prb_d);
    assert(prb_d == 0);
    ctx->helper_caps = saved_caps;

    p_del_rb(ctx, 1, &probe_rb);
    p_del_fb(ctx, 1, &probe_fb);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo1);

    /* Explicit-length non-NUL marker/label inputs under ASan + trace: must never read past length
     * or log payload content, while negative lengths report GL_INVALID_VALUE. */
    char *raw_secret = (char *)malloc(8);
    assert(raw_secret != NULL);
    memcpy(raw_secret, "SECRET42", 8); /* intentionally NOT NUL-terminated */
    int mpipe[2];
    assert(pipe(mpipe) == 0);
    int saved_err2 = dup(2);
    assert(saved_err2 >= 0 && dup2(mpipe[1], 2) == 2);
    close(mpipe[1]);
    ioswine_gles_set_trace(1);
    p_push_mk(ctx, 8, raw_secret);
    p_ins_mk(ctx, 8, raw_secret);
    p_label_obj(ctx, GL_RENDERBUFFER, rbo1, 8, raw_secret);
    GLchar lbl_out[16] = "dirty";
    GLsizei lbl_len = 99;
    p_get_label(ctx, GL_RENDERBUFFER, rbo1, (GLsizei)sizeof(lbl_out), &lbl_len, lbl_out);
    p_pop_mk(ctx);
    ioswine_gles_set_trace(0);
    assert(dup2(saved_err2, 2) == 2);
    close(saved_err2);
    char mtrace[1024];
    ssize_t mn = read(mpipe[0], mtrace, sizeof(mtrace) - 1);
    close(mpipe[0]);
    free(raw_secret);
    assert(mn > 0);
    mtrace[mn] = '\0';
    assert(strstr(mtrace, "glPushGroupMarkerEXT") != NULL);
    assert(strstr(mtrace, "glInsertEventMarkerEXT") != NULL);
    assert(strstr(mtrace, "glLabelObjectEXT") != NULL);
    assert(strstr(mtrace, "SECRET42") == NULL);
    assert(lbl_len == 0 && lbl_out[0] == '\0');
    assert(p_get_error(ctx) == GL_NO_ERROR);
    p_push_mk(ctx, -1, "neg");
    assert(p_get_error(ctx) == GL_INVALID_VALUE);
    p_ins_mk(ctx, -1, "neg");
    assert(p_get_error(ctx) == GL_INVALID_VALUE);
    p_label_obj(ctx, GL_RENDERBUFFER, rbo1, -1, "neg");
    assert(p_get_error(ctx) == GL_INVALID_VALUE);
    p_get_label(ctx, GL_RENDERBUFFER, rbo1, -1, &lbl_len, lbl_out);
    assert(p_get_error(ctx) == GL_INVALID_VALUE);

    /* Attach real GL_DEPTH_COMPONENT24_OES when natively supported, querying actual depth bits/format. */
    p_gen_rb(ctx, 1, &depth1);
    p_bind_rb(ctx, GL_RENDERBUFFER, depth1);
    GLint dbits = 0, dfmt = 0;
    if (has_d24) {
        p_rb_stor(ctx, GL_RENDERBUFFER, IOSWINE_GL_DEPTH_COMPONENT24_OES, (GLsizei)W1, (GLsizei)H1);
        assert(p_get_error(ctx) == GL_NO_ERROR);
        p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &dbits);
        p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &dfmt);
        assert(dbits >= 24 && (uint32_t)dfmt == IOSWINE_GL_DEPTH_COMPONENT24_OES);
    } else {
        p_rb_stor(ctx, GL_RENDERBUFFER, IOSWINE_GL_DEPTH_COMPONENT24_OES, (GLsizei)W1, (GLsizei)H1);
        assert(p_get_error(ctx) == GL_INVALID_ENUM);
        p_rb_stor(ctx, GL_RENDERBUFFER, IOSWINE_GL_DEPTH_COMPONENT16, (GLsizei)W1, (GLsizei)H1);
        assert(p_get_error(ctx) == GL_NO_ERROR);
        p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &dbits);
        assert(dbits >= 16);
    }
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth1);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    /* Create an unrelated 16x16 offscreen RBO to ensure glRenderbufferStorage never
     * clobbers the drawable's present dimensions (96x64). */
    p_gen_rb(ctx, 1, &off_rb);
    p_bind_rb(ctx, GL_RENDERBUFFER, off_rb);
    p_rb_stor(ctx, GL_RENDERBUFFER, GL_RGBA8_OES, 16, 16);

    p_viewport(ctx, 0, 0, (GLsizei)W1, (GLsizei)H1);
    p_clear_col(ctx, 0.0f, 1.0f, 128.0f / 255.0f, 1.0f); /* BGRA [128, 255, 0, 255] */
    p_clear(ctx, GL_COLOR_BUFFER_BIT);
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo1);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1 && hs1.seed == 1u);
    assert(p_get_error(ctx) == GL_NO_ERROR);
    for (uint32_t y = 0; y < H1; y++) {
        const uint8_t *row = buf1 + (size_t)y * S1;
        assert(abs((int)row[0] - 128) <= 1 && row[1] == 255 && row[2] == 0 && row[3] == 255);
        assert(abs((int)row[(W1 - 1) * 4 + 0] - 128) <= 1 && row[(W1 - 1) * 4 + 1] == 255);
        assert(row[W1 * 4] == 0xAA);
    }

    /* Phase 3: resize (64x48) with GLKView delete+recreate. */
    p_del_rb(ctx, 1, &off_rb);
    p_del_rb(ctx, 1, &depth1);
    p_del_rb(ctx, 1, &rbo1);
    p_del_fb(ctx, 1, &fbo1);

    const uint32_t W2 = 64, H2 = 48, S2 = 256;
    uint8_t *buf2 = (uint8_t *)calloc(H2, S2);
    assert(buf2 != NULL);
    IOSwineHostSurface hs2 = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC, .width = W2, .height = H2,
        .bytes_per_row = S2, .seed = 0, .pixels = buf2,
    };
    GLuint fbo2 = 0, rbo2 = 0;
    p_gen_fb(ctx, 1, &fbo2);
    p_bind_fb(ctx, GL_FRAMEBUFFER, fbo2);
    p_gen_rb(ctx, 1, &rbo2);
    p_bind_rb(ctx, GL_RENDERBUFFER, rbo2);
    assert(gliBindViewES(ctx, NULL, 0, 0) == 1);
    assert(hs1.published == 0 && hs1.unbind_count == 1);
    assert(gliBindViewES(ctx, &hs2, 0, IOSWINE_GL_RGBA8) == 1);
    assert(hs2.published == 1 && hs2.bind_count == 1);
    p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo2);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    p_viewport(ctx, 0, 0, (GLsizei)W2, (GLsizei)H2);
    p_clear_col(ctx, 1.0f, 0.0f, 1.0f, 1.0f); /* BGRA [255, 0, 255, 255] */
    p_clear(ctx, GL_COLOR_BUFFER_BIT);
    assert(gliPresentViewES(ctx, 0, 0.0) == 1 && hs2.seed == 1u);
    assert(buf2[0] == 255 && buf2[1] == 0 && buf2[2] == 255 && buf2[3] == 255);

    /* Phase 4: collapse back to 0x0 on the bound RBO -> unpublishes hs2 & zeroes RBO storage. */
    assert(gliBindViewES(ctx, &hs_zero, 0, IOSWINE_GL_RGBA8) == 0);
    assert(hs2.published == 0 && hs2.unbind_count == 1);
    GLint w4 = -1, h4 = -1;
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w4);
    p_rb_param(ctx, GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h4);
    assert(w4 == 0 && h4 == 0);
    assert(p_check_fb(ctx, GL_FRAMEBUFFER) == 0x8CD6u);

    /* Phase 5: concurrent present thread vs bind/resize thread (no UAF/race under ASan). */
    assert(gliBindViewES(ctx, &hs2, 0, IOSWINE_GL_RGBA8) == 1);
    PresentRaceArg ra = { .ctx = ctx, .stop = 0, .calls = 0 };
    pthread_t th;
    assert(pthread_create(&th, NULL, present_race_thread, &ra) == 0);
    while (__atomic_load_n(&ra.calls, __ATOMIC_ACQUIRE) < 2) sleep_ms(1);
    for (int i = 0; i < 30; i++) {
        IOSwineHostSurface *target = (i & 1) ? &hs1 : &hs2;
        assert(gliBindViewES(ctx, target, 0, IOSWINE_GL_RGBA8) == 1);
        if ((i & 3) == 0) sleep_ms(1);
    }
    __atomic_store_n(&ra.stop, 1, __ATOMIC_RELEASE);
    assert(pthread_join(th, NULL) == 0);
    assert(ra.calls >= 5);

    assert(gliBindViewES(ctx, NULL, 0, 0) == 1);
    p_del_rb(ctx, 1, &rbo2);
    p_del_fb(ctx, 1, &fbo2);
    assert(p_get_error(ctx) == GL_NO_ERROR);
    assert(gliDestroyContext(ctx) == 0);
    free(buf1);
    free(buf2);

    printf("  GLKView lifecycle E2E OK (0x0->96x64+depth%d(has_d24=%d)->64x48->0x0, race_presents=%d)\n",
           dbits, has_d24, ra.calls);

    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    stop_helper(hpid, sock);
}

/* Regression: SIGTERM to gles-helper while a client holds an open idle connection
 * must shut down the client socket, join the worker, and exit 0 cleanly (no
 * use-after-dlclose crash). */
static void test_helper_shutdown_active_client(const char *helper_bin, const char *tmp_dir) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "gs");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    GLIFunctionDispatch d;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &d, NULL, 0x20u) == 0 && ctx != NULL);
    assert(ioswine_gles_client_flush(ctx) == 0);

    /* Send SIGTERM while the client connection is still open and idle. */
    assert(kill(hpid, SIGTERM) == 0);
    int st = 0;
    pid_t w = waitpid(hpid, &st, 0);
    assert(w == hpid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    assert(gliDestroyContext(ctx) == 0);
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    (void)unlink(sock);
}

/* ================================================================== */
/* Wave 10 (086): GLES 3.0, VAO, MapBufferRange, TexStorage2D, MSAA,  */
/* BlitFramebuffer, InvalidateFramebuffer, Instancing, ClearBufferfv  */
/* ================================================================== */
static void test_helper_gles3_vao_mapbuf_msaa_texstorage(const char *helper_bin, const char *tmp_dir) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "g3");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    GLIFunctionDispatch d;
    GLIContext ctx = NULL;
    assert(gliCreateContextWithShared(&ctx, NULL, NULL, &d, NULL, IOSWINE_GLI_CTX_FLAG_ES3) == 0 && ctx != NULL);
    assert(ctx->remote == 1);

    typedef const GLubyte *(*fn_get_stringi)(GLIContext, GLenum, GLuint);
    typedef void (*fn_tex_storage_2d)(GLIContext, GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    typedef void (*fn_gen_mipmap)(GLIContext, GLenum);
    typedef void *(*fn_map_buf_range)(GLIContext, GLenum, GLintptr, GLsizeiptr, GLbitfield);
    typedef void (*fn_flush_mapped)(GLIContext, GLenum, GLintptr, GLsizeiptr);
    typedef GLboolean (*fn_unmap_buf)(GLIContext, GLenum);
    typedef void (*fn_copy_buf)(GLIContext, GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr);
    typedef void (*fn_blit_fbo)(GLIContext, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    typedef void (*fn_rb_msaa)(GLIContext, GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    typedef void (*fn_inval_fbo)(GLIContext, GLenum, GLsizei, const GLenum *);
    typedef void (*fn_clear_buf_fv)(GLIContext, GLenum, GLint, const GLfloat *);
    typedef void (*fn_attrib_div)(GLIContext, GLuint, GLuint);
    typedef void (*fn_draw_arr_inst)(GLIContext, GLenum, GLint, GLsizei, GLsizei);
    typedef void (*fn_fb_tex2d)(GLIContext, GLenum, GLenum, GLenum, GLuint, GLint);

    fn_get_string     p_get_str      = (fn_get_string)d.slots[GLI_SLOT_GET_STRING];
    fn_get_stringi    p_get_stri     = (fn_get_stringi)d.slots[GLI_SLOT_GET_STRINGI];
    fn_get_error      p_get_err      = (fn_get_error)d.slots[GLI_SLOT_GET_ERROR];
    fn_get_intv       p_get_intv     = (fn_get_intv)d.slots[GLI_SLOT_GET_INTEGERV];
    fn_viewport       p_viewport     = (fn_viewport)d.slots[GLI_SLOT_VIEWPORT];
    fn_create_shader  p_create_sh    = (fn_create_shader)d.slots[GLI_SLOT_CREATE_SHADER];
    fn_shader_source  p_sh_src       = (fn_shader_source)d.slots[GLI_SLOT_SHADER_SOURCE];
    fn_u32_obj        p_compile_sh   = (fn_u32_obj)d.slots[GLI_SLOT_COMPILE_SHADER];
    fn_get_iv         p_get_shiv     = (fn_get_iv)d.slots[GLI_SLOT_GET_SHADERIV];
    fn_create_program p_create_prog  = (fn_create_program)d.slots[GLI_SLOT_CREATE_PROGRAM];
    fn_prog_shader    p_attach_sh    = (fn_prog_shader)d.slots[GLI_SLOT_ATTACH_SHADER];
    fn_u32_obj        p_link_prog    = (fn_u32_obj)d.slots[GLI_SLOT_LINK_PROGRAM];
    fn_get_iv         p_get_progiv   = (fn_get_iv)d.slots[GLI_SLOT_GET_PROGRAMIV];
    fn_u32_obj        p_use_prog     = (fn_u32_obj)d.slots[GLI_SLOT_USE_PROGRAM];
    fn_get_loc        p_get_uloc     = (fn_get_loc)d.slots[GLI_SLOT_GET_UNIFORM_LOCATION];
    fn_uniform_1i     p_unif_1i      = (fn_uniform_1i)d.slots[GLI_SLOT_UNIFORM_1I];
    fn_gen_ids        p_gen_vao      = (fn_gen_ids)d.slots[GLI_SLOT_GEN_VERTEX_ARRAYS];
    fn_u32_obj        p_bind_vao     = (fn_u32_obj)d.slots[GLI_SLOT_BIND_VERTEX_ARRAY];
    fn_del_ids        p_del_vao      = (fn_del_ids)d.slots[GLI_SLOT_DELETE_VERTEX_ARRAYS];
    fn_gen_ids        p_gen_buf      = (fn_gen_ids)d.slots[GLI_SLOT_GEN_BUFFERS];
    fn_del_ids        p_del_buf      = (fn_del_ids)d.slots[GLI_SLOT_DELETE_BUFFERS];
    fn_bind_id        p_bind_buf     = (fn_bind_id)d.slots[GLI_SLOT_BIND_BUFFER];
    fn_buffer_data    p_buf_data     = (fn_buffer_data)d.slots[GLI_SLOT_BUFFER_DATA];
    fn_map_buf_range  p_map_buf      = (fn_map_buf_range)d.slots[GLI_SLOT_MAP_BUFFER_RANGE];
    fn_flush_mapped   p_flush_buf    = (fn_flush_mapped)d.slots[GLI_SLOT_FLUSH_MAPPED_BUFFER_RANGE];
    fn_unmap_buf      p_unmap_buf    = (fn_unmap_buf)d.slots[GLI_SLOT_UNMAP_BUFFER];
    fn_copy_buf       p_copy_buf     = (fn_copy_buf)d.slots[GLI_SLOT_COPY_BUFFER_SUB_DATA];
    fn_u32_obj        p_en_attr      = (fn_u32_obj)d.slots[GLI_SLOT_ENABLE_VERTEX_ATTRIB_ARRAY];
    fn_attrib_ptr     p_attr_ptr     = (fn_attrib_ptr)d.slots[GLI_SLOT_VERTEX_ATTRIB_POINTER];
    fn_attrib_div     p_attr_div     = (fn_attrib_div)d.slots[GLI_SLOT_VERTEX_ATTRIB_DIVISOR];
    fn_draw_arr_inst  p_draw_inst    = (fn_draw_arr_inst)d.slots[GLI_SLOT_DRAW_ARRAYS_INSTANCED];
    fn_gen_ids        p_gen_tex      = (fn_gen_ids)d.slots[GLI_SLOT_GEN_TEXTURES];
    fn_del_ids        p_del_tex      = (fn_del_ids)d.slots[GLI_SLOT_DELETE_TEXTURES];
    fn_bind_id        p_bind_tex     = (fn_bind_id)d.slots[GLI_SLOT_BIND_TEXTURE];
    fn_tex_parami     p_tex_pi       = (fn_tex_parami)d.slots[GLI_SLOT_TEX_PARAMETERI];
    fn_tex_storage_2d p_tex_stor2d   = (fn_tex_storage_2d)d.slots[GLI_SLOT_TEX_STORAGE_2D];
    fn_tex_sub_2d     p_tex_sub2d    = (fn_tex_sub_2d)d.slots[GLI_SLOT_TEX_SUB_IMAGE_2D];
    fn_gen_mipmap     p_gen_mip      = (fn_gen_mipmap)d.slots[GLI_SLOT_GENERATE_MIPMAP];
    fn_gen_ids        p_gen_fb       = (fn_gen_ids)d.slots[GLI_SLOT_GEN_FRAMEBUFFERS];
    fn_del_ids        p_del_fb       = (fn_del_ids)d.slots[GLI_SLOT_DELETE_FRAMEBUFFERS];
    fn_bind_id        p_bind_fb      = (fn_bind_id)d.slots[GLI_SLOT_BIND_FRAMEBUFFER];
    fn_check_fb       p_check_fb     = (fn_check_fb)d.slots[GLI_SLOT_CHECK_FRAMEBUFFER_STATUS];
    fn_fb_rbo         p_fb_rbo       = (fn_fb_rbo)d.slots[GLI_SLOT_FRAMEBUFFER_RENDERBUFFER];
    fn_fb_tex2d       p_fb_tex2d     = (fn_fb_tex2d)d.slots[GLI_SLOT_FRAMEBUFFER_TEXTURE_2D];
    fn_gen_ids        p_gen_rb       = (fn_gen_ids)d.slots[GLI_SLOT_GEN_RENDERBUFFERS];
    fn_del_ids        p_del_rb       = (fn_del_ids)d.slots[GLI_SLOT_DELETE_RENDERBUFFERS];
    fn_bind_id        p_bind_rb      = (fn_bind_id)d.slots[GLI_SLOT_BIND_RENDERBUFFER];
    fn_rb_msaa        p_rb_msaa      = (fn_rb_msaa)d.slots[GLI_SLOT_RENDERBUFFER_STORAGE_MULTISAMPLE_APPLE];
    fn_blit_fbo       p_blit_fbo     = (fn_blit_fbo)d.slots[GLI_SLOT_BLIT_FRAMEBUFFER];
    fn_inval_fbo      p_inval_fbo    = (fn_inval_fbo)d.slots[GLI_SLOT_DISCARD_FRAMEBUFFER];
    fn_clear_buf_fv   p_clear_bfv    = (fn_clear_buf_fv)d.slots[GLI_SLOT_CLEAR_BUFFER_FV];
    fn_read_pixels    p_read_px      = (fn_read_pixels)d.slots[GLI_SLOT_READ_PIXELS];

    /* 1. ES 3.0 version & glGetStringi enumeration */
    assert(ctx->is_es3 == 1);
    assert(strcmp((const char *)p_get_str(ctx, IOSWINE_GL_VERSION), "OpenGL ES 3.0 IOSwine") == 0);
    assert(strcmp((const char *)p_get_str(ctx, IOSWINE_GL_SHADING_LANGUAGE_VERSION),
                  "OpenGL ES GLSL ES 3.00") == 0);
    GLint maj = 0, min = 99, num_ext = 0;
    p_get_intv(ctx, IOSWINE_GL_MAJOR_VERSION, &maj);
    p_get_intv(ctx, IOSWINE_GL_MINOR_VERSION, &min);
    p_get_intv(ctx, IOSWINE_GL_NUM_EXTENSIONS, &num_ext);
    assert(maj == 3 && min == 0 && num_ext >= 4);

    int saw_vao = 0, saw_srgb = 0;
    for (GLint i = 0; i < num_ext; i++) {
        const char *tok = (const char *)p_get_stri(ctx, IOSWINE_GL_EXTENSIONS, (GLuint)i);
        assert(tok != NULL && tok[0] != '\0');
        if (strcmp(tok, "GL_OES_vertex_array_object") == 0) saw_vao = 1;
        if (strcmp(tok, "GL_EXT_sRGB") == 0) saw_srgb = 1;
    }
    assert(saw_vao && saw_srgb);
    assert(p_get_stri(ctx, IOSWINE_GL_EXTENSIONS, (GLuint)num_ext) == NULL);
    assert(p_get_err(ctx) == IOSWINE_GL_INVALID_VALUE);
    assert(p_get_stri(ctx, IOSWINE_GL_VERSION, 0) == NULL);
    assert(p_get_err(ctx) == IOSWINE_GL_INVALID_ENUM);

    /* 2. Compile & link GLSL ES 3.00 shader */
    const char *vs300 =
        "#version 300 es\n"
        "layout(location=0) in vec2 aPos;\n"
        "layout(location=1) in vec2 aOffset;\n"
        "out vec2 vUv;\n"
        "void main() {\n"
        "  vUv = aPos * 0.5 + 0.5;\n"
        "  gl_Position = vec4(aPos + aOffset, 0.0, 1.0);\n"
        "}\n";
    const char *fs300 =
        "#version 300 es\n"
        "precision mediump float;\n"
        "uniform sampler2D uTex;\n"
        "in vec2 vUv;\n"
        "out vec4 fragColor;\n"
        "void main() { fragColor = texture(uTex, vUv); }\n";

    GLuint vs = p_create_sh(ctx, GL_VERTEX_SHADER);
    GLuint fs = p_create_sh(ctx, GL_FRAGMENT_SHADER);
    p_sh_src(ctx, vs, 1, &vs300, NULL);
    p_sh_src(ctx, fs, 1, &fs300, NULL);
    p_compile_sh(ctx, vs);
    p_compile_sh(ctx, fs);
    GLint ok = 0;
    p_get_shiv(ctx, vs, GL_COMPILE_STATUS, &ok); assert(ok == 1);
    p_get_shiv(ctx, fs, GL_COMPILE_STATUS, &ok); assert(ok == 1);
    GLuint prog = p_create_prog(ctx);
    p_attach_sh(ctx, prog, vs);
    p_attach_sh(ctx, prog, fs);
    p_link_prog(ctx, prog);
    p_get_progiv(ctx, prog, GL_LINK_STATUS, &ok); assert(ok == 1);
    p_use_prog(ctx, prog);
    p_unif_1i(ctx, p_get_uloc(ctx, prog, "uTex"), 0);

    /* 3. glMapBufferRange (write + explicit flush + read) + glCopyBufferSubData */
    GLuint bufs[3] = {0, 0, 0};
    p_gen_buf(ctx, 3, bufs);
    static const float quad[12] = {
        -1.f, -1.f,  1.f, -1.f, -1.f,  1.f,
        -1.f,  1.f,  1.f, -1.f,  1.f,  1.f,
    };
    p_bind_buf(ctx, GL_ARRAY_BUFFER, bufs[0]);
    p_buf_data(ctx, GL_ARRAY_BUFFER, sizeof(quad), NULL, GL_STATIC_DRAW);
    void *mapped = p_map_buf(ctx, GL_ARRAY_BUFFER, 0, sizeof(quad),
                             GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
    assert(mapped != NULL);
    memcpy(mapped, quad, sizeof(quad));
    p_flush_buf(ctx, GL_ARRAY_BUFFER, 0, sizeof(quad));
    assert(p_unmap_buf(ctx, GL_ARRAY_BUFFER) == IOSWINE_GL_TRUE);

    /* Read back via GL_MAP_READ_BIT and copy into bufs[1] via glCopyBufferSubData */
    const float *rmap = (const float *)p_map_buf(ctx, GL_ARRAY_BUFFER, 0, sizeof(quad), GL_MAP_READ_BIT);
    assert(rmap != NULL && memcmp(rmap, quad, sizeof(quad)) == 0);
    assert(p_unmap_buf(ctx, GL_ARRAY_BUFFER) == IOSWINE_GL_TRUE);

    p_bind_buf(ctx, GL_COPY_READ_BUFFER, bufs[0]);
    p_bind_buf(ctx, GL_COPY_WRITE_BUFFER, bufs[1]);
    p_buf_data(ctx, GL_COPY_WRITE_BUFFER, sizeof(quad), NULL, GL_STATIC_DRAW);
    p_copy_buf(ctx, GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(quad));

    /* Per-instance offset buffer (0, 0) */
    static const float inst_off[2] = { 0.0f, 0.0f };
    p_bind_buf(ctx, GL_ARRAY_BUFFER, bufs[2]);
    p_buf_data(ctx, GL_ARRAY_BUFFER, sizeof(inst_off), inst_off, GL_STATIC_DRAW);

    /* 4. VAO creation, attribute binding, switching, and glTexStorage2D + glGenerateMipmap */
    GLuint vaos[2] = {0, 0};
    p_gen_vao(ctx, 2, vaos);
    assert(vaos[0] != 0 && vaos[1] != 0 && vaos[0] != vaos[1]);
    p_bind_vao(ctx, vaos[0]);
    p_bind_buf(ctx, GL_ARRAY_BUFFER, bufs[1]);
    p_en_attr(ctx, 0);
    p_attr_ptr(ctx, 0, 2, GL_FLOAT, 0, 0, (const void *)0);
    p_bind_buf(ctx, GL_ARRAY_BUFFER, bufs[2]);
    p_en_attr(ctx, 1);
    p_attr_ptr(ctx, 1, 2, GL_FLOAT, 0, 0, (const void *)0);
    p_attr_div(ctx, 1, 1);
    /* Switch to vaos[1] and back to vaos[0] to verify real VAO state isolation */
    p_bind_vao(ctx, vaos[1]);
    p_bind_vao(ctx, vaos[0]);

    GLuint tex = 0;
    p_gen_tex(ctx, 1, &tex);
    p_bind_tex(ctx, GL_TEXTURE_2D, tex);
    p_tex_stor2d(ctx, GL_TEXTURE_2D, 2, GL_RGBA8_OES, 4, 4);
    uint8_t texels[4 * 4 * 4];
    for (int i = 0; i < 16; i++) {
        texels[i * 4 + 0] = 30;
        texels[i * 4 + 1] = 180;
        texels[i * 4 + 2] = 90;
        texels[i * 4 + 3] = 255;
    }
    p_tex_sub2d(ctx, GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    p_gen_mip(ctx, GL_TEXTURE_2D);
    p_tex_pi(ctx, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    p_tex_pi(ctx, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    /* 5. Clear with glClearBufferfv and draw instanced quad */
    p_viewport(ctx, 0, 0, 16, 16);
    const GLfloat clear_col[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    p_clear_bfv(ctx, GL_COLOR, 0, clear_col);
    p_draw_inst(ctx, GL_TRIANGLES, 0, 6, 1);

    uint8_t px[4] = {0, 0, 0, 0};
    p_read_px(ctx, 8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    assert(abs((int)px[0] - 30) <= 2 && abs((int)px[1] - 180) <= 2 &&
           abs((int)px[2] - 90) <= 2 && px[3] == 255);
    assert(p_get_err(ctx) == GL_NO_ERROR);

    /* 6. MSAA FBO + glBlitFramebuffer + glInvalidateFramebuffer */
    if (ctx->helper_caps & IWG_CAP_MULTISAMPLE) {
        GLuint ms_fb = 0, ms_rb = 0, dst_fb = 0, dst_tex = 0;
        p_gen_fb(ctx, 1, &ms_fb);
        p_gen_rb(ctx, 1, &ms_rb);
        p_bind_fb(ctx, GL_FRAMEBUFFER, ms_fb);
        p_bind_rb(ctx, GL_RENDERBUFFER, ms_rb);
        p_rb_msaa(ctx, GL_RENDERBUFFER, 4, GL_RGBA8_OES, 16, 16);
        p_fb_rbo(ctx, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, ms_rb);
        assert(p_check_fb(ctx, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        const GLfloat ms_col[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
        p_clear_bfv(ctx, GL_COLOR, 0, ms_col);

        p_gen_fb(ctx, 1, &dst_fb);
        p_gen_tex(ctx, 1, &dst_tex);
        p_bind_tex(ctx, GL_TEXTURE_2D, dst_tex);
        p_tex_stor2d(ctx, GL_TEXTURE_2D, 1, GL_RGBA8_OES, 16, 16);
        p_bind_fb(ctx, GL_DRAW_FRAMEBUFFER, dst_fb);
        p_fb_tex2d(ctx, GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst_tex, 0);
        assert(p_check_fb(ctx, GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        p_bind_fb(ctx, GL_READ_FRAMEBUFFER, ms_fb);
        p_blit_fbo(ctx, 0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        const GLenum inval_atts[1] = { GL_COLOR_ATTACHMENT0 };
        p_inval_fbo(ctx, GL_READ_FRAMEBUFFER, 1, inval_atts);

        p_bind_fb(ctx, GL_FRAMEBUFFER, dst_fb);
        uint8_t mpx[4] = {0, 0, 0, 0};
        p_read_px(ctx, 8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, mpx);
        assert(abs((int)mpx[0] - 64) <= 2 && abs((int)mpx[1] - 128) <= 2 &&
               abs((int)mpx[2] - 191) <= 2 && mpx[3] == 255);
        assert(p_get_err(ctx) == GL_NO_ERROR);

        p_bind_fb(ctx, GL_FRAMEBUFFER, 0);
        p_del_fb(ctx, 1, &ms_fb);
        p_del_fb(ctx, 1, &dst_fb);
        p_del_rb(ctx, 1, &ms_rb);
        p_del_tex(ctx, 1, &dst_tex);
    }

    /* 7. Leave a buffer mapped across gliDestroyContext to verify zero-leak teardown (ASan/LSan) */
    p_bind_buf(ctx, GL_ARRAY_BUFFER, bufs[0]);
    void *leak_probe = p_map_buf(ctx, GL_ARRAY_BUFFER, 0, 16, GL_MAP_WRITE_BIT);
    assert(leak_probe != NULL);

    p_del_vao(ctx, 2, vaos);
    p_del_tex(ctx, 1, &tex);
    p_del_buf(ctx, 3, bufs);
    assert(gliDestroyContext(ctx) == 0);

    printf("  GLES 3.0 E2E OK (VAO, MapBufferRange, TexStorage2D+Mipmap, MSAA+Blit, Instancing)\n");
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    stop_helper(hpid, sock);
}

/* ================================================================== */
/* Wave 10 (086): Real Sharegroup Texture Sharing + Primary Context   */
/* Destruction Safety + CVOpenGLESTextureCache (gliSetInteger 0x38e)  */
/* ================================================================== */
static void test_helper_sharegroup_and_cv_iosurface(const char *helper_bin, const char *tmp_dir) {
    char sock[104];
    make_abs_sock_path(sock, sizeof(sock), tmp_dir, "g3s");
    pid_t hpid = spawn_helper(helper_bin, sock);
    assert(setenv("IOSWINE_GLES_HELPER_SOCK", sock, 1) == 0);

    void *dev = NULL, *sg = NULL;
    uint8_t caps[64];
    assert(gldCreateDevice(&dev, 1u, caps) == 0);
    assert(gldCreateShareGroup(dev, &sg, 4u) == 0 && sg != NULL);

    GLIFunctionDispatch d1, d2, d3;
    GLIContext c1 = NULL, c2 = NULL, c3 = NULL;
    assert(gliCreateContextWithShared(&c1, NULL, sg, &d1, NULL, IOSWINE_GLI_CTX_FLAG_ES3) == 0 && c1 != NULL);
    assert(gliCreateContextWithShared(&c2, NULL, sg, &d2, NULL, IOSWINE_GLI_CTX_FLAG_ES3) == 0 && c2 != NULL);

    fn_gen_ids        p_gen_tex  = (fn_gen_ids)d1.slots[GLI_SLOT_GEN_TEXTURES];
    fn_bind_id        p_bind_tex = (fn_bind_id)d1.slots[GLI_SLOT_BIND_TEXTURE];
    fn_tex_parami     p_tex_pi   = (fn_tex_parami)d1.slots[GLI_SLOT_TEX_PARAMETERI];
    fn_get_error      p_get_err  = (fn_get_error)d1.slots[GLI_SLOT_GET_ERROR];
    fn_viewport       p_vp       = (fn_viewport)d1.slots[GLI_SLOT_VIEWPORT];
    fn_create_shader  p_cr_sh    = (fn_create_shader)d1.slots[GLI_SLOT_CREATE_SHADER];
    fn_shader_source  p_sh_src   = (fn_shader_source)d1.slots[GLI_SLOT_SHADER_SOURCE];
    fn_u32_obj        p_comp_sh  = (fn_u32_obj)d1.slots[GLI_SLOT_COMPILE_SHADER];
    fn_create_program p_cr_pr    = (fn_create_program)d1.slots[GLI_SLOT_CREATE_PROGRAM];
    fn_prog_shader    p_att_sh   = (fn_prog_shader)d1.slots[GLI_SLOT_ATTACH_SHADER];
    fn_bind_attrib    p_bind_at  = (fn_bind_attrib)d1.slots[GLI_SLOT_BIND_ATTRIB_LOCATION];
    fn_u32_obj        p_link_pr  = (fn_u32_obj)d1.slots[GLI_SLOT_LINK_PROGRAM];
    fn_u32_obj        p_use_pr   = (fn_u32_obj)d1.slots[GLI_SLOT_USE_PROGRAM];
    fn_get_loc        p_get_uloc = (fn_get_loc)d1.slots[GLI_SLOT_GET_UNIFORM_LOCATION];
    fn_uniform_1i     p_unif_1i  = (fn_uniform_1i)d1.slots[GLI_SLOT_UNIFORM_1I];
    fn_gen_ids        p_gen_buf  = (fn_gen_ids)d1.slots[GLI_SLOT_GEN_BUFFERS];
    fn_bind_id        p_bind_buf = (fn_bind_id)d1.slots[GLI_SLOT_BIND_BUFFER];
    fn_buffer_data    p_buf_data = (fn_buffer_data)d1.slots[GLI_SLOT_BUFFER_DATA];
    fn_u32_obj        p_en_attr  = (fn_u32_obj)d1.slots[GLI_SLOT_ENABLE_VERTEX_ATTRIB_ARRAY];
    fn_attrib_ptr     p_attr_ptr = (fn_attrib_ptr)d1.slots[GLI_SLOT_VERTEX_ATTRIB_POINTER];
    fn_draw_arrays    p_draw_arr = (fn_draw_arrays)d1.slots[GLI_SLOT_DRAW_ARRAYS];
    fn_read_pixels    p_read_px  = (fn_read_pixels)d1.slots[GLI_SLOT_READ_PIXELS];

    /* Upload a texture on c1 via CVOpenGLESTextureCache path (gliSetInteger 0x38e) with padded stride */
    const uint32_t TW = 8, TH = 8, STRIDE = 64; /* padded stride > TW * 4 */
    uint8_t *iosurf_px = (uint8_t *)calloc(1, STRIDE * TH);
    assert(iosurf_px != NULL);
    for (uint32_t y = 0; y < TH; y++) {
        for (uint32_t x = 0; x < TW; x++) {
            uint8_t *p = iosurf_px + y * STRIDE + x * 4u;
            p[0] = 220; /* B */
            p[1] = 110; /* G */
            p[2] = 40;  /* R */
            p[3] = 255; /* A */
        }
    }
    IOSwineHostSurface hs = {
        .magic = IOSWINE_HOST_SURFACE_MAGIC,
        .width = TW, .height = TH, .bytes_per_row = STRIDE,
        .pixels = iosurf_px,
    };
    const uint32_t mock_surf_id = 0x55AAu;
    ioswine_gles_host_register_iosurface(mock_surf_id, &hs);

    GLuint shared_tex = 0;
    p_gen_tex(c1, 1, &shared_tex);
    p_bind_tex(c1, GL_TEXTURE_2D, shared_tex);
    p_tex_pi(c1, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_tex_pi(c1, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    int tex_params[9] = {
        (int)mock_surf_id, (int)GL_TEXTURE_2D, (int)GL_RGBA,
        (int)TW, (int)TH, (int)GL_BGRA_EXT, (int)GL_UNSIGNED_BYTE, 0, 0
    };
    assert(gliSetInteger(c1, IOSWINE_GLI_PARAM_TEX_IMAGE_IOSURFACE, tex_params) == 0);
    int inv_params[2] = { (int)GL_TEXTURE_2D, 0 };
    assert(gliSetInteger(c1, IOSWINE_GLI_PARAM_TEX_IMAGE_INVERT, inv_params) == 0);
    assert(p_get_err(c1) == GL_NO_ERROR);

    /* Destroy c1 (the primary context!) while c2 survives, then create c3 in the SAME sharegroup */
    assert(gliDestroyContext(c1) == 0);
    c1 = NULL;
    assert(gliCreateContextWithShared(&c3, NULL, sg, &d3, NULL, IOSWINE_GLI_CTX_FLAG_ES3) == 0 && c3 != NULL);

    /* Render shared_tex on c3 — proves sharegroup survived c1 destruction & shared_tex is live on c3 */
    const char *vs_s =
        "attribute vec2 aPos; varying vec2 vUv;\n"
        "void main() { vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs_s =
        "precision mediump float; uniform sampler2D uTex; varying vec2 vUv;\n"
        "void main() { gl_FragColor = texture2D(uTex, vUv); }\n";
    GLuint vs = p_cr_sh(c3, GL_VERTEX_SHADER), fs = p_cr_sh(c3, GL_FRAGMENT_SHADER);
    p_sh_src(c3, vs, 1, &vs_s, NULL); p_comp_sh(c3, vs);
    p_sh_src(c3, fs, 1, &fs_s, NULL); p_comp_sh(c3, fs);
    GLuint prog = p_cr_pr(c3);
    p_att_sh(c3, prog, vs); p_att_sh(c3, prog, fs);
    p_bind_at(c3, prog, 0, "aPos");
    p_link_pr(c3, prog);
    p_use_pr(c3, prog);
    p_unif_1i(c3, p_get_uloc(c3, prog, "uTex"), 0);

    static const float quad[12] = { -1,-1, 1,-1, -1,1, -1,1, 1,-1, 1,1 };
    GLuint vbo = 0;
    p_gen_buf(c3, 1, &vbo);
    p_bind_buf(c3, GL_ARRAY_BUFFER, vbo);
    p_buf_data(c3, GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    p_en_attr(c3, 0);
    p_attr_ptr(c3, 0, 2, GL_FLOAT, 0, 0, (const void *)0);

    p_bind_tex(c3, GL_TEXTURE_2D, shared_tex);
    p_vp(c3, 0, 0, 16, 16);
    p_draw_arr(c3, GL_TRIANGLES, 0, 6);
    uint8_t out_px[4] = {0, 0, 0, 0};
    p_read_px(c3, 8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out_px);
    /* BGRA (B=220,G=110,R=40,A=255) uploaded -> RGBA readback (R=40,G=110,B=220,A=255) */
    assert(abs((int)out_px[0] - 40) <= 2 && abs((int)out_px[1] - 110) <= 2 &&
           abs((int)out_px[2] - 220) <= 2 && out_px[3] == 255);
    assert(p_get_err(c3) == GL_NO_ERROR);

    /* Also verify sRGB8_ALPHA8 drawable bind succeeds on c2 */
    assert(gliBindViewES(c2, &hs, 0, IOSWINE_GL_SRGB8_ALPHA8) == 1);
    assert(gliBindViewES(c2, NULL, 0, 0) == 1);

    ioswine_gles_host_register_iosurface(mock_surf_id, NULL);
    free(iosurf_px);
    assert(gliDestroyContext(c2) == 0);
    assert(gliDestroyContext(c3) == 0);
    assert(gldDestroyShareGroup(sg) == 0);
    assert(gldDestroyDevice(dev) == 0);

    printf("  Sharegroup + CVOpenGLESTextureCache (0x38e) + sRGB drawable E2E OK\n");
    unsetenv("IOSWINE_GLES_HELPER_SOCK");
    stop_helper(hpid, sock);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    test_slot_offsets();
    test_gli_and_gld_lifecycle();
    test_trace_logging();

    const char *helper_bin = (argc > 1 && argv[1][0]) ? argv[1] : getenv("IOSWINE_GLES_HELPER_BIN");
    const char *tmp_dir = (argc > 2 && argv[2][0]) ? argv[2] : "/tmp/opencode";
    if (!helper_bin && access("build/gles-helper/gles-helper-host", X_OK) == 0) {
        helper_bin = "build/gles-helper/gles-helper-host";
    }

    if (helper_bin) {
        test_helper_unreachable(tmp_dir);
        test_helper_triangle_and_client_arrays(helper_bin, tmp_dir);
        test_helper_yuv420p_and_extensions(helper_bin, tmp_dir, 0);
        test_helper_yuv420p_and_extensions(helper_bin, tmp_dir, 1);
        test_helper_errors_multictx_and_disconnect(helper_bin, tmp_dir);
        test_helper_glkview_lifecycle(helper_bin, tmp_dir);
        test_helper_shutdown_active_client(helper_bin, tmp_dir);
        test_helper_gles3_vao_mapbuf_msaa_texstorage(helper_bin, tmp_dir);
        test_helper_sharegroup_and_cv_iosurface(helper_bin, tmp_dir);
        puts("gles_dispatch_test: Step 0 stub + live IWG1 helper (ES2 + ES3 + VAO + MapBufferRange + MSAA + Sharegroup + CVOpenGLESTextureCache) OK");
    } else {
        puts("gles_dispatch_test: slot offsets, gli*/gld* lifecycle, GLES 2.0 dispatch and trace OK");
    }
    return 0;
}
