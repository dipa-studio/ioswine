/* SPDX-License-Identifier: MIT
 * gles_helper.c — Headless EGL + OpenGL ES 2.0 helper daemon for ioswine.
 *
 * Dynamically loads libEGL and libGLESv2 via dlopen() so one MIT C11 binary
 * runs on Linux PC (Mesa surfaceless/llvmpipe or GPU) and arm64 Android
 * (/system/lib64/libEGL.so + /system/lib64/libGLESv2.so) with DT_NEEDED
 * restricted to libc.so, libdl.so, and libm.so.
 *
 * Usage:
 *   gles-helper --probe
 *   gles-helper [--serve] <socket_path> [--once] [--quiet]
 */
#define _POSIX_C_SOURCE 200809L

#include "gles_wire.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Minimal Khronos EGL & GLES 2.0 ABI definitions (LP64 Linux / Android)     */
/* ------------------------------------------------------------------------- */

typedef int32_t      EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef intptr_t     EGLAttrib;
typedef void        *EGLDisplay;
typedef void        *EGLConfig;
typedef void        *EGLSurface;
typedef void        *EGLContext;
typedef void        *EGLNativeDisplayType;
typedef void        *EGLDeviceEXT;

#define EGL_FALSE                       0u
#define EGL_TRUE                        1u
#define EGL_DEFAULT_DISPLAY             ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY                  ((EGLDisplay)0)
#define EGL_NO_CONFIG                   ((EGLConfig)0)
#define EGL_NO_SURFACE                  ((EGLSurface)0)
#define EGL_NO_CONTEXT                  ((EGLContext)0)
#define EGL_SUCCESS                     0x3000
#define EGL_ALPHA_SIZE                  0x3021
#define EGL_BLUE_SIZE                   0x3022
#define EGL_GREEN_SIZE                  0x3023
#define EGL_RED_SIZE                    0x3024
#define EGL_DEPTH_SIZE                  0x3025
#define EGL_STENCIL_SIZE                0x3026
#define EGL_SURFACE_TYPE                0x3033
#define EGL_PBUFFER_BIT                 0x0001
#define EGL_NONE                        0x3038
#define EGL_RENDERABLE_TYPE             0x3040
#define EGL_VENDOR                      0x3053
#define EGL_VERSION                     0x3054
#define EGL_EXTENSIONS                  0x3055
#define EGL_HEIGHT                      0x3056
#define EGL_WIDTH                       0x3057
#define EGL_CONTEXT_CLIENT_VERSION      0x3098
#define EGL_OPENGL_ES_API               0x30A0
#define EGL_OPENGL_ES2_BIT              0x0004
#define EGL_PLATFORM_DEVICE_EXT         0x313Fu
#define EGL_PLATFORM_SURFACELESS_MESA   0x31DDu

typedef uint32_t GLenum;
typedef uint32_t GLbitfield;
typedef uint32_t GLuint;
typedef int32_t  GLint;
typedef int32_t  GLsizei;
typedef uint8_t  GLboolean;
typedef float    GLfloat;
typedef char     GLchar;
typedef uint8_t  GLubyte;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;

#define GL_FIXED                        0x140Cu
#define GL_MAJOR_VERSION                0x821Bu
#define GL_MINOR_VERSION                0x821Cu
#define GL_NUM_EXTENSIONS               0x821Du

