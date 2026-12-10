/*
 * MIT License
 *
 * OpenGL ES 2.0 guest probe: exercises 23G90 OpenGLES.framework
 * EAGLContext + GLIFunctionDispatch + CAEAGLLayer end-to-end against
 * IOSwineGLEngine.bundle.
 *
 * - Without IOSWINE_GLES_HELPER_SOCK: validates Step 0 stub lifecycle & dispatch.
 * - With IOSWINE_GLES_HELPER_SOCK (or --triangle): compiles a GLSL ES 1.00
 *   RGB triangle shader, draws into the CAEAGLLayer-backed FBO/RBO, verifies
 *   exact glReadPixels RGBA8 output, presents, and verifies exact top-down
 *   BGRA8 pixels (4096/4096) on CAEAGLLayer.contents's IOSurface.
 */
#include <stddef.h>
#include <stdint.h>

#ifndef nil
#define nil ((id)0)
#endif

extern int   printf(const char *fmt, ...);
extern int   fflush(void *stream);
extern int   strcmp(const char *a, const char *b);
extern int   strncmp(const char *a, const char *b, size_t n);
extern char *getenv(const char *name);
extern void *memset(void *s, int c, size_t n);

typedef uint32_t GLenum;
typedef uint8_t  GLboolean;
typedef uint32_t GLbitfield;
typedef int32_t  GLint;
typedef int32_t  GLsizei;
typedef uint8_t  GLubyte;
typedef uint32_t GLuint;
typedef float    GLfloat;
typedef float    GLclampf;
typedef intptr_t GLsizeiptr;
typedef char     GLchar;

typedef struct __IOSurface *IOSurfaceRef;
extern int      IOSurfaceLock(IOSurfaceRef surface, uint32_t options, uint32_t *seed);
extern int      IOSurfaceUnlock(IOSurfaceRef surface, uint32_t options, uint32_t *seed);
extern size_t   IOSurfaceGetWidth(IOSurfaceRef surface);
extern size_t   IOSurfaceGetHeight(IOSurfaceRef surface);
extern size_t   IOSurfaceGetBytesPerRow(IOSurfaceRef surface);
extern void    *IOSurfaceGetBaseAddress(IOSurfaceRef surface);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef surface);
extern uint32_t IOSurfaceGetSeed(IOSurfaceRef surface);

extern const GLubyte *glGetString(GLenum name);
extern void   glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a);
extern void   glClear(GLbitfield mask);
extern GLenum glGetError(void);
extern void   glViewport(GLint x, GLint y, GLsizei w, GLsizei h);
extern void   glGetIntegerv(GLenum pname, GLint *params);
extern void   glGenFramebuffers(GLsizei n, GLuint *ids);
extern void   glBindFramebuffer(GLenum target, GLuint fb);
extern void   glDeleteFramebuffers(GLsizei n, const GLuint *ids);
extern void   glFramebufferRenderbuffer(GLenum target, GLenum attach, GLenum rbtarget, GLuint rb);
extern GLenum glCheckFramebufferStatus(GLenum target);
extern void   glGenRenderbuffers(GLsizei n, GLuint *ids);
extern void   glBindRenderbuffer(GLenum target, GLuint rb);
extern void   glDeleteRenderbuffers(GLsizei n, const GLuint *ids);
extern void   glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
extern void   glRenderbufferStorageMultisampleAPPLE(GLenum target, GLsizei samples, GLenum internalformat,
                                                    GLsizei width, GLsizei height);
extern void   glResolveMultisampleFramebufferAPPLE(void);
extern void   glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *params);
extern void   glLabelObjectEXT(GLenum type, GLuint object, GLsizei length, const GLchar *label);
extern void   glInsertEventMarkerEXT(GLsizei length, const GLchar *marker);
extern void   glPushGroupMarkerEXT(GLsizei length, const GLchar *marker);
extern void   glPopGroupMarkerEXT(void);
extern void   glFlush(void);
extern void   glFinish(void);

