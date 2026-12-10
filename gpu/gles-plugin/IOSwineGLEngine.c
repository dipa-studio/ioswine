/*
 * MIT License
 *
 * IOSwineGLEngine entry points for 23G90 OpenGLES.framework (20 gli*
 * functions) and libGFXShared.dylib (131 gld* driver plugin functions),
 * wired over IWG1 (IOSWINE_GLES_HELPER_SOCK) to gpu/gles-helper while
 * preserving 100% Step 0 stub behavior when IOSWINE_GLES_HELPER_SOCK is unset.
 */
#include "gles_abi.h"
#include "gles_client.h"

#ifdef IOSWINE_GLES_HOST_TEST
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
typedef pthread_mutex_t gles_view_lock_t;
#define GLES_VIEW_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static inline void gles_view_lock(gles_view_lock_t *l) { pthread_mutex_lock(l); }
static inline void gles_view_unlock(gles_view_lock_t *l) { pthread_mutex_unlock(l); }
#else
extern void *calloc(size_t nmemb, size_t size);
extern void  free(void *ptr);
extern void *memset(void *s, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
extern int pthread_main_np(void);
extern struct dispatch_queue_s _dispatch_main_q;
extern void dispatch_async_f(struct dispatch_queue_s *, void *, void (*)(void *));
typedef struct {
    uint32_t _os_unfair_lock_opaque;
} gles_view_lock_t;
extern void os_unfair_lock_lock(gles_view_lock_t *lock);
extern void os_unfair_lock_unlock(gles_view_lock_t *lock);
#define GLES_VIEW_LOCK_INIT { 0u }
static inline void gles_view_lock(gles_view_lock_t *l) { os_unfair_lock_lock(l); }
static inline void gles_view_unlock(gles_view_lock_t *l) { os_unfair_lock_unlock(l); }

/* CoreFoundation / IOSurface / ObjC runtime imports (verified on 23G90). */
typedef const void *CFTypeRef;
typedef struct __IOSurface *IOSurfaceRef;
extern CFTypeRef CFRetain(CFTypeRef cf);
extern void      CFRelease(CFTypeRef cf);
extern const void *kCFAllocatorDefault;
extern const void *kCFTypeDictionaryKeyCallBacks;
extern const void *kCFTypeDictionaryValueCallBacks;
extern void *CFNumberCreate(const void *alloc, long type, const void *value_ptr);
extern void *CFDictionaryCreate(const void *alloc, const void **keys, const void **values,
                                long count, const void *key_cbs, const void *val_cbs);

extern const void *kIOSurfaceWidth;
extern const void *kIOSurfaceHeight;
extern const void *kIOSurfaceBytesPerElement;
extern const void *kIOSurfaceBytesPerRow;
extern const void *kIOSurfacePixelFormat;
extern IOSurfaceRef IOSurfaceCreate(void *properties);
extern IOSurfaceRef IOSurfaceLookup(uint32_t csid);
extern int          IOSurfaceLock(IOSurfaceRef surface, uint32_t options, uint32_t *seed);
extern int          IOSurfaceUnlock(IOSurfaceRef surface, uint32_t options, uint32_t *seed);
extern size_t       IOSurfaceGetWidth(IOSurfaceRef surface);
extern size_t       IOSurfaceGetHeight(IOSurfaceRef surface);
extern size_t       IOSurfaceGetBytesPerRow(IOSurfaceRef surface);
extern void        *IOSurfaceGetBaseAddress(IOSurfaceRef surface);
extern size_t       IOSurfaceGetPlaneCount(IOSurfaceRef surface);
extern size_t       IOSurfaceGetWidthOfPlane(IOSurfaceRef surface, size_t planeIndex);
extern size_t       IOSurfaceGetHeightOfPlane(IOSurfaceRef surface, size_t planeIndex);
extern size_t       IOSurfaceGetBytesPerRowOfPlane(IOSurfaceRef surface, size_t planeIndex);
extern void        *IOSurfaceGetBaseAddressOfPlane(IOSurfaceRef surface, size_t planeIndex);

extern void *sel_registerName(const char *str);
extern void *objc_getClass(const char *name);
extern void  objc_msgSend(void);
extern void *objc_retain(void *obj);
extern void  objc_release(void *obj);

typedef struct {
    double x, y;
    double w, h;
} GLESRect;

/* Documented EAGLNativeWindowObject vtable header (+0..+55). Function slots are
 * IA/0 PAC-signed by arm64e QuartzCore. */
typedef struct CAEAGLNativeWindow {
    uint32_t version;       /* +0: 5 on 23G90 */
    uint32_t reserved0;
    void    *attach;        /* +8:  int (*)(void *win, uint32_t pixel_fmt, void *callbacks) */
    void    *detach;        /* +16: void (*)(void *win) */
    void    *begin;         /* +24: IOSurfaceRef (*)(void *win) */
    void    *swap;          /* +32: int (*)(void *win, uint32_t flags, double time) */
    void    *collect;       /* +40 */
    void    *get_transform; /* +48 */
} CAEAGLNativeWindow;

/* Private tail verified ONLY for 23G90 QuartzCore ABI version 5 (allocated by
 * -[CAEAGLLayer nativeWindow] at 0x1841334e0, size 0x108 bytes). Never access
 * for any other ABI version. */
#define CAEAGL_NATIVE_WINDOW_VER_23G90 5u
typedef struct CAEAGLNativeWindowV5 {
    CAEAGLNativeWindow base;
    uint8_t  opaque0[96];   /* +56..+151 */
    void    *layer;         /* +152: CAEAGLLayer * */
    uint8_t  opaque1[48];   /* +160..+207 */
    uint32_t win_width;     /* +208: pixel width computed by attach() */
    uint32_t win_height;    /* +212: pixel height computed by attach() */
} CAEAGLNativeWindowV5;

_Static_assert(offsetof(CAEAGLNativeWindow, attach) == 8, "CAEAGLNativeWindow.attach offset");
_Static_assert(offsetof(CAEAGLNativeWindow, detach) == 16, "CAEAGLNativeWindow.detach offset");
_Static_assert(offsetof(CAEAGLNativeWindow, begin) == 24, "CAEAGLNativeWindow.begin offset");
_Static_assert(offsetof(CAEAGLNativeWindowV5, layer) == 152, "CAEAGLNativeWindowV5.layer offset");
_Static_assert(offsetof(CAEAGLNativeWindowV5, win_width) == 208, "CAEAGLNativeWindowV5.win_width offset");
_Static_assert(offsetof(CAEAGLNativeWindowV5, win_height) == 212, "CAEAGLNativeWindowV5.win_height offset");

static void *gles_strip_pac(void *ptr) {
    if (!ptr) return NULL;
#if defined(__aarch64__)
    register uint64_t x0 __asm__("x0") = (uint64_t)(uintptr_t)ptr;
    __asm__ volatile(".inst 0xdac143e0\n" : "+r"(x0)); /* xpaci x0 */
    return (void *)(uintptr_t)x0;
#else
    return ptr;
#endif
}

static void gles_layer_set_contents(void *layer, void *contents) {
    if (!layer) return;
    void *sel = sel_registerName("setContents:");
    ((void (*)(void *, void *, void *))objc_msgSend)(layer, sel, contents);
}

static void *gles_layer_get_contents(void *layer) {
    if (!layer) return NULL;
    void *sel = sel_registerName("contents");
    return ((void *(*)(void *, void *))objc_msgSend)(layer, sel);
}

static IOSurfaceRef gles_create_bgra_iosurface(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return NULL;
    int32_t w = (int32_t)width;
    int32_t h = (int32_t)height;
    int32_t bpe = 4;
    int32_t bpr = (int32_t)(((uint64_t)width * 4u + 63u) & ~63u);
    int32_t fmt = 0x42475241; /* 'BGRA' */

    /* kCFNumberSInt32Type = 3 */
    void *nw   = CFNumberCreate(kCFAllocatorDefault, 3, &w);
    void *nh   = CFNumberCreate(kCFAllocatorDefault, 3, &h);
    void *nbpe = CFNumberCreate(kCFAllocatorDefault, 3, &bpe);
    void *nbpr = CFNumberCreate(kCFAllocatorDefault, 3, &bpr);
    void *nfmt = CFNumberCreate(kCFAllocatorDefault, 3, &fmt);
    IOSurfaceRef surf = NULL;
    if (nw && nh && nbpe && nbpr && nfmt) {
        const void *keys[5] = {
            kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
            kIOSurfaceBytesPerRow, kIOSurfacePixelFormat,
        };
        const void *vals[5] = { nw, nh, nbpe, nbpr, nfmt };
        void *dict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 5,
                                        &kCFTypeDictionaryKeyCallBacks,
                                        &kCFTypeDictionaryValueCallBacks);
        if (dict) {
            surf = IOSurfaceCreate(dict);
            CFRelease(dict);
        }
    }
    if (nw) CFRelease(nw);
    if (nh) CFRelease(nh);
    if (nbpe) CFRelease(nbpe);
    if (nbpr) CFRelease(nbpr);
    if (nfmt) CFRelease(nfmt);
    return surf;
}
#endif