/* Dynamic EGL + GLES 2.0 function dispatch tables */
typedef struct {
    void *egl_lib;
    void *gl_lib;

    EGLDisplay (*eglGetDisplay)(EGLNativeDisplayType);
    EGLDisplay (*eglGetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
    EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
    EGLBoolean (*eglQueryDevicesEXT)(EGLint, EGLDeviceEXT *, EGLint *);
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint *, EGLint *);
    EGLBoolean (*eglTerminate)(EGLDisplay);
    EGLBoolean (*eglBindAPI)(EGLenum);
    const char *(*eglQueryString)(EGLDisplay, EGLint);
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext);
    EGLSurface (*eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
    EGLBoolean (*eglDestroySurface)(EGLDisplay, EGLSurface);
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLBoolean (*eglReleaseThread)(void);
    EGLint     (*eglGetError)(void);
    void      *(*eglGetProcAddress)(const char *);

    const GLubyte *(*glGetString)(GLenum);
    void           (*glGetIntegerv)(GLenum, GLint *);
    GLenum         (*glGetError)(void);
    void           (*glViewport)(GLint, GLint, GLsizei, GLsizei);
    void           (*glScissor)(GLint, GLint, GLsizei, GLsizei);
    void           (*glEnable)(GLenum);
    void           (*glDisable)(GLenum);
    void           (*glBlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
    void           (*glBlendEquationSeparate)(GLenum, GLenum);
    void           (*glBlendColor)(GLfloat, GLfloat, GLfloat, GLfloat);
    void           (*glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    void           (*glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
    void           (*glClear)(GLbitfield);
    void           (*glClearDepthf)(GLfloat);
    void           (*glClearStencil)(GLint);
    void           (*glDepthFunc)(GLenum);
    void           (*glDepthMask)(GLboolean);
    void           (*glCullFace)(GLenum);
    void           (*glFrontFace)(GLenum);
    void           (*glPixelStorei)(GLenum, GLint);
    void           (*glActiveTexture)(GLenum);

    GLuint (*glCreateShader)(GLenum);
    void   (*glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void   (*glCompileShader)(GLuint);
    void   (*glGetShaderiv)(GLuint, GLenum, GLint *);
    void   (*glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void   (*glDeleteShader)(GLuint);
    GLuint (*glCreateProgram)(void);
    void   (*glAttachShader)(GLuint, GLuint);
    void   (*glDetachShader)(GLuint, GLuint);
    void   (*glBindAttribLocation)(GLuint, GLuint, const GLchar *);
    void   (*glLinkProgram)(GLuint);
    void   (*glGetProgramiv)(GLuint, GLenum, GLint *);
    void   (*glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void   (*glUseProgram)(GLuint);
    void   (*glDeleteProgram)(GLuint);
    GLint  (*glGetUniformLocation)(GLuint, const GLchar *);
    GLint  (*glGetAttribLocation)(GLuint, const GLchar *);
    void   (*glUniform1iv)(GLint, GLsizei, const GLint *);
    void   (*glUniform2iv)(GLint, GLsizei, const GLint *);
    void   (*glUniform3iv)(GLint, GLsizei, const GLint *);
    void   (*glUniform4iv)(GLint, GLsizei, const GLint *);
    void   (*glUniform1fv)(GLint, GLsizei, const GLfloat *);
    void   (*glUniform2fv)(GLint, GLsizei, const GLfloat *);
    void   (*glUniform3fv)(GLint, GLsizei, const GLfloat *);
    void   (*glUniform4fv)(GLint, GLsizei, const GLfloat *);
    void   (*glUniformMatrix2fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void   (*glUniformMatrix3fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void   (*glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *);

    void (*glGenBuffers)(GLsizei, GLuint *);
    void (*glDeleteBuffers)(GLsizei, const GLuint *);
    void (*glBindBuffer)(GLenum, GLuint);
    void (*glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
    void (*glBufferSubData)(GLenum, GLintptr, GLsizeiptr, const void *);
    void (*glEnableVertexAttribArray)(GLuint);
    void (*glDisableVertexAttribArray)(GLuint);
    void (*glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);

    void   (*glGenTextures)(GLsizei, GLuint *);
    void   (*glDeleteTextures)(GLsizei, const GLuint *);
    void   (*glBindTexture)(GLenum, GLuint);
    void   (*glTexParameteri)(GLenum, GLenum, GLint);
    void   (*glTexParameterf)(GLenum, GLenum, GLfloat);
    void   (*glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void   (*glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
    void   (*glGenFramebuffers)(GLsizei, GLuint *);
    void   (*glDeleteFramebuffers)(GLsizei, const GLuint *);
    void   (*glBindFramebuffer)(GLenum, GLuint);
    void   (*glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*glCheckFramebufferStatus)(GLenum);
    void   (*glGenRenderbuffers)(GLsizei, GLuint *);
    void   (*glDeleteRenderbuffers)(GLsizei, const GLuint *);
    void   (*glBindRenderbuffer)(GLenum, GLuint);
    void   (*glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
    void   (*glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
    void   (*glGetRenderbufferParameteriv)(GLenum, GLenum, GLint *);
    void   (*glDrawArrays)(GLenum, GLint, GLsizei);
    void   (*glDrawElements)(GLenum, GLsizei, GLenum, const void *);
    void   (*glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
    void   (*glFlush)(void);
    void   (*glFinish)(void);
    void   (*glGenerateMipmap)(GLenum);

    /* Optional GLES 3.0 / OES / EXT entry points */
    void   (*glGenVertexArrays)(GLsizei, GLuint *);
    void   (*glDeleteVertexArrays)(GLsizei, const GLuint *);
    void   (*glBindVertexArray)(GLuint);
    void   (*glTexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    void   (*glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
    void   (*glRenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    void   (*glInvalidateFramebuffer)(GLenum, GLsizei, const GLenum *);
    void   (*glDrawBuffers)(GLsizei, const GLenum *);
    void   (*glReadBuffer)(GLenum);
    void   (*glCopyBufferSubData)(GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr);
    void   (*glClearBufferfv)(GLenum, GLint, const GLfloat *);
    void   (*glClearBufferiv)(GLenum, GLint, const GLint *);
    void   (*glClearBufferuiv)(GLenum, GLint, const GLuint *);
    void   (*glClearBufferfi)(GLenum, GLint, GLfloat, GLint);
    void   (*glVertexAttribDivisor)(GLuint, GLuint);
    void   (*glDrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei);
    void   (*glDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
} GlesApi;

typedef struct {
    GlesApi    api;
    EGLDisplay dpy;
    EGLConfig  cfg;
    EGLint     egl_major;
    EGLint     egl_minor;
    bool       has_surfaceless;
    bool       has_tex_bgra;
    bool       has_tex_rg;
    bool       has_packed_ds;
    bool       has_depth24;
    bool       has_gles3;
    bool       has_vao;
    bool       has_srgb;
    bool       has_multisample;
    int32_t    max_samples;
    uint32_t   caps;
    uint32_t   max_tex_size;
    char       platform_name[32];
    char       hello_info[512];
} GlesBackend;

static GlesBackend g_backend;
static volatile sig_atomic_t g_stop = 0;
static bool g_quiet = false;

static void log_msg(const char *fmt, ...) {
    if (g_quiet)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "gles-helper: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void on_term_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

/* ------------------------------------------------------------------------- */
/* Growable byte buffer                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint8_t *data;
    size_t   size;
    size_t   cap;
} ByteBuf;

static void buf_reset(ByteBuf *b) {
    b->size = 0;
}

static void buf_free(ByteBuf *b) {
    free(b->data);
    b->data = NULL;
    b->size = 0;
    b->cap = 0;
}

static bool buf_reserve(ByteBuf *b, size_t need) {
    if (need > IWG_MAX_MESSAGE)
        return false;
    if (need <= b->cap)
        return true;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > IWG_MAX_MESSAGE / 2) {
            cap = IWG_MAX_MESSAGE;
            break;
        }
        cap *= 2;
    }
    if (cap < need)
        return false;
    uint8_t *p = realloc(b->data, cap);
    if (!p)
        return false;
    b->data = p;
    b->cap = cap;
    return true;
}

static bool buf_append(ByteBuf *b, const void *src, size_t n) {
    if (n == 0)
        return true;
    if (!src || n > IWG_MAX_MESSAGE - b->size)
        return false;
    if (!buf_reserve(b, b->size + n))
        return false;
    memcpy(b->data + b->size, src, n);
    b->size += n;
    return true;
}

static IwgStatus set_err(ByteBuf *out, IwgStatus status, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    size_t len = (size_t)n;
    if (len >= sizeof(msg))
        len = sizeof(msg) - 1;
    buf_reset(out);
    (void)buf_append(out, msg, len);
    return status;
}

/* ------------------------------------------------------------------------- */
/* Dynamic library & EGL/GLES initialization                                 */
/* ------------------------------------------------------------------------- */

static bool load_sym(void *lib, const char *name, void *dst_fn_ptr) {
    void *sym = dlsym(lib, name);
    if (!sym)
        return false;
    memcpy(dst_fn_ptr, &sym, sizeof(sym));
    return true;
}

static bool load_gl_sym(GlesApi *api, const char *name, void *dst_fn_ptr) {
    void *sym = dlsym(api->gl_lib, name);
    if (!sym && api->eglGetProcAddress)
        sym = api->eglGetProcAddress(name);
    if (!sym) {
        fprintf(stderr, "gles-helper: missing GLES2 symbol: %s\n", name);
        return false;
    }
    memcpy(dst_fn_ptr, &sym, sizeof(sym));
    return true;
}

static void load_egl_opt(GlesApi *api, const char *name, void *dst_fn_ptr) {
    void *sym = dlsym(api->egl_lib, name);
    if (!sym && api->eglGetProcAddress)
        sym = api->eglGetProcAddress(name);
    if (sym)
        memcpy(dst_fn_ptr, &sym, sizeof(sym));
}

static void load_gl_opt(GlesApi *api, const char *name, const char *fallback, void *dst_fn_ptr) {
    void *sym = dlsym(api->gl_lib, name);
    if (!sym && api->eglGetProcAddress)
        sym = api->eglGetProcAddress(name);
    if (!sym && fallback) {
        sym = dlsym(api->gl_lib, fallback);
        if (!sym && api->eglGetProcAddress)
            sym = api->eglGetProcAddress(fallback);
    }
    if (sym)
        memcpy(dst_fn_ptr, &sym, sizeof(sym));
}

static bool has_ext_token(const char *exts, const char *token) {
    if (!exts || !token || !*token)
        return false;
    size_t tlen = strlen(token);
    const char *p = exts;
    while ((p = strstr(p, token)) != NULL) {
        bool left_ok = (p == exts || p[-1] == ' ');
        bool right_ok = (p[tlen] == '\0' || p[tlen] == ' ');
        if (left_ok && right_ok)
            return true;
        p += tlen;
    }
    return false;
}

static void *dlopen_candidates(const char *env_name, const char *const *names) {
    const char *override = getenv(env_name);
    if (override && *override) {
        void *h = dlopen(override, RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
        fprintf(stderr, "gles-helper: dlopen(%s=%s) failed: %s\n",
                env_name, override, dlerror());
        return NULL;
    }
    for (size_t i = 0; names[i] != NULL; i++) {
        void *h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (h)
            return h;
    }
    fprintf(stderr, "gles-helper: failed to dlopen %s (%s)\n",
            names[0], dlerror());
    return NULL;
}

static bool load_egl_gles_api(GlesApi *api) {
#ifdef __ANDROID__
    static const char *const egl_names[] = {
        "libEGL.so", "/system/lib64/libEGL.so", NULL
    };
    static const char *const gl_names[] = {
        "libGLESv2.so", "/system/lib64/libGLESv2.so", NULL
    };
#else
    static const char *const egl_names[] = {
        "libEGL.so.1", "libEGL.so", NULL
    };
    static const char *const gl_names[] = {
        "libGLESv2.so.2", "libGLESv2.so", NULL
    };
#endif

    api->egl_lib = dlopen_candidates("IOSWINE_GLES_EGL_LIB", egl_names);
    if (!api->egl_lib)
        return false;
    api->gl_lib = dlopen_candidates("IOSWINE_GLES_GL_LIB", gl_names);
    if (!api->gl_lib)
        return false;

#define REQ_EGL(fn) do { \
    if (!load_sym(api->egl_lib, #fn, &api->fn)) { \
        fprintf(stderr, "gles-helper: missing EGL symbol: %s\n", #fn); \
        return false; \
    } \
} while (0)

    REQ_EGL(eglGetDisplay);
    REQ_EGL(eglInitialize);
    REQ_EGL(eglTerminate);
    REQ_EGL(eglQueryString);
    REQ_EGL(eglChooseConfig);
    REQ_EGL(eglCreateContext);
    REQ_EGL(eglDestroyContext);
    REQ_EGL(eglCreatePbufferSurface);
    REQ_EGL(eglDestroySurface);
    REQ_EGL(eglMakeCurrent);
    REQ_EGL(eglGetError);
    REQ_EGL(eglGetProcAddress);
#undef REQ_EGL

    load_egl_opt(api, "eglBindAPI", &api->eglBindAPI);
    load_egl_opt(api, "eglReleaseThread", &api->eglReleaseThread);
    load_egl_opt(api, "eglGetPlatformDisplay", &api->eglGetPlatformDisplay);
    load_egl_opt(api, "eglGetPlatformDisplayEXT", &api->eglGetPlatformDisplayEXT);
    load_egl_opt(api, "eglQueryDevicesEXT", &api->eglQueryDevicesEXT);

#define REQ_GL(fn) do { \
    if (!load_gl_sym(api, #fn, &api->fn)) \
        return false; \
} while (0)

    REQ_GL(glGetString);
    REQ_GL(glGetIntegerv);
    REQ_GL(glGetError);
    REQ_GL(glViewport);
    REQ_GL(glScissor);
    REQ_GL(glEnable);
    REQ_GL(glDisable);
    REQ_GL(glBlendFuncSeparate);
    REQ_GL(glBlendEquationSeparate);
    REQ_GL(glBlendColor);
    REQ_GL(glColorMask);
    REQ_GL(glClearColor);
    REQ_GL(glClear);
    REQ_GL(glClearDepthf);
    REQ_GL(glClearStencil);
    REQ_GL(glDepthFunc);
    REQ_GL(glDepthMask);
    REQ_GL(glCullFace);
    REQ_GL(glFrontFace);
    REQ_GL(glPixelStorei);
    REQ_GL(glActiveTexture);

    REQ_GL(glCreateShader);
    REQ_GL(glShaderSource);
    REQ_GL(glCompileShader);
    REQ_GL(glGetShaderiv);
    REQ_GL(glGetShaderInfoLog);
    REQ_GL(glDeleteShader);
    REQ_GL(glCreateProgram);
    REQ_GL(glAttachShader);
    REQ_GL(glDetachShader);
    REQ_GL(glBindAttribLocation);
    REQ_GL(glLinkProgram);
    REQ_GL(glGetProgramiv);
    REQ_GL(glGetProgramInfoLog);
    REQ_GL(glUseProgram);
    REQ_GL(glDeleteProgram);
    REQ_GL(glGetUniformLocation);
    REQ_GL(glGetAttribLocation);
    REQ_GL(glUniform1iv);
    REQ_GL(glUniform2iv);
    REQ_GL(glUniform3iv);
    REQ_GL(glUniform4iv);
    REQ_GL(glUniform1fv);
    REQ_GL(glUniform2fv);
    REQ_GL(glUniform3fv);
    REQ_GL(glUniform4fv);
    REQ_GL(glUniformMatrix2fv);
    REQ_GL(glUniformMatrix3fv);
    REQ_GL(glUniformMatrix4fv);

    REQ_GL(glGenBuffers);
    REQ_GL(glDeleteBuffers);
    REQ_GL(glBindBuffer);
    REQ_GL(glBufferData);
    REQ_GL(glBufferSubData);
    REQ_GL(glEnableVertexAttribArray);
    REQ_GL(glDisableVertexAttribArray);
    REQ_GL(glVertexAttribPointer);

    REQ_GL(glGenTextures);
    REQ_GL(glDeleteTextures);
    REQ_GL(glBindTexture);
    REQ_GL(glTexParameteri);
    REQ_GL(glTexParameterf);
    REQ_GL(glTexImage2D);
    REQ_GL(glTexSubImage2D);
    REQ_GL(glGenFramebuffers);
    REQ_GL(glDeleteFramebuffers);
    REQ_GL(glBindFramebuffer);
    REQ_GL(glFramebufferTexture2D);
    REQ_GL(glCheckFramebufferStatus);
    REQ_GL(glGenRenderbuffers);
    REQ_GL(glDeleteRenderbuffers);
    REQ_GL(glBindRenderbuffer);
    REQ_GL(glRenderbufferStorage);
    REQ_GL(glFramebufferRenderbuffer);
    REQ_GL(glGetRenderbufferParameteriv);
    REQ_GL(glDrawArrays);
    REQ_GL(glDrawElements);
    REQ_GL(glReadPixels);
    REQ_GL(glFlush);
    REQ_GL(glFinish);
    REQ_GL(glGenerateMipmap);
#undef REQ_GL

    load_gl_opt(api, "glGenVertexArrays", "glGenVertexArraysOES", &api->glGenVertexArrays);
    load_gl_opt(api, "glDeleteVertexArrays", "glDeleteVertexArraysOES", &api->glDeleteVertexArrays);
    load_gl_opt(api, "glBindVertexArray", "glBindVertexArrayOES", &api->glBindVertexArray);
    load_gl_opt(api, "glTexStorage2D", "glTexStorage2DEXT", &api->glTexStorage2D);
    load_gl_opt(api, "glBlitFramebuffer", NULL, &api->glBlitFramebuffer);
    load_gl_opt(api, "glRenderbufferStorageMultisample", "glRenderbufferStorageMultisampleEXT",
                &api->glRenderbufferStorageMultisample);
    load_gl_opt(api, "glInvalidateFramebuffer", "glDiscardFramebufferEXT", &api->glInvalidateFramebuffer);
    load_gl_opt(api, "glDrawBuffers", "glDrawBuffersEXT", &api->glDrawBuffers);
    load_gl_opt(api, "glReadBuffer", NULL, &api->glReadBuffer);
    load_gl_opt(api, "glCopyBufferSubData", NULL, &api->glCopyBufferSubData);
    load_gl_opt(api, "glClearBufferfv", NULL, &api->glClearBufferfv);
    load_gl_opt(api, "glClearBufferiv", NULL, &api->glClearBufferiv);
    load_gl_opt(api, "glClearBufferuiv", NULL, &api->glClearBufferuiv);
    load_gl_opt(api, "glClearBufferfi", NULL, &api->glClearBufferfi);
    load_gl_opt(api, "glVertexAttribDivisor", "glVertexAttribDivisorEXT", &api->glVertexAttribDivisor);
    load_gl_opt(api, "glDrawArraysInstanced", "glDrawArraysInstancedEXT", &api->glDrawArraysInstanced);
    load_gl_opt(api, "glDrawElementsInstanced", "glDrawElementsInstancedEXT", &api->glDrawElementsInstanced);

    return true;
}

static bool try_open_surfaceless(GlesBackend *b) {
    const char *client_exts = b->api.eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (client_exts && !has_ext_token(client_exts, "EGL_MESA_platform_surfaceless"))
        return false;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    if (b->api.eglGetPlatformDisplay) {
        dpy = b->api.eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                           EGL_DEFAULT_DISPLAY, NULL);
    } else if (b->api.eglGetPlatformDisplayEXT) {
        dpy = b->api.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA,
                                              EGL_DEFAULT_DISPLAY, NULL);
    }
    if (dpy == EGL_NO_DISPLAY)
        return false;
    EGLint maj = 0, min = 0;
    if (!b->api.eglInitialize(dpy, &maj, &min))
        return false;
    b->dpy = dpy;
    b->egl_major = maj;
    b->egl_minor = min;
    snprintf(b->platform_name, sizeof(b->platform_name), "surfaceless-mesa");
    return true;
}

static bool try_open_default(GlesBackend *b) {
    EGLDisplay dpy = b->api.eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY)
        return false;
    EGLint maj = 0, min = 0;
    if (!b->api.eglInitialize(dpy, &maj, &min))
        return false;
    b->dpy = dpy;
    b->egl_major = maj;
    b->egl_minor = min;
    snprintf(b->platform_name, sizeof(b->platform_name), "default");
    return true;
}

static bool try_open_device(GlesBackend *b) {
    if (!b->api.eglQueryDevicesEXT || !b->api.eglGetPlatformDisplayEXT)
        return false;
    EGLDeviceEXT devs[8];
    EGLint ndev = 0;
    if (!b->api.eglQueryDevicesEXT(8, devs, &ndev) || ndev <= 0)
        return false;
    for (EGLint i = 0; i < ndev; i++) {
        EGLDisplay dpy = b->api.eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT,
                                                         devs[i], NULL);
        if (dpy == EGL_NO_DISPLAY)
            continue;
        EGLint maj = 0, min = 0;
        if (b->api.eglInitialize(dpy, &maj, &min)) {
            b->dpy = dpy;
            b->egl_major = maj;
            b->egl_minor = min;
            snprintf(b->platform_name, sizeof(b->platform_name), "device-%d", (int)i);
            return true;
        }
    }
    return false;
}

static bool create_egl_context_pair(GlesBackend *b, EGLContext share, bool want_es3,
                                    EGLContext *out_ctx, EGLSurface *out_surf) {
    if (b->api.eglBindAPI)
        (void)b->api.eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint ctx_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, want_es3 ? 3 : 2,
        EGL_NONE
    };
    EGLContext ctx = b->api.eglCreateContext(b->dpy, b->cfg, share, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT)
        return false;

    EGLSurface surf = EGL_NO_SURFACE;
    if (b->has_surfaceless) {
        if (b->api.eglMakeCurrent(b->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
            *out_ctx = ctx;
            *out_surf = EGL_NO_SURFACE;
            return true;
        }
    }

    static const EGLint pbuf_attribs[] = {
        EGL_WIDTH, 1,
        EGL_HEIGHT, 1,
        EGL_NONE
    };
    surf = b->api.eglCreatePbufferSurface(b->dpy, b->cfg, pbuf_attribs);
    if (surf == EGL_NO_SURFACE) {
        b->api.eglDestroyContext(b->dpy, ctx);
        return false;
    }
    if (!b->api.eglMakeCurrent(b->dpy, surf, surf, ctx)) {
        b->api.eglDestroySurface(b->dpy, surf);
        b->api.eglDestroyContext(b->dpy, ctx);
        return false;
    }
    *out_ctx = ctx;
    *out_surf = surf;
    return true;
}

static bool backend_init(GlesBackend *b) {
    memset(b, 0, sizeof(*b));
    if (!load_egl_gles_api(&b->api))
        return false;

    if (b->api.eglBindAPI)
        (void)b->api.eglBindAPI(EGL_OPENGL_ES_API);

    const char *pref = getenv("IOSWINE_GLES_EGL_PLATFORM");
    bool ok = false;
    if (pref && strcmp(pref, "default") == 0) {
        ok = try_open_default(b) || try_open_surfaceless(b) || try_open_device(b);
    } else if (pref && strcmp(pref, "device") == 0) {
        ok = try_open_device(b) || try_open_surfaceless(b) || try_open_default(b);
    } else if (pref && strcmp(pref, "surfaceless") == 0) {
        ok = try_open_surfaceless(b) || try_open_default(b) || try_open_device(b);
    } else {
#ifdef __ANDROID__
        ok = try_open_default(b) || try_open_surfaceless(b) || try_open_device(b);
#else
        ok = try_open_surfaceless(b) || try_open_default(b) || try_open_device(b);
#endif
    }

    if (!ok) {
        fprintf(stderr, "gles-helper: failed to initialize EGL display (err=0x%x)\n",
                (unsigned)b->api.eglGetError());
        return false;
    }

    const char *dpy_exts = b->api.eglQueryString(b->dpy, EGL_EXTENSIONS);
    b->has_surfaceless = has_ext_token(dpy_exts, "EGL_KHR_surfaceless_context");

    static const EGLint cfg_pbuf_rgba8[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    static const EGLint cfg_rgba8[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    static const EGLint cfg_min[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE
    };

    EGLint num_cfg = 0;
    if (!b->api.eglChooseConfig(b->dpy, cfg_pbuf_rgba8, &b->cfg, 1, &num_cfg) || num_cfg < 1) {
        num_cfg = 0;
        if (!b->api.eglChooseConfig(b->dpy, cfg_rgba8, &b->cfg, 1, &num_cfg) || num_cfg < 1) {
            num_cfg = 0;
            if (!b->api.eglChooseConfig(b->dpy, cfg_min, &b->cfg, 1, &num_cfg) || num_cfg < 1) {
                fprintf(stderr, "gles-helper: no matching GLES2 EGLConfig (err=0x%x)\n",
                        (unsigned)b->api.eglGetError());
                b->api.eglTerminate(b->dpy);
                b->dpy = EGL_NO_DISPLAY;
                return false;
            }
        }
    }

    /* Probe once to query GL strings/capabilities and validate backend.
     * Try ES 3.0 first; fall back to ES 2.0 on older EGL drivers. */
    EGLContext probe_ctx = EGL_NO_CONTEXT;
    EGLSurface probe_surf = EGL_NO_SURFACE;
    bool probed_es3 = create_egl_context_pair(b, EGL_NO_CONTEXT, true, &probe_ctx, &probe_surf);
    if (!probed_es3) {
        if (!create_egl_context_pair(b, EGL_NO_CONTEXT, false, &probe_ctx, &probe_surf)) {
            fprintf(stderr, "gles-helper: probe context creation failed (err=0x%x)\n",
                    (unsigned)b->api.eglGetError());
            b->api.eglTerminate(b->dpy);
            b->dpy = EGL_NO_DISPLAY;
            return false;
        }
    }

    const char *gl_ver  = (const char *)b->api.glGetString(GL_VERSION);
    const char *gl_rend = (const char *)b->api.glGetString(GL_RENDERER);
    const char *gl_vend = (const char *)b->api.glGetString(GL_VENDOR);
    const char *gl_exts = (const char *)b->api.glGetString(GL_EXTENSIONS);
    GLint max_tex = 2048;
    b->api.glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
    if (max_tex < 64)
        max_tex = 64;
    if ((uint32_t)max_tex > IWG_MAX_TEX_DIM)
        max_tex = (GLint)IWG_MAX_TEX_DIM;
    b->max_tex_size = (uint32_t)max_tex;

    b->has_gles3 = probed_es3 && gl_ver && strncmp(gl_ver, "OpenGL ES 3.", 12) == 0;
    b->has_tex_bgra = has_ext_token(gl_exts, "GL_EXT_texture_format_BGRA8888");
    b->has_tex_rg = b->has_gles3 || has_ext_token(gl_exts, "GL_EXT_texture_rg");
    b->has_packed_ds = b->has_gles3 || has_ext_token(gl_exts, "GL_OES_packed_depth_stencil");
    b->has_vao = b->api.glGenVertexArrays && b->api.glDeleteVertexArrays && b->api.glBindVertexArray &&
                 (b->has_gles3 || has_ext_token(gl_exts, "GL_OES_vertex_array_object"));
    b->has_srgb = b->has_gles3 || has_ext_token(gl_exts, "GL_EXT_sRGB");

    GLint max_samples = 0;
    if (b->api.glRenderbufferStorageMultisample && b->api.glBlitFramebuffer &&
        (b->has_gles3 || has_ext_token(gl_exts, "GL_EXT_multisampled_render_to_texture"))) {
        b->api.glGetIntegerv(GL_MAX_SAMPLES, &max_samples);
        if (b->api.glGetError() != GL_NO_ERROR)
            max_samples = 0;
    }
    b->max_samples = (int32_t)max_samples;
    b->has_multisample = (b->api.glRenderbufferStorageMultisample && b->api.glBlitFramebuffer && max_samples >= 2);

    /* Check storage in this disposable context before advertising depth24. */
    bool supports_depth24 = has_ext_token(gl_exts, "GL_OES_depth24") ||
                            (gl_ver && strncmp(gl_ver, "OpenGL ES 3.", 12) == 0);
    if (supports_depth24 && b->api.glGetError() == GL_NO_ERROR) {
        GLuint probe_rbo = 0;
        b->api.glGenRenderbuffers(1, &probe_rbo);
        if (probe_rbo != 0) {
            b->api.glBindRenderbuffer(GL_RENDERBUFFER, probe_rbo);
            b->api.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, 4, 4);
            GLint depth_bits = 0, format = 0;
            b->api.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &depth_bits);
            b->api.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &format);
            b->has_depth24 = b->api.glGetError() == GL_NO_ERROR && depth_bits >= 24 &&
                             format == GL_DEPTH_COMPONENT24_OES;
            b->api.glBindRenderbuffer(GL_RENDERBUFFER, 0);
            b->api.glDeleteRenderbuffers(1, &probe_rbo);
        }
    }

    b->caps = IWG_CAP_BGRA_READBACK | IWG_CAP_BATCH | IWG_CAP_RBO_READBACK;
    if (b->has_tex_bgra)
        b->caps |= IWG_CAP_TEX_BGRA;
    if (b->has_tex_rg)
        b->caps |= IWG_CAP_TEX_RG;
    if (b->has_packed_ds)
        b->caps |= IWG_CAP_DEPTH_STENCIL;
    if (b->has_surfaceless)
        b->caps |= IWG_CAP_SURFACELESS;
    if (b->has_depth24)
        b->caps |= IWG_CAP_DEPTH24;
    if (b->has_gles3)
        b->caps |= IWG_CAP_GLES3;
    if (b->has_vao)
        b->caps |= IWG_CAP_VAO;
    if (b->has_srgb)
        b->caps |= IWG_CAP_SRGB;
    if (b->has_multisample)
        b->caps |= IWG_CAP_MULTISAMPLE;

    snprintf(b->hello_info, sizeof(b->hello_info),
             "EGL %d.%d (%s) | %s | %s | %s",
             (int)b->egl_major, (int)b->egl_minor, b->platform_name,
             gl_vend ? gl_vend : "?",
             gl_rend ? gl_rend : "?",
             gl_ver  ? gl_ver  : "?");

    b->api.eglMakeCurrent(b->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (probe_surf != EGL_NO_SURFACE)
        b->api.eglDestroySurface(b->dpy, probe_surf);
    b->api.eglDestroyContext(b->dpy, probe_ctx);
    return true;
}

static void backend_shutdown(GlesBackend *b) {
    if (b->dpy != EGL_NO_DISPLAY) {
        b->api.eglMakeCurrent(b->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        b->api.eglTerminate(b->dpy);
        b->dpy = EGL_NO_DISPLAY;
    }
    if (b->api.eglReleaseThread)
        b->api.eglReleaseThread();
    if (b->api.gl_lib) {
        dlclose(b->api.gl_lib);
        b->api.gl_lib = NULL;
    }
    if (b->api.egl_lib) {
        dlclose(b->api.egl_lib);
        b->api.egl_lib = NULL;
    }
}

/* ------------------------------------------------------------------------- */
/* Per-context resource tables & GL state tracking                           */
/* ------------------------------------------------------------------------- */

enum {
    KIND_SHADER       = 1u,
    KIND_PROGRAM      = 2u,
    KIND_BUFFER       = 3u,
    KIND_TEXTURE      = 4u,
    KIND_FRAMEBUFFER  = 5u,
    KIND_RENDERBUFFER = 6u,
    KIND_VAO          = 7u
};

#define CAP_SHADERS       2048u
#define CAP_PROGRAMS      2048u
#define CAP_BUFFERS       2048u
#define CAP_TEXTURES      2048u
#define CAP_FRAMEBUFFERS  1024u
#define CAP_RENDERBUFFERS 1024u
#define CAP_VAOS          512u

/*
 * Generational guest handle encoding (31-bit positive uint32):
 *   bits  0..11: slot_index + 1 (1..2048)
 *   bits 12..14: kind tag (1..6)
 *   bits 15..30: generation (1..65535)
 */
static uint32_t make_handle(uint32_t slot, uint32_t kind, uint16_t *gen_io) {
    uint16_t g = (uint16_t)(*gen_io + 1u);
    if (g == 0)
        g = 1u;
    *gen_io = g;
    return ((uint32_t)g << 15) | ((kind & 7u) << 12) | ((slot + 1u) & 0xFFFu);
}

static bool decode_handle(uint32_t h, uint32_t expected_kind, uint32_t cap, uint32_t *out_slot) {
    if (h == 0)
        return false;
    uint32_t kind = (h >> 12) & 7u;
    uint32_t idx1 = h & 0xFFFu;
    if (kind != expected_kind || idx1 == 0 || idx1 > cap)
        return false;
    *out_slot = idx1 - 1u;
    return true;
}

typedef struct {
    uint32_t guest_id;
    GLuint   real_id;
    uint16_t gen;
    bool     in_use;
} IdSlot;

typedef struct {
    uint32_t guest_id;
    GLuint   real_id;
    uint32_t size;
    uint8_t *shadow;
    uint32_t shadow_size;
    uint16_t gen;
    bool     in_use;
} BufSlot;

typedef struct {
    bool     enabled;
    bool     configured;
    uint32_t buf_guest;
    int32_t  size;
    uint32_t type;
    int32_t  stride;
    uint32_t divisor;
    uint64_t offset;
} AttribState;

typedef struct {
    uint32_t    bound_elem_buf_guest;
    AttribState attribs[IWG_MAX_VERTEX_ATTRIBS];
} VaoState;

typedef struct {
    uint32_t guest_id;
    GLuint   real_id;
    uint16_t gen;
    bool     in_use;
    VaoState state;
} VaoSlot;

typedef struct {
    uint32_t refcount;
    IdSlot   shaders[CAP_SHADERS];
    IdSlot   programs[CAP_PROGRAMS];
    BufSlot  buffers[CAP_BUFFERS];
    IdSlot   textures[CAP_TEXTURES];
    IdSlot   renderbuffers[CAP_RENDERBUFFERS];
} GlesShareGroup;

typedef struct {
    uint32_t   guest_id;
    bool       is_es3;
    EGLContext egl_ctx;
    EGLSurface egl_surf;
    GlesShareGroup *share;

    /* Default offscreen FBO representing guest FBO 0 */
    GLuint   surface_fbo;
    GLuint   readback_fbo; /* private, unattached between presents */
    GLuint   surface_color_tex;
    GLuint   surface_depth_rbo;
    GLuint   surface_stencil_rbo;
    uint32_t surface_w;
    uint32_t surface_h;
    uint32_t surface_flags;
    uint32_t surface_color_fmt;

    /* Tracked GL state */
    uint32_t sticky_gl_error;
    uint32_t saved_driver_errors; /* GLES errors 0x500..0x507, observed during readback */
    int32_t  pack_alignment;
    int32_t  unpack_alignment;
    uint32_t active_tex_unit;
    uint32_t bound_program_guest;
    uint32_t bound_array_buf_guest;
    uint32_t bound_copy_read_buf_guest;
    uint32_t bound_copy_write_buf_guest;
    uint32_t bound_uniform_buf_guest;
    uint32_t bound_pixel_pack_buf_guest;
    uint32_t bound_pixel_unpack_buf_guest;
    uint32_t bound_fbo_guest;      /* draw framebuffer (also GL_FRAMEBUFFER) */
    uint32_t bound_read_fbo_guest; /* read framebuffer */
    uint32_t bound_rbo_guest;
    uint32_t bound_vao_guest;
    uint32_t bound_tex2d_guest[IWG_MAX_TEX_UNITS];
    uint32_t bound_texcube_guest[IWG_MAX_TEX_UNITS];

    uint32_t max_vertex_attribs;
    uint32_t max_tex_units;
    uint32_t max_tex_size;

    VaoState default_vao;
    VaoSlot  vaos[CAP_VAOS];
    IdSlot   framebuffers[CAP_FRAMEBUFFERS];
} GlesContext;

typedef struct {
    int          fd;
    GlesContext *ctxs[IWG_MAX_CONTEXTS];
    uint32_t     next_ctx_id;
    GlesContext *current;
    ByteBuf      req_buf;
    ByteBuf      reply_buf;
    ByteBuf      scratch_buf;
} GlesSession;

static IdSlot *alloc_id_slot(IdSlot *tbl, uint32_t cap, uint32_t kind, GLuint real_id) {
    for (uint32_t i = 0; i < cap; i++) {
        if (!tbl[i].in_use) {
            tbl[i].in_use = true;
            tbl[i].real_id = real_id;
            tbl[i].guest_id = make_handle(i, kind, &tbl[i].gen);
            return &tbl[i];
        }
    }
    return NULL;
}

static IdSlot *find_id_slot(IdSlot *tbl, uint32_t cap, uint32_t kind, uint32_t guest_id) {
    uint32_t idx = 0;
    if (!decode_handle(guest_id, kind, cap, &idx))
        return NULL;
    if (!tbl[idx].in_use || tbl[idx].guest_id != guest_id)
        return NULL;
    return &tbl[idx];
}

static BufSlot *alloc_buf_slot(BufSlot *tbl, uint32_t cap, GLuint real_id) {
    for (uint32_t i = 0; i < cap; i++) {
        if (!tbl[i].in_use) {
            tbl[i].in_use = true;
            tbl[i].real_id = real_id;
            tbl[i].size = 0;
            tbl[i].shadow = NULL;
            tbl[i].shadow_size = 0;
            tbl[i].guest_id = make_handle(i, KIND_BUFFER, &tbl[i].gen);
            return &tbl[i];
        }
    }
    return NULL;
}

static BufSlot *find_buf_slot(BufSlot *tbl, uint32_t cap, uint32_t guest_id) {
    uint32_t idx = 0;
    if (!decode_handle(guest_id, KIND_BUFFER, cap, &idx))
        return NULL;
    if (!tbl[idx].in_use || tbl[idx].guest_id != guest_id)
        return NULL;
    return &tbl[idx];
}

static VaoSlot *alloc_vao_slot(VaoSlot *tbl, uint32_t cap, GLuint real_id) {
    for (uint32_t i = 0; i < cap; i++) {
        if (!tbl[i].in_use) {
            memset(&tbl[i].state, 0, sizeof(tbl[i].state));
            tbl[i].in_use = true;
            tbl[i].real_id = real_id;
            tbl[i].guest_id = make_handle(i, KIND_VAO, &tbl[i].gen);
            return &tbl[i];
        }
    }
    return NULL;
}

static VaoSlot *find_vao_slot(VaoSlot *tbl, uint32_t cap, uint32_t guest_id) {
    uint32_t idx = 0;
    if (!decode_handle(guest_id, KIND_VAO, cap, &idx))
        return NULL;
    if (!tbl[idx].in_use || tbl[idx].guest_id != guest_id)
        return NULL;
    return &tbl[idx];
}

static VaoState *cur_vao_state(GlesContext *ctx) {
    if (ctx->bound_vao_guest != 0) {
        VaoSlot *v = find_vao_slot(ctx->vaos, CAP_VAOS, ctx->bound_vao_guest);
        if (v)
            return &v->state;
    }
    return &ctx->default_vao;
}

static uint32_t *bound_buf_slot_ptr(GlesContext *ctx, uint32_t target) {
    switch (target) {
        case GL_ARRAY_BUFFER:         return &ctx->bound_array_buf_guest;
        case GL_ELEMENT_ARRAY_BUFFER: return &cur_vao_state(ctx)->bound_elem_buf_guest;
        case GL_COPY_READ_BUFFER:     return &ctx->bound_copy_read_buf_guest;
        case GL_COPY_WRITE_BUFFER:    return &ctx->bound_copy_write_buf_guest;
        case GL_UNIFORM_BUFFER:       return &ctx->bound_uniform_buf_guest;
        case GL_PIXEL_PACK_BUFFER:    return &ctx->bound_pixel_pack_buf_guest;
        case GL_PIXEL_UNPACK_BUFFER:  return &ctx->bound_pixel_unpack_buf_guest;
        default:                      return NULL;
    }
}

static void record_gl_error(GlesContext *ctx, uint32_t err) {
    if (ctx && ctx->sticky_gl_error == GL_NO_ERROR)
        ctx->sticky_gl_error = err;
}

/* Preserve guest-visible errors while isolating the error from glReadPixels.
 * A lost context can return CONTEXT_LOST repeatedly, so bound the drain. */
static GLenum save_driver_errors(GlesContext *ctx) {
    GLenum first = GL_NO_ERROR;
    for (unsigned i = 0; i < 8; ++i) {
        GLenum err = g_backend.api.glGetError();
        if (err == GL_NO_ERROR) break;
        if (first == GL_NO_ERROR) first = err;
        if (err >= GL_INVALID_ENUM && err < GL_INVALID_ENUM + 8)
            ctx->saved_driver_errors |= 1u << (err - GL_INVALID_ENUM);
        else
            record_gl_error(ctx, err);
    }
    return first;
}

static void destroy_surface_fbo(GlesContext *ctx) {
    GlesApi *api = &g_backend.api;
    if (ctx->surface_fbo) {
        api->glDeleteFramebuffers(1, &ctx->surface_fbo);
        ctx->surface_fbo = 0;
    }
    if (ctx->surface_color_tex) {
        api->glDeleteTextures(1, &ctx->surface_color_tex);
        ctx->surface_color_tex = 0;
    }
    if (ctx->surface_depth_rbo) {
        api->glDeleteRenderbuffers(1, &ctx->surface_depth_rbo);
        ctx->surface_depth_rbo = 0;
    }
    if (ctx->surface_stencil_rbo) {
        api->glDeleteRenderbuffers(1, &ctx->surface_stencil_rbo);
        ctx->surface_stencil_rbo = 0;
    }
    ctx->surface_w = 0;
    ctx->surface_h = 0;
    ctx->surface_flags = 0;
    ctx->surface_color_fmt = 0;
}

static GLuint resolve_fbo_real(GlesContext *ctx, uint32_t guest_id) {
    if (guest_id == 0)
        return ctx->surface_fbo;
    IdSlot *s = find_id_slot(ctx->framebuffers, CAP_FRAMEBUFFERS, KIND_FRAMEBUFFER, guest_id);
    return s ? s->real_id : ctx->surface_fbo;
}

static void bind_tracked_fbo(GlesContext *ctx) {
    GlesApi *api = &g_backend.api;
    GLuint draw_id = resolve_fbo_real(ctx, ctx->bound_fbo_guest);
    GLuint read_id = resolve_fbo_real(ctx, ctx->bound_read_fbo_guest);
    if (draw_id == read_id || !ctx->is_es3) {
        api->glBindFramebuffer(GL_FRAMEBUFFER, draw_id);
    } else {
        api->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_id);
        api->glBindFramebuffer(GL_READ_FRAMEBUFFER, read_id);
    }
}

static void destroy_gles_context(GlesContext *ctx) {
    if (!ctx)
        return;
    GlesApi *api = &g_backend.api;
    bool made_current = false;
    if (ctx->egl_ctx != EGL_NO_CONTEXT) {
        made_current = api->eglMakeCurrent(g_backend.dpy, ctx->egl_surf, ctx->egl_surf, ctx->egl_ctx) != 0;
        if (made_current) {
            api->glUseProgram(0);
            if (api->glBindVertexArray)
                api->glBindVertexArray(0);
            api->glBindFramebuffer(GL_FRAMEBUFFER, 0);
            api->glBindRenderbuffer(GL_RENDERBUFFER, 0);
            api->glBindBuffer(GL_ARRAY_BUFFER, 0);
            api->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            destroy_surface_fbo(ctx);
            if (ctx->readback_fbo) api->glDeleteFramebuffers(1, &ctx->readback_fbo);

            for (uint32_t i = 0; i < CAP_FRAMEBUFFERS; i++) {
                if (ctx->framebuffers[i].in_use)
                    api->glDeleteFramebuffers(1, &ctx->framebuffers[i].real_id);
            }
            if (api->glDeleteVertexArrays) {
                for (uint32_t i = 0; i < CAP_VAOS; i++) {
                    if (ctx->vaos[i].in_use)
                        api->glDeleteVertexArrays(1, &ctx->vaos[i].real_id);
                }
            }
        }
    }

    if (ctx->share) {
        if (ctx->share->refcount > 0)
            ctx->share->refcount--;
        if (ctx->share->refcount == 0) {
            if (made_current) {
                for (uint32_t i = 0; i < CAP_PROGRAMS; i++) {
                    if (ctx->share->programs[i].in_use)
                        api->glDeleteProgram(ctx->share->programs[i].real_id);
                }
                for (uint32_t i = 0; i < CAP_SHADERS; i++) {
                    if (ctx->share->shaders[i].in_use)
                        api->glDeleteShader(ctx->share->shaders[i].real_id);
                }
                for (uint32_t i = 0; i < CAP_BUFFERS; i++) {
                    if (ctx->share->buffers[i].in_use)
                        api->glDeleteBuffers(1, &ctx->share->buffers[i].real_id);
                }
                for (uint32_t i = 0; i < CAP_TEXTURES; i++) {
                    if (ctx->share->textures[i].in_use)
                        api->glDeleteTextures(1, &ctx->share->textures[i].real_id);
                }
                for (uint32_t i = 0; i < CAP_RENDERBUFFERS; i++) {
                    if (ctx->share->renderbuffers[i].in_use)
                        api->glDeleteRenderbuffers(1, &ctx->share->renderbuffers[i].real_id);
                }
            }
            for (uint32_t i = 0; i < CAP_BUFFERS; i++) {
                free(ctx->share->buffers[i].shadow);
                ctx->share->buffers[i].shadow = NULL;
            }
            free(ctx->share);
        }
        ctx->share = NULL;
    }

    if (ctx->egl_ctx != EGL_NO_CONTEXT) {
        if (made_current)
            api->eglMakeCurrent(g_backend.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        api->eglDestroyContext(g_backend.dpy, ctx->egl_ctx);
        ctx->egl_ctx = EGL_NO_CONTEXT;
    }
    if (ctx->egl_surf != EGL_NO_SURFACE) {
        api->eglDestroySurface(g_backend.dpy, ctx->egl_surf);
        ctx->egl_surf = EGL_NO_SURFACE;
    }
    free(ctx);
}

static GlesContext *find_session_ctx(GlesSession *s, uint32_t ctx_id, uint32_t *out_slot) {
    if (ctx_id == 0)
        return NULL;
    for (uint32_t i = 0; i < IWG_MAX_CONTEXTS; i++) {
        if (s->ctxs[i] && s->ctxs[i]->guest_id == ctx_id) {
            if (out_slot)
                *out_slot = i;
            return s->ctxs[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Validation helpers                                                        */
/* ------------------------------------------------------------------------- */

static bool valid_cap_enum(uint32_t cap) {
    switch (cap) {
        case GL_BLEND:
        case GL_CULL_FACE:
        case GL_DEPTH_TEST:
        case GL_DITHER:
        case GL_POLYGON_OFFSET_FILL:
        case GL_SAMPLE_ALPHA_TO_COVERAGE:
        case GL_SAMPLE_COVERAGE:
        case GL_SCISSOR_TEST:
        case GL_STENCIL_TEST:
            return true;
        default:
            return false;
    }
}

static bool valid_blend_factor(uint32_t f) {
    switch (f) {
        case GL_ZERO:
        case GL_ONE:
        case GL_SRC_COLOR:
        case GL_ONE_MINUS_SRC_COLOR:
        case GL_DST_COLOR:
        case GL_ONE_MINUS_DST_COLOR:
        case GL_SRC_ALPHA:
        case GL_ONE_MINUS_SRC_ALPHA:
        case GL_DST_ALPHA:
        case GL_ONE_MINUS_DST_ALPHA:
        case GL_CONSTANT_COLOR:
        case GL_ONE_MINUS_CONSTANT_COLOR:
        case GL_CONSTANT_ALPHA:
        case GL_ONE_MINUS_CONSTANT_ALPHA:
        case GL_SRC_ALPHA_SATURATE:
            return true;
        default:
            return false;
    }
}

static bool valid_blend_eq(uint32_t m) {
    return m == GL_FUNC_ADD || m == GL_FUNC_SUBTRACT || m == GL_FUNC_REVERSE_SUBTRACT;
}

static bool valid_draw_mode(uint32_t mode) {
    return mode <= GL_TRIANGLE_FAN;
}

static bool valid_tex_bind_target(uint32_t target) {
    return target == GL_TEXTURE_2D || target == GL_TEXTURE_CUBE_MAP;
}

static bool valid_tex_image_target(uint32_t target) {
    if (target == GL_TEXTURE_2D)
        return true;
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X &&
           target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z;
}

static bool valid_buf_target(const GlesContext *ctx, uint32_t target) {
    if (target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER)
        return true;
    if (ctx && ctx->is_es3) {
        return target == GL_COPY_READ_BUFFER || target == GL_COPY_WRITE_BUFFER ||
               target == GL_UNIFORM_BUFFER || target == GL_PIXEL_PACK_BUFFER ||
               target == GL_PIXEL_UNPACK_BUFFER;
    }
    return false;
}

static bool valid_buf_usage(uint32_t usage) {
    return usage == GL_STREAM_DRAW || usage == GL_STATIC_DRAW || usage == GL_DYNAMIC_DRAW ||
           usage == 0x88E1u /* STREAM_READ */ || usage == 0x88E2u /* STREAM_COPY */ ||
           usage == 0x88E5u /* STATIC_READ */ || usage == 0x88E6u /* STATIC_COPY */ ||
           usage == 0x88E9u /* DYNAMIC_READ */ || usage == 0x88EAu /* DYNAMIC_COPY */;
}

static bool valid_fbo_target(const GlesContext *ctx, uint32_t target) {
    if (target == GL_FRAMEBUFFER)
        return true;
    if (ctx && (ctx->is_es3 || g_backend.has_multisample))
        return target == GL_READ_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER;
    return false;
}

static bool valid_fbo_attachment(const GlesContext *ctx, uint32_t att) {
    if (att == GL_COLOR_ATTACHMENT0 || att == GL_DEPTH_ATTACHMENT || att == GL_STENCIL_ATTACHMENT)
        return true;
    if (ctx && ctx->is_es3) {
        if (att == GL_DEPTH_STENCIL_ATTACHMENT)
            return true;
        if (att >= GL_COLOR_ATTACHMENT0 && att <= GL_COLOR_ATTACHMENT3)
            return true;
    }
    return false;
}

static uint32_t pixel_format_bpp(uint32_t format, uint32_t type) {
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

static bool valid_tex_internalformat(int32_t internalformat, uint32_t format) {
    if ((uint32_t)internalformat == format)
        return true;
    switch ((uint32_t)internalformat) {
        case GL_R8_EXT:
        case GL_R16F:
        case GL_R32F:       return format == GL_RED_EXT;
        case GL_RG8_EXT:
        case GL_RG16F:
        case GL_RG32F:      return format == GL_RG_EXT;
        case GL_RGB8_OES:
        case GL_SRGB8:
        case GL_RGB16F:
        case GL_RGB32F:     return format == GL_RGB;
        case GL_RGBA8_OES:
        case GL_SRGB8_ALPHA8:
        case GL_RGBA16F:
        case GL_RGBA32F:    return format == GL_RGBA;
        case GL_BGRA8_EXT:  return format == GL_BGRA_EXT;
        default:            return false;
    }
}

static bool valid_tex_storage_format(uint32_t internalformat) {
    switch (internalformat) {
        case GL_R8_EXT:
        case GL_RG8_EXT:
        case GL_RGB8_OES:
        case GL_RGBA8_OES:
        case GL_RGBA4:
        case GL_RGB5_A1:
        case GL_RGB565:
        case GL_SRGB8:
        case GL_SRGB8_ALPHA8:
        case GL_R16F:
        case GL_RG16F:
        case GL_RGB16F:
        case GL_RGBA16F:
        case GL_R32F:
        case GL_RG32F:
        case GL_RGB32F:
        case GL_RGBA32F:
        case GL_DEPTH_COMPONENT16:
        case GL_DEPTH_COMPONENT24_OES:
        case GL_DEPTH24_STENCIL8_OES:
        case GL_DEPTH_COMPONENT32F:
        case GL_DEPTH32F_STENCIL8:
            return true;
        default:
            return false;
    }
}

static bool calc_pixel_bytes(int32_t width, int32_t height, uint32_t bpp,
                             int32_t alignment, uint64_t *out_min, uint64_t *out_full) {
    if (width < 0 || height < 0 || bpp == 0)
        return false;
    if (alignment != 1 && alignment != 2 && alignment != 4 && alignment != 8)
        return false;
    if (width == 0 || height == 0) {
        *out_min = 0;
        *out_full = 0;
        return true;
    }
    uint64_t row = (uint64_t)width * (uint64_t)bpp;
    uint64_t a = (uint64_t)alignment;
    uint64_t aligned = (row + a - 1u) & ~(a - 1u);
    if (aligned < row)
        return false;
    if ((uint64_t)height > (UINT64_MAX / aligned))
        return false;
    *out_full = aligned * (uint64_t)height;
    *out_min = aligned * (uint64_t)(height - 1) + row;
    return true;
}

static uint32_t attrib_type_bytes(uint32_t type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE:
            return 1u;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT:
        case GL_HALF_FLOAT_OES:
        case GL_HALF_FLOAT:
            return 2u;
        case GL_FLOAT:
        case GL_FIXED:
            return 4u;
        default:
            return 0u;
    }
}

static IwgStatus validate_enabled_attribs(GlesContext *ctx, uint64_t max_vertex,
                                          uint64_t max_instance, ByteBuf *out) {
    VaoState *vs = cur_vao_state(ctx);
    for (uint32_t i = 0; i < ctx->max_vertex_attribs; i++) {
        const AttribState *a = &vs->attribs[i];
        if (!a->enabled)
            continue;
        if (!a->configured || a->buf_guest == 0) {
            record_gl_error(ctx, GL_INVALID_OPERATION);
            return set_err(out, IWG_ERR_INVALID_OP_GL,
                           "vertex attrib %u enabled without bound VBO pointer", i);
        }
        BufSlot *vbo = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, a->buf_guest);
        if (!vbo) {
            record_gl_error(ctx, GL_INVALID_OPERATION);
            return set_err(out, IWG_ERR_INVALID_HANDLE,
                           "vertex attrib %u references deleted VBO %u", i, a->buf_guest);
        }
        uint32_t comp_bytes = attrib_type_bytes(a->type);
        uint64_t elem_bytes = (uint64_t)a->size * (uint64_t)comp_bytes;
        uint64_t eff_stride = (a->stride == 0) ? elem_bytes : (uint64_t)a->stride;
        if (a->offset > vbo->size || elem_bytes > vbo->size - a->offset) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_VALUE,
                           "vertex attrib %u offset out of VBO bounds", i);
        }
        uint64_t max_idx = (a->divisor > 0) ? (max_instance / (uint64_t)a->divisor) : max_vertex;
        if (max_idx > 0 && eff_stride > 0) {
            uint64_t avail = (uint64_t)vbo->size - a->offset - elem_bytes;
            if (max_idx > avail / eff_stride) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE,
                               "vertex attrib %u index %llu exceeds VBO size %u",
                               i, (unsigned long long)max_idx, vbo->size);
            }
        }
    }
    return IWG_OK;
}

static bool has_embedded_nul(const uint8_t *p, size_t n) {
    return memchr(p, '\0', n) != NULL;
}

/* ------------------------------------------------------------------------- */
/* Opcode handlers                                                           */
/* ------------------------------------------------------------------------- */

static IwgStatus handle_hello(const uint8_t *in, size_t in_len, ByteBuf *out) {
    (void)in;
    if (in_len != 0)
        return set_err(out, IWG_ERR_PROTOCOL, "HELLO expects empty payload");
    size_t info_len = strlen(g_backend.hello_info);
    IwgHelloReply rep = {
        .version         = IWG_VERSION,
        .caps            = g_backend.caps,
        .max_tex_size    = g_backend.max_tex_size,
        .max_surface_dim = IWG_MAX_SURFACE_DIM,
        .info_len        = (uint32_t)info_len
    };
    buf_reset(out);
    if (!buf_append(out, &rep, sizeof(rep)) ||
        !buf_append(out, g_backend.hello_info, info_len))
        return set_err(out, IWG_ERR_OOM, "OOM building HELLO reply");
    return IWG_OK;
}

static IwgStatus handle_create_context(GlesSession *s, const uint8_t *in, size_t in_len, ByteBuf *out) {
    IwgCreateContextReq req = {0};
    if (in_len == sizeof(req)) {
        memcpy(&req, in, sizeof(req));
    } else if (in_len != 0) {
        return set_err(out, IWG_ERR_PROTOCOL, "CREATE_CONTEXT invalid payload size");
    }

    uint32_t free_slot = IWG_MAX_CONTEXTS;
    for (uint32_t i = 0; i < IWG_MAX_CONTEXTS; i++) {
        if (!s->ctxs[i]) {
            free_slot = i;
            break;
        }
    }
    if (free_slot == IWG_MAX_CONTEXTS)
        return set_err(out, IWG_ERR_LIMIT, "max contexts per connection reached");

    EGLContext share_egl = EGL_NO_CONTEXT;
    GlesContext *share_peer = NULL;
    if (req.share_ctx_id != 0) {
        share_peer = find_session_ctx(s, req.share_ctx_id, NULL);
        if (!share_peer)
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid share_ctx_id %u", req.share_ctx_id);
        share_egl = share_peer->egl_ctx;
    }

    bool want_es3 = ((req.flags & IWG_CTX_FLAG_ES3) != 0) && g_backend.has_gles3;
    if (share_peer && share_peer->is_es3 && g_backend.has_gles3)
        want_es3 = true;

    GlesContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return set_err(out, IWG_ERR_OOM, "OOM allocating context");

    if (share_peer) {
        ctx->share = share_peer->share;
        ctx->share->refcount++;
    } else {
        ctx->share = calloc(1, sizeof(*ctx->share));
        if (!ctx->share) {
            free(ctx);
            return set_err(out, IWG_ERR_OOM, "OOM allocating sharegroup");
        }
        ctx->share->refcount = 1;
    }

    if (!create_egl_context_pair(&g_backend, share_egl, want_es3, &ctx->egl_ctx, &ctx->egl_surf)) {
        if (share_peer) {
            ctx->share->refcount--;
        } else {
            free(ctx->share);
        }
        free(ctx);
        /* Restore previous current context if any */
        if (s->current) {
            g_backend.api.eglMakeCurrent(g_backend.dpy, s->current->egl_surf,
                                         s->current->egl_surf, s->current->egl_ctx);
        }
        return set_err(out, IWG_ERR_EGL, "eglCreateContext/MakeCurrent failed (0x%x)",
                       (unsigned)g_backend.api.eglGetError());
    }
    ctx->is_es3 = want_es3;

    ctx->pack_alignment = 4;
    ctx->unpack_alignment = 4;

    GLint mv = 8, mtu = 8, mts = 2048;
    g_backend.api.glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &mv);
    g_backend.api.glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &mtu);
    g_backend.api.glGetIntegerv(GL_MAX_TEXTURE_SIZE, &mts);
    if (mv < 8) mv = 8;
    if ((uint32_t)mv > IWG_MAX_VERTEX_ATTRIBS) mv = (GLint)IWG_MAX_VERTEX_ATTRIBS;
    if (mtu < 8) mtu = 8;
    if ((uint32_t)mtu > IWG_MAX_TEX_UNITS) mtu = (GLint)IWG_MAX_TEX_UNITS;
    if (mts < 64) mts = 64;
    if ((uint32_t)mts > IWG_MAX_TEX_DIM) mts = (GLint)IWG_MAX_TEX_DIM;
    ctx->max_vertex_attribs = (uint32_t)mv;
    ctx->max_tex_units = (uint32_t)mtu;
    ctx->max_tex_size = (uint32_t)mts;

    s->next_ctx_id++;
    if (s->next_ctx_id == 0)
        s->next_ctx_id = 1;
    ctx->guest_id = s->next_ctx_id;
    s->ctxs[free_slot] = ctx;
    s->current = ctx;

    IwgU32Reply rep = { .value = ctx->guest_id };
    buf_reset(out);
    if (!buf_append(out, &rep, sizeof(rep)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus handle_destroy_context(GlesSession *s, const uint8_t *in, size_t in_len, ByteBuf *out) {
    uint32_t target_id = 0;
    if (in_len == sizeof(IwgU32Req)) {
        IwgU32Req req;
        memcpy(&req, in, sizeof(req));
        target_id = req.value;
    } else if (in_len != 0) {
        return set_err(out, IWG_ERR_PROTOCOL, "DESTROY_CONTEXT invalid payload size");
    }

    GlesContext *target = NULL;
    uint32_t slot = 0;
    if (target_id == 0) {
        if (!s->current)
            return set_err(out, IWG_ERR_NO_CONTEXT, "no current context to destroy");
        target = find_session_ctx(s, s->current->guest_id, &slot);
    } else {
        target = find_session_ctx(s, target_id, &slot);
    }
    if (!target)
        return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid context handle %u", target_id);

    GlesContext *prev = (s->current == target) ? NULL : s->current;
    s->ctxs[slot] = NULL;
    if (s->current == target)
        s->current = NULL;

    destroy_gles_context(target);
    if (prev) {
        g_backend.api.eglMakeCurrent(g_backend.dpy, prev->egl_surf, prev->egl_surf, prev->egl_ctx);
        s->current = prev;
    }
    buf_reset(out);
    return IWG_OK;
}

static IwgStatus handle_make_current(GlesSession *s, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "MAKE_CURRENT invalid payload size");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));
    if (req.value == 0) {
        g_backend.api.eglMakeCurrent(g_backend.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        s->current = NULL;
        buf_reset(out);
        return IWG_OK;
    }
    GlesContext *ctx = find_session_ctx(s, req.value, NULL);
    if (!ctx)
        return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid context handle %u", req.value);
    if (!g_backend.api.eglMakeCurrent(g_backend.dpy, ctx->egl_surf, ctx->egl_surf, ctx->egl_ctx)) {
        return set_err(out, IWG_ERR_EGL, "eglMakeCurrent failed (0x%x)",
                       (unsigned)g_backend.api.eglGetError());
    }
    s->current = ctx;
    buf_reset(out);
    return IWG_OK;
}

static IwgStatus handle_set_surface(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgSetSurfaceReq))
        return set_err(out, IWG_ERR_PROTOCOL, "SET_SURFACE invalid payload size");
    IwgSetSurfaceReq req;
    memcpy(&req, in, sizeof(req));

    if (req.width == 0 || req.height == 0 ||
        req.width > IWG_MAX_SURFACE_DIM || req.height > IWG_MAX_SURFACE_DIM ||
        req.width > ctx->max_tex_size || req.height > ctx->max_tex_size) {
        record_gl_error(ctx, GL_INVALID_VALUE);
        return set_err(out, IWG_ERR_INVALID_VALUE,
                       "invalid surface dimensions %ux%u (max %u)",
                       req.width, req.height, ctx->max_tex_size);
    }

    GlesApi *api = &g_backend.api;

    GLuint new_fbo = 0, new_tex = 0, new_depth = 0, new_stencil = 0;
    api->glGenFramebuffers(1, &new_fbo);
    api->glGenTextures(1, &new_tex);
    if (!new_fbo || !new_tex) {
        if (new_fbo) api->glDeleteFramebuffers(1, &new_fbo);
        if (new_tex) api->glDeleteTextures(1, &new_tex);
        return set_err(out, IWG_ERR_EGL, "failed to allocate surface FBO/texture");
    }

    uint32_t color_fmt = GL_RGBA;
    if ((req.flags & IWG_SURF_BGRA_COLOR) && g_backend.has_tex_bgra)
        color_fmt = GL_BGRA_EXT;

    /* Save active unit & bindings so guest state is untouched */
    api->glActiveTexture(GL_TEXTURE0);
    api->glBindTexture(GL_TEXTURE_2D, new_tex);
    api->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    api->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    api->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    api->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    api->glTexImage2D(GL_TEXTURE_2D, 0, (GLint)color_fmt,
                      (GLsizei)req.width, (GLsizei)req.height, 0,
                      color_fmt, GL_UNSIGNED_BYTE, NULL);

    api->glBindFramebuffer(GL_FRAMEBUFFER, new_fbo);
    api->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, new_tex, 0);

    bool want_depth = (req.flags & IWG_SURF_DEPTH) != 0;
    bool want_stencil = (req.flags & IWG_SURF_STENCIL) != 0;

    if (want_depth && want_stencil && g_backend.has_packed_ds) {
        api->glGenRenderbuffers(1, &new_depth);
        api->glBindRenderbuffer(GL_RENDERBUFFER, new_depth);
        api->glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES,
                                   (GLsizei)req.width, (GLsizei)req.height);
        api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                       GL_RENDERBUFFER, new_depth);
        api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                       GL_RENDERBUFFER, new_depth);
    } else {
        if (want_depth) {
            api->glGenRenderbuffers(1, &new_depth);
            api->glBindRenderbuffer(GL_RENDERBUFFER, new_depth);
            api->glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16,
                                       (GLsizei)req.width, (GLsizei)req.height);
            api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                           GL_RENDERBUFFER, new_depth);
        }
        if (want_stencil) {
            api->glGenRenderbuffers(1, &new_stencil);
            api->glBindRenderbuffer(GL_RENDERBUFFER, new_stencil);
            api->glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8,
                                       (GLsizei)req.width, (GLsizei)req.height);
            api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                                           GL_RENDERBUFFER, new_stencil);
        }
    }

    GLenum fb_status = api->glCheckFramebufferStatus(GL_FRAMEBUFFER);

    /* If BGRA color attachment is not FBO-complete on this driver, retry with RGBA */
    if (fb_status != GL_FRAMEBUFFER_COMPLETE && color_fmt == GL_BGRA_EXT) {
        color_fmt = GL_RGBA;
        api->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                          (GLsizei)req.width, (GLsizei)req.height, 0,
                          GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        fb_status = api->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    }

    /* Restore guest bindings */
    {
        IdSlot *t0 = find_id_slot(ctx->share->textures, CAP_TEXTURES, KIND_TEXTURE,
                                  ctx->bound_tex2d_guest[0]);
        api->glBindTexture(GL_TEXTURE_2D, t0 ? t0->real_id : 0);
        api->glActiveTexture(GL_TEXTURE0 + ctx->active_tex_unit);
        IdSlot *rb = find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER,
                                  ctx->bound_rbo_guest);
        api->glBindRenderbuffer(GL_RENDERBUFFER, rb ? rb->real_id : 0);
    }

    if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
        bind_tracked_fbo(ctx);
        api->glDeleteFramebuffers(1, &new_fbo);
        api->glDeleteTextures(1, &new_tex);
        if (new_depth) api->glDeleteRenderbuffers(1, &new_depth);
        if (new_stencil) api->glDeleteRenderbuffers(1, &new_stencil);
        return set_err(out, IWG_ERR_EGL,
                       "surface FBO incomplete (status=0x%x)", (unsigned)fb_status);
    }

    destroy_surface_fbo(ctx);
    ctx->surface_fbo = new_fbo;
    ctx->surface_color_tex = new_tex;
    ctx->surface_depth_rbo = new_depth;
    ctx->surface_stencil_rbo = new_stencil;
    ctx->surface_w = req.width;
    ctx->surface_h = req.height;
    ctx->surface_flags = req.flags;
    ctx->surface_color_fmt = color_fmt;

    bind_tracked_fbo(ctx);
    if (!(req.flags & IWG_SURF_KEEP_VIEWPORT)) {
        api->glViewport(0, 0, (GLsizei)req.width, (GLsizei)req.height);
        api->glScissor(0, 0, (GLsizei)req.width, (GLsizei)req.height);
    }

    IwgSetSurfaceReply rep = {
        .width        = ctx->surface_w,
        .height       = ctx->surface_h,
        .color_format = ctx->surface_color_fmt,
        .flags        = ctx->surface_flags
    };
    buf_reset(out);
    if (!buf_append(out, &rep, sizeof(rep)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus handle_readback_bgra(GlesSession *s, GlesContext *ctx,
                                      const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgReadbackReq))
        return set_err(out, IWG_ERR_PROTOCOL, "READBACK_BGRA invalid payload size");
    IwgReadbackReq req;
    memcpy(&req, in, sizeof(req));

    GlesApi *api = &g_backend.api;
    GLuint target_fbo = 0;
    IdSlot *color_rbo = NULL;
    bool is_surface_fbo = false;
    if (req.flags & IWG_READBACK_RBO) {
        color_rbo = find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER, req.fbo_id);
        if (!color_rbo) {
            record_gl_error(ctx, GL_INVALID_OPERATION);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid readback renderbuffer %u", req.fbo_id);
        }
        if (!ctx->readback_fbo) api->glGenFramebuffers(1, &ctx->readback_fbo);
        if (!ctx->readback_fbo) return set_err(out, IWG_ERR_OOM, "readback framebuffer allocation failed");
        target_fbo = ctx->readback_fbo;
    } else if (req.fbo_id == 0 || (req.fbo_id == IWG_FBO_CURRENT && ctx->bound_fbo_guest == 0)) {
        if (ctx->surface_fbo == 0) {
            record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
            return set_err(out, IWG_ERR_INVALID_OP_GL, "no offscreen surface allocated");
        }
        target_fbo = ctx->surface_fbo;
        is_surface_fbo = true;
    } else if (req.fbo_id == IWG_FBO_CURRENT) {
        IdSlot *fb = find_id_slot(ctx->framebuffers, CAP_FRAMEBUFFERS,
                                  KIND_FRAMEBUFFER, ctx->bound_fbo_guest);
        if (!fb)
            return set_err(out, IWG_ERR_INVALID_HANDLE, "bound FBO no longer exists");
        target_fbo = fb->real_id;
    } else {
        IdSlot *fb = find_id_slot(ctx->framebuffers, CAP_FRAMEBUFFERS,
                                  KIND_FRAMEBUFFER, req.fbo_id);
        if (!fb) {
            record_gl_error(ctx, GL_INVALID_OPERATION);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid FBO handle %u", req.fbo_id);
        }
        target_fbo = fb->real_id;
    }

    int32_t rx = req.x;
    int32_t ry = req.y;
    uint32_t rw = req.width;
    uint32_t rh = req.height;

    if (is_surface_fbo && rx == 0 && ry == 0 && rw == 0 && rh == 0) {
        rw = ctx->surface_w;
        rh = ctx->surface_h;
    }

    if (rx < 0 || ry < 0 || rw == 0 || rh == 0 ||
        rw > IWG_MAX_SURFACE_DIM || rh > IWG_MAX_SURFACE_DIM) {
        record_gl_error(ctx, GL_INVALID_VALUE);
        return set_err(out, IWG_ERR_INVALID_VALUE,
                       "invalid readback rect (%d,%d %ux%u)", rx, ry, rw, rh);
    }
    if (is_surface_fbo) {
        if ((uint64_t)rx + rw > ctx->surface_w || (uint64_t)ry + rh > ctx->surface_h) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_VALUE,
                           "readback rect exceeds surface %ux%u",
                           ctx->surface_w, ctx->surface_h);
        }
    }
    if (color_rbo) {
        /* Storage may have changed since the guest bound its drawable. An
         * out-of-bounds glReadPixels has undefined pixels even if it succeeds. */
        GLint width = 0, height = 0;
        IdSlot *bound = find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER,
                                     ctx->bound_rbo_guest);
        api->glBindRenderbuffer(GL_RENDERBUFFER, color_rbo->real_id);
        api->glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &width);
        api->glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &height);
        api->glBindRenderbuffer(GL_RENDERBUFFER, bound ? bound->real_id : 0);
        if ((int64_t)rx + rw > width || (int64_t)ry + rh > height) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_VALUE, "readback exceeds renderbuffer %dx%d", width, height);
        }
    }

    uint64_t total_u64 = (uint64_t)rw * (uint64_t)rh * 4u;
    if (total_u64 > IWG_MAX_MESSAGE)
        return set_err(out, IWG_ERR_LIMIT, "readback exceeds max message size");
    size_t total = (size_t)total_u64;

    bool flip = (req.flags & IWG_READBACK_BOTTOM_UP) == 0;
    bool swizzle_bgra = (req.flags & IWG_READBACK_RGBA) == 0;
    buf_reset(out);
    if (!buf_reserve(out, total) || ((flip || swizzle_bgra) && !buf_reserve(&s->scratch_buf, total)))
        return set_err(out, IWG_ERR_OOM, "OOM allocating readback buffer");

    api->glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
    if (color_rbo)
        api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color_rbo->real_id);
    GLenum fb_status = api->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
        if (color_rbo) api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 0);
        bind_tracked_fbo(ctx);
        record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
        return set_err(out, IWG_ERR_INVALID_OP_GL,
                       "readback FBO incomplete (0x%x)", (unsigned)fb_status);
    }

    if (ctx->pack_alignment != 4)
        api->glPixelStorei(GL_PACK_ALIGNMENT, 4);

    save_driver_errors(ctx);
    api->glReadPixels(rx, ry, (GLsizei)rw, (GLsizei)rh, GL_RGBA, GL_UNSIGNED_BYTE,
                      (flip || swizzle_bgra) ? s->scratch_buf.data : out->data);
    GLenum read_error = save_driver_errors(ctx);
    if (ctx->pack_alignment != 4)
        api->glPixelStorei(GL_PACK_ALIGNMENT, ctx->pack_alignment);
    if (color_rbo) api->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 0);
    bind_tracked_fbo(ctx);
    if (read_error != GL_NO_ERROR)
        return set_err(out, IWG_ERR_INVALID_OP_GL, "drawable glReadPixels failed (0x%x)", read_error);

    if (flip || swizzle_bgra) {
        size_t row_bytes = (size_t)rw * 4u;
        for (uint32_t y = 0; y < rh; y++) {
            uint32_t src_y = flip ? (rh - 1u - y) : y;
            const uint8_t *src = s->scratch_buf.data + (size_t)src_y * row_bytes;
            uint8_t *dst = out->data + (size_t)y * row_bytes;
            if (swizzle_bgra) {
                for (uint32_t x = 0; x < rw; x++) {
                    dst[0] = src[2]; /* B */
                    dst[1] = src[1]; /* G */
                    dst[2] = src[0]; /* R */
                    dst[3] = src[3]; /* A */
                    src += 4;
                    dst += 4;
                }
            } else {
                memcpy(dst, src, row_bytes);
            }
        }
    }
    out->size = total;
    return IWG_OK;
}