extern GLuint glCreateShader(GLenum type);
extern void   glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length);
extern void   glCompileShader(GLuint shader);
extern void   glGetShaderiv(GLuint shader, GLenum pname, GLint *params);
extern void   glGetShaderInfoLog(GLuint shader, GLsizei max_len, GLsizei *length, GLchar *log);
extern void   glDeleteShader(GLuint shader);
extern GLuint glCreateProgram(void);
extern void   glAttachShader(GLuint program, GLuint shader);
extern void   glBindAttribLocation(GLuint program, GLuint index, const GLchar *name);
extern void   glLinkProgram(GLuint program);
extern void   glGetProgramiv(GLuint program, GLenum pname, GLint *params);
extern void   glGetProgramInfoLog(GLuint program, GLsizei max_len, GLsizei *length, GLchar *log);
extern void   glUseProgram(GLuint program);
extern void   glDeleteProgram(GLuint program);
extern void   glGenBuffers(GLsizei n, GLuint *ids);
extern void   glBindBuffer(GLenum target, GLuint buf);
extern void   glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
extern void   glDeleteBuffers(GLsizei n, const GLuint *ids);
extern void   glEnableVertexAttribArray(GLuint index);
extern void   glDisableVertexAttribArray(GLuint index);
extern void   glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized,
                                    GLsizei stride, const void *ptr);
extern void   glDrawArrays(GLenum mode, GLint first, GLsizei count);
extern void   glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *pixels);

typedef struct { double x, y; } ProbePoint;
typedef struct { double w, h; } ProbeSize;
typedef struct { ProbePoint origin; ProbeSize size; } ProbeRect;

__attribute__((objc_root_class))
@interface NSObject
+ (id)alloc;
- (id)init;
@end

@interface EAGLSharegroup : NSObject
@end

@interface EAGLContext : NSObject
- (id)initWithAPI:(unsigned long)api;
+ (signed char)setCurrentContext:(EAGLContext *)context;
+ (EAGLContext *)currentContext;
- (unsigned long)API;
- (EAGLSharegroup *)sharegroup;
- (signed char)renderbufferStorage:(unsigned long)target fromDrawable:(id)drawable;
- (signed char)presentRenderbuffer:(unsigned long)target;
@end

@interface CAEAGLLayer : NSObject
- (void)setBounds:(ProbeRect)bounds;
- (void)setContentsScale:(double)scale;
- (id)contents;
@end

enum {
    GL_NO_ERROR                   = 0x0000u,
    GL_TRIANGLES                  = 0x0004u,
    GL_INVALID_ENUM               = 0x0500u,
    GL_INVALID_VALUE              = 0x0501u,
    GL_INVALID_OPERATION          = 0x0502u,
    GL_UNSIGNED_BYTE              = 0x1401u,
    GL_FLOAT                      = 0x1406u,
    GL_RGBA                       = 0x1908u,
    GL_COLOR_BUFFER_BIT           = 0x4000u,
    GL_VIEWPORT                   = 0x0BA2u,
    GL_VENDOR                     = 0x1F00u,
    GL_RENDERER                   = 0x1F01u,
    GL_VERSION                    = 0x1F02u,
    GL_EXTENSIONS                 = 0x1F03u,
    GL_RGBA8_OES                  = 0x8058u,
    GL_DEPTH_COMPONENT16          = 0x81A5u,
    GL_DEPTH_COMPONENT24_OES      = 0x81A6u,
    GL_DEPTH_COMPONENT32_OES      = 0x81A7u,
    GL_ARRAY_BUFFER               = 0x8892u,
    GL_STATIC_DRAW                = 0x88E4u,
    GL_FRAGMENT_SHADER            = 0x8B30u,
    GL_VERTEX_SHADER              = 0x8B31u,
    GL_COMPILE_STATUS             = 0x8B81u,
    GL_LINK_STATUS                = 0x8B82u,
    GL_SHADING_LANGUAGE_VERSION   = 0x8B8Cu,
    GL_FRAMEBUFFER_BINDING        = 0x8CA6u,
    GL_FRAMEBUFFER_COMPLETE       = 0x8CD5u,
    GL_FRAMEBUFFER_INCOMPLETE_ATT = 0x8CD6u,
    GL_COLOR_ATTACHMENT0          = 0x8CE0u,
    GL_DEPTH_ATTACHMENT           = 0x8D00u,
    GL_FRAMEBUFFER                = 0x8D40u,
    GL_RENDERBUFFER               = 0x8D41u,
    GL_RENDERBUFFER_WIDTH         = 0x8D42u,
    GL_RENDERBUFFER_HEIGHT        = 0x8D43u,
    GL_RENDERBUFFER_INTERNAL_FMT  = 0x8D44u,
    GL_RENDERBUFFER_DEPTH_SIZE    = 0x8D54u,
};