/* libGFXShared.dylib imports (23G90 ABI). */
extern void gfxInitializeLibrary(const uint32_t *services, const uint8_t *flags, uint32_t count,
                                 void *cb_alloc, void *cb_free, void *mem_func, uint32_t os_flags);
extern void gfxReleaseLibrary(void);

#define GLI_EXPORT __attribute__((visibility("default")))

enum {
    IOSWINE_CGL_NO_ERROR    = 0,
    IOSWINE_CGL_BAD_CONTEXT = 10009,
    IOSWINE_CGL_BAD_ADDRESS = 10014,
    IOSWINE_CGL_BAD_MEM     = 10015,
};

enum {
    IOSWINE_GLI_PARAM_MULTI_THREADED = 313,
    IOSWINE_GLI_PARAM_CLIENT_MODE    = 701,
};

typedef struct IOSwineGLDDevice {
    uint32_t magic;
    uint32_t display_mask;
} IOSwineGLDDevice;

typedef struct IOSwineGLDShareGroup {
    uint32_t magic;
    uint32_t version;
    uint32_t primary_helper_ctx_id;
    uint32_t member_ctx_ids[32];
    uint32_t member_count;
} IOSwineGLDShareGroup;

static void sg_add_member(IOSwineGLDShareGroup *sg, uint32_t ctx_id) {
    if (!sg || sg->magic != IOSWINE_GL_CTX_MAGIC || ctx_id == 0) return;
    for (uint32_t i = 0; i < sg->member_count; i++) {
        if (sg->member_ctx_ids[i] == ctx_id) return;
    }
    if (sg->member_count < 32u) {
        sg->member_ctx_ids[sg->member_count++] = ctx_id;
    }
    if (sg->primary_helper_ctx_id == 0) {
        sg->primary_helper_ctx_id = ctx_id;
    }
}

static void sg_remove_member(IOSwineGLDShareGroup *sg, uint32_t ctx_id) {
    if (!sg || sg->magic != IOSWINE_GL_CTX_MAGIC || ctx_id == 0) return;
    for (uint32_t i = 0; i < sg->member_count; i++) {
        if (sg->member_ctx_ids[i] == ctx_id) {
            sg->member_ctx_ids[i] = sg->member_ctx_ids[sg->member_count - 1u];
            sg->member_ctx_ids[sg->member_count - 1u] = 0;
            sg->member_count--;
            break;
        }
    }
    if (sg->primary_helper_ctx_id == ctx_id) {
        sg->primary_helper_ctx_id = sg->member_count ? sg->member_ctx_ids[0] : 0u;
    }
}

#ifdef IOSWINE_GLES_HOST_TEST
typedef struct HostIosurfEntry {
    uint32_t id;
    IOSwineHostSurface *surf;
} HostIosurfEntry;
static HostIosurfEntry g_host_iosurfs[16];
void ioswine_gles_host_register_iosurface(uint32_t id, IOSwineHostSurface *surf) {
    for (size_t i = 0; i < 16; i++) {
        if (g_host_iosurfs[i].id == id || (!surf && g_host_iosurfs[i].id == id)) {
            g_host_iosurfs[i].id = surf ? id : 0;
            g_host_iosurfs[i].surf = surf;
            return;
        }
    }
    if (!surf) return;
    for (size_t i = 0; i < 16; i++) {
        if (g_host_iosurfs[i].id == 0) {
            g_host_iosurfs[i].id = id;
            g_host_iosurfs[i].surf = surf;
            return;
        }
    }
}
static IOSwineHostSurface *host_lookup_iosurface(uint32_t id) {
    if (!id) return NULL;
    for (size_t i = 0; i < 16; i++) {
        if (g_host_iosurfs[i].id == id) return g_host_iosurfs[i].surf;
    }
    return NULL;
}
#endif

static IOSwineGLDDevice g_gld_device = {
    .magic = IOSWINE_GL_CTX_MAGIC,
    .display_mask = 1u,
};

/* Serializes drawable bind/unbind/present across UIKit main thread and render threads
 * (strict lock order: g_view_lock -> gles_client internal lock). */
static gles_view_lock_t g_view_lock = GLES_VIEW_LOCK_INIT;

/* A repeating video write changes the seed, not the contents pointer. Notify
 * QuartzCore on its main run loop, without a synchronous dispatch from mpv's
 * render queue. A delayed notice must not republish a resized/detached view.
 * This lock never spans the socket RPC or an IOSurface pixel copy. */
static gles_view_lock_t g_layer_update_lock = GLES_VIEW_LOCK_INIT;

typedef struct IOSwineLayerUpdate {
    IOSwineGLContext *ctx;
    void *layer, *surface;
} IOSwineLayerUpdate;

/* Compare/replace contents atomically with respect to drawable detach. Do not
 * hold the notification mutex while sending messages into QuartzCore. */
#ifdef IOSWINE_GLES_HOST_TEST
static gles_view_lock_t g_mock_transaction = GLES_VIEW_LOCK_INIT;
static void layer_lock(void) { gles_view_lock(&g_mock_transaction); }
static void layer_unlock(void) { gles_view_unlock(&g_mock_transaction); }
#else
static void layer_transaction(const char *selector) {
    ((void (*)(void *, void *))objc_msgSend)(objc_getClass("CATransaction"), sel_registerName(selector));
}
static void layer_lock(void) { layer_transaction("lock"); }
static void layer_unlock(void) { layer_transaction("unlock"); }
#endif

static void publish_layer_change(void *layer, void *surface) {
#ifdef IOSWINE_GLES_HOST_TEST
    (void)layer;
    IOSwineHostSurface *hs = surface;
    hs->contents_changes++;
#else
    if (gles_layer_get_contents(layer) == surface) {
        /* 23G90 -[CALayer setContentsChanged] (0x183f800ac) marks the
         * contents property in the current transaction without invoking draw. */
        ((void (*)(void *, void *))objc_msgSend)(layer, sel_registerName("setContentsChanged"));
    } else {
        gles_layer_set_contents(layer, surface);
    }
#endif
}

static void finish_layer_update(void *arg) {
    IOSwineLayerUpdate *update = arg;
    layer_lock();
    gles_view_lock(&g_layer_update_lock);
    int active = update->ctx != NULL;
    if (active) update->ctx->pending_layer_update = NULL;
    gles_view_unlock(&g_layer_update_lock);
    if (active) publish_layer_change(update->layer, update->surface);
    layer_unlock();
#ifndef IOSWINE_GLES_HOST_TEST
    objc_release(update->layer);
    CFRelease(update->surface);
#endif
    free(update);
}

static int notify_layer(IOSwineGLContext *ctx) {
#ifdef IOSWINE_GLES_HOST_TEST
    IOSwineHostSurface *hs = ctx->bound_surface;
    int on_main = !hs->queue_update;
#else
    if (!ctx->bound_layer) return 1;
    int on_main = pthread_main_np();
#endif
    if (on_main) {
        publish_layer_change(ctx->bound_layer, ctx->bound_surface);
        return 1;
    }
    gles_view_lock(&g_layer_update_lock);
    if (ctx->pending_layer_update) {
        gles_view_unlock(&g_layer_update_lock);
        return 1;
    }
    IOSwineLayerUpdate *update = calloc(1, sizeof(*update));
    if (!update) {
        gles_view_unlock(&g_layer_update_lock);
        return 0;
    }
    update->ctx = ctx;
    ctx->pending_layer_update = update;
    gles_view_unlock(&g_layer_update_lock);
#ifdef IOSWINE_GLES_HOST_TEST
    update->surface = hs;
    hs->queue_update(update, finish_layer_update);
#else
    update->layer = objc_retain(ctx->bound_layer);
    update->surface = (void *)CFRetain(ctx->bound_surface);
    /* 23G90 __dispatch_client_callout invokes the callback with BLRAAZ. */
    dispatch_async_f(&_dispatch_main_q, update,
                     (void (*)(void *))ioswine_gles_sign_function((ioswine_gli_fn_t)finish_layer_update));
#endif
    return 1;
}