static IwgStatus handle_read_pixels(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgReadPixelsReq))
        return set_err(out, IWG_ERR_PROTOCOL, "READ_PIXELS invalid payload size");
    IwgReadPixelsReq req;
    memcpy(&req, in, sizeof(req));

    if (ctx->bound_fbo_guest == 0 && ctx->surface_fbo == 0) {
        record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
        return set_err(out, IWG_ERR_INVALID_OP_GL, "no offscreen surface allocated");
    }
    if (req.x < 0 || req.y < 0 || req.width <= 0 || req.height <= 0 ||
        (uint32_t)req.width > IWG_MAX_SURFACE_DIM ||
        (uint32_t)req.height > IWG_MAX_SURFACE_DIM) {
        record_gl_error(ctx, GL_INVALID_VALUE);
        return set_err(out, IWG_ERR_INVALID_VALUE, "invalid READ_PIXELS dimensions");
    }
    if (req.format != GL_RGBA && req.format != GL_RGB &&
        req.format != GL_ALPHA && req.format != GL_BGRA_EXT) {
        record_gl_error(ctx, GL_INVALID_ENUM);
        return set_err(out, IWG_ERR_INVALID_ENUM, "unsupported READ_PIXELS format 0x%x", req.format);
    }
    uint32_t bpp = pixel_format_bpp(req.format, req.type);
    if (bpp == 0) {
        record_gl_error(ctx, GL_INVALID_ENUM);
        return set_err(out, IWG_ERR_INVALID_ENUM, "unsupported READ_PIXELS format/type");
    }

    uint64_t min_bytes = 0, full_bytes = 0;
    if (!calc_pixel_bytes(req.width, req.height, bpp, ctx->pack_alignment, &min_bytes, &full_bytes) ||
        full_bytes > IWG_MAX_MESSAGE) {
        return set_err(out, IWG_ERR_LIMIT, "READ_PIXELS size exceeds limit");
    }

    buf_reset(out);
    if (!buf_reserve(out, (size_t)full_bytes))
        return set_err(out, IWG_ERR_OOM, "OOM");
    memset(out->data, 0, (size_t)full_bytes);
    g_backend.api.glReadPixels(req.x, req.y, req.width, req.height,
                               req.format, req.type, out->data);
    out->size = (size_t)full_bytes;
    return IWG_OK;
}