#define LOG(fmt, ...) do { printf("GLESProbe: " fmt "\n", ##__VA_ARGS__); fflush(NULL); } while (0)

static const char *kTriVertSrc =
    "attribute vec2 a_pos;\n"
    "attribute vec3 a_col;\n"
    "varying vec3 v_col;\n"
    "void main() {\n"
    "    v_col = a_col;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char *kTriFragSrc =
    "precision mediump float;\n"
    "varying vec3 v_col;\n"
    "void main() {\n"
    "    gl_FragColor = vec4(v_col, 1.0);\n"
    "}\n";

static int near_u8(uint8_t v, int expect, int tol) {
    int d = (int)v - expect;
    if (d < 0) d = -d;
    return d <= tol;
}

static int run_triangle_pass(EAGLContext *ctx, CAEAGLLayer *layer, int verify_pixels) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    if (!vs || !fs) {
        LOG("FAIL glCreateShader vs=%u fs=%u", vs, fs);
        return 20;
    }
    glShaderSource(vs, 1, &kTriVertSrc, NULL);
    glCompileShader(vs);
    glShaderSource(fs, 1, &kTriFragSrc, NULL);
    glCompileShader(fs);

    GLint ok_vs = 0, ok_fs = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok_vs);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok_fs);
    if (!ok_vs || !ok_fs) {
        char log[256];
        log[0] = '\0';
        glGetShaderInfoLog(!ok_vs ? vs : fs, (GLsizei)sizeof(log), NULL, log);
        LOG("FAIL shader compile vs=%d fs=%d log=%s", ok_vs, ok_fs, log);
        return 21;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "a_pos");
    glBindAttribLocation(prog, 1, "a_col");
    glLinkProgram(prog);

    GLint ok_link = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok_link);
    if (!ok_link) {
        char log[256];
        log[0] = '\0';
        glGetProgramInfoLog(prog, (GLsizei)sizeof(log), NULL, log);
        LOG("FAIL program link log=%s", log);
        return 22;
    }

    /* Vertex layout: { x, y, r, g, b } */
    static const GLfloat verts[15] = {
        -0.80f, -0.75f,  1.0f, 0.0f, 0.0f, /* bottom-left: Red   */
         0.80f, -0.75f,  0.0f, 1.0f, 0.0f, /* bottom-right: Green */
         0.00f,  0.85f,  0.0f, 0.0f, 1.0f, /* top: Blue          */
    };

    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)sizeof(verts), verts, GL_STATIC_DRAW);

    glViewport(0, 0, 64, 64);
    glClearColor(32.0f / 255.0f, 64.0f / 255.0f, 128.0f / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glUseProgram(prog);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 5 * (GLsizei)sizeof(GLfloat), (const void *)0);
    glVertexAttribPointer(1, 3, GL_FLOAT, 0, 5 * (GLsizei)sizeof(GLfloat),
                          (const void *)(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(0);

    static uint8_t rgba[64 * 64 * 4];
    memset(rgba, 0xcd, sizeof(rgba));
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

    signed char presented = [ctx presentRenderbuffer:GL_RENDERBUFFER];
    GLenum err = glGetError();
    if (!presented || err != GL_NO_ERROR) {
        LOG("FAIL triangle present=%d err=0x%x", (int)presented, err);
        return 23;
    }

    if (verify_pixels) {
        const uint8_t *bg   = rgba + (61 * 64 + 2) * 4;
        const uint8_t *top  = rgba + (54 * 64 + 32) * 4;
        const uint8_t *bl   = rgba + (12 * 64 + 14) * 4;
        const uint8_t *br   = rgba + (12 * 64 + 50) * 4;
        LOG("readpixels bg=[%u,%u,%u,%u] top=[%u,%u,%u,%u] bl=[%u,%u,%u,%u] br=[%u,%u,%u,%u]",
            bg[0], bg[1], bg[2], bg[3],
            top[0], top[1], top[2], top[3],
            bl[0], bl[1], bl[2], bl[3],
            br[0], br[1], br[2], br[3]);

        if (!near_u8(bg[0], 32, 2) || !near_u8(bg[1], 64, 2) || !near_u8(bg[2], 128, 2) || bg[3] != 255) {
            LOG("FAIL glReadPixels background mismatch");
            return 24;
        }
        if (!(top[2] > 180 && top[0] < 60 && top[1] < 60 && top[3] == 255) ||
            !(bl[0] > 180 && bl[1] < 60 && bl[2] < 60 && bl[3] == 255) ||
            !(br[1] > 180 && br[0] < 60 && br[2] < 60 && br[3] == 255)) {
            LOG("FAIL glReadPixels RGB triangle colors mismatch");
            return 25;
        }

        IOSurfaceRef surf = (__bridge IOSurfaceRef)[layer contents];
        if (!surf) {
            LOG("FAIL CAEAGLLayer.contents is nil");
            return 26;
        }
        size_t sw = IOSurfaceGetWidth(surf);
        size_t sh = IOSurfaceGetHeight(surf);
        size_t stride = IOSurfaceGetBytesPerRow(surf);
        uint32_t fmt = IOSurfaceGetPixelFormat(surf);
        uint32_t seed = IOSurfaceGetSeed(surf);
        LOG("iosurface=%zux%zu stride=%zu fmt=0x%08x seed=%u", sw, sh, stride, fmt, seed);
        if (sw != 64 || sh != 64 || fmt != 0x42475241u || stride < 256 || seed == 0) {
            LOG("FAIL CAEAGLLayer IOSurface metadata mismatch");
            return 27;
        }

        if (IOSurfaceLock(surf, 1u /* kIOSurfaceLockReadOnly */, NULL) != 0) {
            LOG("FAIL IOSurfaceLock read-only");
            return 28;
        }
        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
        if (!base) {
            (void)IOSurfaceUnlock(surf, 1u, NULL);
            LOG("FAIL IOSurfaceGetBaseAddress nil");
            return 28;
        }

        size_t matched = 0;
        for (size_t y = 0; y < 64; y++) {
            const uint8_t *srow = base + y * stride;
            const uint8_t *grow = rgba + (63 - y) * 64 * 4;
            for (size_t x = 0; x < 64; x++) {
                const uint8_t *sp = srow + x * 4;
                const uint8_t *gp = grow + x * 4;
                if (sp[0] == gp[2] && sp[1] == gp[1] && sp[2] == gp[0] && sp[3] == gp[3]) {
                    matched++;
                }
            }
        }
        const uint8_t *s_top = base + 9 * stride + 32 * 4;
        LOG("iosurface top_bgra=[%u,%u,%u,%u] matched=%zu/4096",
            s_top[0], s_top[1], s_top[2], s_top[3], matched);
        (void)IOSurfaceUnlock(surf, 1u, NULL);

        if (matched != 4096u) {
            LOG("FAIL IOSurface BGRA pixels mismatch (%zu/4096)", matched);
            return 29;
        }
        LOG("triangle=ok readback=4096/4096 iosurface=64x64/BGRA");
    }

    glUseProgram(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDeleteBuffers(1, &vbo);
    glDeleteProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return 0;
}

static int verify_solid_iosurface(CAEAGLLayer *layer, size_t expect_w, size_t expect_h,
                                  int expect_b, int expect_g, int expect_r, const char *stage) {
    IOSurfaceRef surf = (__bridge IOSurfaceRef)[layer contents];
    if (!surf) {
        LOG("FAIL %s CAEAGLLayer.contents is nil", stage);
        return 30;
    }
    size_t sw = IOSurfaceGetWidth(surf);
    size_t sh = IOSurfaceGetHeight(surf);
    size_t stride = IOSurfaceGetBytesPerRow(surf);
    uint32_t fmt = IOSurfaceGetPixelFormat(surf);
    uint32_t seed = IOSurfaceGetSeed(surf);
    if (sw != expect_w || sh != expect_h || fmt != 0x42475241u || stride < expect_w * 4u || seed == 0) {
        LOG("FAIL %s iosurface=%zux%zu fmt=0x%08x stride=%zu seed=%u expect=%zux%zu",
            stage, sw, sh, fmt, stride, seed, expect_w, expect_h);
        return 31;
    }
    if (IOSurfaceLock(surf, 1u, NULL) != 0) {
        LOG("FAIL %s IOSurfaceLock", stage);
        return 32;
    }
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t matched = 0;
    size_t total = expect_w * expect_h;
    if (base) {
        for (size_t y = 0; y < expect_h; y++) {
            const uint8_t *row = base + y * stride;
            for (size_t x = 0; x < expect_w; x++) {
                const uint8_t *p = row + x * 4;
                if (near_u8(p[0], expect_b, 1) && near_u8(p[1], expect_g, 1) &&
                    near_u8(p[2], expect_r, 1) && p[3] == 255) {
                    matched++;
                }
            }
        }
    }
    (void)IOSurfaceUnlock(surf, 1u, NULL);
    if (matched != total) {
        LOG("FAIL %s pixels matched=%zu/%zu", stage, matched, total);
        return 33;
    }
    LOG("%s=ok iosurface=%zux%zu/BGRA matched=%zu/%zu seed=%u",
        stage, sw, sh, matched, total, seed);
    return 0;
}

static int probe_has_ext(const char *exts, const char *tok) {
    if (!exts || !tok || !tok[0]) return 0;
    size_t tlen = 0;
    while (tok[tlen]) tlen++;
    const char *p = exts;
    while (*p) {
        while (*p == ' ') p++;
        const char *start = p;
        while (*p && *p != ' ') p++;
        if ((size_t)(p - start) == tlen && strncmp(start, tok, tlen) == 0) return 1;
    }
    return 0;
}

/* Mirrors real 23G90 GLKView lifecycle observed in Yattee MPVOGLView:
 *   1. Initial bindDrawable at CGRectZero (0x0) -> defer cleanly (renderbufferStorage=0,
 *      rb=0x0, fbo_status=0x8cd6, delete FBO/RBO, bind FBO 0, viewport 0x0, clear OK),
 *      plus explicit-length non-NUL EXT marker/label checks.
 *   2. First layout (48x32 @ 2x = 96x64) + real depth24 capability query & unsupported
 *      depth/MSAA/resolve GL error checks -> complete + BGRA pixels.
 *   3. Layout resize (32x24 @ 2x = 64x48) -> complete + resized BGRA pixels.
 *   4. Collapse back to 0x0 -> defer cleanly (0x8cd6) + stale IOSurface cleared. */
static int run_glkview_lifecycle_pass(EAGLContext *ctx) {
    CAEAGLLayer *zlayer = [[CAEAGLLayer alloc] init];
    if (!zlayer) {
        LOG("FAIL glkview CAEAGLLayer alloc");
        return 34;
    }
    [zlayer setBounds:(ProbeRect){{0.0, 0.0}, {0.0, 0.0}}];
    [zlayer setContentsScale:2.0];

    /* Phase 1: zero-size initial bindDrawable + explicit-length non-NUL EXT markers. */
    const char raw_mk[4] = { 'G', 'L', 'K', 'V' };
    glPushGroupMarkerEXT(4, raw_mk);
    glInsertEventMarkerEXT(4, raw_mk);
    GLuint fbo0 = 0, rbo0 = 0;
    glGenFramebuffers(1, &fbo0);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo0);
    glGenRenderbuffers(1, &rbo0);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo0);
    glLabelObjectEXT(GL_RENDERBUFFER, rbo0, 4, raw_mk);
    signed char b0 = [ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:zlayer];
    GLint w0 = -1, h0 = -1;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w0);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo0);
    GLenum st0 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glDeleteFramebuffers(1, &fbo0);
    glDeleteRenderbuffers(1, &rbo0);
    glPopGroupMarkerEXT();

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, 0, 0);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    (void)[ctx presentRenderbuffer:GL_RENDERBUFFER];
    GLenum err0 = glGetError();
    LOG("glkview_zero bind=%d rb=%dx%d status=0x%x err=0x%x", (int)b0, w0, h0, st0, err0);
    if (b0 != 0 || w0 != 0 || h0 != 0 || st0 != GL_FRAMEBUFFER_INCOMPLETE_ATT || err0 != GL_NO_ERROR) {
        LOG("FAIL glkview zero-size phase");
        return 35;
    }

    /* Phase 2: first non-zero layout (48x32 @ 2x = 96x64) + real depth-format & MSAA error checks. */
    const char *exts = (const char *)glGetString(GL_EXTENSIONS);
    int has_d24 = probe_has_ext(exts, "GL_OES_depth24");
    if (probe_has_ext(exts, "GL_APPLE_framebuffer_multisample")) {
        LOG("FAIL unexpected GL_APPLE_framebuffer_multisample advertised");
        return 36;
    }

    [zlayer setBounds:(ProbeRect){{0.0, 0.0}, {48.0, 32.0}}];
    [zlayer setContentsScale:2.0];
    GLuint fbo1 = 0, rbo1 = 0, depth1 = 0, tmp_rb = 0;
    glGenFramebuffers(1, &fbo1);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo1);
    glGenRenderbuffers(1, &rbo1);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo1);
    signed char b1 = [ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:zlayer];
    GLint w1 = 0, h1 = 0;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w1);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h1);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo1);

    /* Unsupported depth32 & unsupported MSAA/resolve must report spec GL errors without faking storage. */
    glGenRenderbuffers(1, &tmp_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, tmp_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32_OES, w1, h1);
    GLenum err_d32 = glGetError();
    glRenderbufferStorageMultisampleAPPLE(GL_RENDERBUFFER, 4, GL_RGBA8_OES, w1, h1);
    GLenum err_msaa = glGetError();
    GLint msaa_w = -1;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &msaa_w);
    glResolveMultisampleFramebufferAPPLE();
    GLenum err_res = glGetError();
    glDeleteRenderbuffers(1, &tmp_rb);
    if (err_d32 != GL_INVALID_ENUM || err_msaa != GL_INVALID_VALUE ||
        msaa_w != 0 || err_res != GL_INVALID_OPERATION) {
        LOG("FAIL unsupported format/MSAA checks d32=0x%x msaa=0x%x w=%d res=0x%x",
            err_d32, err_msaa, msaa_w, err_res);
        return 36;
    }

    glGenRenderbuffers(1, &depth1);
    glBindRenderbuffer(GL_RENDERBUFFER, depth1);
    GLint dbits = 0, dfmt = 0;
    if (has_d24) {
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, w1, h1);
        if (glGetError() != GL_NO_ERROR) {
            LOG("FAIL GL_DEPTH_COMPONENT24_OES error despite GL_OES_depth24");
            return 36;
        }
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &dbits);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FMT, &dfmt);
        if (dbits < 24 || (uint32_t)dfmt != GL_DEPTH_COMPONENT24_OES) {
            LOG("FAIL GL_DEPTH_COMPONENT24_OES mismatch depth_bits=%d fmt=0x%x", dbits, dfmt);
            return 36;
        }
    } else {
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, w1, h1);
        if (glGetError() != GL_INVALID_ENUM) {
            LOG("FAIL unsupported GL_DEPTH_COMPONENT24_OES did not report GL_INVALID_ENUM");
            return 36;
        }
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w1, h1);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_DEPTH_SIZE, &dbits);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FMT, &dfmt);
        if (dbits < 16 || glGetError() != GL_NO_ERROR) {
            LOG("FAIL GL_DEPTH_COMPONENT16 fallback depth_bits=%d", dbits);
            return 36;
        }
    }
    LOG("glkview_depth has_d24=%d bits=%d fmt=0x%x", has_d24, dbits, dfmt);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth1);
    GLenum st1 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (!b1 || w1 != 96 || h1 != 64 || st1 != GL_FRAMEBUFFER_COMPLETE) {
        LOG("FAIL glkview layout1 bind=%d rb=%dx%d status=0x%x", (int)b1, w1, h1, st1);
        return 36;
    }
    glViewport(0, 0, w1, h1);
    glClearColor(0.0f, 1.0f, 128.0f / 255.0f, 1.0f); /* BGRA [128, 255, 0, 255] */
    glClear(GL_COLOR_BUFFER_BIT);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo1);
    if (![ctx presentRenderbuffer:GL_RENDERBUFFER] || glGetError() != GL_NO_ERROR) {
        LOG("FAIL glkview layout1 present");
        return 37;
    }
    int vrc = verify_solid_iosurface(zlayer, 96, 64, 128, 255, 0, "glkview_layout1");
    if (vrc != 0) return vrc;

    /* Phase 3: layout resize (32x24 @ 2x = 64x48) on the same CAEAGLLayer. */
    [zlayer setBounds:(ProbeRect){{0.0, 0.0}, {32.0, 24.0}}];
    glDeleteRenderbuffers(1, &depth1);
    glDeleteRenderbuffers(1, &rbo1);
    glDeleteFramebuffers(1, &fbo1);

    GLuint fbo2 = 0, rbo2 = 0;
    glGenFramebuffers(1, &fbo2);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo2);
    glGenRenderbuffers(1, &rbo2);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo2);
    signed char b2 = [ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:zlayer];
    GLint w2 = 0, h2 = 0;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w2);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h2);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo2);
    GLenum st2 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (!b2 || w2 != 64 || h2 != 48 || st2 != GL_FRAMEBUFFER_COMPLETE) {
        LOG("FAIL glkview resize bind=%d rb=%dx%d status=0x%x", (int)b2, w2, h2, st2);
        return 38;
    }
    glViewport(0, 0, w2, h2);
    glClearColor(1.0f, 0.0f, 1.0f, 1.0f); /* BGRA [255, 0, 255, 255] */
    glClear(GL_COLOR_BUFFER_BIT);
    glBindRenderbuffer(GL_RENDERBUFFER, rbo2);
    if (![ctx presentRenderbuffer:GL_RENDERBUFFER] || glGetError() != GL_NO_ERROR) {
        LOG("FAIL glkview resize present");
        return 39;
    }
    vrc = verify_solid_iosurface(zlayer, 64, 48, 255, 0, 255, "glkview_resize");
    if (vrc != 0) return vrc;

    /* Phase 4: collapse back to 0x0 must fail bind cleanly and clear stale IOSurface. */
    [zlayer setBounds:(ProbeRect){{0.0, 0.0}, {0.0, 0.0}}];
    signed char b3 = [ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:zlayer];
    GLint w3 = -1, h3 = -1;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w3);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h3);
    GLenum st3 = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    id stale_contents = [zlayer contents];
    LOG("glkview_collapse bind=%d rb=%dx%d status=0x%x contents=%p",
        (int)b3, w3, h3, st3, (__bridge void *)stale_contents);
    if (b3 != 0 || w3 != 0 || h3 != 0 || st3 != GL_FRAMEBUFFER_INCOMPLETE_ATT || stale_contents != nil) {
        LOG("FAIL glkview collapse phase");
        return 40;
    }

    glDeleteRenderbuffers(1, &rbo2);
    glDeleteFramebuffers(1, &fbo2);
    if (glGetError() != GL_NO_ERROR) {
        LOG("FAIL glkview cleanup GL error");
        return 41;
    }
    LOG("glkview_lifecycle=ok (0x0->96x64->64x48->0x0)");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *sock = getenv("IOSWINE_GLES_HELPER_SOCK");
        int has_helper = (sock && sock[0] == '/') ? 1 : 0;
        int want_triangle = has_helper;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--triangle") == 0) want_triangle = 1;
        }

        LOG("initWithAPI:2 begin (helper=%d triangle=%d)", has_helper, want_triangle);
        EAGLContext *ctx = [[EAGLContext alloc] initWithAPI:2];
        if (!ctx) {
            LOG("FAIL initWithAPI:2 returned nil");
            return 10;
        }
        if ([ctx API] != 2 || ![ctx sharegroup]) {
            LOG("FAIL API=%lu sharegroup=%p", [ctx API], (__bridge void *)[ctx sharegroup]);
            return 11;
        }
        LOG("context=ok api=%lu sharegroup=%p", [ctx API], (__bridge void *)[ctx sharegroup]);

        if (![EAGLContext setCurrentContext:ctx] || [EAGLContext currentContext] != ctx) {
            LOG("FAIL setCurrentContext");
            return 12;
        }
        LOG("setCurrentContext=ok");

        const char *ver = (const char *)glGetString(GL_VERSION);
        const char *glsl = (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION);
        const char *vendor = (const char *)glGetString(GL_VENDOR);
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        const char *exts = (const char *)glGetString(GL_EXTENSIONS);
        LOG("GL_VERSION=%s", ver ? ver : "(null)");
        LOG("GL_SHADING_LANGUAGE_VERSION=%s", glsl ? glsl : "(null)");
        LOG("GL_VENDOR=%s GL_RENDERER=%s", vendor ? vendor : "(null)", renderer ? renderer : "(null)");
        LOG("GL_EXTENSIONS=%s", exts ? exts : "(null)");
        if (!ver || strcmp(ver, "OpenGL ES 2.0 IOSwine") != 0 ||
            !glsl || strncmp(glsl, "OpenGL ES GLSL ES 1.00", 22) != 0) {
            LOG("FAIL unexpected GL strings");
            return 13;
        }

        glViewport(0, 0, 64, 64);
        glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        GLenum err = glGetError();
        GLint vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_VIEWPORT, vp);
        LOG("clear=ok err=0x%x viewport=%d,%d,%d,%d", err, vp[0], vp[1], vp[2], vp[3]);
        if (err != GL_NO_ERROR || vp[0] != 0 || vp[1] != 0 || vp[2] != 64 || vp[3] != 64) {
            LOG("FAIL clear/viewport check");
            return 14;
        }

        CAEAGLLayer *layer = [[CAEAGLLayer alloc] init];
        if (!layer) {
            LOG("FAIL CAEAGLLayer alloc/init returned nil");
            return 15;
        }
        [layer setBounds:(ProbeRect){{0.0, 0.0}, {64.0, 64.0}}];
        [layer setContentsScale:1.0];

        GLuint fbo = 0, rbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenRenderbuffers(1, &rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        if (!fbo || !rbo) {
            LOG("FAIL gen fbo=%u rbo=%u", fbo, rbo);
            return 15;
        }

        signed char bound = [ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:layer];
        LOG("CAEAGLLayer renderbufferStorage=%d fbo=%u rbo=%u", (int)bound, fbo, rbo);
        if (!bound) {
            LOG("FAIL renderbufferStorage:fromDrawable:");
            return 15;
        }

        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        GLint fbo_bound = 0, rbw = 0, rbh = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo_bound);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &rbw);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &rbh);
        LOG("fbo_status=0x%x fbo_binding=%d rb=%dx%d", status, fbo_bound, rbw, rbh);
        if (status != GL_FRAMEBUFFER_COMPLETE || (GLuint)fbo_bound != fbo) {
            LOG("FAIL framebuffer status/binding");
            return 16;
        }
        if (has_helper && (rbw != 64 || rbh != 64)) {
            LOG("FAIL renderbuffer dimensions %dx%d != 64x64", rbw, rbh);
            return 16;
        }

        if (want_triangle) {
            int trc = run_triangle_pass(ctx, layer, has_helper);
            if (trc != 0) return trc;
        } else {
            glClear(GL_COLOR_BUFFER_BIT);
            glFlush();
            glFinish();
            signed char presented = [ctx presentRenderbuffer:GL_RENDERBUFFER];
            err = glGetError();
            LOG("presentRenderbuffer=%d err=0x%x", (int)presented, err);
            if (!presented || err != GL_NO_ERROR) {
                LOG("FAIL presentRenderbuffer");
                return 17;
            }
        }

        (void)[ctx renderbufferStorage:GL_RENDERBUFFER fromDrawable:nil];
        glDeleteRenderbuffers(1, &rbo);
        glDeleteFramebuffers(1, &fbo);

        if (has_helper) {
            int lrc = run_glkview_lifecycle_pass(ctx);
            if (lrc != 0) return lrc;
        }

        [EAGLContext setCurrentContext:nil];
        LOG("PASS");
    }
    return 0;
}