static int supported_view_rbo_format(uint32_t internal_format) {
    switch (internal_format) {
    case GL_RGBA8_OES:
    case GL_RGB8_OES:
    case GL_RGB565:
    case GL_RGBA4:
    case GL_RGB5_A1:
    case GL_SRGB8_ALPHA8:
        return 1;
    default:
        return 0;
    }
}

static size_t eng_append_str(char *dst, size_t cap, size_t pos, const char *s) {
    if (!s) s = "(null)";
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    if (cap > 0) dst[pos] = '\0';
    return pos;
}

static size_t eng_append_u32(char *dst, size_t cap, size_t pos, uint32_t v) {
    char tmp[12];
    size_t n = 0;
    if (!v) return eng_append_str(dst, cap, pos, "0");
    while (v && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (cap > 0) dst[pos] = '\0';
    return pos;
}

static size_t eng_append_hex(char *dst, size_t cap, size_t pos, uint32_t v) {
    static const char hex[] = "0123456789abcdef";
    char tmp[10];
    size_t n = 0;
    pos = eng_append_str(dst, cap, pos, "0x");
    if (!v) return eng_append_str(dst, cap, pos, "0");
    while (v && n < sizeof(tmp)) {
        tmp[n++] = hex[v & 0xfu];
        v >>= 4;
    }
    while (n && pos + 1 < cap) dst[pos++] = tmp[--n];
    if (cap > 0) dst[pos] = '\0';
    return pos;
}

static void log_bind_fail(const char *reason, uint32_t rbo, uint32_t fmt, uint32_t win_ver,
                          uint32_t win_w, uint32_t win_h, uint32_t bw, uint32_t bh,
                          uint32_t scale_x100) {
    char buf[280];
    size_t pos = 0;
    pos = eng_append_str(buf, sizeof(buf), pos, "gliBindViewES FAIL reason=");
    pos = eng_append_str(buf, sizeof(buf), pos, reason);
    pos = eng_append_str(buf, sizeof(buf), pos, " rbo=");
    pos = eng_append_hex(buf, sizeof(buf), pos, rbo);
    pos = eng_append_str(buf, sizeof(buf), pos, " fmt=");
    pos = eng_append_hex(buf, sizeof(buf), pos, fmt);
    pos = eng_append_str(buf, sizeof(buf), pos, " win_ver=");
    pos = eng_append_u32(buf, sizeof(buf), pos, win_ver);
    pos = eng_append_str(buf, sizeof(buf), pos, " win_px=");
    pos = eng_append_u32(buf, sizeof(buf), pos, win_w);
    pos = eng_append_str(buf, sizeof(buf), pos, "x");
    pos = eng_append_u32(buf, sizeof(buf), pos, win_h);
    pos = eng_append_str(buf, sizeof(buf), pos, " bounds=");
    pos = eng_append_u32(buf, sizeof(buf), pos, bw);
    pos = eng_append_str(buf, sizeof(buf), pos, "x");
    pos = eng_append_u32(buf, sizeof(buf), pos, bh);
    pos = eng_append_str(buf, sizeof(buf), pos, " scale_x100=");
    pos = eng_append_u32(buf, sizeof(buf), pos, scale_x100);
    ioswine_gles_diag_log(buf);
}

static void log_bind_ok(uint32_t w, uint32_t h, uint32_t rbo, uint32_t fbo,
                        uint32_t fmt, const char *src) {
    if (!ioswine_gles_trace_enabled()) return;
    char buf[240];
    size_t pos = 0;
    pos = eng_append_str(buf, sizeof(buf), pos, "gliBindViewES OK ");
    pos = eng_append_u32(buf, sizeof(buf), pos, w);
    pos = eng_append_str(buf, sizeof(buf), pos, "x");
    pos = eng_append_u32(buf, sizeof(buf), pos, h);
    pos = eng_append_str(buf, sizeof(buf), pos, " rbo=");
    pos = eng_append_hex(buf, sizeof(buf), pos, rbo);
    pos = eng_append_str(buf, sizeof(buf), pos, " fbo=");
    pos = eng_append_hex(buf, sizeof(buf), pos, fbo);
    pos = eng_append_str(buf, sizeof(buf), pos, " fmt=");
    pos = eng_append_hex(buf, sizeof(buf), pos, fmt);
    pos = eng_append_str(buf, sizeof(buf), pos, " src=");
    pos = eng_append_str(buf, sizeof(buf), pos, src);
    ioswine_gles_diag_log(buf);
}

static void log_present_fail(const char *reason, uint32_t fbo, uint32_t w, uint32_t h) {
    char buf[220];
    size_t pos = 0;
    pos = eng_append_str(buf, sizeof(buf), pos, "gliPresentViewES FAIL reason=");
    pos = eng_append_str(buf, sizeof(buf), pos, reason);
    pos = eng_append_str(buf, sizeof(buf), pos, " fbo=");
    pos = eng_append_hex(buf, sizeof(buf), pos, fbo);
    pos = eng_append_str(buf, sizeof(buf), pos, " size=");
    pos = eng_append_u32(buf, sizeof(buf), pos, w);
    pos = eng_append_str(buf, sizeof(buf), pos, "x");
    pos = eng_append_u32(buf, sizeof(buf), pos, h);
    ioswine_gles_diag_log(buf);
}

static void unbind_view_es(IOSwineGLContext *ctx, int clear_rbo_storage) {
    if (!ctx) return;
    gles_view_lock(&g_layer_update_lock);
    if (ctx->pending_layer_update) {
        ctx->pending_layer_update->ctx = NULL;
        ctx->pending_layer_update = NULL;
    }
    gles_view_unlock(&g_layer_update_lock);
#ifndef IOSWINE_GLES_HOST_TEST
    if (ctx->bound_layer && ctx->bound_surface) {
        layer_lock();
        if (gles_layer_get_contents(ctx->bound_layer) == ctx->bound_surface)
            gles_layer_set_contents(ctx->bound_layer, NULL);
        layer_unlock();
    }
    if (ctx->bound_surface) {
        CFRelease((CFTypeRef)ctx->bound_surface);
        ctx->bound_surface = NULL;
    }
    if (ctx->native_attached && ctx->bound_window) {
        CAEAGLNativeWindow *win = (CAEAGLNativeWindow *)ctx->bound_window;
        if (win->detach) {
            void (*detach_fn)(void *) = (void (*)(void *))gles_strip_pac(win->detach);
            detach_fn(win);
        }
        ctx->native_attached = 0;
    }
#else
    if (ctx->bound_surface) {
        IOSwineHostSurface *hs = (IOSwineHostSurface *)ctx->bound_surface;
        if (hs->magic == IOSWINE_HOST_SURFACE_MAGIC) {
            layer_lock();
            hs->published = 0;
            hs->unbind_count++;
            layer_unlock();
        }
        ctx->bound_surface = NULL;
    }
    ctx->native_attached = 0;
#endif
    ctx->bound_layer = NULL;
    ctx->bound_window = NULL;
    ctx->view_rbo = 0;
    ctx->view_fbo = 0;

    if (ctx->remote) {
        ctx->rb_width = 0;
        ctx->rb_height = 0;
        /* Match 23G90 Apple GLEngine _gliBindViewES(ctx, NULL): deallocate bound RBO
         * storage to 0x0 so glGetRenderbufferParameteriv / glCheckFramebufferStatus
         * accurately reflect an unbound or zero-size drawable instead of stale size. */
        if (clear_rbo_storage && ctx->bound_rbo != 0) {
            IwgRboStorageReq zreq = {
                .target         = GL_RENDERBUFFER,
                .internalformat = GL_RGBA8_OES,
                .width          = 0,
                .height         = 0,
            };
            (void)ioswine_gles_client_enqueue(ctx, IWG_OP_RENDERBUFFER_STORAGE,
                                              &zreq, sizeof(zreq));
        }
    }
}

static int create_context_impl(GLIContext *out_ctx, const GLIPixelFormat *pf,
                               void *shared_state, uint32_t explicit_share_id,
                               GLIFunctionDispatch *front_disp,
                               GLIFunctionDispatch *back_disp, uint32_t flags) {
    (void)pf;
    if (!out_ctx) return IOSWINE_CGL_BAD_ADDRESS;
    *out_ctx = NULL;
    IOSwineGLContext *ctx = (IOSwineGLContext *)calloc(1, sizeof(*ctx));
    if (!ctx) return IOSWINE_CGL_BAD_MEM;
    ioswine_gles_init_context(ctx, flags, shared_state);

    if (ioswine_gles_helper_sock_path() != NULL) {
        uint32_t share_id = explicit_share_id;
        IOSwineGLDShareGroup *sg = (IOSwineGLDShareGroup *)shared_state;
        if (share_id == 0 && sg && sg->magic == IOSWINE_GL_CTX_MAGIC) {
            share_id = sg->primary_helper_ctx_id;
        }
        if (ioswine_gles_client_create_context(ctx, share_id) != 0) {
            ctx->magic = 0;
            free(ctx);
            return IOSWINE_CGL_BAD_CONTEXT;
        }
        if (sg && sg->magic == IOSWINE_GL_CTX_MAGIC) {
            sg_add_member(sg, ctx->helper_ctx_id);
        }
    }

    if (front_disp) ioswine_gles_populate_dispatch(front_disp);
    if (back_disp) ioswine_gles_populate_dispatch(back_disp);
    *out_ctx = ctx;
    return IOSWINE_CGL_NO_ERROR;
}

/* ================================================================== */
/* 20 gli* entry points resolved by 23G90 OpenGLES.framework          */
/* ================================================================== */

GLI_EXPORT void gliInitializeLibrary(const uint32_t *services, const uint8_t *flags, uint32_t count,
                                     void *mem_func, uint32_t os_flags) {
    ioswine_gles_trace_log("gliInitializeLibrary");
    gfxInitializeLibrary(services, flags, count, NULL, NULL, mem_func, os_flags);
}

GLI_EXPORT void gliTerminateLibrary(void) {
    ioswine_gles_trace_log("gliTerminateLibrary");
    ioswine_gles_client_terminate();
    gfxReleaseLibrary();
}

/* 23G90 _eagl_init checks `cbz w0, fail` -> non-zero (1) indicates success. */
GLI_EXPORT int gliGetVersion(int *major, int *minor, int *features) {
    ioswine_gles_trace_log("gliGetVersion");
    if (major) *major = 2;
    if (minor) *minor = 3;
    if (features) *features = 0x20000;
    return 1;
}

GLI_EXPORT int gliChoosePixelFormat(GLIPixelFormat **out_pf, const int *attribs) {
    (void)attribs;
    ioswine_gles_trace_log("gliChoosePixelFormat");
    if (!out_pf) return IOSWINE_CGL_BAD_ADDRESS;
    *out_pf = NULL;
    GLIPixelFormat *pf = (GLIPixelFormat *)calloc(1, sizeof(*pf));
    if (!pf) return IOSWINE_CGL_BAD_MEM;
    pf->next = NULL;
    pf->renderer_id = IOSWINE_GLD_RENDERER_ID;
    pf->os_support = IOSWINE_GLI_OS_SUPPORT_ES3;
    *out_pf = pf;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliDestroyPixelFormat(GLIPixelFormat *pf) {
    ioswine_gles_trace_log("gliDestroyPixelFormat");
    if (!pf) return IOSWINE_CGL_BAD_ADDRESS;
    while (pf) {
        GLIPixelFormat *next = pf->next;
        free(pf);
        pf = next;
    }
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliQueryRendererInfo(GLIRendererInfo **out_info, uint32_t display_mask) {
    (void)display_mask;
    ioswine_gles_trace_log("gliQueryRendererInfo");
    if (!out_info) return IOSWINE_CGL_BAD_ADDRESS;
    *out_info = NULL;
    GLIRendererInfo *info = (GLIRendererInfo *)calloc(1, sizeof(*info));
    if (!info) return IOSWINE_CGL_BAD_MEM;
    info->next = NULL;
    info->renderer_id = IOSWINE_GLD_RENDERER_ID;
    info->os_support = IOSWINE_GLI_OS_SUPPORT_ES3;
    *out_info = info;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliDestroyRendererInfo(GLIRendererInfo *info) {
    ioswine_gles_trace_log("gliDestroyRendererInfo");
    if (!info) return IOSWINE_CGL_BAD_ADDRESS;
    free(info);
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliCreateContextWithShared(GLIContext *out_ctx, const GLIPixelFormat *pf,
                                          void *shared_state, GLIFunctionDispatch *front_disp,
                                          GLIFunctionDispatch *back_disp, uint32_t flags) {
    ioswine_gles_trace_log("gliCreateContextWithShared");
    return create_context_impl(out_ctx, pf, shared_state, 0u, front_disp, back_disp, flags);
}

GLI_EXPORT int gliCreateContext(GLIContext *out_ctx, const GLIPixelFormat *pf,
                                GLIContext share_ctx, GLIFunctionDispatch *front_disp,
                                GLIFunctionDispatch *back_disp, uint32_t flags) {
    ioswine_gles_trace_log("gliCreateContext");
    void *shared_state = NULL;
    uint32_t explicit_share_id = 0u;
    if (share_ctx) {
        if (share_ctx->magic != IOSWINE_GL_CTX_MAGIC) return IOSWINE_CGL_BAD_CONTEXT;
        shared_state = share_ctx->shared_state;
        if (share_ctx->remote) explicit_share_id = share_ctx->helper_ctx_id;
    }
    return create_context_impl(out_ctx, pf, shared_state, explicit_share_id,
                               front_disp, back_disp, flags);
}

GLI_EXPORT int gliDestroyContext(GLIContext ctx) {
    ioswine_gles_trace_log("gliDestroyContext");
    if (!ctx) return IOSWINE_CGL_BAD_CONTEXT;
    if (ctx->magic != IOSWINE_GL_CTX_MAGIC) return IOSWINE_CGL_BAD_CONTEXT;
    gles_view_lock(&g_view_lock);
    unbind_view_es(ctx, 0);
    gles_view_unlock(&g_view_lock);
    if (ctx->shared_state) {
        IOSwineGLDShareGroup *sg = (IOSwineGLDShareGroup *)ctx->shared_state;
        sg_remove_member(sg, ctx->helper_ctx_id);
    }
    ioswine_gles_cleanup_mapped_bufs(ctx);
    if (ctx->remote) {
        ioswine_gles_client_destroy_context(ctx);
    }
    ctx->magic = 0;
    free(ctx);
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliAttachDrawableWithOptions(GLIContext ctx, int type, void *drawable,
                                            int virtual_screen, uint32_t options) {
    (void)type; (void)virtual_screen; (void)options;
    ioswine_gles_trace_log("gliAttachDrawableWithOptions");
    if (!ctx || ctx->magic != IOSWINE_GL_CTX_MAGIC) return IOSWINE_CGL_BAD_CONTEXT;
    ctx->bound_window = drawable;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliAttachDrawable(GLIContext ctx, int type, void *drawable, int virtual_screen) {
    return gliAttachDrawableWithOptions(ctx, type, drawable, virtual_screen, 0);
}

static uint32_t tex_iosurface_bpp(GLenum format, GLenum type) {
    uint32_t comps = 0;
    switch (format) {
    case GL_ALPHA:
    case GL_LUMINANCE:
    case GL_RED_EXT:          comps = 1; break;
    case GL_LUMINANCE_ALPHA:
    case GL_RG_EXT:           comps = 2; break;
    case GL_RGB:
    case GL_SRGB_EXT:         comps = 3; break;
    case GL_RGBA:
    case GL_BGRA_EXT:
    case GL_SRGB_ALPHA_EXT:   comps = 4; break;
    default:                  return 0;
    }
    switch (type) {
    case GL_UNSIGNED_BYTE:          return comps;
    case GL_UNSIGNED_SHORT_5_6_5:   return (format == GL_RGB) ? 2u : 0u;
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1: return (format == GL_RGBA) ? 2u : 0u;
    case GL_HALF_FLOAT_OES:
    case GL_HALF_FLOAT:             return comps * 2u;
    case GL_FLOAT:                  return comps * 4u;
    default:                        return 0;
    }
}

/* 23G90 -[EAGLContext texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:]
 * (0x240a8d358) invokes gliSetInteger(ctx, 0x38e, params) where params[0..7] =
 * { iosurface_id, target, internalFormat, width, height, format, type, plane }. */
static int handle_tex_image_iosurface(IOSwineGLContext *ctx, const int *params) {
    uint32_t surf_id        = (uint32_t)params[0];
    GLenum   target         = (GLenum)params[1];
    GLint    internalformat = (GLint)params[2];
    GLsizei  width          = (GLsizei)params[3];
    GLsizei  height         = (GLsizei)params[4];
    GLenum   format         = (GLenum)params[5];
    GLenum   type           = (GLenum)params[6];
    uint32_t plane          = (uint32_t)params[7];

    if (width <= 0 || height <= 0 || surf_id == 0) return IOSWINE_CGL_BAD_ADDRESS;
    uint32_t bpp = tex_iosurface_bpp(format, type);
    if (bpp == 0) return IOSWINE_CGL_BAD_ADDRESS;

    const uint8_t *src = NULL;
    size_t src_bpr = 0;
    size_t src_w = 0, src_h = 0;

#ifdef IOSWINE_GLES_HOST_TEST
    (void)plane;
    IOSwineHostSurface *hs = host_lookup_iosurface(surf_id);
    if (!hs || hs->magic != IOSWINE_HOST_SURFACE_MAGIC || !hs->pixels)
        return IOSWINE_CGL_BAD_ADDRESS;
    src = hs->pixels;
    src_bpr = hs->bytes_per_row;
    src_w = hs->width;
    src_h = hs->height;
#else
    IOSurfaceRef surf = IOSurfaceLookup(surf_id);
    if (!surf) return IOSWINE_CGL_BAD_ADDRESS;
    if (IOSurfaceLock(surf, 1u /* kIOSurfaceLockReadOnly */, NULL) != 0) {
        CFRelease((CFTypeRef)surf);
        return IOSWINE_CGL_BAD_ADDRESS;
    }
    size_t nplanes = IOSurfaceGetPlaneCount(surf);
    if (nplanes > 0) {
        if (plane >= nplanes) {
            IOSurfaceUnlock(surf, 1u, NULL);
            CFRelease((CFTypeRef)surf);
            return IOSWINE_CGL_BAD_ADDRESS;
        }
        src = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(surf, plane);
        src_bpr = IOSurfaceGetBytesPerRowOfPlane(surf, plane);
        src_w = IOSurfaceGetWidthOfPlane(surf, plane);
        src_h = IOSurfaceGetHeightOfPlane(surf, plane);
    } else {
        src = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
        src_bpr = IOSurfaceGetBytesPerRow(surf);
        src_w = IOSurfaceGetWidth(surf);
        src_h = IOSurfaceGetHeight(surf);
    }
#endif

    int rc = IOSWINE_CGL_NO_ERROR;
    size_t row_bytes = (size_t)width * (size_t)bpp;
    if (!src || (size_t)width > src_w || (size_t)height > src_h || src_bpr < row_bytes) {
        rc = IOSWINE_CGL_BAD_ADDRESS;
    } else {
        /* Pack tightly into a temporary buffer with unpack_alignment=1 semantics
         * so any IOSurface bytes-per-row padding is stripped cleanly. */
        size_t total = row_bytes * (size_t)height;
        uint8_t *packed = (uint8_t *)calloc(1, total ? total : 1u);
        if (!packed) {
            rc = IOSWINE_CGL_BAD_MEM;
        } else {
            for (GLsizei y = 0; y < height; y++) {
                memcpy(packed + (size_t)y * row_bytes, src + (size_t)y * src_bpr, row_bytes);
            }
            GLint saved_align = ctx->unpack_alignment;
            ctx->unpack_alignment = 1;
            if (ctx->remote) {
                IwgPixelStoreReq ps = { .pname = GL_UNPACK_ALIGNMENT, .param = 1 };
                (void)ioswine_gles_client_enqueue(ctx, IWG_OP_PIXEL_STOREI, &ps, sizeof(ps));
            }
            if (ioswine_gles_upload_tex_image_2d(ctx, target, 0, internalformat,
                                                 width, height, format, type, packed) != 0) {
                rc = IOSWINE_CGL_BAD_CONTEXT;
            }
            ctx->unpack_alignment = saved_align;
            if (ctx->remote) {
                IwgPixelStoreReq ps = { .pname = GL_UNPACK_ALIGNMENT, .param = saved_align };
                (void)ioswine_gles_client_enqueue(ctx, IWG_OP_PIXEL_STOREI, &ps, sizeof(ps));
            }
            free(packed);
        }
    }

#ifndef IOSWINE_GLES_HOST_TEST
    IOSurfaceUnlock(surf, 1u, NULL);
    CFRelease((CFTypeRef)surf);
#endif
    return rc;
}

GLI_EXPORT int gliSetInteger(GLIContext ctx, int pname, const int *params) {
    ioswine_gles_trace_log("gliSetInteger");
    if (!ctx || ctx->magic != IOSWINE_GL_CTX_MAGIC) return IOSWINE_CGL_BAD_CONTEXT;
    if (!params) return IOSWINE_CGL_BAD_ADDRESS;
    if (pname == IOSWINE_GLI_PARAM_MULTI_THREADED) {
        ctx->multi_threaded = (*params != 0) ? 1 : 0;
    } else if (pname == IOSWINE_GLI_PARAM_CLIENT_MODE) {
        (void)params;
    } else if (pname == IOSWINE_GLI_PARAM_TEX_IMAGE_IOSURFACE) {
        return handle_tex_image_iosurface(ctx, params);
    } else if (pname == IOSWINE_GLI_PARAM_TEX_IMAGE_INVERT) {
        (void)params;
    }
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliGetInteger(GLIContext ctx, int pname, int *params) {
    ioswine_gles_trace_log("gliGetInteger");
    if (!ctx || ctx->magic != IOSWINE_GL_CTX_MAGIC) return IOSWINE_CGL_BAD_CONTEXT;
    if (!params) return IOSWINE_CGL_BAD_ADDRESS;
    if (pname == IOSWINE_GLI_PARAM_MULTI_THREADED) {
        *params = ctx->multi_threaded;
    } else {
        *params = 0;
    }
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT void gliGetAttribute(GLIContext ctx, int attrib, void *value) {
    (void)attrib;
    ioswine_gles_trace_log("gliGetAttribute");
    if (!ctx || !value) return;
    *(void **)value = ctx->profiler_storage;
}

GLI_EXPORT void gliSetAttribute(GLIContext ctx, int attrib, const void *value) {
    (void)attrib;
    ioswine_gles_trace_log("gliSetAttribute");
    if (!ctx) return;
    ctx->profiler_storage = (void *)value;
}

GLI_EXPORT int gliCopyAttributes(GLIContext dst, GLIContext src, uint32_t mask) {
    (void)mask;
    ioswine_gles_trace_log("gliCopyAttributes");
    if (!dst || !src) return IOSWINE_CGL_BAD_CONTEXT;
    dst->clear_depth = src->clear_depth;
    dst->clear_stencil = src->clear_stencil;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gliGetMemoryAnnotationList(void *a, void *b, void *c) {
    (void)a; (void)b; (void)c;
    ioswine_gles_trace_log("gliGetMemoryAnnotationList");
    return IOSWINE_CGL_NO_ERROR;
}

/* 23G90 -[EAGLContext renderbufferStorage:fromDrawable:] checks `cbz w0, fail`:
 * non-zero (1) indicates success, 0 indicates failure. */
static int bind_view_es_locked(GLIContext ctx, void *native_window, int retained,
                               uint32_t internal_format) {
    (void)retained;
    if (!native_window) {
        unbind_view_es(ctx, 1);
        return 1;
    }

    unbind_view_es(ctx, 0);
    ctx->bound_window = native_window;
    uint32_t req_fmt = internal_format ? internal_format : IOSWINE_GL_RGBA8;
    ctx->rb_format = req_fmt;

    if (!ctx->remote) {
        return 1;
    }
    if (!supported_view_rbo_format(req_fmt)) {
        log_bind_fail("unsupported-color-format", ctx->bound_rbo, req_fmt, 0, 0, 0, 0, 0, 0);
        unbind_view_es(ctx, 1);
        return 0;
    }

    uint32_t width = 0;
    uint32_t height = 0;
    const char *src_tag = "host";
    uint32_t diag_ver = 0, diag_win_w = 0, diag_win_h = 0;
    uint32_t diag_bw = 0, diag_bh = 0, diag_scale_x100 = 100;

#ifndef IOSWINE_GLES_HOST_TEST
    CAEAGLNativeWindow *win = (CAEAGLNativeWindow *)native_window;
    diag_ver = win->version;
    if (win->version < 1u || win->version > 16u || !win->attach || !win->detach || !win->begin) {
        log_bind_fail("invalid-window", ctx->bound_rbo, req_fmt, diag_ver, 0, 0, 0, 0, 0);
        unbind_view_es(ctx, 1);
        return 0;
    }

    /* Private tail (layer +152, win_width +208, win_height +212) is verified ONLY for
     * 23G90 QuartzCore ABI version 5; never dereference past +55 for other ABI versions. */
    CAEAGLNativeWindowV5 *win_v5 =
        (win->version == CAEAGL_NATIVE_WINDOW_VER_23G90) ? (CAEAGLNativeWindowV5 *)win : NULL;
    void *layer = win_v5 ? win_v5->layer : NULL;
    double scale = 1.0;
    double bw = 0.0, bh = 0.0;
    if (layer) {
        void *sel_bounds = sel_registerName("bounds");
        void *sel_scale = sel_registerName("contentsScale");
        GLESRect bounds = ((GLESRect (*)(void *, void *))objc_msgSend)(layer, sel_bounds);
        scale = ((double (*)(void *, void *))objc_msgSend)(layer, sel_scale);
        if (!(scale > 0.0 && scale <= 16.0)) scale = 1.0;
        bw = (bounds.w > 0.0) ? bounds.w : 0.0;
        bh = (bounds.h > 0.0) ? bounds.h : 0.0;
        diag_bw = (bw <= 65535.0) ? (uint32_t)(bw + 0.5) : 65535u;
        diag_bh = (bh <= 65535.0) ? (uint32_t)(bh + 0.5) : 65535u;
        diag_scale_x100 = (uint32_t)(scale * 100.0 + 0.5);
    }

    int (*attach_fn)(void *, uint32_t, void *) =
        (int (*)(void *, uint32_t, void *))gles_strip_pac(win->attach);
    if (!attach_fn(win, 0x42475241u /* 'BGRA' */, NULL)) {
        if (win_v5) {
            diag_win_w = win_v5->win_width;
            diag_win_h = win_v5->win_height;
        }
        log_bind_fail("attach-failed", ctx->bound_rbo, req_fmt, diag_ver,
                      diag_win_w, diag_win_h, diag_bw, diag_bh, diag_scale_x100);
        unbind_view_es(ctx, 1);
        return 0;
    }
    ctx->native_attached = 1;
    ctx->bound_layer = layer;
    if (win_v5) {
        diag_win_w = win_v5->win_width;
        diag_win_h = win_v5->win_height;
    }

    /* Zero-size layer (e.g. GLKView bindDrawable during initWithFrame:CGRectZero before
     * AutoLayout/SwiftUI assigns bounds): defer cleanly without manufacturing a visible frame. */
    if (win_v5 && (diag_win_w == 0 || diag_win_h == 0)) {
        double dw = bw * scale;
        double dh = bh * scale;
        if (!(dw >= 1.0 && dh >= 1.0)) {
            log_bind_fail("zero-size", ctx->bound_rbo, req_fmt, diag_ver,
                          diag_win_w, diag_win_h, diag_bw, diag_bh, diag_scale_x100);
            unbind_view_es(ctx, 1);
            return 0;
        }
    }

    IOSurfaceRef (*begin_fn)(void *) = (IOSurfaceRef (*)(void *))gles_strip_pac(win->begin);
    IOSurfaceRef surf = begin_fn(win);
    if (surf) {
        CFRetain((CFTypeRef)surf);
        width = (uint32_t)IOSurfaceGetWidth(surf);
        height = (uint32_t)IOSurfaceGetHeight(surf);
        src_tag = "native";
    } else if (win_v5) {
        double dw = (diag_win_w > 0) ? (double)diag_win_w : (bw * scale);
        double dh = (diag_win_h > 0) ? (double)diag_win_h : (bh * scale);
        if (dw >= 1.0 && dh >= 1.0 && dw <= (double)IWG_MAX_SURFACE_DIM &&
            dh <= (double)IWG_MAX_SURFACE_DIM) {
            width = (uint32_t)(dw + 0.5);
            height = (uint32_t)(dh + 0.5);
            surf = gles_create_bgra_iosurface(width, height);
            src_tag = "fallback";
        }
    }

    if (width == 0 || height == 0) {
        if (surf) CFRelease((CFTypeRef)surf);
        log_bind_fail((!win_v5 && !surf) ? "begin-null" : "zero-size",
                      ctx->bound_rbo, req_fmt, diag_ver,
                      diag_win_w, diag_win_h, diag_bw, diag_bh, diag_scale_x100);
        unbind_view_es(ctx, 1);
        return 0;
    }
    if (width > ctx->helper_max_surf_dim || height > ctx->helper_max_surf_dim) {
        if (surf) CFRelease((CFTypeRef)surf);
        log_bind_fail("oversize", ctx->bound_rbo, req_fmt, diag_ver,
                      width, height, diag_bw, diag_bh, diag_scale_x100);
        unbind_view_es(ctx, 1);
        return 0;
    }
    if (!surf) {
        log_bind_fail("iosurface-null", ctx->bound_rbo, req_fmt, diag_ver,
                      width, height, diag_bw, diag_bh, diag_scale_x100);
        unbind_view_es(ctx, 1);
        return 0;
    }
    ctx->bound_surface = surf;
#else
    IOSwineHostSurface *hs = (IOSwineHostSurface *)native_window;
    if (hs->magic == IOSWINE_HOST_SURFACE_MAGIC) {
        diag_win_w = hs->width;
        diag_win_h = hs->height;
        diag_bw = hs->width;
        diag_bh = hs->height;
        if (hs->width == 0 || hs->height == 0) {
            log_bind_fail("zero-size", ctx->bound_rbo, req_fmt, 0,
                          diag_win_w, diag_win_h, diag_bw, diag_bh, diag_scale_x100);
            unbind_view_es(ctx, 1);
            return 0;
        }
        if (hs->width > ctx->helper_max_surf_dim || hs->height > ctx->helper_max_surf_dim) {
            log_bind_fail("oversize", ctx->bound_rbo, req_fmt, 0,
                          diag_win_w, diag_win_h, diag_bw, diag_bh, diag_scale_x100);
            unbind_view_es(ctx, 1);
            return 0;
        }
        if (!hs->pixels || hs->bytes_per_row < hs->width * 4u) {
            log_bind_fail("invalid-host-surface", ctx->bound_rbo, req_fmt, 0,
                          diag_win_w, diag_win_h, diag_bw, diag_bh, diag_scale_x100);
            unbind_view_es(ctx, 1);
            return 0;
        }
        width = hs->width;
        height = hs->height;
        ctx->bound_surface = hs;
        src_tag = "host";
    } else {
        width = 64u;
        height = 64u;
        ctx->bound_surface = NULL;
        src_tag = "host-default";
    }
#endif

    if (ioswine_gles_client_set_surface(ctx, width, height,
                                        IWG_SURF_DEPTH | IWG_SURF_STENCIL |
                                        IWG_SURF_KEEP_VIEWPORT) != 0) {
        log_bind_fail("set-surface-failed", ctx->bound_rbo, req_fmt, diag_ver,
                      width, height, diag_bw, diag_bh, diag_scale_x100);
        unbind_view_es(ctx, 1);
        return 0;
    }

    ctx->rb_width = (GLint)width;
    ctx->rb_height = (GLint)height;
    ctx->view_rbo = ctx->bound_rbo;
    ctx->view_fbo = ctx->view_rbo ? ioswine_gles_find_fbo_for_rbo(ctx, ctx->view_rbo) : 0u;

    if (ctx->view_rbo != 0) {
        IwgRboStorageReq rreq = {
            .target         = GL_RENDERBUFFER,
            .internalformat = req_fmt,
            .width          = (int32_t)width,
            .height         = (int32_t)height,
        };
        uint32_t st = IWG_ERR_PROTOCOL;
        if (ioswine_gles_client_rpc(ctx, IWG_OP_RENDERBUFFER_STORAGE,
                                    &rreq, sizeof(rreq), NULL, NULL, &st) != 0 ||
            st != IWG_OK) {
            log_bind_fail("rbo-storage-failed", ctx->view_rbo, req_fmt, diag_ver,
                          width, height, diag_bw, diag_bh, diag_scale_x100);
            unbind_view_es(ctx, 1);
            return 0;
        }
    }

#ifndef IOSWINE_GLES_HOST_TEST
    if (ctx->bound_layer && ctx->bound_surface) {
        /* Publish live BGRA8 IOSurface directly onto CAEAGLLayer.contents only after
         * helper surface + RBO provisioning succeed, so both ca_layer_capture.c and
         * snapshot.c see valid rendered frames and never a half-initialized surface. */
        gles_layer_set_contents(ctx->bound_layer, ctx->bound_surface);
    }
#else
    if (ctx->bound_surface) {
        IOSwineHostSurface *hs_pub = (IOSwineHostSurface *)ctx->bound_surface;
        if (hs_pub->magic == IOSWINE_HOST_SURFACE_MAGIC) {
            hs_pub->bind_count++;
            hs_pub->published = 1;
        }
    }
#endif

    log_bind_ok(width, height, ctx->view_rbo, ctx->view_fbo, req_fmt, src_tag);
    return 1;
}

GLI_EXPORT int gliBindViewES(GLIContext ctx, void *native_window, int retained,
                             uint32_t internal_format) {
    ioswine_gles_trace_log("gliBindViewES");
    if (!ctx || ctx->magic != IOSWINE_GL_CTX_MAGIC) return 0;
    gles_view_lock(&g_view_lock);
    int rc = bind_view_es_locked(ctx, native_window, retained, internal_format);
    gles_view_unlock(&g_view_lock);
    return rc;
}

typedef struct {
    void *surface;
    uint32_t w, h, seed;
    uint32_t visible_samples, sample_hash;
    const char *failure;
} DrawableFrame;

/* Sample the destination while its pixels are still locked. A positive count
 * proves visible, non-black pixels; a zero count only describes this grid. */
static void sample_frame(DrawableFrame *f, const uint8_t *base, size_t stride) {
    uint32_t hash = 2166136261u;
    for (unsigned y = 0; y < 16; ++y) {
        const uint8_t *row = base + (size_t)((2 * y + 1) * f->h / 32) * stride;
        for (unsigned x = 0; x < 16; ++x) {
            const uint8_t *p = row + ((2 * x + 1) * f->w / 32) * 4;
            if (p[3] && (p[0] | p[1] | p[2])) ++f->visible_samples;
            for (unsigned k = 0; k < 4; ++k) hash = (hash ^ p[k]) * 16777619u;
        }
    }
    f->sample_hash = hash;
}

static int store_drawable_frame(void *arg, const uint8_t *pixels) {
    DrawableFrame *f = arg;
#ifdef IOSWINE_GLES_HOST_TEST
    IOSwineHostSurface *hs = f->surface;
    uint8_t *base = hs->pixels;
    size_t stride = hs->bytes_per_row, sw = hs->width, sh = hs->height;
#else
    IOSurfaceRef surf = f->surface;
    uint8_t *base = IOSurfaceGetBaseAddress(surf);
    size_t stride = IOSurfaceGetBytesPerRow(surf);
    size_t sw = IOSurfaceGetWidth(surf), sh = IOSurfaceGetHeight(surf);
#endif
    size_t row = (size_t)f->w * 4;
    if (!base || sw != f->w || sh != f->h || stride < row) {
        f->failure = "drawable-layout";
        return -1;
    }
#ifndef IOSWINE_GLES_HOST_TEST
    if (IOSurfaceLock(surf, 0, NULL)) {
        f->failure = "iosurface-lock-failed";
        return -1;
    }
#endif
    if (stride == row) {
        memcpy(base, pixels, row * f->h);
    } else {
        for (size_t y = 0; y < f->h; ++y) memcpy(base + stride * y, pixels + row * y, row);
    }
    if (ioswine_gles_trace_enabled()) sample_frame(f, base, stride);
#ifdef IOSWINE_GLES_HOST_TEST
    f->seed = ++hs->seed;
#else
    if (IOSurfaceUnlock(surf, 0, &f->seed)) {
        f->failure = "iosurface-unlock-failed";
        return -1;
    }
#endif
    return 0;
}

static void log_drawable_frame(const DrawableFrame *f, const IwgReadbackReq *req) {
    if (!ioswine_gles_trace_enabled()) return;
    char buf[192];
    const char *target = (req->flags & IWG_READBACK_RBO) ? "drawable-present rbo=" : "drawable-present fbo=";
    size_t n = eng_append_str(buf, sizeof(buf), 0, target);
    n = eng_append_hex(buf, sizeof(buf), n, req->fbo_id);
    n = eng_append_str(buf, sizeof(buf), n, " size=");
    n = eng_append_u32(buf, sizeof(buf), n, f->w);
    n = eng_append_str(buf, sizeof(buf), n, "x");
    n = eng_append_u32(buf, sizeof(buf), n, f->h);
    n = eng_append_str(buf, sizeof(buf), n, " seed=");
    n = eng_append_u32(buf, sizeof(buf), n, f->seed);
    n = eng_append_str(buf, sizeof(buf), n, " visible_nonblack=");
    n = eng_append_u32(buf, sizeof(buf), n, f->visible_samples);
    n = eng_append_str(buf, sizeof(buf), n, "/256 sample_hash=");
    eng_append_hex(buf, sizeof(buf), n, f->sample_hash);
    ioswine_gles_diag_log(buf);
}

static int present_view_es_locked(GLIContext ctx, int after_min_duration, double time) {
    (void)after_min_duration; (void)time;
    if (!ctx->remote) {
        ctx->present_count++;
        return 1;
    }

    if (ioswine_gles_client_flush(ctx) < 0) {
        log_present_fail("flush-failed", ctx->view_fbo, ctx->surface_w, ctx->surface_h);
        return 0;
    }

    /* Match 23G90 GLEngine _gliPresentViewES: if no drawable is currently bound
     * (e.g. GLKView presenting after a zero-size deferred bind), skip cleanly without
     * manufacturing a visible frame. */
    if (!ctx->bound_window) {
        ioswine_gles_trace_log("gliPresentViewES: no bound drawable (deferred)");
        return 0;
    }

    /* Always use drawable dimensions from gliBindViewES (surface_w/h), never rb_width/h
     * which can be overwritten by offscreen depth/color glRenderbufferStorage calls. */
    uint32_t w = ctx->surface_w;
    uint32_t h = ctx->surface_h;

    if (ctx->bound_surface && w > 0 && h > 0) {
        DrawableFrame frame = { .surface = ctx->bound_surface, .w = w, .h = h, .failure = "readback-failed" };
        IwgReadbackReq req = { .width = w, .height = h };
        if (ctx->view_rbo && (ctx->helper_caps & IWG_CAP_RBO_READBACK)) {
            req.flags = IWG_READBACK_RBO;
            req.fbo_id = ctx->view_rbo;
        } else if (ctx->view_rbo) {
            /* Older IWG1 helpers can only read an attached framebuffer. */
            req.fbo_id = ctx->view_fbo ? ctx->view_fbo : ioswine_gles_find_fbo_for_rbo(ctx, ctx->view_rbo);
            if (!req.fbo_id) {
                log_present_fail("no-drawable-fbo", 0, w, h);
                return 0;
            }
        }
        if (ioswine_gles_client_readback_bgra(ctx, &req, store_drawable_frame, &frame)) {
            log_present_fail(frame.failure, ctx->view_fbo, w, h);
            return 0;
        }
        if (!notify_layer(ctx)) {
            log_present_fail("layer-update-oom", ctx->view_fbo, w, h);
            return 0;
        }
        log_drawable_frame(&frame, &req);
    }

    ctx->present_count++;
    return 1;
}

GLI_EXPORT int gliPresentViewES(GLIContext ctx, int after_min_duration, double time) {
    ioswine_gles_trace_log("gliPresentViewES");
    if (!ctx || ctx->magic != IOSWINE_GL_CTX_MAGIC) return 0;
    gles_view_lock(&g_view_lock);
    int rc = present_view_es_locked(ctx, after_min_duration, time);
    gles_view_unlock(&g_view_lock);
    return rc;
}

GLI_EXPORT void gleFlushCommandBuffer(GLIContext ctx) {
    if (ctx && ctx->magic == IOSWINE_GL_CTX_MAGIC && ctx->remote) {
        (void)ioswine_gles_client_enqueue(ctx, IWG_OP_FLUSH, NULL, 0);
        (void)ioswine_gles_client_flush(ctx);
    }
}

GLI_EXPORT void gleFinishCommandBuffer(GLIContext ctx) {
    if (ctx && ctx->magic == IOSWINE_GL_CTX_MAGIC && ctx->remote) {
        (void)ioswine_gles_client_rpc(ctx, IWG_OP_FINISH, NULL, 0, NULL, NULL, NULL);
    }
}

/* ================================================================== */
/* 131 gld* driver plugin exports required by 23G90 libGFXShared.dylib */
/* ================================================================== */

GLI_EXPORT void gldInitializeLibrary(const uint32_t *services, const uint8_t *flags,
                                     uint32_t mask, void *cb1, void *cb2, uint32_t os_flags) {
    (void)services; (void)flags; (void)mask; (void)cb1; (void)cb2; (void)os_flags;
    ioswine_gles_trace_log("gldInitializeLibrary");
}

GLI_EXPORT void gldTerminateLibrary(void) {
    ioswine_gles_trace_log("gldTerminateLibrary");
}

/* 23G90 libGFXShared _gfxInitializeLibrary requires:
 *   return != 0, *major == 4, *minor == 1, *patch == 16, (*driver_id & 0xffff00ff) == 0. */
GLI_EXPORT int gldGetVersion(int *major, int *minor, int *patch, int *driver_id) {
    ioswine_gles_trace_log("gldGetVersion");
    if (major) *major = 4;
    if (minor) *minor = 1;
    if (patch) *patch = 16;
    if (driver_id) *driver_id = (int)IOSWINE_GLD_DRIVER_ID_RAW;
    return 1;
}

GLI_EXPORT int gldCreateDevice(void **out_dev, uint32_t display_mask, void *caps) {
    (void)caps;
    ioswine_gles_trace_log("gldCreateDevice");
    if (!out_dev) return IOSWINE_CGL_BAD_ADDRESS;
    g_gld_device.display_mask = display_mask ? display_mask : 1u;
    *out_dev = &g_gld_device;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gldDestroyDevice(void *dev) {
    (void)dev;
    ioswine_gles_trace_log("gldDestroyDevice");
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gldPopulateRendererInfo(void *dev, GLIRendererInfo *info) {
    (void)dev;
    if (!info) return IOSWINE_CGL_BAD_ADDRESS;
    memset(info, 0, sizeof(*info));
    info->renderer_id = IOSWINE_GLD_RENDERER_ID;
    info->os_support = IOSWINE_GLI_OS_SUPPORT_ES3;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gldChoosePixelFormat(GLIPixelFormat **out_pf, const int *attribs) {
    return gliChoosePixelFormat(out_pf, attribs);
}

GLI_EXPORT int gldDestroyPixelFormat(GLIPixelFormat *pf) {
    return gliDestroyPixelFormat(pf);
}

GLI_EXPORT int gldCreateShareGroup(void *dev, void **out_share, uint32_t version) {
    (void)dev;
    ioswine_gles_trace_log("gldCreateShareGroup");
    if (!out_share) return IOSWINE_CGL_BAD_ADDRESS;
    IOSwineGLDShareGroup *sg = (IOSwineGLDShareGroup *)calloc(1, sizeof(*sg));
    if (!sg) return IOSWINE_CGL_BAD_MEM;
    sg->magic = IOSWINE_GL_CTX_MAGIC;
    sg->version = version;
    sg->primary_helper_ctx_id = 0;
    *out_share = sg;
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT int gldDestroyShareGroup(void *share) {
    ioswine_gles_trace_log("gldDestroyShareGroup");
    if (share) free(share);
    return IOSWINE_CGL_NO_ERROR;
}

GLI_EXPORT const char *gldGetDeviceString(void *dev, int kind) {
    (void)dev; (void)kind;
    return "IOSwine GLES 2.0 Step0";
}

#define GLD_STUB(name) GLI_EXPORT int name(void) { return 0; }

GLD_STUB(gldCreateDevicePartitionGroup)
GLD_STUB(gldDestroyDevicePartitionGroup)
GLD_STUB(gldCreateDevicePartition)
GLD_STUB(gldDestroyDevicePartition)
GLD_STUB(gldGetDevicePartitionInfo)
GLD_STUB(gldCreateContext)
GLD_STUB(gldReclaimContext)
GLD_STUB(gldDestroyContext)
GLD_STUB(gldAttachDrawable)
GLD_STUB(gldPopulateContextDispatch)
GLD_STUB(gldUpdateDispatch)
GLD_STUB(gldUpdateReadFramebuffer)
GLD_STUB(gldUpdateDrawFramebuffer)
GLD_STUB(gldUpdateTransformFeedbackState)
GLD_STUB(gldGetError)
GLD_STUB(gldSetInteger)
GLD_STUB(gldGetInteger)
GLD_STUB(gldClearFramebufferData)
GLD_STUB(gldBlitFramebufferData)
GLD_STUB(gldReadFramebufferData)
GLD_STUB(gldPresentFramebufferData)
GLD_STUB(gldFlushContext)
GLD_STUB(gldFinishContext)
GLD_STUB(gldWaitForContext)
GLD_STUB(gldTestObject)
GLD_STUB(gldFlushObject)
GLD_STUB(gldFinishObject)
GLD_STUB(gldWaitForObject)
GLD_STUB(gldCreateTexture)
GLD_STUB(gldIsTextureResident)
GLD_STUB(gldModifyTexture)
GLD_STUB(gldGenerateTexMipmaps)
GLD_STUB(gldLoadTexture)
GLD_STUB(gldUnbindTexture)
GLD_STUB(gldReclaimTexture)
GLD_STUB(gldDestroyTexture)
GLD_STUB(gldCopyTexSubImage)
GLD_STUB(gldModifyTexSubImage)
GLD_STUB(gldGetTextureLevelInfo)
GLD_STUB(gldRestoreTextureData)
GLD_STUB(gldGetTextureAllocationIdentifiers)
GLD_STUB(gldCopyTextureData)
GLD_STUB(gldCreateBuffer)
GLD_STUB(gldBufferSubData)
GLD_STUB(gldCopyBufferSubData)
GLD_STUB(gldLoadBuffer)
GLD_STUB(gldRestoreBufferData)
GLD_STUB(gldUnbindBuffer)
GLD_STUB(gldReclaimBuffer)
GLD_STUB(gldDestroyBuffer)
GLD_STUB(gldGetBufferAllocationIdentifiers)
GLD_STUB(gldGetMemoryPlugin)
GLD_STUB(gldSetMemoryPlugin)
GLD_STUB(gldTestMemoryPlugin)
GLD_STUB(gldFlushMemoryPlugin)
GLD_STUB(gldDestroyMemoryPlugin)
GLD_STUB(gldCreateFramebuffer)
GLD_STUB(gldLoadFramebuffer)
GLD_STUB(gldUnbindFramebuffer)
GLD_STUB(gldDiscardFramebuffer)
GLD_STUB(gldReclaimFramebuffer)
GLD_STUB(gldDestroyFramebuffer)
GLD_STUB(gldCreatePipelineProgram)
GLD_STUB(gldGetPipelineProgramInfo)
GLD_STUB(gldModifyPipelineProgram)
GLD_STUB(gldUnbindPipelineProgram)
GLD_STUB(gldDestroyPipelineProgram)
GLD_STUB(gldCreateProgram)
GLD_STUB(gldDestroyProgram)
GLD_STUB(gldCreateVertexArray)
GLD_STUB(gldModifyVertexArray)
GLD_STUB(gldFlushVertexArray)
GLD_STUB(gldUnbindVertexArray)
GLD_STUB(gldReclaimVertexArray)
GLD_STUB(gldDestroyVertexArray)
GLD_STUB(gldCreateFence)
GLD_STUB(gldSetFenceOnContext)
GLD_STUB(gldSetFenceOnQueue)
GLD_STUB(gldClearFence)
GLD_STUB(gldFlushFenceOnQueue)
GLD_STUB(gldFinishFenceOnQueue)
GLD_STUB(gldWaitForFenceOnContext)
GLD_STUB(gldWaitForFenceOnQueue)
GLD_STUB(gldGetFenceStatus)
GLD_STUB(gldGetFenceProfilingInfo)
GLD_STUB(gldDestroyFence)
GLD_STUB(gldCreateQuery)
GLD_STUB(gldModifyQuery)
GLD_STUB(gldGetQueryInfo)
GLD_STUB(gldDestroyQuery)
GLD_STUB(gldObjectPurgeable)
GLD_STUB(gldObjectUnpurgeable)
GLD_STUB(gldCreateSampler)
GLD_STUB(gldDestroySampler)
GLD_STUB(gldCreateComputeContext)
GLD_STUB(gldDestroyComputeContext)
GLD_STUB(gldCreateQueue)
GLD_STUB(gldDestroyQueue)
GLD_STUB(gldFlushQueue)
GLD_STUB(gldFinishQueue)
GLD_STUB(gldCreateComputeModule)
GLD_STUB(gldDestroyComputeModule)
GLD_STUB(gldCompileComputeModule)
GLD_STUB(gldLinkComputeModules)
GLD_STUB(gldWriteComputeModuleBinary)
GLD_STUB(gldCreateComputeProgram)
GLD_STUB(gldDestroyComputeProgram)
GLD_STUB(gldLinkComputeProgram)
GLD_STUB(gldBuildComputeProgram)
GLD_STUB(gldWriteComputeProgramBinary)
GLD_STUB(gldCreateKernel)
GLD_STUB(gldDestroyKernel)
GLD_STUB(gldExecuteKernel)
GLD_STUB(gldExecuteNativeKernel)
GLD_STUB(gldCopyBufferDataWithQueue)
GLD_STUB(gldCopyTextureDataWithQueue)
GLD_STUB(gldCopyBufferDataToTextureWithQueue)
GLD_STUB(gldCopyTextureDataToBufferWithQueue)
GLD_STUB(gldReadTextureData)
GLD_STUB(gldFinishBufferCPUAccess)
