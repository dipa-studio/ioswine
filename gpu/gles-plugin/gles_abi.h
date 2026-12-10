/*
 * MIT License
 *
 * IOSwineGLEngine ABI definitions for 23G90 OpenGLES.framework +
 * libGFXShared.dylib (Step 0 stub + Step 2 IWG1 helper wiring).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "dispatch_slots.h"

/* Core GLES 2.0 scalar types. */
typedef uint32_t GLenum;
typedef uint8_t  GLboolean;
typedef uint32_t GLbitfield;
typedef int8_t   GLbyte;
typedef int16_t  GLshort;
typedef int32_t  GLint;
typedef int32_t  GLsizei;
typedef uint8_t  GLubyte;
typedef uint16_t GLushort;
typedef uint32_t GLuint;
typedef float    GLfloat;
typedef float    GLclampf;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;
typedef char     GLchar;

/* Core GLES 2.0 constants. */
#define IOSWINE_GL_FALSE                          0u
#define IOSWINE_GL_TRUE                           1u
#define IOSWINE_GL_NO_ERROR                       0u
#define IOSWINE_GL_INVALID_ENUM                   0x0500u
#define IOSWINE_GL_INVALID_VALUE                  0x0501u
#define IOSWINE_GL_INVALID_OPERATION              0x0502u
#define IOSWINE_GL_OUT_OF_MEMORY                  0x0505u

#define IOSWINE_GL_VENDOR                         0x1F00u
#define IOSWINE_GL_RENDERER                       0x1F01u
#define IOSWINE_GL_VERSION                        0x1F02u
#define IOSWINE_GL_EXTENSIONS                     0x1F03u
#define IOSWINE_GL_SHADING_LANGUAGE_VERSION       0x8B8Cu