static IwgStatus handle_get_string(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "GET_STRING invalid payload size");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));
    switch (req.value) {
        case GL_VENDOR:
        case GL_RENDERER:
        case GL_VERSION:
        case GL_SHADING_LANGUAGE_VERSION:
        case GL_EXTENSIONS:
            break;
        default:
            record_gl_error(ctx, GL_INVALID_ENUM);
            return set_err(out, IWG_ERR_INVALID_ENUM, "invalid GET_STRING enum 0x%x", req.value);
    }
    const char *str = (const char *)g_backend.api.glGetString(req.value);
    if (!str)
        str = "";
    buf_reset(out);
    if (!buf_append(out, str, strlen(str)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus handle_get_integerv(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "GET_INTEGERV invalid payload size");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));

    int32_t vals[4] = {0, 0, 0, 0};
    uint32_t count = 1;
    bool handled_virtual = true;

    switch (req.value) {
        case GL_FRAMEBUFFER_BINDING:
            vals[0] = (int32_t)ctx->bound_fbo_guest;
            break;
        case GL_READ_FRAMEBUFFER_BINDING:
            vals[0] = (int32_t)ctx->bound_read_fbo_guest;
            break;
        case GL_VERTEX_ARRAY_BINDING:
            vals[0] = (int32_t)ctx->bound_vao_guest;
            break;
        case GL_RENDERBUFFER_BINDING:
            vals[0] = (int32_t)ctx->bound_rbo_guest;
            break;
        case GL_CURRENT_PROGRAM:
            vals[0] = (int32_t)ctx->bound_program_guest;
            break;
        case GL_ARRAY_BUFFER_BINDING:
            vals[0] = (int32_t)ctx->bound_array_buf_guest;
            break;
        case GL_ELEMENT_ARRAY_BUFFER_BINDING:
            vals[0] = (int32_t)cur_vao_state(ctx)->bound_elem_buf_guest;
            break;
        case GL_MAX_SAMPLES:
            vals[0] = g_backend.max_samples;
            break;
        case GL_TEXTURE_BINDING_2D:
            vals[0] = (int32_t)ctx->bound_tex2d_guest[ctx->active_tex_unit];
            break;
        case GL_TEXTURE_BINDING_CUBE_MAP:
            vals[0] = (int32_t)ctx->bound_texcube_guest[ctx->active_tex_unit];
            break;
        case GL_PACK_ALIGNMENT:
            vals[0] = ctx->pack_alignment;
            break;
        case GL_UNPACK_ALIGNMENT:
            vals[0] = ctx->unpack_alignment;
            break;
        case GL_ACTIVE_TEXTURE:
            vals[0] = (int32_t)(GL_TEXTURE0 + ctx->active_tex_unit);
            break;
        default:
            handled_virtual = false;
            break;
    }

    if (!handled_virtual) {
        switch (req.value) {
            case GL_VIEWPORT:
            case GL_SCISSOR_BOX:
                count = 4;
                break;
            case GL_MAX_VIEWPORT_DIMS:
            case GL_ALIASED_POINT_SIZE_RANGE:
            case GL_ALIASED_LINE_WIDTH_RANGE:
                count = 2;
                break;
            case GL_MAX_TEXTURE_SIZE:
            case GL_MAX_CUBE_MAP_TEXTURE_SIZE:
            case GL_MAX_RENDERBUFFER_SIZE:
            case GL_MAX_VERTEX_ATTRIBS:
            case GL_MAX_VERTEX_UNIFORM_VECTORS:
            case GL_MAX_VARYING_VECTORS:
            case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS:
            case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS:
            case GL_MAX_TEXTURE_IMAGE_UNITS:
            case GL_MAX_FRAGMENT_UNIFORM_VECTORS:
            case GL_RED_BITS:
            case GL_GREEN_BITS:
            case GL_BLUE_BITS:
            case GL_ALPHA_BITS:
            case GL_DEPTH_BITS:
            case GL_STENCIL_BITS:
            case GL_SUBPIXEL_BITS:
            case GL_CULL_FACE_MODE:
            case GL_FRONT_FACE:
            case GL_DEPTH_FUNC:
            case GL_STENCIL_FUNC:
            case GL_STENCIL_REF:
            case GL_STENCIL_VALUE_MASK:
            case GL_STENCIL_WRITEMASK:
            case GL_SAMPLE_BUFFERS:
            case GL_SAMPLES:
            case GL_NUM_COMPRESSED_TEXTURE_FORMATS:
            case GL_IMPLEMENTATION_COLOR_READ_TYPE:
            case GL_IMPLEMENTATION_COLOR_READ_FORMAT:
            case GL_BLEND_DST_RGB:
            case GL_BLEND_SRC_RGB:
            case GL_BLEND_DST_ALPHA:
            case GL_BLEND_SRC_ALPHA:
            case GL_BLEND_EQUATION_RGB:
            case GL_BLEND_EQUATION_ALPHA:
            case GL_MAJOR_VERSION:
            case GL_MINOR_VERSION:
            case GL_NUM_EXTENSIONS:
                count = 1;
                break;
            default:
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "unsupported GET_INTEGERV pname 0x%x", req.value);
        }
        GLint tmp[4] = {0, 0, 0, 0};
        g_backend.api.glGetIntegerv(req.value, tmp);
        for (uint32_t i = 0; i < count; i++)
            vals[i] = (int32_t)tmp[i];

        if (req.value == GL_MAX_TEXTURE_SIZE && vals[0] > (int32_t)IWG_MAX_TEX_DIM)
            vals[0] = (int32_t)IWG_MAX_TEX_DIM;
        else if (req.value == GL_MAX_RENDERBUFFER_SIZE && vals[0] > (int32_t)IWG_MAX_SURFACE_DIM)
            vals[0] = (int32_t)IWG_MAX_SURFACE_DIM;
        else if (req.value == GL_MAX_VERTEX_ATTRIBS && vals[0] > (int32_t)IWG_MAX_VERTEX_ATTRIBS)
            vals[0] = (int32_t)IWG_MAX_VERTEX_ATTRIBS;
        else if ((req.value == GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS ||
                  req.value == GL_MAX_TEXTURE_IMAGE_UNITS) &&
                 vals[0] > (int32_t)IWG_MAX_TEX_UNITS)
            vals[0] = (int32_t)IWG_MAX_TEX_UNITS;
    }

    IwgIntvReply rep = { .count = count };
    buf_reset(out);
    if (!buf_append(out, &rep, sizeof(rep)) ||
        !buf_append(out, vals, (size_t)count * sizeof(int32_t)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus handle_gen_ids(IdSlot *tbl, uint32_t cap, uint32_t kind,
                                void (*gl_gen)(GLsizei, GLuint *),
                                void (*gl_del)(GLsizei, const GLuint *),
                                const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "GEN_* invalid payload size");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));
    if (req.value == 0 || req.value > IWG_MAX_GEN_COUNT)
        return set_err(out, IWG_ERR_INVALID_VALUE, "GEN_* count %u out of range", req.value);

    uint32_t free_slots = 0;
    for (uint32_t i = 0; i < cap; i++) {
        if (!tbl[i].in_use)
            free_slots++;
    }
    if (free_slots < req.value)
        return set_err(out, IWG_ERR_LIMIT, "object handle table full");

    GLuint real_ids[IWG_MAX_GEN_COUNT];
    uint32_t guest_ids[IWG_MAX_GEN_COUNT];
    gl_gen((GLsizei)req.value, real_ids);
    for (uint32_t i = 0; i < req.value; i++) {
        if (real_ids[i] == 0) {
            gl_del((GLsizei)req.value, real_ids);
            return set_err(out, IWG_ERR_EGL, "GL object allocation failed");
        }
    }
    for (uint32_t i = 0; i < req.value; i++) {
        IdSlot *s = alloc_id_slot(tbl, cap, kind, real_ids[i]);
        guest_ids[i] = s->guest_id;
    }

    buf_reset(out);
    if (!buf_append(out, guest_ids, (size_t)req.value * sizeof(uint32_t)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus handle_gen_buffers(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len != sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "GEN_BUFFERS invalid payload size");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));
    if (req.value == 0 || req.value > IWG_MAX_GEN_COUNT)
        return set_err(out, IWG_ERR_INVALID_VALUE, "GEN_BUFFERS count %u out of range", req.value);

    uint32_t free_slots = 0;
    for (uint32_t i = 0; i < CAP_BUFFERS; i++) {
        if (!ctx->share->buffers[i].in_use)
            free_slots++;
    }
    if (free_slots < req.value)
        return set_err(out, IWG_ERR_LIMIT, "buffer handle table full");

    GLuint real_ids[IWG_MAX_GEN_COUNT];
    uint32_t guest_ids[IWG_MAX_GEN_COUNT];
    g_backend.api.glGenBuffers((GLsizei)req.value, real_ids);
    for (uint32_t i = 0; i < req.value; i++) {
        if (real_ids[i] == 0) {
            g_backend.api.glDeleteBuffers((GLsizei)req.value, real_ids);
            return set_err(out, IWG_ERR_EGL, "glGenBuffers failed");
        }
    }
    for (uint32_t i = 0; i < req.value; i++) {
        BufSlot *s = alloc_buf_slot(ctx->share->buffers, CAP_BUFFERS, real_ids[i]);
        guest_ids[i] = s->guest_id;
    }

    buf_reset(out);
    if (!buf_append(out, guest_ids, (size_t)req.value * sizeof(uint32_t)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus parse_delete_list(const uint8_t *in, size_t in_len,
                                   uint32_t *out_count, uint32_t *ids, ByteBuf *out) {
    if (in_len < sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "DELETE_* truncated header");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));
    if (req.value > IWG_MAX_GEN_COUNT)
        return set_err(out, IWG_ERR_INVALID_VALUE, "DELETE_* count %u exceeds max", req.value);
    if (in_len != sizeof(IwgU32Req) + (size_t)req.value * sizeof(uint32_t))
        return set_err(out, IWG_ERR_PROTOCOL, "DELETE_* payload length mismatch");
    if (req.value > 0)
        memcpy(ids, in + sizeof(IwgU32Req), (size_t)req.value * sizeof(uint32_t));
    *out_count = req.value;
    return IWG_OK;
}

static IwgStatus handle_delete_buffers(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    uint32_t count = 0;
    uint32_t ids[IWG_MAX_GEN_COUNT];
    IwgStatus st = parse_delete_list(in, in_len, &count, ids, out);
    if (st != IWG_OK)
        return st;

    /* Pre-validate all non-zero IDs */
    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] != 0 && !find_buf_slot(ctx->share->buffers, CAP_BUFFERS, ids[i])) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid buffer handle %u", ids[i]);
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] == 0)
            continue;
        BufSlot *s = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, ids[i]);
        if (!s)
            continue; /* duplicate in same list */
        if (ctx->bound_array_buf_guest == ids[i]) {
            ctx->bound_array_buf_guest = 0;
            g_backend.api.glBindBuffer(GL_ARRAY_BUFFER, 0);
        }
        VaoState *vs = cur_vao_state(ctx);
        if (vs->bound_elem_buf_guest == ids[i]) {
            vs->bound_elem_buf_guest = 0;
            g_backend.api.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        }
        if (ctx->bound_copy_read_buf_guest == ids[i]) ctx->bound_copy_read_buf_guest = 0;
        if (ctx->bound_copy_write_buf_guest == ids[i]) ctx->bound_copy_write_buf_guest = 0;
        if (ctx->bound_uniform_buf_guest == ids[i]) ctx->bound_uniform_buf_guest = 0;
        if (ctx->bound_pixel_pack_buf_guest == ids[i]) ctx->bound_pixel_pack_buf_guest = 0;
        if (ctx->bound_pixel_unpack_buf_guest == ids[i]) ctx->bound_pixel_unpack_buf_guest = 0;
        g_backend.api.glDeleteBuffers(1, &s->real_id);
        free(s->shadow);
        s->shadow = NULL;
        s->shadow_size = 0;
        s->size = 0;
        s->real_id = 0;
        s->guest_id = 0;
        s->in_use = false;
    }
    buf_reset(out);
    return IWG_OK;
}

