/*
 * bg_urlsession.c - in-process background NSURLSession shim (Radar #15).
 *
 * 23G90 findings (CFNetwork, dyld_shared_cache_arm64e):
 *   - +[NSURLSession sessionWithConfiguration:] tail-calls
 *     objc_msgSend(NSURLSession, sessionWithConfiguration:delegate:delegateQueue:).
 *   - +[NSURLSession sessionWithConfiguration:delegate:delegateQueue:] and
 *     +[NSURLSession _sessionWithConfiguration:delegate:delegateDispatchQueue:]
 *     both directly branch to +[NSURLSession _sessionWithConfiguration:delegate:
 *     delegateQueue:delegateDispatchQueue:] (stripped _cmd internal call).
 *   - +[AVAssetDownloadURLSession sessionWithConfiguration:assetDownloadDelegate:
 *     delegateQueue:] checks CFEqual([cfg disposition],
 *     __kCFURLSessionConfigurationBackgroundDisposition) and throws
 *     NSInvalidArgumentException if not background; otherwise it copies cfg,
 *     sets _supportsAVAssetDownloads=YES, and directly branches to
 *     +_sessionWithConfiguration:delegate:delegateQueue:delegateDispatchQueue:.
 *   - -[NSURLSessionConfiguration copy] calls -mutableCopyWithZone:, returning
 *     a +1 mutable copy on which -setDisposition: and -setBackgroundSession:
 *     are direct ivar stores.
 *
 * By leaving NSURLSessionConfiguration's background constructors intact and
 * swizzling NSURLSession's own factory methods (only when self == NSURLSession
 * and !_supportsAVAssetDownloads), AVAssetDownloadURLSession (YouTube) keeps
 * seeing a real background configuration while ordinary NSURLSession
 * background downloads run in-process through our working DNS-SD + trustd
 * stack with every configuration property preserved.
 *
 * Freestanding C11, no libc, no malloc. No em dashes are used in this file.
 */
#include "bg_urlsession.h"

#ifndef BGUS_HOST_TEST
#include "linux.h"
extern const char *lsk_getenv(const char *name);
#define BGUS_GAPIS_ADDR     0x1ec954040ULL
#define BGUS_GAPIS_OBJ_DISC 0x63faULL
#define BGUS_SLOT_DLSYM     16ULL
#define BGUS_DIV_DLSYM      0x839dULL
#endif

static void *(*bg_p_objc_getClass)(const char *name);
static void *(*bg_p_sel_registerName)(const char *name);
static void *(*bg_p_class_getClassMethod)(void *cls, void *sel);
static void *(*bg_p_method_setImplementation)(void *method, void *imp);
static void *bg_p_objc_msgSend;
static void (*bg_p_objc_release)(void *obj);
static void (*bg_p_objc_addLoadImageFunc)(void (*func)(const void *mh));

static int g_bg_syms_resolved;
static unsigned g_bg_hooks;
static unsigned g_bg_hooks_pub;
static unsigned g_bg_converted;
static int g_bg_watcher_registered;
static volatile int g_bg_installing;
static void *g_bg_cls_session;
static void *g_bg_default_disp;
static void *g_bg_orig_session_delegate;
static void *g_bg_orig_session_dispatch;

#ifdef BGUS_HOST_TEST
static const bgus_ops_t *g_bg_ops;
#endif