#define IOSWINE_GL_DEPTH_WRITEMASK                0x0B72u
#define IOSWINE_GL_DEPTH_CLEAR_VALUE              0x0B73u
#define IOSWINE_GL_VIEWPORT                       0x0BA2u
#define IOSWINE_GL_SCISSOR_BOX                    0x0C10u
#define IOSWINE_GL_COLOR_CLEAR_VALUE              0x0C22u
#define IOSWINE_GL_COLOR_WRITEMASK                0x0C23u
#define IOSWINE_GL_UNPACK_ALIGNMENT               0x0CF5u
#define IOSWINE_GL_PACK_ALIGNMENT                 0x0D05u
#define IOSWINE_GL_MAX_TEXTURE_SIZE               0x0D33u
#define IOSWINE_GL_MAX_VIEWPORT_DIMS              0x0D3Au
#define IOSWINE_GL_SUBPIXEL_BITS                  0x0D50u
#define IOSWINE_GL_RED_BITS                       0x0D52u
#define IOSWINE_GL_GREEN_BITS                     0x0D53u
#define IOSWINE_GL_BLUE_BITS                      0x0D54u
#define IOSWINE_GL_ALPHA_BITS                     0x0D55u
#define IOSWINE_GL_DEPTH_BITS                     0x0D56u
#define IOSWINE_GL_STENCIL_BITS                   0x0D57u
#define IOSWINE_GL_RGBA                           0x1908u
#define IOSWINE_GL_RGBA8                          0x8058u
#define IOSWINE_GL_BGRA_EXT                       0x80E1u
#define IOSWINE_GL_DEPTH_COMPONENT16              0x81A5u
#define IOSWINE_GL_DEPTH_COMPONENT24_OES          0x81A6u
#define IOSWINE_GL_MAJOR_VERSION                  0x821Bu
#define IOSWINE_GL_MINOR_VERSION                  0x821Cu
#define IOSWINE_GL_NUM_EXTENSIONS                 0x821Du
#define IOSWINE_GL_TEXTURE0                       0x84C0u
#define IOSWINE_GL_ACTIVE_TEXTURE                 0x84E0u
#define IOSWINE_GL_MAX_RENDERBUFFER_SIZE          0x84E8u
#define IOSWINE_GL_MAX_VERTEX_ATTRIBS             0x8869u
#define IOSWINE_GL_MAX_TEXTURE_IMAGE_UNITS        0x8872u
#define IOSWINE_GL_ARRAY_BUFFER                   0x8892u
#define IOSWINE_GL_ELEMENT_ARRAY_BUFFER           0x8893u
#define IOSWINE_GL_ARRAY_BUFFER_BINDING           0x8894u
#define IOSWINE_GL_ELEMENT_ARRAY_BUFFER_BINDING   0x8895u
#define IOSWINE_GL_DEPTH24_STENCIL8_OES           0x88F0u
#define IOSWINE_GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS 0x8B4Cu
#define IOSWINE_GL_MAX_COMBINED_TEX_IMAGE_UNITS   0x8B4Du
#define IOSWINE_GL_DELETE_STATUS                  0x8B80u
#define IOSWINE_GL_COMPILE_STATUS                 0x8B81u
#define IOSWINE_GL_LINK_STATUS                    0x8B82u
#define IOSWINE_GL_VALIDATE_STATUS                0x8B83u
#define IOSWINE_GL_INFO_LOG_LENGTH                0x8B84u
#define IOSWINE_GL_ATTACHED_SHADERS               0x8B85u
#define IOSWINE_GL_ACTIVE_UNIFORMS                0x8B86u
#define IOSWINE_GL_ACTIVE_UNIFORM_MAX_LENGTH      0x8B87u
#define IOSWINE_GL_SHADER_SOURCE_LENGTH           0x8B88u
#define IOSWINE_GL_ACTIVE_ATTRIBUTES              0x8B89u
#define IOSWINE_GL_ACTIVE_ATTRIBUTE_MAX_LENGTH    0x8B8Au
#define IOSWINE_GL_CURRENT_PROGRAM                0x8B8Du
#define IOSWINE_GL_SRGB8_ALPHA8                   0x8C43u
#define IOSWINE_GL_FRAMEBUFFER_BINDING            0x8CA6u
#define IOSWINE_GL_RENDERBUFFER_BINDING           0x8CA7u
#define IOSWINE_GL_FRAMEBUFFER_COMPLETE           0x8CD5u
#define IOSWINE_GL_COLOR_ATTACHMENT0              0x8CE0u
#define IOSWINE_GL_FRAMEBUFFER                    0x8D40u
#define IOSWINE_GL_RENDERBUFFER                   0x8D41u
#define IOSWINE_GL_RENDERBUFFER_WIDTH             0x8D42u
#define IOSWINE_GL_RENDERBUFFER_HEIGHT            0x8D43u
#define IOSWINE_GL_RENDERBUFFER_INTERNAL_FORMAT   0x8D44u
#define IOSWINE_GL_RENDERBUFFER_RED_SIZE          0x8D50u
#define IOSWINE_GL_RENDERBUFFER_GREEN_SIZE        0x8D51u
#define IOSWINE_GL_RENDERBUFFER_BLUE_SIZE         0x8D52u
#define IOSWINE_GL_RENDERBUFFER_ALPHA_SIZE        0x8D53u
#define IOSWINE_GL_RENDERBUFFER_DEPTH_SIZE        0x8D54u
#define IOSWINE_GL_RENDERBUFFER_STENCIL_SIZE      0x8D55u
#define IOSWINE_GL_MAX_VERTEX_UNIFORM_VECTORS     0x8DFBu
#define IOSWINE_GL_MAX_VARYING_VECTORS            0x8DFCu
#define IOSWINE_GL_MAX_FRAGMENT_UNIFORM_VECTORS   0x8DFDu

/* GLI driver/device identity matching libGFXShared (23G90):
 *   gldGetVersion returns driver_id = 0x00000200 (bits outside 0x0000ff00 == 0, != 0x400).
 *   libGFXShared computes plugin->driver_id = driver_id | 0x20000 = 0x00020200,
 *   and device->device_id = (1 << 24) | plugin->driver_id = 0x01020200.
 */
#define IOSWINE_GLD_DRIVER_ID_RAW   0x00000200u
#define IOSWINE_GLD_DRIVER_ID       0x00020200u
#define IOSWINE_GLD_RENDERER_ID     0x01020200u
/* Bit 8 (0x100) required by EAGLSharegroup for ES 1.1 / ES 2.0.
 * Bit 17 (0x20000) required by 23G90 EAGLSharegroup (0x240a8d628) for ES 3.0. */
#define IOSWINE_GLI_OS_SUPPORT_ES2  0x00000100u
#define IOSWINE_GLI_OS_SUPPORT_ES3  0x00020100u

/* Context API flags passed by 23G90 -[EAGLContext commonInitWithAPI:properties:] (0x240a8e950). */
#define IOSWINE_GLI_CTX_FLAG_ES1    0x00000010u
#define IOSWINE_GLI_CTX_FLAG_ES2    0x00000020u
#define IOSWINE_GLI_CTX_FLAG_ES3    0x00000040u

/* 23G90 gliSetInteger selectors from -[EAGLContext texImageIOSurface:...] (0x240a8d358). */
#define IOSWINE_GLI_PARAM_TEX_IMAGE_IOSURFACE 0x38e
#define IOSWINE_GLI_PARAM_TEX_IMAGE_INVERT    0x399