static IwgStatus handle_delete_textures(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    uint32_t count = 0;
    uint32_t ids[IWG_MAX_GEN_COUNT];
    IwgStatus st = parse_delete_list(in, in_len, &count, ids, out);
    if (st != IWG_OK)
        return st;

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] != 0 && !find_id_slot(ctx->share->textures, CAP_TEXTURES, KIND_TEXTURE, ids[i])) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid texture handle %u", ids[i]);
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] == 0)
            continue;
        IdSlot *s = find_id_slot(ctx->share->textures, CAP_TEXTURES, KIND_TEXTURE, ids[i]);
        if (!s)
            continue;
        for (uint32_t u = 0; u < IWG_MAX_TEX_UNITS; u++) {
            if (ctx->bound_tex2d_guest[u] == ids[i])
                ctx->bound_tex2d_guest[u] = 0;
            if (ctx->bound_texcube_guest[u] == ids[i])
                ctx->bound_texcube_guest[u] = 0;
        }
        g_backend.api.glDeleteTextures(1, &s->real_id);
        s->real_id = 0;
        s->guest_id = 0;
        s->in_use = false;
    }
    buf_reset(out);
    return IWG_OK;
}

static IwgStatus handle_delete_framebuffers(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    uint32_t count = 0;
    uint32_t ids[IWG_MAX_GEN_COUNT];
    IwgStatus st = parse_delete_list(in, in_len, &count, ids, out);
    if (st != IWG_OK)
        return st;

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] != 0 && !find_id_slot(ctx->framebuffers, CAP_FRAMEBUFFERS, KIND_FRAMEBUFFER, ids[i])) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid framebuffer handle %u", ids[i]);
        }
    }

    bool rebind_surface = false;
    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] == 0)
            continue;
        IdSlot *s = find_id_slot(ctx->framebuffers, CAP_FRAMEBUFFERS, KIND_FRAMEBUFFER, ids[i]);
        if (!s)
            continue;
        if (ctx->bound_fbo_guest == ids[i]) {
            ctx->bound_fbo_guest = 0;
            rebind_surface = true;
        }
        if (ctx->bound_read_fbo_guest == ids[i]) {
            ctx->bound_read_fbo_guest = 0;
            rebind_surface = true;
        }
        g_backend.api.glDeleteFramebuffers(1, &s->real_id);
        s->real_id = 0;
        s->guest_id = 0;
        s->in_use = false;
    }
    if (rebind_surface)
        bind_tracked_fbo(ctx);
    buf_reset(out);
    return IWG_OK;
}

static IwgStatus handle_delete_renderbuffers(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    uint32_t count = 0;
    uint32_t ids[IWG_MAX_GEN_COUNT];
    IwgStatus st = parse_delete_list(in, in_len, &count, ids, out);
    if (st != IWG_OK)
        return st;

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] != 0 && !find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER, ids[i])) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid renderbuffer handle %u", ids[i]);
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] == 0)
            continue;
        IdSlot *s = find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER, ids[i]);
        if (!s)
            continue;
        if (ctx->bound_rbo_guest == ids[i]) {
            ctx->bound_rbo_guest = 0;
            g_backend.api.glBindRenderbuffer(GL_RENDERBUFFER, 0);
        }
        g_backend.api.glDeleteRenderbuffers(1, &s->real_id);
        s->real_id = 0;
        s->guest_id = 0;
        s->in_use = false;
    }
    buf_reset(out);
    return IWG_OK;
}

static IwgStatus handle_gen_vaos(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (!g_backend.has_vao || !g_backend.api.glGenVertexArrays) {
        record_gl_error(ctx, GL_INVALID_OPERATION);
        return set_err(out, IWG_ERR_INVALID_OP_GL, "VAOs unsupported on host");
    }
    if (in_len != sizeof(IwgU32Req))
        return set_err(out, IWG_ERR_PROTOCOL, "GEN_VERTEX_ARRAYS invalid payload size");
    IwgU32Req req;
    memcpy(&req, in, sizeof(req));
    if (req.value == 0 || req.value > IWG_MAX_GEN_COUNT)
        return set_err(out, IWG_ERR_INVALID_VALUE, "GEN_VERTEX_ARRAYS count %u out of range", req.value);

    uint32_t free_slots = 0;
    for (uint32_t i = 0; i < CAP_VAOS; i++) {
        if (!ctx->vaos[i].in_use)
            free_slots++;
    }
    if (free_slots < req.value)
        return set_err(out, IWG_ERR_LIMIT, "VAO handle table full");

    GLuint real_ids[IWG_MAX_GEN_COUNT];
    uint32_t guest_ids[IWG_MAX_GEN_COUNT];
    g_backend.api.glGenVertexArrays((GLsizei)req.value, real_ids);
    for (uint32_t i = 0; i < req.value; i++) {
        if (real_ids[i] == 0) {
            g_backend.api.glDeleteVertexArrays((GLsizei)req.value, real_ids);
            return set_err(out, IWG_ERR_EGL, "glGenVertexArrays failed");
        }
    }
    for (uint32_t i = 0; i < req.value; i++) {
        VaoSlot *s = alloc_vao_slot(ctx->vaos, CAP_VAOS, real_ids[i]);
        guest_ids[i] = s->guest_id;
    }

    buf_reset(out);
    if (!buf_append(out, guest_ids, (size_t)req.value * sizeof(uint32_t)))
        return set_err(out, IWG_ERR_OOM, "OOM");
    return IWG_OK;
}

static IwgStatus handle_delete_vaos(GlesContext *ctx, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (!g_backend.has_vao || !g_backend.api.glDeleteVertexArrays) {
        record_gl_error(ctx, GL_INVALID_OPERATION);
        return set_err(out, IWG_ERR_INVALID_OP_GL, "VAOs unsupported on host");
    }
    uint32_t count = 0;
    uint32_t ids[IWG_MAX_GEN_COUNT];
    IwgStatus st = parse_delete_list(in, in_len, &count, ids, out);
    if (st != IWG_OK)
        return st;

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] != 0 && !find_vao_slot(ctx->vaos, CAP_VAOS, ids[i])) {
            record_gl_error(ctx, GL_INVALID_VALUE);
            return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid VAO handle %u", ids[i]);
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        if (ids[i] == 0)
            continue;
        VaoSlot *s = find_vao_slot(ctx->vaos, CAP_VAOS, ids[i]);
        if (!s)
            continue;
        if (ctx->bound_vao_guest == ids[i]) {
            ctx->bound_vao_guest = 0;
            g_backend.api.glBindVertexArray(0);
        }
        g_backend.api.glDeleteVertexArrays(1, &s->real_id);
        s->real_id = 0;
        s->guest_id = 0;
        s->in_use = false;
        memset(&s->state, 0, sizeof(s->state));
    }
    buf_reset(out);
    return IWG_OK;
}

/* ------------------------------------------------------------------------- */
/* Single-opcode dispatcher (used by both top-level RPC and BATCH)           */
/* ------------------------------------------------------------------------- */