static size_t bg_strlen(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void bg_log(const char *s) {
    size_t n = bg_strlen(s);
    if (!n) return;
#ifdef BGUS_HOST_TEST
    if (g_bg_ops && g_bg_ops->log_fn) g_bg_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#endif
}

static const char *bg_getenv(const char *name) {
#ifdef BGUS_HOST_TEST
    if (g_bg_ops && g_bg_ops->getenv_fn) return g_bg_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    (void)name;
    return NULL;
#endif
}

static void *bg_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(BGUS_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
#else
    return p;
#endif
}

#if defined(__aarch64__) && !defined(BGUS_HOST_TEST)
static __attribute__((noinline)) void *bg_gapis_dlsym(const char *name) {
    uint64_t obj = *(volatile uint64_t *)BGUS_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (BGUS_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + BGUS_SLOT_DLSYM * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (BGUS_DIV_DLSYM << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = (uint64_t)(intptr_t)-2; /* RTLD_DEFAULT */
    register uint64_t x2 __asm__("x2") = (uint64_t)name;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory");
    return (void *)x0;
}
#endif

static void *bg_dlsym(const char *name) {
#ifdef BGUS_HOST_TEST
    if (g_bg_ops && g_bg_ops->dlsym_fn) return g_bg_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return bg_gapis_dlsym(name);
#else
    (void)name;
    return NULL;
#endif
}

static void *bg_send0(void *obj, const char *sel_name) {
    void *sel = bg_p_sel_registerName(sel_name);
    if (!obj || !sel) return NULL;
    return ((void *(*)(void *, void *))bg_p_objc_msgSend)(obj, sel);
}

static int bg_send_bool0(void *obj, const char *sel_name) {
    void *sel = bg_p_sel_registerName(sel_name);
    if (!obj || !sel) return 0;
    return ((unsigned char (*)(void *, void *))bg_p_objc_msgSend)(obj, sel) != 0;
}

static int bg_responds(void *obj, const char *sel_name) {
    void *resp_sel = bg_p_sel_registerName("respondsToSelector:");
    void *target_sel = bg_p_sel_registerName(sel_name);
    if (!obj || !resp_sel || !target_sel) return 0;
    return ((unsigned char (*)(void *, void *, void *))bg_p_objc_msgSend)(
        obj, resp_sel, target_sel) != 0;
}

static void bg_send1_ptr(void *obj, const char *sel_name, void *a1) {
    void *sel = bg_p_sel_registerName(sel_name);
    if (!obj || !sel) return;
    ((void (*)(void *, void *, void *))bg_p_objc_msgSend)(obj, sel, a1);
}

static void bg_send1_bool(void *obj, const char *sel_name, unsigned char v) {
    void *sel = bg_p_sel_registerName(sel_name);
    if (!obj || !sel) return;
    ((void (*)(void *, void *, unsigned char))bg_p_objc_msgSend)(obj, sel, v);
}

static void bg_release(void *obj) {
    if (!obj) return;
    if (bg_p_objc_release) {
        bg_p_objc_release(obj);
    } else {
        void *sel = bg_p_sel_registerName("release");
        if (sel) ((void (*)(void *, void *))bg_p_objc_msgSend)(obj, sel);
    }
}

/* Obtain and cache CFNetwork's immortal default disposition constant. */
static void *bg_default_disposition(void) {
    void *disp = __atomic_load_n(&g_bg_default_disp, __ATOMIC_ACQUIRE);
    if (disp) return disp;
    void *cfg_cls = bg_p_objc_getClass("NSURLSessionConfiguration");
    if (!cfg_cls) return NULL;
    void *def_cfg = bg_send0(cfg_cls, "defaultSessionConfiguration");
    if (!def_cfg) return NULL;
    disp = bg_send0(def_cfg, "disposition");
    if (disp) {
        __atomic_store_n(&g_bg_default_disp, disp, __ATOMIC_RELEASE);
    }
    return disp;
}

/* If self is NSURLSession and cfg is a non-AV background configuration,
 * return a +1 mutable copy converted to default disposition so CFNetwork
 * creates an in-process local session while preserving all properties.
 * Returns NULL if cfg should be passed through unchanged. */
static void *bg_convert_copy(void *self, void *cfg) {
    void *session_cls = __atomic_load_n(&g_bg_cls_session, __ATOMIC_ACQUIRE);
    if (!cfg || !session_cls || self != session_cls) return NULL;
    if (!bg_responds(cfg, "isBackgroundSession") ||
        !bg_send_bool0(cfg, "isBackgroundSession")) {
        return NULL;
    }
    if (bg_responds(cfg, "_supportsAVAssetDownloads") &&
        bg_send_bool0(cfg, "_supportsAVAssetDownloads")) {
        return NULL;
    }
    void *default_disp = bg_default_disposition();
    if (!default_disp) return NULL;
    void *copy = bg_send0(cfg, "copy");
    if (!copy) return NULL;
    bg_send1_ptr(copy, "setDisposition:", default_disp);
    bg_send1_bool(copy, "setBackgroundSession:", 0);
    unsigned count = __atomic_add_fetch(&g_bg_converted, 1u, __ATOMIC_RELAXED);
    if (count == 1u) {
        bg_log("[bg-urlsession] background session routed in-process\n");
    }
    return copy;
}

static void *bg_hook_session_delegate(void *self, void *cmd, void *cfg,
                                      void *delegate, void *queue) {
    void *orig = g_bg_orig_session_delegate;
    if (!orig) return NULL;
    void *copy = bg_convert_copy(self, cfg);
    void *res = ((void *(*)(void *, void *, void *, void *, void *))orig)(
        self, cmd, copy ? copy : cfg, delegate, queue);
    if (copy) bg_release(copy);
    return res;
}

static void *bg_hook_session_dispatch(void *self, void *cmd, void *cfg,
                                      void *delegate, void *dqueue) {
    void *orig = g_bg_orig_session_dispatch;
    if (!orig) return NULL;
    void *copy = bg_convert_copy(self, cfg);
    void *res = ((void *(*)(void *, void *, void *, void *, void *))orig)(
        self, cmd, copy ? copy : cfg, delegate, dqueue);
    if (copy) bg_release(copy);
    return res;
}

static int bg_ensure_syms(void) {
    if (g_bg_syms_resolved) return 0;
    bg_p_objc_getClass = (void *(*)(const char *))bg_sign_fn(bg_dlsym("objc_getClass"));
    bg_p_sel_registerName = (void *(*)(const char *))bg_sign_fn(bg_dlsym("sel_registerName"));
    bg_p_class_getClassMethod = (void *(*)(void *, void *))bg_sign_fn(bg_dlsym("class_getClassMethod"));
    bg_p_method_setImplementation =
        (void *(*)(void *, void *))bg_sign_fn(bg_dlsym("method_setImplementation"));
    bg_p_objc_msgSend = bg_sign_fn(bg_dlsym("objc_msgSend"));
    bg_p_objc_release = (void (*)(void *))bg_sign_fn(bg_dlsym("objc_release"));
    bg_p_objc_addLoadImageFunc =
        (void (*)(void (*)(const void *)))bg_sign_fn(bg_dlsym("objc_addLoadImageFunc"));
    if (!bg_p_objc_getClass || !bg_p_sel_registerName || !bg_p_class_getClassMethod ||
        !bg_p_method_setImplementation || !bg_p_objc_msgSend) {
        return -1;
    }
    g_bg_syms_resolved = 1;
    return 0;
}

static void bg_swizzle(void *cls, unsigned bit, const char *sel_name,
                       void *imp, void **orig_out) {
    if ((g_bg_hooks & bit) || !cls) return;
    void *sel = bg_p_sel_registerName(sel_name);
    if (!sel) return;
    void *m = bg_p_class_getClassMethod(cls, sel);
    if (!m) return;
    void *old = bg_p_method_setImplementation(m, bg_sign_fn(imp));
    if (!old) return;
    *orig_out = old;
    g_bg_hooks |= bit;
    __atomic_store_n(&g_bg_hooks_pub, g_bg_hooks, __ATOMIC_RELEASE);
}

static void bg_on_load_image(const void *mh) {
    (void)mh;
    (void)bg_urlsession_install_hooks();
}

int bg_urlsession_install_hooks(void) {
    const char *off = bg_getenv("IOSWINE_NO_BG_URLSESSION");
    void (*add_load)(void (*)(const void *)) = NULL;
    unsigned before, after;

    if (off && off[0] == '1' && off[1] == '\0') return -1;
    if (__atomic_load_n(&g_bg_hooks_pub, __ATOMIC_ACQUIRE) == BGUS_HOOK_ALL) return 0;
    if (__atomic_exchange_n(&g_bg_installing, 1, __ATOMIC_ACQ_REL) != 0) {
        return __atomic_load_n(&g_bg_hooks_pub, __ATOMIC_ACQUIRE) ? 0 : -1;
    }
    if (bg_ensure_syms() != 0) {
        __atomic_store_n(&g_bg_installing, 0, __ATOMIC_RELEASE);
        return -1;
    }
    before = g_bg_hooks;
    void *cls = bg_p_objc_getClass("NSURLSession");
    if (cls) {
        __atomic_store_n(&g_bg_cls_session, cls, __ATOMIC_RELEASE);
        bg_swizzle(cls, BGUS_HOOK_SESSION_DELEGATE,
                   "sessionWithConfiguration:delegate:delegateQueue:",
                   (void *)bg_hook_session_delegate, &g_bg_orig_session_delegate);
        bg_swizzle(cls, BGUS_HOOK_SESSION_DISPATCH,
                   "_sessionWithConfiguration:delegate:delegateDispatchQueue:",
                   (void *)bg_hook_session_dispatch, &g_bg_orig_session_dispatch);
    }
    after = g_bg_hooks;
    if (after != BGUS_HOOK_ALL && !g_bg_watcher_registered && bg_p_objc_addLoadImageFunc) {
        g_bg_watcher_registered = 1;
        add_load = bg_p_objc_addLoadImageFunc;
    }
    __atomic_store_n(&g_bg_installing, 0, __ATOMIC_RELEASE);

    if (after != before && after == BGUS_HOOK_ALL) {
        bg_log("[bg-urlsession] NSURLSession background hooks installed\n");
    }
    /* objc_addLoadImageFunc calls back for already-loaded images, which
     * re-enters install; the reentrancy flag is already clear here. */
    if (add_load) add_load((void (*)(const void *))bg_sign_fn((void *)bg_on_load_image));
    return after ? 0 : -1;
}

unsigned bg_urlsession_installed_mask(void) {
    return __atomic_load_n(&g_bg_hooks_pub, __ATOMIC_ACQUIRE);
}

unsigned bg_urlsession_converted_count(void) {
    return __atomic_load_n(&g_bg_converted, __ATOMIC_RELAXED);
}

#ifdef BGUS_HOST_TEST
void bg_urlsession_test_configure(const bgus_ops_t *ops) {
    g_bg_ops = ops;
    bg_p_objc_getClass = NULL;
    bg_p_sel_registerName = NULL;
    bg_p_class_getClassMethod = NULL;
    bg_p_method_setImplementation = NULL;
    bg_p_objc_msgSend = NULL;
    bg_p_objc_release = NULL;
    bg_p_objc_addLoadImageFunc = NULL;
    g_bg_syms_resolved = 0;
    g_bg_hooks = 0;
    g_bg_hooks_pub = 0;
    g_bg_converted = 0;
    g_bg_watcher_registered = 0;
    g_bg_installing = 0;
    g_bg_cls_session = NULL;
    g_bg_default_disp = NULL;
    g_bg_orig_session_delegate = NULL;
    g_bg_orig_session_dispatch = NULL;
}
#endif