#define IOSWINE_GL_CTX_MAGIC        0x49474C32u /* "IGL2" */
#define IOSWINE_FBO_RBO_MAP_CAP     64u
#define IOSWINE_MAX_CLIENT_ATTRIBS  32u
#define IOSWINE_MAX_EXT_TOKENS      24u
#define IOSWINE_MAX_MAPPED_BUFS     8u

/* 23G90 GLIPixelFormat: EAGLSharegroup reads +0 (next), +8 (renderer_id), +12 (os_support). */
typedef struct GLIPixelFormat {
    struct GLIPixelFormat *next;
    uint32_t renderer_id;
    uint32_t os_support;
    uint32_t reserved[28];
} GLIPixelFormat;

_Static_assert(offsetof(GLIPixelFormat, next) == 0, "GLIPixelFormat.next offset");
_Static_assert(offsetof(GLIPixelFormat, renderer_id) == 8, "GLIPixelFormat.renderer_id offset");
_Static_assert(offsetof(GLIPixelFormat, os_support) == 12, "GLIPixelFormat.os_support offset");

/* 23G90 GLIRendererInfo: gliQueryRendererInfo allocates 0x88 (136) bytes per entry. */
typedef struct GLIRendererInfo {
    struct GLIRendererInfo *next;
    uint32_t renderer_id;
    uint32_t os_support;
    uint32_t reserved[30];
} GLIRendererInfo;

_Static_assert(sizeof(GLIRendererInfo) == 136, "GLIRendererInfo size");

#ifdef IOSWINE_GLES_HOST_TEST
/* Mock IOSurface/drawable object accepted by gliBindViewES in host helper tests. */
#define IOSWINE_HOST_SURFACE_MAGIC 0x48535552u /* "HSUR" */
typedef struct IOSwineHostSurface {
    uint32_t magic;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    uint32_t seed;
    uint8_t *pixels;
    uint32_t bind_count;
    uint32_t unbind_count;
    uint32_t contents_changes;
    void (*queue_update)(void *arg, void (*run)(void *)); /* optional mock main queue */
    int32_t  published;
} IOSwineHostSurface;
#endif

typedef struct IOSwineFboRboEntry {
    GLuint fbo;
    GLuint color_rbo;
} IOSwineFboRboEntry;

typedef struct IOSwineClientAttrib {
    uint8_t     is_client;
    uint8_t     normalized;
    int16_t     size;
    GLenum      type;
    GLsizei     stride;
    const void *ptr;
} IOSwineClientAttrib;

typedef struct IOSwineMappedBuf {
    uint32_t target;
    uint32_t buf_id;
    uint32_t offset;
    uint32_t length;
    uint32_t access;
    uint8_t *data;
} IOSwineMappedBuf;

typedef struct IOSwineGLContext {
    uint32_t magic;
    uint32_t api_flags;
    void    *shared_state;
    void    *bound_window;
    void    *profiler_storage;
    int32_t  multi_threaded;

    GLenum   gl_error;
    GLfloat  clear_color[4];
    GLfloat  clear_depth;
    GLint    clear_stencil;
    GLint    viewport[4];
    GLint    scissor[4];

    GLenum   active_texture;
    GLuint   bound_fbo;
    GLuint   bound_read_fbo;
    GLuint   bound_rbo;
    GLuint   bound_array_buf;
    GLuint   bound_elem_buf;
    GLuint   bound_copy_read_buf;
    GLuint   bound_copy_write_buf;
    GLuint   bound_uniform_buf;
    GLuint   bound_pixel_pack_buf;
    GLuint   bound_pixel_unpack_buf;
    GLuint   bound_tex_2d;
    GLuint   bound_vao;
    GLuint   current_program;

    GLint    rb_width;
    GLint    rb_height;
    GLenum   rb_format;
    GLint    pack_alignment;
    GLint    unpack_alignment;

    GLuint   next_tex;
    GLuint   next_buf;
    GLuint   next_fbo;
    GLuint   next_rbo;
    GLuint   next_vao;
    GLuint   next_shader;
    GLuint   next_program;
    GLuint   next_query;

    uint64_t gl_call_count;
    uint64_t present_count;

    /* Step 2: IWG1 helper & drawable IOSurface state. */
    int32_t  remote;
    int32_t  is_es3;
    uint32_t helper_ctx_id;
    uint32_t helper_caps;
    uint32_t helper_max_tex_size;
    uint32_t helper_max_surf_dim;
    int32_t  helper_max_samples;
    void    *bound_surface;
    void    *bound_layer;
    struct IOSwineLayerUpdate *pending_layer_update;
    int32_t  native_attached;
    GLuint   view_rbo;
    GLuint   view_fbo;
    uint32_t surface_w;
    uint32_t surface_h;
    uint8_t  color_mask[4];
    uint8_t  depth_mask;
    uint8_t  reserved_masks[3];

    IOSwineFboRboEntry  fbo_rbo_map[IOSWINE_FBO_RBO_MAP_CAP];
    uint32_t            attrib_enabled_mask;
    IOSwineClientAttrib client_attribs[IOSWINE_MAX_CLIENT_ATTRIBS];
    GLuint              scratch_vbo;
    GLuint              scratch_ebo;

    IOSwineMappedBuf    mapped_bufs[IOSWINE_MAX_MAPPED_BUFS];

    char renderer_str[160];
    char extensions_str[512];
    char ext_tokens_buf[512];
    const char *ext_tokens[IOSWINE_MAX_EXT_TOKENS];
    uint32_t ext_token_count;
} IOSwineGLContext;