static IwgStatus dispatch_single(GlesSession *s, uint32_t op,
                                 const uint8_t *in, size_t in_len, ByteBuf *out) {
    buf_reset(out);

    switch (op) {
        case IWG_OP_HELLO:
            return handle_hello(in, in_len, out);
        case IWG_OP_CREATE_CONTEXT:
            return handle_create_context(s, in, in_len, out);
        case IWG_OP_DESTROY_CONTEXT:
            return handle_destroy_context(s, in, in_len, out);
        case IWG_OP_MAKE_CURRENT:
            return handle_make_current(s, in, in_len, out);
        case IWG_OP_BATCH:
            return set_err(out, IWG_ERR_INVALID_OP, "nested BATCH is forbidden");
        default:
            break;
    }

    GlesContext *ctx = s->current;
    if (!ctx)
        return set_err(out, IWG_ERR_NO_CONTEXT, "op %u requires a current context", op);

    GlesApi *api = &g_backend.api;

    switch (op) {
        /* ---- Surface & Readback ---- */
        case IWG_OP_SET_SURFACE:
            return handle_set_surface(ctx, in, in_len, out);
        case IWG_OP_READBACK_BGRA:
            return handle_readback_bgra(s, ctx, in, in_len, out);
        case IWG_OP_READ_PIXELS:
            return handle_read_pixels(ctx, in, in_len, out);

        /* ---- State & Query ---- */
        case IWG_OP_GET_STRING:
            return handle_get_string(ctx, in, in_len, out);
        case IWG_OP_GET_INTEGERV:
            return handle_get_integerv(ctx, in, in_len, out);
        case IWG_OP_GET_ERROR: {
            if (in_len != 0)
                return set_err(out, IWG_ERR_PROTOCOL, "GET_ERROR expects empty payload");
            uint32_t err = ctx->sticky_gl_error;
            if (err != GL_NO_ERROR) {
                ctx->sticky_gl_error = GL_NO_ERROR;
            } else if (ctx->saved_driver_errors) {
                err = GL_INVALID_ENUM + (uint32_t)__builtin_ctz(ctx->saved_driver_errors);
                ctx->saved_driver_errors &= ctx->saved_driver_errors - 1;
            } else {
                err = (uint32_t)api->glGetError();
            }
            IwgU32Reply rep = { .value = err };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_VIEWPORT: {
            if (in_len != sizeof(IwgRectReq))
                return set_err(out, IWG_ERR_PROTOCOL, "VIEWPORT invalid size");
            IwgRectReq r;
            memcpy(&r, in, sizeof(r));
            if (r.width < 0 || r.height < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "negative viewport size");
            }
            api->glViewport(r.x, r.y, r.width, r.height);
            return IWG_OK;
        }
        case IWG_OP_SCISSOR: {
            if (in_len != sizeof(IwgRectReq))
                return set_err(out, IWG_ERR_PROTOCOL, "SCISSOR invalid size");
            IwgRectReq r;
            memcpy(&r, in, sizeof(r));
            if (r.width < 0 || r.height < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "negative scissor size");
            }
            api->glScissor(r.x, r.y, r.width, r.height);
            return IWG_OK;
        }
        case IWG_OP_ENABLE:
        case IWG_OP_DISABLE: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "ENABLE/DISABLE invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (!valid_cap_enum(r.value)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid cap enum 0x%x", r.value);
            }
            if (op == IWG_OP_ENABLE)
                api->glEnable(r.value);
            else
                api->glDisable(r.value);
            return IWG_OK;
        }
        case IWG_OP_BLEND_FUNC_SEPARATE: {
            if (in_len != sizeof(IwgBlendFuncReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BLEND_FUNC_SEPARATE invalid size");
            IwgBlendFuncReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_blend_factor(r.src_rgb) || !valid_blend_factor(r.dst_rgb) ||
                !valid_blend_factor(r.src_alpha) || !valid_blend_factor(r.dst_alpha)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid blend factor");
            }
            api->glBlendFuncSeparate(r.src_rgb, r.dst_rgb, r.src_alpha, r.dst_alpha);
            return IWG_OK;
        }
        case IWG_OP_BLEND_EQUATION_SEPARATE: {
            if (in_len != sizeof(IwgBlendEqReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BLEND_EQUATION_SEPARATE invalid size");
            IwgBlendEqReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_blend_eq(r.mode_rgb) || !valid_blend_eq(r.mode_alpha)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid blend equation");
            }
            api->glBlendEquationSeparate(r.mode_rgb, r.mode_alpha);
            return IWG_OK;
        }
        case IWG_OP_BLEND_COLOR: {
            if (in_len != sizeof(IwgColor4fReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BLEND_COLOR invalid size");
            IwgColor4fReq r;
            memcpy(&r, in, sizeof(r));
            api->glBlendColor(r.r, r.g, r.b, r.a);
            return IWG_OK;
        }
        case IWG_OP_COLOR_MASK: {
            if (in_len != sizeof(IwgColorMaskReq))
                return set_err(out, IWG_ERR_PROTOCOL, "COLOR_MASK invalid size");
            IwgColorMaskReq r;
            memcpy(&r, in, sizeof(r));
            api->glColorMask(r.r ? 1u : 0u, r.g ? 1u : 0u, r.b ? 1u : 0u, r.a ? 1u : 0u);
            return IWG_OK;
        }
        case IWG_OP_CLEAR_COLOR: {
            if (in_len != sizeof(IwgColor4fReq))
                return set_err(out, IWG_ERR_PROTOCOL, "CLEAR_COLOR invalid size");
            IwgColor4fReq r;
            memcpy(&r, in, sizeof(r));
            api->glClearColor(r.r, r.g, r.b, r.a);
            return IWG_OK;
        }
        case IWG_OP_CLEAR: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "CLEAR invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            const uint32_t valid_bits = GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT;
            if ((r.value & ~valid_bits) != 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid CLEAR mask 0x%x", r.value);
            }
            if (ctx->bound_fbo_guest == 0 && ctx->surface_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "CLEAR without allocated surface");
            }
            api->glClear(r.value);
            return IWG_OK;
        }
        case IWG_OP_PIXEL_STOREI: {
            if (in_len != sizeof(IwgPixelStoreReq))
                return set_err(out, IWG_ERR_PROTOCOL, "PIXEL_STOREI invalid size");
            IwgPixelStoreReq r;
            memcpy(&r, in, sizeof(r));
            if (r.pname != GL_PACK_ALIGNMENT && r.pname != GL_UNPACK_ALIGNMENT) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid PIXEL_STOREI pname 0x%x", r.pname);
            }
            if (r.param != 1 && r.param != 2 && r.param != 4 && r.param != 8) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid alignment %d", r.param);
            }
            if (r.pname == GL_PACK_ALIGNMENT)
                ctx->pack_alignment = r.param;
            else
                ctx->unpack_alignment = r.param;
            api->glPixelStorei(r.pname, r.param);
            return IWG_OK;
        }
        case IWG_OP_ACTIVE_TEXTURE: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "ACTIVE_TEXTURE invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value < GL_TEXTURE0 || (r.value - GL_TEXTURE0) >= ctx->max_tex_units) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid texture unit 0x%x", r.value);
            }
            ctx->active_tex_unit = r.value - GL_TEXTURE0;
            api->glActiveTexture(r.value);
            return IWG_OK;
        }
        case IWG_OP_DEPTH_FUNC: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "DEPTH_FUNC invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value < GL_NEVER || r.value > GL_ALWAYS) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid depth func 0x%x", r.value);
            }
            api->glDepthFunc(r.value);
            return IWG_OK;
        }
        case IWG_OP_DEPTH_MASK: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "DEPTH_MASK invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            api->glDepthMask(r.value ? 1u : 0u);
            return IWG_OK;
        }
        case IWG_OP_CLEAR_DEPTHF: {
            if (in_len != sizeof(IwgF32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "CLEAR_DEPTHF invalid size");
            IwgF32Req r;
            memcpy(&r, in, sizeof(r));
            api->glClearDepthf(r.value);
            return IWG_OK;
        }
        case IWG_OP_CLEAR_STENCIL: {
            if (in_len != sizeof(IwgI32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "CLEAR_STENCIL invalid size");
            IwgI32Req r;
            memcpy(&r, in, sizeof(r));
            api->glClearStencil(r.value);
            return IWG_OK;
        }
        case IWG_OP_CULL_FACE: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "CULL_FACE invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value != GL_FRONT && r.value != GL_BACK && r.value != GL_FRONT_AND_BACK) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid cull mode 0x%x", r.value);
            }
            api->glCullFace(r.value);
            return IWG_OK;
        }
        case IWG_OP_FRONT_FACE: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "FRONT_FACE invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value != GL_CW && r.value != GL_CCW) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid front face 0x%x", r.value);
            }
            api->glFrontFace(r.value);
            return IWG_OK;
        }

        /* ---- Shaders & Programs ---- */
        case IWG_OP_CREATE_SHADER: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "CREATE_SHADER invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value != GL_VERTEX_SHADER && r.value != GL_FRAGMENT_SHADER) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid shader type 0x%x", r.value);
            }
            GLuint real_sh = api->glCreateShader(r.value);
            if (real_sh == 0)
                return set_err(out, IWG_ERR_EGL, "glCreateShader failed");
            IdSlot *slot = alloc_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, real_sh);
            if (!slot) {
                api->glDeleteShader(real_sh);
                return set_err(out, IWG_ERR_LIMIT, "shader handle table full");
            }
            IwgU32Reply rep = { .value = slot->guest_id };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_SHADER_SOURCE: {
            if (in_len < sizeof(IwgShaderSourceReq))
                return set_err(out, IWG_ERR_PROTOCOL, "SHADER_SOURCE truncated");
            IwgShaderSourceReq r;
            memcpy(&r, in, sizeof(r));
            if (r.length > IWG_MAX_SHADER_SOURCE)
                return set_err(out, IWG_ERR_LIMIT, "shader source exceeds %u bytes", IWG_MAX_SHADER_SOURCE);
            if (in_len != sizeof(r) + r.length)
                return set_err(out, IWG_ERR_PROTOCOL, "SHADER_SOURCE length mismatch");
            IdSlot *slot = find_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, r.shader);
            if (!slot) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid shader handle %u", r.shader);
            }
            const GLchar *src = (r.length > 0) ? (const GLchar *)(in + sizeof(r)) : "";
            GLint len = (GLint)r.length;
            api->glShaderSource(slot->real_id, 1, &src, &len);
            return IWG_OK;
        }
        case IWG_OP_COMPILE_SHADER: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "COMPILE_SHADER invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            IdSlot *slot = find_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, r.value);
            if (!slot) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid shader handle %u", r.value);
            }
            api->glCompileShader(slot->real_id);
            return IWG_OK;
        }
        case IWG_OP_GET_SHADERIV: {
            if (in_len != sizeof(IwgObjParamReq))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_SHADERIV invalid size");
            IwgObjParamReq r;
            memcpy(&r, in, sizeof(r));
            IdSlot *slot = find_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, r.object);
            if (!slot) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid shader handle %u", r.object);
            }
            switch (r.pname) {
                case GL_SHADER_TYPE:
                case GL_DELETE_STATUS:
                case GL_COMPILE_STATUS:
                case GL_INFO_LOG_LENGTH:
                case GL_SHADER_SOURCE_LENGTH:
                    break;
                default:
                    record_gl_error(ctx, GL_INVALID_ENUM);
                    return set_err(out, IWG_ERR_INVALID_ENUM, "invalid GET_SHADERIV pname 0x%x", r.pname);
            }
            GLint val = 0;
            api->glGetShaderiv(slot->real_id, r.pname, &val);
            IwgI32Reply rep = { .value = (int32_t)val };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_GET_SHADER_INFO_LOG: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_SHADER_INFO_LOG invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            IdSlot *slot = find_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, r.value);
            if (!slot) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid shader handle %u", r.value);
            }
            GLint log_len = 0;
            api->glGetShaderiv(slot->real_id, GL_INFO_LOG_LENGTH, &log_len);
            if (log_len > 0) {
                if ((uint32_t)log_len > IWG_MAX_INFO_LOG)
                    log_len = (GLint)IWG_MAX_INFO_LOG;
                if (!buf_reserve(out, (size_t)log_len))
                    return set_err(out, IWG_ERR_OOM, "OOM");
                GLsizei written = 0;
                api->glGetShaderInfoLog(slot->real_id, (GLsizei)log_len, &written, (GLchar *)out->data);
                if (written < 0)
                    written = 0;
                if (written > log_len)
                    written = log_len;
                while (written > 0 && out->data[written - 1] == '\0')
                    written--;
                out->size = (size_t)written;
            }
            return IWG_OK;
        }
        case IWG_OP_DELETE_SHADER: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "DELETE_SHADER invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value == 0)
                return IWG_OK;
            IdSlot *slot = find_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, r.value);
            if (!slot) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid shader handle %u", r.value);
            }
            api->glDeleteShader(slot->real_id);
            slot->real_id = 0;
            slot->guest_id = 0;
            slot->in_use = false;
            return IWG_OK;
        }
        case IWG_OP_CREATE_PROGRAM: {
            if (in_len != 0)
                return set_err(out, IWG_ERR_PROTOCOL, "CREATE_PROGRAM expects empty payload");
            GLuint real_prog = api->glCreateProgram();
            if (real_prog == 0)
                return set_err(out, IWG_ERR_EGL, "glCreateProgram failed");
            IdSlot *slot = alloc_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, real_prog);
            if (!slot) {
                api->glDeleteProgram(real_prog);
                return set_err(out, IWG_ERR_LIMIT, "program handle table full");
            }
            IwgU32Reply rep = { .value = slot->guest_id };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_ATTACH_SHADER:
        case IWG_OP_DETACH_SHADER: {
            if (in_len != sizeof(IwgProgramShaderReq))
                return set_err(out, IWG_ERR_PROTOCOL, "ATTACH/DETACH_SHADER invalid size");
            IwgProgramShaderReq r;
            memcpy(&r, in, sizeof(r));
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.program);
            IdSlot *sh = find_id_slot(ctx->share->shaders, CAP_SHADERS, KIND_SHADER, r.shader);
            if (!prog || !sh) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE,
                               "invalid program(%u)/shader(%u) handle", r.program, r.shader);
            }
            if (op == IWG_OP_ATTACH_SHADER)
                api->glAttachShader(prog->real_id, sh->real_id);
            else
                api->glDetachShader(prog->real_id, sh->real_id);
            return IWG_OK;
        }
        case IWG_OP_BIND_ATTRIB_LOCATION: {
            if (in_len < sizeof(IwgBindAttribReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_ATTRIB_LOCATION truncated");
            IwgBindAttribReq r;
            memcpy(&r, in, sizeof(r));
            if (r.name_len == 0 || r.name_len > IWG_MAX_NAME_LEN)
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid attrib name length %u", r.name_len);
            if (in_len != sizeof(r) + r.name_len)
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_ATTRIB_LOCATION length mismatch");
            if (r.index >= ctx->max_vertex_attribs) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "attrib index %u >= %u",
                               r.index, ctx->max_vertex_attribs);
            }
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.program);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.program);
            }
            const uint8_t *nb = in + sizeof(r);
            if (has_embedded_nul(nb, r.name_len))
                return set_err(out, IWG_ERR_INVALID_VALUE, "embedded NUL in attrib name");
            char name[IWG_MAX_NAME_LEN + 1];
            memcpy(name, nb, r.name_len);
            name[r.name_len] = '\0';
            api->glBindAttribLocation(prog->real_id, r.index, name);
            return IWG_OK;
        }
        case IWG_OP_LINK_PROGRAM: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "LINK_PROGRAM invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.value);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.value);
            }
            api->glLinkProgram(prog->real_id);
            return IWG_OK;
        }
        case IWG_OP_GET_PROGRAMIV: {
            if (in_len != sizeof(IwgObjParamReq))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_PROGRAMIV invalid size");
            IwgObjParamReq r;
            memcpy(&r, in, sizeof(r));
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.object);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.object);
            }
            switch (r.pname) {
                case GL_DELETE_STATUS:
                case GL_LINK_STATUS:
                case GL_VALIDATE_STATUS:
                case GL_INFO_LOG_LENGTH:
                case GL_ATTACHED_SHADERS:
                case GL_ACTIVE_ATTRIBUTES:
                case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH:
                case GL_ACTIVE_UNIFORMS:
                case GL_ACTIVE_UNIFORM_MAX_LENGTH:
                    break;
                default:
                    record_gl_error(ctx, GL_INVALID_ENUM);
                    return set_err(out, IWG_ERR_INVALID_ENUM, "invalid GET_PROGRAMIV pname 0x%x", r.pname);
            }
            GLint val = 0;
            api->glGetProgramiv(prog->real_id, r.pname, &val);
            IwgI32Reply rep = { .value = (int32_t)val };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_GET_PROGRAM_INFO_LOG: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_PROGRAM_INFO_LOG invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.value);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.value);
            }
            GLint log_len = 0;
            api->glGetProgramiv(prog->real_id, GL_INFO_LOG_LENGTH, &log_len);
            if (log_len > 0) {
                if ((uint32_t)log_len > IWG_MAX_INFO_LOG)
                    log_len = (GLint)IWG_MAX_INFO_LOG;
                if (!buf_reserve(out, (size_t)log_len))
                    return set_err(out, IWG_ERR_OOM, "OOM");
                GLsizei written = 0;
                api->glGetProgramInfoLog(prog->real_id, (GLsizei)log_len, &written, (GLchar *)out->data);
                if (written < 0)
                    written = 0;
                if (written > log_len)
                    written = log_len;
                while (written > 0 && out->data[written - 1] == '\0')
                    written--;
                out->size = (size_t)written;
            }
            return IWG_OK;
        }
        case IWG_OP_USE_PROGRAM: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "USE_PROGRAM invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value == 0) {
                ctx->bound_program_guest = 0;
                api->glUseProgram(0);
                return IWG_OK;
            }
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.value);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.value);
            }
            ctx->bound_program_guest = r.value;
            api->glUseProgram(prog->real_id);
            return IWG_OK;
        }
        case IWG_OP_DELETE_PROGRAM: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "DELETE_PROGRAM invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value == 0)
                return IWG_OK;
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.value);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.value);
            }
            if (ctx->bound_program_guest == r.value) {
                ctx->bound_program_guest = 0;
                api->glUseProgram(0);
            }
            api->glDeleteProgram(prog->real_id);
            prog->real_id = 0;
            prog->guest_id = 0;
            prog->in_use = false;
            return IWG_OK;
        }
        case IWG_OP_GET_UNIFORM_LOCATION:
        case IWG_OP_GET_ATTRIB_LOCATION: {
            if (in_len < sizeof(IwgNamedObjReq))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_*_LOCATION truncated");
            IwgNamedObjReq r;
            memcpy(&r, in, sizeof(r));
            if (r.name_len == 0 || r.name_len > IWG_MAX_NAME_LEN)
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid symbol name length %u", r.name_len);
            if (in_len != sizeof(r) + r.name_len)
                return set_err(out, IWG_ERR_PROTOCOL, "GET_*_LOCATION length mismatch");
            IdSlot *prog = find_id_slot(ctx->share->programs, CAP_PROGRAMS, KIND_PROGRAM, r.program);
            if (!prog) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid program handle %u", r.program);
            }
            const uint8_t *nb = in + sizeof(r);
            if (has_embedded_nul(nb, r.name_len))
                return set_err(out, IWG_ERR_INVALID_VALUE, "embedded NUL in symbol name");
            char name[IWG_MAX_NAME_LEN + 1];
            memcpy(name, nb, r.name_len);
            name[r.name_len] = '\0';
            GLint loc = (op == IWG_OP_GET_UNIFORM_LOCATION)
                            ? api->glGetUniformLocation(prog->real_id, name)
                            : api->glGetAttribLocation(prog->real_id, name);
            IwgI32Reply rep = { .value = (int32_t)loc };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_UNIFORM_IV:
        case IWG_OP_UNIFORM_FV: {
            if (in_len < sizeof(IwgUniformReq))
                return set_err(out, IWG_ERR_PROTOCOL, "UNIFORM_* truncated");
            IwgUniformReq r;
            memcpy(&r, in, sizeof(r));
            if (r.location < -1) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid uniform location %d", r.location);
            }
            if (r.dim < 1 || r.dim > 4 || r.count == 0 || r.count > IWG_MAX_UNIFORM_COUNT) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid uniform dim=%u count=%u", r.dim, r.count);
            }
            size_t data_bytes = (size_t)r.dim * (size_t)r.count * 4u;
            if (in_len != sizeof(r) + data_bytes)
                return set_err(out, IWG_ERR_PROTOCOL, "UNIFORM_* payload size mismatch");
            if (ctx->bound_program_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "UNIFORM_* without active program");
            }
            if (r.location == -1)
                return IWG_OK; /* GLES 2.0: -1 silently ignored */

            buf_reset(&s->scratch_buf);
            if (!buf_append(&s->scratch_buf, in + sizeof(r), data_bytes))
                return set_err(out, IWG_ERR_OOM, "OOM");
            if (op == IWG_OP_UNIFORM_IV) {
                const GLint *vals = (const GLint *)s->scratch_buf.data;
                switch (r.dim) {
                    case 1: api->glUniform1iv(r.location, (GLsizei)r.count, vals); break;
                    case 2: api->glUniform2iv(r.location, (GLsizei)r.count, vals); break;
                    case 3: api->glUniform3iv(r.location, (GLsizei)r.count, vals); break;
                    case 4: api->glUniform4iv(r.location, (GLsizei)r.count, vals); break;
                }
            } else {
                const GLfloat *vals = (const GLfloat *)s->scratch_buf.data;
                switch (r.dim) {
                    case 1: api->glUniform1fv(r.location, (GLsizei)r.count, vals); break;
                    case 2: api->glUniform2fv(r.location, (GLsizei)r.count, vals); break;
                    case 3: api->glUniform3fv(r.location, (GLsizei)r.count, vals); break;
                    case 4: api->glUniform4fv(r.location, (GLsizei)r.count, vals); break;
                }
            }
            return IWG_OK;
        }
        case IWG_OP_UNIFORM_MATRIX_FV: {
            if (in_len < sizeof(IwgUniformReq))
                return set_err(out, IWG_ERR_PROTOCOL, "UNIFORM_MATRIX_FV truncated");
            IwgUniformReq r;
            memcpy(&r, in, sizeof(r));
            if (r.location < -1) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid uniform location %d", r.location);
            }
            if (r.dim < 2 || r.dim > 4 || r.count == 0 || r.count > IWG_MAX_UNIFORM_COUNT) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid matrix dim=%u count=%u", r.dim, r.count);
            }
            if (r.transpose != 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "GLES 2.0 requires transpose == 0");
            }
            size_t data_bytes = (size_t)r.dim * (size_t)r.dim * (size_t)r.count * sizeof(GLfloat);
            if (in_len != sizeof(r) + data_bytes)
                return set_err(out, IWG_ERR_PROTOCOL, "UNIFORM_MATRIX_FV payload size mismatch");
            if (ctx->bound_program_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "UNIFORM_MATRIX_FV without active program");
            }
            if (r.location == -1)
                return IWG_OK;
            buf_reset(&s->scratch_buf);
            if (!buf_append(&s->scratch_buf, in + sizeof(r), data_bytes))
                return set_err(out, IWG_ERR_OOM, "OOM");
            const GLfloat *mats = (const GLfloat *)s->scratch_buf.data;
            switch (r.dim) {
                case 2: api->glUniformMatrix2fv(r.location, (GLsizei)r.count, 0, mats); break;
                case 3: api->glUniformMatrix3fv(r.location, (GLsizei)r.count, 0, mats); break;
                case 4: api->glUniformMatrix4fv(r.location, (GLsizei)r.count, 0, mats); break;
            }
            return IWG_OK;
        }

        /* ---- Buffers & Vertex Attribs ---- */
        case IWG_OP_GEN_BUFFERS:
            return handle_gen_buffers(ctx, in, in_len, out);
        case IWG_OP_DELETE_BUFFERS:
            return handle_delete_buffers(ctx, in, in_len, out);
        case IWG_OP_BIND_BUFFER: {
            if (in_len != sizeof(IwgBindTargetReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_BUFFER invalid size");
            IwgBindTargetReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_buf_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid buffer target 0x%x", r.target);
            }
            GLuint real_id = 0;
            if (r.id != 0) {
                BufSlot *b = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, r.id);
                if (!b) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid buffer handle %u", r.id);
                }
                real_id = b->real_id;
            }
            uint32_t *slot_ptr = bound_buf_slot_ptr(ctx, r.target);
            if (slot_ptr)
                *slot_ptr = r.id;
            api->glBindBuffer(r.target, real_id);
            return IWG_OK;
        }
        case IWG_OP_BUFFER_DATA: {
            if (in_len < sizeof(IwgBufferDataReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BUFFER_DATA truncated");
            IwgBufferDataReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_buf_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid buffer target 0x%x", r.target);
            }
            if (!valid_buf_usage(r.usage)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid buffer usage 0x%x", r.usage);
            }
            if (r.size > IWG_MAX_BUFFER_SIZE)
                return set_err(out, IWG_ERR_LIMIT, "BUFFER_DATA size %u exceeds max %u",
                               r.size, IWG_MAX_BUFFER_SIZE);
            size_t expect = sizeof(r) + (r.has_data ? (size_t)r.size : 0u);
            if (in_len != expect)
                return set_err(out, IWG_ERR_PROTOCOL, "BUFFER_DATA payload size mismatch");

            uint32_t *slot_ptr = bound_buf_slot_ptr(ctx, r.target);
            uint32_t bound_id = slot_ptr ? *slot_ptr : 0u;
            BufSlot *b = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, bound_id);
            if (!b) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "BUFFER_DATA with no buffer bound");
            }

            const void *upload_ptr = r.has_data ? (const void *)(in + sizeof(r)) : NULL;

            /* Keep shadow copy for index buffers (and small buffers <= 256 KiB) to
             * verify DRAW_ELEMENTS indices safely on the host before calling GL. */
            free(b->shadow);
            b->shadow = NULL;
            b->shadow_size = 0;
            bool keep_shadow = (r.size > 0) &&
                               (r.target == GL_ELEMENT_ARRAY_BUFFER || r.size <= (256u << 10));
            if (keep_shadow) {
                b->shadow = calloc(1, r.size);
                if (!b->shadow)
                    return set_err(out, IWG_ERR_OOM, "OOM allocating buffer shadow");
                b->shadow_size = r.size;
                if (r.has_data)
                    memcpy(b->shadow, upload_ptr, r.size);
                else if (r.target == GL_ELEMENT_ARRAY_BUFFER)
                    upload_ptr = b->shadow; /* zero-init index buffer */
            }

            api->glBufferData(r.target, (GLsizeiptr)r.size, upload_ptr, r.usage);
            b->size = r.size;
            return IWG_OK;
        }
        case IWG_OP_BUFFER_SUB_DATA: {
            if (in_len < sizeof(IwgBufferSubDataReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BUFFER_SUB_DATA truncated");
            IwgBufferSubDataReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_buf_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid buffer target 0x%x", r.target);
            }
            if (in_len != sizeof(r) + (size_t)r.size)
                return set_err(out, IWG_ERR_PROTOCOL, "BUFFER_SUB_DATA payload size mismatch");

            uint32_t *slot_ptr = bound_buf_slot_ptr(ctx, r.target);
            uint32_t bound_id = slot_ptr ? *slot_ptr : 0u;
            BufSlot *b = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, bound_id);
            if (!b) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "BUFFER_SUB_DATA with no buffer bound");
            }
            if (r.offset > b->size || r.size > b->size - r.offset) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE,
                               "BUFFER_SUB_DATA [%u+%u] exceeds buffer size %u",
                               r.offset, r.size, b->size);
            }
            if (r.size > 0) {
                if (b->shadow && r.offset <= b->shadow_size && r.size <= b->shadow_size - r.offset)
                    memcpy(b->shadow + r.offset, in + sizeof(r), r.size);
                api->glBufferSubData(r.target, (GLintptr)r.offset, (GLsizeiptr)r.size,
                                     in + sizeof(r));
            }
            return IWG_OK;
        }
        case IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY:
        case IWG_OP_DISABLE_VERTEX_ATTRIB_ARRAY: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "VERTEX_ATTRIB_ARRAY invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value >= ctx->max_vertex_attribs) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "vertex attrib index %u >= %u",
                               r.value, ctx->max_vertex_attribs);
            }
            bool en = (op == IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY);
            cur_vao_state(ctx)->attribs[r.value].enabled = en;
            if (en)
                api->glEnableVertexAttribArray(r.value);
            else
                api->glDisableVertexAttribArray(r.value);
            return IWG_OK;
        }
        case IWG_OP_VERTEX_ATTRIB_POINTER: {
            if (in_len != sizeof(IwgVertexAttribPtrReq))
                return set_err(out, IWG_ERR_PROTOCOL, "VERTEX_ATTRIB_POINTER invalid size");
            IwgVertexAttribPtrReq r;
            memcpy(&r, in, sizeof(r));
            if (r.index >= ctx->max_vertex_attribs) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "attrib index %u >= %u",
                               r.index, ctx->max_vertex_attribs);
            }
            if (r.size < 1 || r.size > 4 || r.stride < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid attrib size=%d stride=%d",
                               r.size, r.stride);
            }
            if (attrib_type_bytes(r.type) == 0) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid attrib type 0x%x", r.type);
            }
            if (ctx->bound_array_buf_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL,
                               "VERTEX_ATTRIB_POINTER requires bound GL_ARRAY_BUFFER");
            }
            BufSlot *vbo = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, ctx->bound_array_buf_guest);
            if (!vbo) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "bound ARRAY_BUFFER invalid");
            }
            if (r.offset > (uint64_t)IWG_MAX_BUFFER_SIZE) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "attrib offset exceeds buffer cap");
            }

            AttribState *a = &cur_vao_state(ctx)->attribs[r.index];
            a->configured = true;
            a->buf_guest = ctx->bound_array_buf_guest;
            a->size = r.size;
            a->type = r.type;
            a->stride = r.stride;
            a->offset = r.offset;

            api->glVertexAttribPointer(r.index, r.size, r.type,
                                       r.normalized ? 1u : 0u,
                                       r.stride, (const void *)(uintptr_t)r.offset);
            return IWG_OK;
        }

        /* ---- Textures, Framebuffers, Renderbuffers, Draw & Sync ---- */
        case IWG_OP_GEN_TEXTURES:
            return handle_gen_ids(ctx->share->textures, CAP_TEXTURES, KIND_TEXTURE,
                                  api->glGenTextures, api->glDeleteTextures, in, in_len, out);
        case IWG_OP_DELETE_TEXTURES:
            return handle_delete_textures(ctx, in, in_len, out);
        case IWG_OP_BIND_TEXTURE: {
            if (in_len != sizeof(IwgBindTargetReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_TEXTURE invalid size");
            IwgBindTargetReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_tex_bind_target(r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid texture target 0x%x", r.target);
            }
            GLuint real_id = 0;
            if (r.id != 0) {
                IdSlot *t = find_id_slot(ctx->share->textures, CAP_TEXTURES, KIND_TEXTURE, r.id);
                if (!t) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid texture handle %u", r.id);
                }
                real_id = t->real_id;
            }
            if (r.target == GL_TEXTURE_2D)
                ctx->bound_tex2d_guest[ctx->active_tex_unit] = r.id;
            else
                ctx->bound_texcube_guest[ctx->active_tex_unit] = r.id;
            api->glBindTexture(r.target, real_id);
            return IWG_OK;
        }
        case IWG_OP_TEX_PARAMETERI: {
            if (in_len != sizeof(IwgTexParamIReq))
                return set_err(out, IWG_ERR_PROTOCOL, "TEX_PARAMETERI invalid size");
            IwgTexParamIReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_tex_bind_target(r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid texture target 0x%x", r.target);
            }
            if (r.pname != GL_TEXTURE_MIN_FILTER && r.pname != GL_TEXTURE_MAG_FILTER &&
                r.pname != GL_TEXTURE_WRAP_S && r.pname != GL_TEXTURE_WRAP_T) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid tex param pname 0x%x", r.pname);
            }
            api->glTexParameteri(r.target, r.pname, r.param);
            return IWG_OK;
        }
        case IWG_OP_TEX_PARAMETERF: {
            if (in_len != sizeof(IwgTexParamFReq))
                return set_err(out, IWG_ERR_PROTOCOL, "TEX_PARAMETERF invalid size");
            IwgTexParamFReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_tex_bind_target(r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid texture target 0x%x", r.target);
            }
            if (r.pname != GL_TEXTURE_MIN_FILTER && r.pname != GL_TEXTURE_MAG_FILTER &&
                r.pname != GL_TEXTURE_WRAP_S && r.pname != GL_TEXTURE_WRAP_T) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid tex param pname 0x%x", r.pname);
            }
            api->glTexParameterf(r.target, r.pname, r.param);
            return IWG_OK;
        }
        case IWG_OP_TEX_IMAGE_2D: {
            if (in_len < sizeof(IwgTexImage2DReq))
                return set_err(out, IWG_ERR_PROTOCOL, "TEX_IMAGE_2D truncated");
            IwgTexImage2DReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_tex_image_target(r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid tex image target 0x%x", r.target);
            }
            if (r.level < 0 || r.level > 14 || r.border != 0 ||
                r.width < 0 || r.height < 0 ||
                (uint32_t)r.width > ctx->max_tex_size ||
                (uint32_t)r.height > ctx->max_tex_size) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE,
                               "invalid TEX_IMAGE_2D dims %dx%d level=%d border=%d",
                               r.width, r.height, r.level, r.border);
            }
            uint32_t bpp = pixel_format_bpp(r.format, r.type);
            if (bpp == 0 || !valid_tex_internalformat(r.internalformat, r.format)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM,
                               "unsupported TEX_IMAGE_2D ifmt=0x%x fmt=0x%x type=0x%x",
                               (unsigned)r.internalformat, r.format, r.type);
            }
            uint64_t min_bytes = 0, full_bytes = 0;
            if (!calc_pixel_bytes(r.width, r.height, bpp, ctx->unpack_alignment,
                                  &min_bytes, &full_bytes)) {
                return set_err(out, IWG_ERR_INVALID_VALUE, "TEX_IMAGE_2D size overflow");
            }
            if (full_bytes > IWG_MAX_MESSAGE - sizeof(r))
                return set_err(out, IWG_ERR_LIMIT, "TEX_IMAGE_2D exceeds max message size");

            size_t payload = in_len - sizeof(r);
            const void *pixels = NULL;
            if (r.has_data) {
                if (payload != min_bytes && payload != full_bytes) {
                    record_gl_error(ctx, GL_INVALID_VALUE);
                    return set_err(out, IWG_ERR_INVALID_VALUE,
                                   "TEX_IMAGE_2D payload %zu != expected %llu..%llu",
                                   payload, (unsigned long long)min_bytes,
                                   (unsigned long long)full_bytes);
                }
                if (payload > 0) {
                    if (payload < full_bytes) {
                        buf_reset(&s->scratch_buf);
                        if (!buf_reserve(&s->scratch_buf, (size_t)full_bytes))
                            return set_err(out, IWG_ERR_OOM, "OOM");
                        memcpy(s->scratch_buf.data, in + sizeof(r), payload);
                        memset(s->scratch_buf.data + payload, 0, (size_t)full_bytes - payload);
                        pixels = s->scratch_buf.data;
                    } else {
                        pixels = in + sizeof(r);
                    }
                }
            } else if (payload != 0) {
                return set_err(out, IWG_ERR_PROTOCOL, "TEX_IMAGE_2D has_data=0 with trailing bytes");
            }

            api->glTexImage2D(r.target, r.level, r.internalformat,
                              r.width, r.height, r.border, r.format, r.type, pixels);
            return IWG_OK;
        }
        case IWG_OP_TEX_SUB_IMAGE_2D: {
            if (in_len < sizeof(IwgTexSubImage2DReq))
                return set_err(out, IWG_ERR_PROTOCOL, "TEX_SUB_IMAGE_2D truncated");
            IwgTexSubImage2DReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_tex_image_target(r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid tex subimage target 0x%x", r.target);
            }
            if (r.level < 0 || r.level > 14 || r.xoffset < 0 || r.yoffset < 0 ||
                r.width < 0 || r.height < 0 ||
                (uint32_t)r.xoffset > ctx->max_tex_size ||
                (uint32_t)r.yoffset > ctx->max_tex_size ||
                (uint32_t)r.width > ctx->max_tex_size ||
                (uint32_t)r.height > ctx->max_tex_size) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid TEX_SUB_IMAGE_2D rect");
            }
            uint32_t bpp = pixel_format_bpp(r.format, r.type);
            if (bpp == 0) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "unsupported TEX_SUB_IMAGE_2D fmt/type");
            }
            uint64_t min_bytes = 0, full_bytes = 0;
            if (!calc_pixel_bytes(r.width, r.height, bpp, ctx->unpack_alignment,
                                  &min_bytes, &full_bytes)) {
                return set_err(out, IWG_ERR_INVALID_VALUE, "TEX_SUB_IMAGE_2D size overflow");
            }
            if (full_bytes > IWG_MAX_MESSAGE - sizeof(r))
                return set_err(out, IWG_ERR_LIMIT, "TEX_SUB_IMAGE_2D exceeds max message size");

            size_t payload = in_len - sizeof(r);
            if (payload != min_bytes && payload != full_bytes) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE,
                               "TEX_SUB_IMAGE_2D payload %zu != expected %llu..%llu",
                               payload, (unsigned long long)min_bytes,
                               (unsigned long long)full_bytes);
            }
            if (r.width == 0 || r.height == 0)
                return IWG_OK;

            const void *pixels = in + sizeof(r);
            if (payload < full_bytes) {
                buf_reset(&s->scratch_buf);
                if (!buf_reserve(&s->scratch_buf, (size_t)full_bytes))
                    return set_err(out, IWG_ERR_OOM, "OOM");
                memcpy(s->scratch_buf.data, in + sizeof(r), payload);
                memset(s->scratch_buf.data + payload, 0, (size_t)full_bytes - payload);
                pixels = s->scratch_buf.data;
            }
            api->glTexSubImage2D(r.target, r.level, r.xoffset, r.yoffset,
                                 r.width, r.height, r.format, r.type, pixels);
            return IWG_OK;
        }
        case IWG_OP_GEN_FRAMEBUFFERS:
            return handle_gen_ids(ctx->framebuffers, CAP_FRAMEBUFFERS, KIND_FRAMEBUFFER,
                                  api->glGenFramebuffers, api->glDeleteFramebuffers, in, in_len, out);
        case IWG_OP_DELETE_FRAMEBUFFERS:
            return handle_delete_framebuffers(ctx, in, in_len, out);
        case IWG_OP_BIND_FRAMEBUFFER: {
            if (in_len != sizeof(IwgBindTargetReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_FRAMEBUFFER invalid size");
            IwgBindTargetReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_fbo_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO target 0x%x", r.target);
            }
            GLuint real_id = ctx->surface_fbo;
            if (r.id != 0) {
                IdSlot *fb = find_id_slot(ctx->framebuffers, CAP_FRAMEBUFFERS, KIND_FRAMEBUFFER, r.id);
                if (!fb) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid framebuffer handle %u", r.id);
                }
                real_id = fb->real_id;
            }
            if (r.target == GL_FRAMEBUFFER) {
                ctx->bound_fbo_guest = r.id;
                ctx->bound_read_fbo_guest = r.id;
            } else if (r.target == GL_DRAW_FRAMEBUFFER) {
                ctx->bound_fbo_guest = r.id;
            } else {
                ctx->bound_read_fbo_guest = r.id;
            }
            api->glBindFramebuffer(r.target, real_id);
            return IWG_OK;
        }
        case IWG_OP_FRAMEBUFFER_TEXTURE_2D: {
            if (in_len != sizeof(IwgFboTex2DReq))
                return set_err(out, IWG_ERR_PROTOCOL, "FRAMEBUFFER_TEXTURE_2D invalid size");
            IwgFboTex2DReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_fbo_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO target 0x%x", r.target);
            }
            if (!valid_fbo_attachment(ctx, r.attachment)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO attachment 0x%x", r.attachment);
            }
            if (r.level < 0 || (!ctx->is_es3 && r.level != 0)) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid FBO tex level %d", r.level);
            }
            uint32_t target_fbo = (r.target == GL_READ_FRAMEBUFFER) ? ctx->bound_read_fbo_guest
                                                                    : ctx->bound_fbo_guest;
            if (target_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "cannot mutate default FBO 0");
            }
            GLuint real_tex = 0;
            if (r.texture != 0) {
                if (!valid_tex_image_target(r.textarget)) {
                    record_gl_error(ctx, GL_INVALID_ENUM);
                    return set_err(out, IWG_ERR_INVALID_ENUM, "invalid textarget 0x%x", r.textarget);
                }
                IdSlot *t = find_id_slot(ctx->share->textures, CAP_TEXTURES, KIND_TEXTURE, r.texture);
                if (!t) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid texture handle %u", r.texture);
                }
                real_tex = t->real_id;
            }
            api->glFramebufferTexture2D(r.target, r.attachment, r.textarget, real_tex, r.level);
            return IWG_OK;
        }
        case IWG_OP_CHECK_FRAMEBUFFER_STATUS: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "CHECK_FRAMEBUFFER_STATUS invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (!valid_fbo_target(ctx, r.value)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO target 0x%x", r.value);
            }
            uint32_t target_fbo = (r.value == GL_READ_FRAMEBUFFER) ? ctx->bound_read_fbo_guest
                                                                   : ctx->bound_fbo_guest;
            uint32_t st = (target_fbo == 0 && ctx->surface_fbo == 0)
                              ? 0u
                              : (uint32_t)api->glCheckFramebufferStatus(r.value);
            IwgU32Reply rep = { .value = st };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_GEN_RENDERBUFFERS:
            return handle_gen_ids(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER,
                                  api->glGenRenderbuffers, api->glDeleteRenderbuffers, in, in_len, out);
        case IWG_OP_DELETE_RENDERBUFFERS:
            return handle_delete_renderbuffers(ctx, in, in_len, out);
        case IWG_OP_BIND_RENDERBUFFER: {
            if (in_len != sizeof(IwgBindTargetReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_RENDERBUFFER invalid size");
            IwgBindTargetReq r;
            memcpy(&r, in, sizeof(r));
            if (r.target != GL_RENDERBUFFER) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid RBO target 0x%x", r.target);
            }
            GLuint real_id = 0;
            if (r.id != 0) {
                IdSlot *rb = find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS, KIND_RENDERBUFFER, r.id);
                if (!rb) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid renderbuffer handle %u", r.id);
                }
                real_id = rb->real_id;
            }
            ctx->bound_rbo_guest = r.id;
            api->glBindRenderbuffer(GL_RENDERBUFFER, real_id);
            return IWG_OK;
        }
        case IWG_OP_RENDERBUFFER_STORAGE: {
            if (in_len != sizeof(IwgRboStorageReq))
                return set_err(out, IWG_ERR_PROTOCOL, "RENDERBUFFER_STORAGE invalid size");
            IwgRboStorageReq r;
            memcpy(&r, in, sizeof(r));
            if (r.target != GL_RENDERBUFFER) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid RBO target 0x%x", r.target);
            }
            if (ctx->bound_rbo_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "RENDERBUFFER_STORAGE with no RBO bound");
            }
            if (r.width < 0 || r.height < 0 ||
                (uint32_t)r.width > IWG_MAX_SURFACE_DIM ||
                (uint32_t)r.height > IWG_MAX_SURFACE_DIM) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid RBO dims %dx%d", r.width, r.height);
            }
            switch (r.internalformat) {
                case GL_RGBA4:
                case GL_RGB5_A1:
                case GL_RGB565:
                case GL_DEPTH_COMPONENT16:
                case GL_STENCIL_INDEX8:
                case GL_RGBA8_OES:
                case GL_RGB8_OES:
                    break;
                case GL_SRGB8_ALPHA8:
                    if (!g_backend.has_srgb) {
                        record_gl_error(ctx, GL_INVALID_ENUM);
                        return set_err(out, IWG_ERR_INVALID_ENUM, "GL_SRGB8_ALPHA8 unsupported");
                    }
                    break;
                case GL_DEPTH_COMPONENT24_OES:
                    if (!g_backend.has_depth24) {
                        record_gl_error(ctx, GL_INVALID_ENUM);
                        return set_err(out, IWG_ERR_INVALID_ENUM, "GL_DEPTH_COMPONENT24_OES unsupported");
                    }
                    break;
                case GL_DEPTH24_STENCIL8_OES:
                    if (!g_backend.has_packed_ds) {
                        record_gl_error(ctx, GL_INVALID_ENUM);
                        return set_err(out, IWG_ERR_INVALID_ENUM, "GL_DEPTH24_STENCIL8_OES unsupported");
                    }
                    break;
                case GL_DEPTH_COMPONENT32F:
                case GL_DEPTH32F_STENCIL8:
                    if (!ctx->is_es3) {
                        record_gl_error(ctx, GL_INVALID_ENUM);
                        return set_err(out, IWG_ERR_INVALID_ENUM, "ES3 depth format unsupported");
                    }
                    break;
                default:
                    record_gl_error(ctx, GL_INVALID_ENUM);
                    return set_err(out, IWG_ERR_INVALID_ENUM, "invalid RBO internalformat 0x%x", r.internalformat);
            }
            api->glRenderbufferStorage(GL_RENDERBUFFER, r.internalformat, r.width, r.height);
            return IWG_OK;
        }
        case IWG_OP_FRAMEBUFFER_RENDERBUFFER: {
            if (in_len != sizeof(IwgFboRboReq))
                return set_err(out, IWG_ERR_PROTOCOL, "FRAMEBUFFER_RENDERBUFFER invalid size");
            IwgFboRboReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_fbo_target(ctx, r.target) || r.renderbuffertarget != GL_RENDERBUFFER) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO/RBO target");
            }
            if (!valid_fbo_attachment(ctx, r.attachment)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO attachment 0x%x", r.attachment);
            }
            uint32_t target_fbo = (r.target == GL_READ_FRAMEBUFFER) ? ctx->bound_read_fbo_guest
                                                                    : ctx->bound_fbo_guest;
            if (target_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "cannot mutate default FBO 0");
            }
            GLuint real_rb = 0;
            if (r.renderbuffer != 0) {
                IdSlot *rb = find_id_slot(ctx->share->renderbuffers, CAP_RENDERBUFFERS,
                                          KIND_RENDERBUFFER, r.renderbuffer);
                if (!rb) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid RBO handle %u", r.renderbuffer);
                }
                real_rb = rb->real_id;
            }
            api->glFramebufferRenderbuffer(r.target, r.attachment, GL_RENDERBUFFER, real_rb);
            return IWG_OK;
        }
        case IWG_OP_GET_RENDERBUFFER_PARAMETERIV: {
            if (in_len != sizeof(IwgObjParamReq))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_RENDERBUFFER_PARAMETERIV invalid size");
            IwgObjParamReq r;
            memcpy(&r, in, sizeof(r));
            if (r.object != GL_RENDERBUFFER) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid RBO target 0x%x", r.object);
            }
            switch (r.pname) {
                case GL_RENDERBUFFER_WIDTH:
                case GL_RENDERBUFFER_HEIGHT:
                case GL_RENDERBUFFER_INTERNAL_FORMAT:
                case GL_RENDERBUFFER_RED_SIZE:
                case GL_RENDERBUFFER_GREEN_SIZE:
                case GL_RENDERBUFFER_BLUE_SIZE:
                case GL_RENDERBUFFER_ALPHA_SIZE:
                case GL_RENDERBUFFER_DEPTH_SIZE:
                case GL_RENDERBUFFER_STENCIL_SIZE:
                    break;
                default:
                    record_gl_error(ctx, GL_INVALID_ENUM);
                    return set_err(out, IWG_ERR_INVALID_ENUM, "invalid RBO pname 0x%x", r.pname);
            }
            GLint val = 0;
            api->glGetRenderbufferParameteriv(GL_RENDERBUFFER, r.pname, &val);
            IwgI32Reply rep = { .value = (int32_t)val };
            if (!buf_append(out, &rep, sizeof(rep)))
                return set_err(out, IWG_ERR_OOM, "OOM");
            return IWG_OK;
        }
        case IWG_OP_DRAW_ARRAYS: {
            if (in_len != sizeof(IwgDrawArraysReq))
                return set_err(out, IWG_ERR_PROTOCOL, "DRAW_ARRAYS invalid size");
            IwgDrawArraysReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_draw_mode(r.mode)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid draw mode 0x%x", r.mode);
            }
            if (r.first < 0 || r.count < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "negative first=%d/count=%d", r.first, r.count);
            }
            if (ctx->bound_fbo_guest == 0 && ctx->surface_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ARRAYS without allocated surface");
            }
            if (ctx->bound_program_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ARRAYS without active program");
            }
            if (r.count == 0)
                return IWG_OK;
            uint64_t max_vtx = (uint64_t)r.first + (uint64_t)r.count - 1u;
            IwgStatus vst = validate_enabled_attribs(ctx, max_vtx, 0, out);
            if (vst != IWG_OK)
                return vst;
            api->glDrawArrays(r.mode, r.first, r.count);
            return IWG_OK;
        }
        case IWG_OP_DRAW_ELEMENTS: {
            if (in_len != sizeof(IwgDrawElementsReq))
                return set_err(out, IWG_ERR_PROTOCOL, "DRAW_ELEMENTS invalid size");
            IwgDrawElementsReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_draw_mode(r.mode)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid draw mode 0x%x", r.mode);
            }
            uint32_t idx_size = 0;
            if (r.type == GL_UNSIGNED_BYTE)       idx_size = 1;
            else if (r.type == GL_UNSIGNED_SHORT) idx_size = 2;
            else if (r.type == GL_UNSIGNED_INT)   idx_size = 4;
            else {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid index type 0x%x", r.type);
            }
            if (r.count < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "negative count %d", r.count);
            }
            if (ctx->bound_fbo_guest == 0 && ctx->surface_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ELEMENTS without allocated surface");
            }
            if (ctx->bound_program_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ELEMENTS without active program");
            }
            uint32_t eb_guest = cur_vao_state(ctx)->bound_elem_buf_guest;
            if (eb_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ELEMENTS requires bound ELEMENT_ARRAY_BUFFER");
            }
            BufSlot *eb = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, eb_guest);
            if (!eb) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "bound ELEMENT_ARRAY_BUFFER invalid");
            }
            if (r.count == 0)
                return IWG_OK;

            uint64_t need_bytes = (uint64_t)r.count * (uint64_t)idx_size;
            if (r.indices_offset > eb->size || need_bytes > (uint64_t)eb->size - r.indices_offset) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE,
                               "DRAW_ELEMENTS index range exceeds EBO size %u", eb->size);
            }

            uint64_t max_vtx = 0;
            if (eb->shadow && r.indices_offset <= eb->shadow_size &&
                need_bytes <= (uint64_t)eb->shadow_size - r.indices_offset) {
                const uint8_t *p = eb->shadow + r.indices_offset;
                for (int32_t i = 0; i < r.count; i++) {
                    uint64_t idx = 0;
                    if (idx_size == 1) {
                        idx = p[i];
                    } else if (idx_size == 2) {
                        uint16_t v = 0;
                        memcpy(&v, p + (size_t)i * 2u, 2);
                        idx = v;
                    } else {
                        uint32_t v = 0;
                        memcpy(&v, p + (size_t)i * 4u, 4);
                        idx = v;
                    }
                    if (idx > max_vtx)
                        max_vtx = idx;
                }
            }
            IwgStatus vst = validate_enabled_attribs(ctx, max_vtx, 0, out);
            if (vst != IWG_OK)
                return vst;

            api->glDrawElements(r.mode, r.count, r.type, (const void *)(uintptr_t)r.indices_offset);
            return IWG_OK;
        }
        case IWG_OP_FLUSH:
            if (in_len != 0)
                return set_err(out, IWG_ERR_PROTOCOL, "FLUSH expects empty payload");
            api->glFlush();
            return IWG_OK;
        case IWG_OP_FINISH:
            if (in_len != 0)
                return set_err(out, IWG_ERR_PROTOCOL, "FINISH expects empty payload");
            api->glFinish();
            return IWG_OK;

        /* ---- GLES 3.0 & high-impact extensions (086) ---- */
        case IWG_OP_GEN_VERTEX_ARRAYS:
            return handle_gen_vaos(ctx, in, in_len, out);
        case IWG_OP_DELETE_VERTEX_ARRAYS:
            return handle_delete_vaos(ctx, in, in_len, out);
        case IWG_OP_BIND_VERTEX_ARRAY: {
            if (!g_backend.has_vao || !api->glBindVertexArray) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "VAOs unsupported on host");
            }
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "BIND_VERTEX_ARRAY invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            GLuint real_id = 0;
            if (r.value != 0) {
                VaoSlot *v = find_vao_slot(ctx->vaos, CAP_VAOS, r.value);
                if (!v) {
                    record_gl_error(ctx, GL_INVALID_OPERATION);
                    return set_err(out, IWG_ERR_INVALID_HANDLE, "invalid VAO handle %u", r.value);
                }
                real_id = v->real_id;
            }
            ctx->bound_vao_guest = r.value;
            api->glBindVertexArray(real_id);
            return IWG_OK;
        }
        case IWG_OP_TEX_STORAGE_2D: {
            if (!api->glTexStorage2D) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glTexStorage2D unsupported on host");
            }
            if (in_len != sizeof(IwgTexStorage2DReq))
                return set_err(out, IWG_ERR_PROTOCOL, "TEX_STORAGE_2D invalid size");
            IwgTexStorage2DReq r;
            memcpy(&r, in, sizeof(r));
            if (r.target != GL_TEXTURE_2D && r.target != GL_TEXTURE_CUBE_MAP) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid TEX_STORAGE_2D target 0x%x", r.target);
            }
            if (r.levels < 1 || r.width < 1 || r.height < 1 ||
                (uint32_t)r.width > ctx->max_tex_size || (uint32_t)r.height > ctx->max_tex_size) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid TEX_STORAGE_2D dims");
            }
            if (!valid_tex_storage_format(r.internalformat)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid TEX_STORAGE_2D format 0x%x",
                               r.internalformat);
            }
            api->glTexStorage2D(r.target, r.levels, r.internalformat, r.width, r.height);
            return IWG_OK;
        }
        case IWG_OP_GENERATE_MIPMAP: {
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "GENERATE_MIPMAP invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            if (r.value != GL_TEXTURE_2D && r.value != GL_TEXTURE_CUBE_MAP) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid GENERATE_MIPMAP target 0x%x", r.value);
            }
            api->glGenerateMipmap(r.value);
            return IWG_OK;
        }
        case IWG_OP_BLIT_FRAMEBUFFER: {
            if (!api->glBlitFramebuffer) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glBlitFramebuffer unsupported on host");
            }
            if (in_len != sizeof(IwgBlitFboReq))
                return set_err(out, IWG_ERR_PROTOCOL, "BLIT_FRAMEBUFFER invalid size");
            IwgBlitFboReq r;
            memcpy(&r, in, sizeof(r));
            if ((r.mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) != 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "invalid BLIT_FRAMEBUFFER mask 0x%x", r.mask);
            }
            if (r.filter != GL_NEAREST && r.filter != GL_LINEAR) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid BLIT_FRAMEBUFFER filter 0x%x", r.filter);
            }
            api->glBlitFramebuffer(r.sx0, r.sy0, r.sx1, r.sy1,
                                   r.dx0, r.dy0, r.dx1, r.dy1,
                                   r.mask, r.filter);
            return IWG_OK;
        }
        case IWG_OP_RENDERBUFFER_STORAGE_MS: {
            if (!api->glRenderbufferStorageMultisample) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "multisample RBO unsupported on host");
            }
            if (in_len != sizeof(IwgRboStorageMsReq))
                return set_err(out, IWG_ERR_PROTOCOL, "RENDERBUFFER_STORAGE_MS invalid size");
            IwgRboStorageMsReq r;
            memcpy(&r, in, sizeof(r));
            if (r.target != GL_RENDERBUFFER) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid RBO target 0x%x", r.target);
            }
            if (ctx->bound_rbo_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "RENDERBUFFER_STORAGE_MS with no RBO bound");
            }
            if (r.samples < 0 || r.samples > g_backend.max_samples ||
                r.width < 0 || r.height < 0 ||
                (uint32_t)r.width > IWG_MAX_SURFACE_DIM ||
                (uint32_t)r.height > IWG_MAX_SURFACE_DIM) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE,
                               "invalid MS RBO samples=%d dims=%dx%d", r.samples, r.width, r.height);
            }
            api->glRenderbufferStorageMultisample(GL_RENDERBUFFER, r.samples,
                                                  r.internalformat, r.width, r.height);
            return IWG_OK;
        }
        case IWG_OP_INVALIDATE_FRAMEBUFFER: {
            if (in_len < sizeof(IwgInvalidateFboReq))
                return set_err(out, IWG_ERR_PROTOCOL, "INVALIDATE_FRAMEBUFFER truncated");
            IwgInvalidateFboReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_fbo_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid FBO target 0x%x", r.target);
            }
            if (r.count > 16u || in_len != sizeof(r) + (size_t)r.count * sizeof(uint32_t))
                return set_err(out, IWG_ERR_PROTOCOL, "INVALIDATE_FRAMEBUFFER payload mismatch");
            if (api->glInvalidateFramebuffer && r.count > 0) {
                GLenum atts[16];
                memcpy(atts, in + sizeof(r), (size_t)r.count * sizeof(uint32_t));
                /* Translate default FBO 0 (backed by surface_fbo) attachments if needed */
                uint32_t target_fbo = (r.target == GL_READ_FRAMEBUFFER) ? ctx->bound_read_fbo_guest
                                                                        : ctx->bound_fbo_guest;
                if (target_fbo == 0) {
                    for (uint32_t i = 0; i < r.count; i++) {
                        if (atts[i] == GL_COLOR) atts[i] = GL_COLOR_ATTACHMENT0;
                        else if (atts[i] == GL_DEPTH) atts[i] = GL_DEPTH_ATTACHMENT;
                        else if (atts[i] == GL_STENCIL) atts[i] = GL_STENCIL_ATTACHMENT;
                    }
                }
                api->glInvalidateFramebuffer(r.target, (GLsizei)r.count, atts);
            }
            return IWG_OK;
        }
        case IWG_OP_GET_BUFFER_SUB_DATA: {
            if (in_len != sizeof(IwgGetBufSubDataReq))
                return set_err(out, IWG_ERR_PROTOCOL, "GET_BUFFER_SUB_DATA invalid size");
            IwgGetBufSubDataReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_buf_target(ctx, r.target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid buffer target 0x%x", r.target);
            }
            uint32_t *slot_ptr = bound_buf_slot_ptr(ctx, r.target);
            uint32_t bound_id = slot_ptr ? *slot_ptr : 0u;
            BufSlot *b = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, bound_id);
            if (!b) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "GET_BUFFER_SUB_DATA with no buffer bound");
            }
            if (r.offset > b->size || r.size > b->size - r.offset) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "GET_BUFFER_SUB_DATA out of bounds");
            }
            buf_reset(out);
            if (r.size > 0) {
                if (b->shadow && r.offset <= b->shadow_size && r.size <= b->shadow_size - r.offset) {
                    if (!buf_append(out, b->shadow + r.offset, r.size))
                        return set_err(out, IWG_ERR_OOM, "OOM");
                } else {
                    if (!buf_reserve(out, r.size))
                        return set_err(out, IWG_ERR_OOM, "OOM");
                    memset(out->data, 0, r.size);
                    out->size = r.size;
                }
            }
            return IWG_OK;
        }
        case IWG_OP_DRAW_BUFFERS: {
            if (!api->glDrawBuffers) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glDrawBuffers unsupported");
            }
            if (in_len < sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "DRAW_BUFFERS truncated");
            IwgU32Req cnt;
            memcpy(&cnt, in, sizeof(cnt));
            if (cnt.value > 16u || in_len != sizeof(cnt) + (size_t)cnt.value * sizeof(uint32_t))
                return set_err(out, IWG_ERR_PROTOCOL, "DRAW_BUFFERS payload mismatch");
            GLenum bufs[16];
            if (cnt.value > 0)
                memcpy(bufs, in + sizeof(cnt), (size_t)cnt.value * sizeof(uint32_t));
            if (ctx->bound_fbo_guest == 0) {
                for (uint32_t i = 0; i < cnt.value; i++) {
                    if (bufs[i] == GL_BACK) bufs[i] = GL_COLOR_ATTACHMENT0;
                }
            }
            api->glDrawBuffers((GLsizei)cnt.value, bufs);
            return IWG_OK;
        }
        case IWG_OP_READ_BUFFER: {
            if (!api->glReadBuffer) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glReadBuffer unsupported");
            }
            if (in_len != sizeof(IwgU32Req))
                return set_err(out, IWG_ERR_PROTOCOL, "READ_BUFFER invalid size");
            IwgU32Req r;
            memcpy(&r, in, sizeof(r));
            GLenum mode = r.value;
            if (ctx->bound_read_fbo_guest == 0 && mode == GL_BACK)
                mode = GL_COLOR_ATTACHMENT0;
            api->glReadBuffer(mode);
            return IWG_OK;
        }
        case IWG_OP_COPY_BUFFER_SUB_DATA: {
            if (!api->glCopyBufferSubData) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glCopyBufferSubData unsupported");
            }
            if (in_len != sizeof(IwgCopyBufSubDataReq))
                return set_err(out, IWG_ERR_PROTOCOL, "COPY_BUFFER_SUB_DATA invalid size");
            IwgCopyBufSubDataReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_buf_target(ctx, r.read_target) || !valid_buf_target(ctx, r.write_target)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid COPY_BUFFER_SUB_DATA target");
            }
            uint32_t *rp = bound_buf_slot_ptr(ctx, r.read_target);
            uint32_t *wp = bound_buf_slot_ptr(ctx, r.write_target);
            BufSlot *rb = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, rp ? *rp : 0u);
            BufSlot *wb = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, wp ? *wp : 0u);
            if (!rb || !wb) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "COPY_BUFFER_SUB_DATA missing bound buffer");
            }
            if (r.read_offset > rb->size || r.size > rb->size - r.read_offset ||
                r.write_offset > wb->size || r.size > wb->size - r.write_offset) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "COPY_BUFFER_SUB_DATA out of bounds");
            }
            if (r.size > 0) {
                if (rb->shadow && wb->shadow &&
                    r.read_offset <= rb->shadow_size && r.size <= rb->shadow_size - r.read_offset &&
                    r.write_offset <= wb->shadow_size && r.size <= wb->shadow_size - r.write_offset) {
                    memmove(wb->shadow + r.write_offset, rb->shadow + r.read_offset, r.size);
                }
                api->glCopyBufferSubData(r.read_target, r.write_target,
                                         (GLintptr)r.read_offset, (GLintptr)r.write_offset,
                                         (GLsizeiptr)r.size);
            }
            return IWG_OK;
        }
        case IWG_OP_CLEAR_BUFFER_FV:
        case IWG_OP_CLEAR_BUFFER_IV:
        case IWG_OP_CLEAR_BUFFER_UIV:
        case IWG_OP_CLEAR_BUFFER_FI: {
            if (in_len != sizeof(IwgClearBufReq))
                return set_err(out, IWG_ERR_PROTOCOL, "CLEAR_BUFFER invalid size");
            IwgClearBufReq r;
            memcpy(&r, in, sizeof(r));
            if (op == IWG_OP_CLEAR_BUFFER_FV && api->glClearBufferfv) {
                GLfloat fv[4];
                memcpy(fv, r.v, sizeof(fv));
                api->glClearBufferfv(r.buffer, r.drawbuffer, fv);
            } else if (op == IWG_OP_CLEAR_BUFFER_IV && api->glClearBufferiv) {
                GLint iv[4];
                memcpy(iv, r.v, sizeof(iv));
                api->glClearBufferiv(r.buffer, r.drawbuffer, iv);
            } else if (op == IWG_OP_CLEAR_BUFFER_UIV && api->glClearBufferuiv) {
                api->glClearBufferuiv(r.buffer, r.drawbuffer, r.v);
            } else if (op == IWG_OP_CLEAR_BUFFER_FI && api->glClearBufferfi) {
                GLfloat d = 0.0f;
                GLint s_val = 0;
                memcpy(&d, &r.v[0], sizeof(d));
                memcpy(&s_val, &r.v[1], sizeof(s_val));
                api->glClearBufferfi(r.buffer, r.drawbuffer, d, s_val);
            } else {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glClearBuffer* unsupported");
            }
            return IWG_OK;
        }
        case IWG_OP_VERTEX_ATTRIB_DIVISOR: {
            if (!api->glVertexAttribDivisor) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glVertexAttribDivisor unsupported");
            }
            if (in_len != sizeof(IwgVertexAttribDivisorReq))
                return set_err(out, IWG_ERR_PROTOCOL, "VERTEX_ATTRIB_DIVISOR invalid size");
            IwgVertexAttribDivisorReq r;
            memcpy(&r, in, sizeof(r));
            if (r.index >= ctx->max_vertex_attribs) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "attrib index %u >= %u",
                               r.index, ctx->max_vertex_attribs);
            }
            cur_vao_state(ctx)->attribs[r.index].divisor = r.divisor;
            api->glVertexAttribDivisor(r.index, r.divisor);
            return IWG_OK;
        }
        case IWG_OP_DRAW_ARRAYS_INSTANCED: {
            if (!api->glDrawArraysInstanced) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glDrawArraysInstanced unsupported");
            }
            if (in_len != sizeof(IwgDrawArraysInstancedReq))
                return set_err(out, IWG_ERR_PROTOCOL, "DRAW_ARRAYS_INSTANCED invalid size");
            IwgDrawArraysInstancedReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_draw_mode(r.mode)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid draw mode 0x%x", r.mode);
            }
            if (r.first < 0 || r.count < 0 || r.instance_count < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "negative instanced draw params");
            }
            if (ctx->bound_fbo_guest == 0 && ctx->surface_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ARRAYS_INSTANCED without surface");
            }
            if (ctx->bound_program_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ARRAYS_INSTANCED without program");
            }
            if (r.count == 0 || r.instance_count == 0)
                return IWG_OK;
            uint64_t max_vtx = (uint64_t)r.first + (uint64_t)r.count - 1u;
            uint64_t max_inst = (uint64_t)r.instance_count - 1u;
            IwgStatus vst = validate_enabled_attribs(ctx, max_vtx, max_inst, out);
            if (vst != IWG_OK)
                return vst;
            api->glDrawArraysInstanced(r.mode, r.first, r.count, r.instance_count);
            return IWG_OK;
        }
        case IWG_OP_DRAW_ELEMENTS_INSTANCED: {
            if (!api->glDrawElementsInstanced) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "glDrawElementsInstanced unsupported");
            }
            if (in_len != sizeof(IwgDrawElementsInstancedReq))
                return set_err(out, IWG_ERR_PROTOCOL, "DRAW_ELEMENTS_INSTANCED invalid size");
            IwgDrawElementsInstancedReq r;
            memcpy(&r, in, sizeof(r));
            if (!valid_draw_mode(r.mode)) {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid draw mode 0x%x", r.mode);
            }
            uint32_t idx_size = 0;
            if (r.type == GL_UNSIGNED_BYTE)       idx_size = 1;
            else if (r.type == GL_UNSIGNED_SHORT) idx_size = 2;
            else if (r.type == GL_UNSIGNED_INT)   idx_size = 4;
            else {
                record_gl_error(ctx, GL_INVALID_ENUM);
                return set_err(out, IWG_ERR_INVALID_ENUM, "invalid index type 0x%x", r.type);
            }
            if (r.count < 0 || r.instance_count < 0) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "negative instanced count");
            }
            if (ctx->bound_fbo_guest == 0 && ctx->surface_fbo == 0) {
                record_gl_error(ctx, GL_INVALID_FRAMEBUFFER_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ELEMENTS_INSTANCED without surface");
            }
            if (ctx->bound_program_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ELEMENTS_INSTANCED without program");
            }
            uint32_t eb_guest = cur_vao_state(ctx)->bound_elem_buf_guest;
            if (eb_guest == 0) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_OP_GL, "DRAW_ELEMENTS_INSTANCED requires EBO");
            }
            BufSlot *eb = find_buf_slot(ctx->share->buffers, CAP_BUFFERS, eb_guest);
            if (!eb) {
                record_gl_error(ctx, GL_INVALID_OPERATION);
                return set_err(out, IWG_ERR_INVALID_HANDLE, "bound EBO invalid");
            }
            if (r.count == 0 || r.instance_count == 0)
                return IWG_OK;
            uint64_t need_bytes = (uint64_t)r.count * (uint64_t)idx_size;
            if (r.indices_offset > eb->size || need_bytes > (uint64_t)eb->size - r.indices_offset) {
                record_gl_error(ctx, GL_INVALID_VALUE);
                return set_err(out, IWG_ERR_INVALID_VALUE, "DRAW_ELEMENTS_INSTANCED exceeds EBO");
            }
            uint64_t max_vtx = 0;
            if (eb->shadow && r.indices_offset <= eb->shadow_size &&
                need_bytes <= (uint64_t)eb->shadow_size - r.indices_offset) {
                const uint8_t *p = eb->shadow + r.indices_offset;
                for (int32_t i = 0; i < r.count; i++) {
                    uint64_t idx = 0;
                    if (idx_size == 1) idx = p[i];
                    else if (idx_size == 2) { uint16_t v = 0; memcpy(&v, p + (size_t)i * 2u, 2); idx = v; }
                    else { uint32_t v = 0; memcpy(&v, p + (size_t)i * 4u, 4); idx = v; }
                    if (idx > max_vtx) max_vtx = idx;
                }
            }
            IwgStatus vst = validate_enabled_attribs(ctx, max_vtx, (uint64_t)r.instance_count - 1u, out);
            if (vst != IWG_OK)
                return vst;
            api->glDrawElementsInstanced(r.mode, r.count, r.type,
                                         (const void *)(uintptr_t)r.indices_offset,
                                         r.instance_count);
            return IWG_OK;
        }
        default:
            return set_err(out, IWG_ERR_INVALID_OP, "unknown opcode %u", op);
    }
}

static IwgStatus handle_batch(GlesSession *s, const uint8_t *in, size_t in_len, ByteBuf *out) {
    if (in_len < sizeof(IwgBatchReq))
        return set_err(out, IWG_ERR_PROTOCOL, "BATCH truncated header");
    IwgBatchReq breq;
    memcpy(&breq, in, sizeof(breq));
    if (breq.count > IWG_MAX_BATCH_CMDS)
        return set_err(out, IWG_ERR_LIMIT, "BATCH count %u exceeds max %u",
                       breq.count, IWG_MAX_BATCH_CMDS);

    /* Pre-validate entire batch framing before executing any sub-command */
    size_t scan = sizeof(breq);
    for (uint32_t i = 0; i < breq.count; i++) {
        if (in_len - scan < sizeof(IwgBatchCmd))
            return set_err(out, IWG_ERR_PROTOCOL, "BATCH truncated sub-command %u header", i);
        IwgBatchCmd cmd;
        memcpy(&cmd, in + scan, sizeof(cmd));
        scan += sizeof(cmd);
        if (cmd.op == IWG_OP_BATCH)
            return set_err(out, IWG_ERR_INVALID_OP, "nested BATCH at index %u is forbidden", i);
        if (in_len - scan < cmd.size)
            return set_err(out, IWG_ERR_PROTOCOL, "BATCH truncated sub-command %u payload", i);
        scan += cmd.size;
    }
    if (scan != in_len)
        return set_err(out, IWG_ERR_PROTOCOL, "BATCH trailing bytes (%zu)", in_len - scan);

    bool continue_on_err = (breq.flags & IWG_BATCH_CONTINUE_ON_ERROR) != 0;

    buf_reset(out);
    IwgBatchReply hdr = { .executed = 0, .flags = 0 };
    if (!buf_append(out, &hdr, sizeof(hdr)))
        return set_err(out, IWG_ERR_OOM, "OOM");

    ByteBuf sub_out = {0};
    size_t off = sizeof(breq);
    uint32_t executed = 0;

    for (uint32_t i = 0; i < breq.count; i++) {
        IwgBatchCmd cmd;
        memcpy(&cmd, in + off, sizeof(cmd));
        off += sizeof(cmd);
        const uint8_t *cmd_data = in + off;
        off += cmd.size;

        IwgStatus st = dispatch_single(s, cmd.op, cmd_data, cmd.size, &sub_out);
        executed++;

        if (st != IWG_OK && !continue_on_err) {
            char err_copy[384];
            size_t copy_len = sub_out.size;
            if (copy_len >= sizeof(err_copy))
                copy_len = sizeof(err_copy) - 1;
            if (copy_len > 0)
                memcpy(err_copy, sub_out.data, copy_len);
            err_copy[copy_len] = '\0';
            buf_free(&sub_out);
            return set_err(out, st, "batch[%u] op=%u: %s", i, cmd.op, err_copy);
        }

        IwgBatchSubReply srep = {
            .op     = cmd.op,
            .status = (uint32_t)st,
            .size   = (uint32_t)sub_out.size
        };
        if (!buf_append(out, &srep, sizeof(srep)) ||
            !buf_append(out, sub_out.data, sub_out.size)) {
            buf_free(&sub_out);
            return set_err(out, IWG_ERR_LIMIT, "BATCH reply exceeds max message size");
        }
    }

    buf_free(&sub_out);
    hdr.executed = executed;
    memcpy(out->data, &hdr, sizeof(hdr));
    return IWG_OK;
}