typedef IOSwineGLContext *GLIContext;

/* Dispatch population, FBO/RBO mapping, and tracing helpers. */
void   ioswine_gles_init_context(IOSwineGLContext *ctx, uint32_t api_flags, void *shared_state);
void   ioswine_gles_populate_dispatch(GLIFunctionDispatch *disp);
void   ioswine_gles_rebuild_ext_tokens(IOSwineGLContext *ctx);
void   ioswine_gles_cleanup_mapped_bufs(IOSwineGLContext *ctx);
int    ioswine_gles_upload_tex_image_2d(IOSwineGLContext *ctx, GLenum target, GLint level,
                                        GLint internalformat, GLsizei width, GLsizei height,
                                        GLenum format, GLenum type, const void *pixels);
#ifdef IOSWINE_GLES_HOST_TEST
void   ioswine_gles_host_register_iosurface(uint32_t id, IOSwineHostSurface *surf);
#endif
ioswine_gli_fn_t ioswine_gles_sign_function(ioswine_gli_fn_t fn);
void   ioswine_gles_record_fbo_rbo(IOSwineGLContext *ctx, GLuint fbo, GLuint rbo);
GLuint ioswine_gles_find_fbo_for_rbo(const IOSwineGLContext *ctx, GLuint rbo);
void   ioswine_gles_forget_fbo(IOSwineGLContext *ctx, GLuint fbo);
void   ioswine_gles_forget_rbo(IOSwineGLContext *ctx, GLuint rbo);
int    ioswine_gles_trace_enabled(void);
void   ioswine_gles_set_trace(int on);
void   ioswine_gles_trace_log(const char *msg);
void   ioswine_gles_diag_log(const char *msg);

/* All 20 23G90 GLEngine gli* entry points. */
void gliInitializeLibrary(const uint32_t *services, const uint8_t *flags, uint32_t count,
                          void *mem_func, uint32_t os_flags);
void gliTerminateLibrary(void);
int  gliGetVersion(int *major, int *minor, int *features);
int  gliChoosePixelFormat(GLIPixelFormat **out_pf, const int *attribs);
int  gliDestroyPixelFormat(GLIPixelFormat *pf);
int  gliQueryRendererInfo(GLIRendererInfo **out_info, uint32_t display_mask);
int  gliDestroyRendererInfo(GLIRendererInfo *info);
int  gliCreateContext(GLIContext *out_ctx, const GLIPixelFormat *pf, GLIContext share_ctx,
                      GLIFunctionDispatch *front_disp, GLIFunctionDispatch *back_disp, uint32_t flags);
int  gliCreateContextWithShared(GLIContext *out_ctx, const GLIPixelFormat *pf, void *shared_state,
                                GLIFunctionDispatch *front_disp, GLIFunctionDispatch *back_disp,
                                uint32_t flags);
int  gliDestroyContext(GLIContext ctx);
int  gliAttachDrawable(GLIContext ctx, int type, void *drawable, int virtual_screen);
int  gliAttachDrawableWithOptions(GLIContext ctx, int type, void *drawable, int virtual_screen,
                                  uint32_t options);
int  gliSetInteger(GLIContext ctx, int pname, const int *params);
int  gliGetInteger(GLIContext ctx, int pname, int *params);
void gliGetAttribute(GLIContext ctx, int attrib, void *value);
void gliSetAttribute(GLIContext ctx, int attrib, const void *value);
int  gliCopyAttributes(GLIContext dst, GLIContext src, uint32_t mask);
int  gliGetMemoryAnnotationList(void *a, void *b, void *c);
int  gliBindViewES(GLIContext ctx, void *native_window, int retained, uint32_t internal_format);
int  gliPresentViewES(GLIContext ctx, int after_min_duration, double time);