/* ------------------------------------------------------------------------- */
/* Socket I/O & connection lifecycle                                         */
/* ------------------------------------------------------------------------- */

static int read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r == 0)
            return (got == 0) ? 0 : -1; /* 0 = clean EOF before frame; -1 = truncated */
        if (r < 0) {
            if (errno == EINTR) {
                if (g_stop)
                    return 0;
                continue;
            }
            return -1;
        }
        got += (size_t)r;
    }
    return 1;
}

static bool write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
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

/* ------------------------------------------------------------------------- */
/* Threaded connection tracking (capped at 8 concurrent clients)             */
/* ------------------------------------------------------------------------- */

#define MAX_ACTIVE_CONNS 8

static pthread_mutex_t g_conn_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_conn_cv = PTHREAD_COND_INITIALIZER;
static int g_active_conns = 0;
static int g_active_fds[MAX_ACTIVE_CONNS] = { -1, -1, -1, -1, -1, -1, -1, -1 };

static void untrack_conn_fd(int slot, int fd) {
    if (slot < 0 || slot >= MAX_ACTIVE_CONNS)
        return;
    pthread_mutex_lock(&g_conn_mu);
    if (g_active_fds[slot] == fd)
        g_active_fds[slot] = -1;
    pthread_mutex_unlock(&g_conn_mu);
}

static void serve_connection(int fd, int slot) {
    GlesSession *s = calloc(1, sizeof(*s));
    if (!s) {
        untrack_conn_fd(slot, fd);
        close(fd);
        return;
    }
    s->fd = fd;

    for (;;) {
        if (g_stop)
            break;
        IwgHeader hdr;
        int rr = read_exact(fd, &hdr, sizeof(hdr));
        if (rr == 0)
            break; /* clean EOF */
        if (rr < 0) {
            log_msg("connection read error / truncated header");
            break;
        }
        if (hdr.magic != IWG_MAGIC || hdr.version != IWG_VERSION) {
            ByteBuf err = {0};
            IwgStatus st = set_err(&err, IWG_ERR_PROTOCOL,
                                   "bad magic=0x%08x version=%u", hdr.magic, hdr.version);
            IwgHeader rh = {
                .magic   = IWG_MAGIC,
                .version = IWG_VERSION,
                .op      = hdr.op,
                .size    = (uint32_t)err.size,
                .status  = (uint32_t)st,
                .flags   = 0
            };
            (void)write_all(fd, &rh, sizeof(rh));
            (void)write_all(fd, err.data, err.size);
            buf_free(&err);
            break;
        }
        if (hdr.size > IWG_MAX_MESSAGE) {
            ByteBuf err = {0};
            IwgStatus st = set_err(&err, IWG_ERR_LIMIT,
                                   "message size %u exceeds max %u", hdr.size, IWG_MAX_MESSAGE);
            IwgHeader rh = {
                .magic   = IWG_MAGIC,
                .version = IWG_VERSION,
                .op      = hdr.op,
                .size    = (uint32_t)err.size,
                .status  = (uint32_t)st,
                .flags   = 0
            };
            (void)write_all(fd, &rh, sizeof(rh));
            (void)write_all(fd, err.data, err.size);
            buf_free(&err);
            break; /* cannot resync stream past oversize frame */
        }

        buf_reset(&s->req_buf);
        if (hdr.size > 0) {
            if (!buf_reserve(&s->req_buf, hdr.size)) {
                log_msg("OOM reserving %u bytes", hdr.size);
                break;
            }
            if (read_exact(fd, s->req_buf.data, hdr.size) != 1) {
                log_msg("truncated payload for op %u (%u bytes)", hdr.op, hdr.size);
                break;
            }
            s->req_buf.size = hdr.size;
        }

        IwgStatus st;
        if (hdr.op == IWG_OP_BATCH) {
            st = handle_batch(s, s->req_buf.data, s->req_buf.size, &s->reply_buf);
        } else {
            st = dispatch_single(s, hdr.op, s->req_buf.data, s->req_buf.size, &s->reply_buf);
        }

        IwgHeader rh = {
            .magic   = IWG_MAGIC,
            .version = IWG_VERSION,
            .op      = hdr.op,
            .size    = (uint32_t)s->reply_buf.size,
            .status  = (uint32_t)st,
            .flags   = 0
        };
        if (!write_all(fd, &rh, sizeof(rh)) ||
            (s->reply_buf.size > 0 && !write_all(fd, s->reply_buf.data, s->reply_buf.size))) {
            break;
        }
    }

    /* Clean teardown of all contexts & GL resources owned by this connection */
    for (uint32_t i = 0; i < IWG_MAX_CONTEXTS; i++) {
        if (s->ctxs[i]) {
            destroy_gles_context(s->ctxs[i]);
            s->ctxs[i] = NULL;
        }
    }
    s->current = NULL;
    if (g_backend.api.eglReleaseThread)
        g_backend.api.eglReleaseThread();

    buf_free(&s->req_buf);
    buf_free(&s->reply_buf);
    buf_free(&s->scratch_buf);
    untrack_conn_fd(slot, fd);
    close(fd);
    free(s);
}

typedef struct {
    int fd;
    int slot;
} WorkerArg;

static void *conn_worker(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    int fd = wa->fd;
    int slot = wa->slot;
    free(wa);

    serve_connection(fd, slot);

    pthread_mutex_lock(&g_conn_mu);
    if (slot >= 0 && slot < MAX_ACTIVE_CONNS && g_active_fds[slot] == fd)
        g_active_fds[slot] = -1;
    g_active_conns--;
    if (g_active_conns == 0)
        pthread_cond_broadcast(&g_conn_cv);
    pthread_mutex_unlock(&g_conn_mu);
    return NULL;
}

static int run_probe(void) {
    GlesSession s;
    memset(&s, 0, sizeof(s));
    s.fd = -1;

    ByteBuf out = {0};
    IwgStatus st = dispatch_single(&s, IWG_OP_CREATE_CONTEXT, NULL, 0, &out);
    if (st != IWG_OK) {
        fprintf(stderr, "probe: CREATE_CONTEXT failed: %.*s\n", (int)out.size, (const char *)out.data);
        buf_free(&out);
        return 1;
    }

    IwgSetSurfaceReq sreq = { .width = 4, .height = 4, .flags = 0 };
    st = dispatch_single(&s, IWG_OP_SET_SURFACE, (const uint8_t *)&sreq, sizeof(sreq), &out);
    if (st != IWG_OK) {
        fprintf(stderr, "probe: SET_SURFACE failed: %.*s\n", (int)out.size, (const char *)out.data);
        goto fail;
    }

    IwgColor4fReq cc = { 0.25f, 0.50f, 0.75f, 1.0f };
    IwgU32Req cm = { GL_COLOR_BUFFER_BIT };
    if (dispatch_single(&s, IWG_OP_CLEAR_COLOR, (const uint8_t *)&cc, sizeof(cc), &out) != IWG_OK ||
        dispatch_single(&s, IWG_OP_CLEAR, (const uint8_t *)&cm, sizeof(cm), &out) != IWG_OK) {
        fprintf(stderr, "probe: CLEAR failed\n");
        goto fail;
    }

    IwgReadbackReq rb = { 0 };
    st = dispatch_single(&s, IWG_OP_READBACK_BGRA, (const uint8_t *)&rb, sizeof(rb), &out);
    if (st != IWG_OK || out.size != 4u * 4u * 4u) {
        fprintf(stderr, "probe: READBACK_BGRA failed (st=%u size=%zu)\n", (unsigned)st, out.size);
        goto fail;
    }

    printf("gles-helper probe OK: %s (caps=0x%x max_tex=%u bgra0=[%u,%u,%u,%u])\n",
           g_backend.hello_info, g_backend.caps, g_backend.max_tex_size,
           out.data[0], out.data[1], out.data[2], out.data[3]);

    for (uint32_t i = 0; i < IWG_MAX_CONTEXTS; i++) {
        if (s.ctxs[i])
            destroy_gles_context(s.ctxs[i]);
    }
    buf_free(&s.scratch_buf);
    buf_free(&out);
    return 0;

fail:
    for (uint32_t i = 0; i < IWG_MAX_CONTEXTS; i++) {
        if (s.ctxs[i])
            destroy_gles_context(s.ctxs[i]);
    }
    buf_free(&s.scratch_buf);
    buf_free(&out);
    return 1;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s --probe\n"
            "  %s [--serve] <socket_path> [--once] [--quiet]\n",
            prog, prog);
}

int main(int argc, char **argv) {
    bool do_probe = false;
    bool once = false;
    const char *sock_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--probe") == 0) {
            do_probe = true;
        } else if (strcmp(argv[i], "--once") == 0) {
            once = true;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            g_quiet = true;
        } else if (strcmp(argv[i], "--serve") == 0) {
            if (i + 1 >= argc) {
                usage(argv[0]);
                return 2;
            }
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else if (argv[i][0] != '-' && !sock_path) {
            sock_path = argv[i];
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    if (!do_probe && (!sock_path || !*sock_path)) {
        usage(argv[0]);
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (!backend_init(&g_backend))
        return 1;

    if (do_probe) {
        int rc = run_probe();
        backend_shutdown(&g_backend);
        return rc;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "gles-helper: socket path too long: %s\n", sock_path);
        backend_shutdown(&g_backend);
        return 2;
    }
    memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);

    umask(0077);
    (void)unlink(sock_path);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) {
        perror("socket");
        backend_shutdown(&g_backend);
        return 1;
    }
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(lfd);
        backend_shutdown(&g_backend);
        return 1;
    }
    (void)chmod(sock_path, 0600);
    if (listen(lfd, 16) < 0) {
        perror("listen");
        close(lfd);
        (void)unlink(sock_path);
        backend_shutdown(&g_backend);
        return 1;
    }

    log_msg("IWG1 listening: %s (%s)", sock_path, g_backend.hello_info);

    while (!g_stop) {
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }
        if (pr == 0)
            continue;

        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            perror("accept");
            break;
        }

        if (once) {
            serve_connection(cfd, -1);
            break;
        }

        int slot = -1;
        pthread_mutex_lock(&g_conn_mu);
        if (g_active_conns < MAX_ACTIVE_CONNS) {
            for (int i = 0; i < MAX_ACTIVE_CONNS; i++) {
                if (g_active_fds[i] < 0) {
                    slot = i;
                    g_active_fds[i] = cfd;
                    g_active_conns++;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&g_conn_mu);
        if (slot < 0) {
            log_msg("rejecting connection: max concurrent (%d) reached", MAX_ACTIVE_CONNS);
            close(cfd);
            continue;
        }

        WorkerArg *wa = malloc(sizeof(*wa));
        if (!wa) {
            pthread_mutex_lock(&g_conn_mu);
            g_active_fds[slot] = -1;
            g_active_conns--;
            if (g_active_conns == 0)
                pthread_cond_broadcast(&g_conn_cv);
            pthread_mutex_unlock(&g_conn_mu);
            close(cfd);
            continue;
        }
        wa->fd = cfd;
        wa->slot = slot;

        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        int rc = pthread_create(&tid, &attr, conn_worker, wa);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            free(wa);
            pthread_mutex_lock(&g_conn_mu);
            g_active_fds[slot] = -1;
            g_active_conns--;
            if (g_active_conns == 0)
                pthread_cond_broadcast(&g_conn_cv);
            pthread_mutex_unlock(&g_conn_mu);
            close(cfd);
        }
    }

    close(lfd);
    (void)unlink(sock_path);

    /* Shut down all active client sockets so blocked workers wake immediately,
     * and wait until every worker exits before calling eglTerminate()/dlclose(). */
    pthread_mutex_lock(&g_conn_mu);
    for (int i = 0; i < MAX_ACTIVE_CONNS; i++) {
        if (g_active_fds[i] >= 0) {
            (void)shutdown(g_active_fds[i], SHUT_RDWR);
        }
    }
    while (g_active_conns > 0) {
        pthread_cond_wait(&g_conn_cv, &g_conn_mu);
    }
    pthread_mutex_unlock(&g_conn_mu);

    backend_shutdown(&g_backend);
    return 0;
}
