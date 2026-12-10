/*
 * rn_trace.c - opt-in React Native Bridgeless / RCTDisplayLink / error tracer.
 *
 * Strictly gated behind IOSWINE_RN_TRACE=1 (zero runtime lookups, zero ObjC
 * swizzles, zero overhead when unset). Designed for diagnosing Discord's
 * React Native Bridgeless startup (RCTHost / RCTInstance / RCTJSThreadManager /
 * RCTTurboModuleManager / RCTDisplayLink / RCTExceptionsManager) and verifying
 * non-main CFRunLoop / NSRunLoop delivery and JS thread IDs.
 *
 * Locking discipline (23G90 libobjc):
 *   objc_addLoadImageFunc acquires libobjc's non-recursive _runtimeLock
 *   (os_unfair_lock) before invoking callbacks for both already-loaded and
 *   newly-loaded images. Calling objc_getClass / class_* / method_* from
 *   inside the callback traps in __os_unfair_lock_recursive_abort (SIGTRAP).
 *   We therefore follow the cadisplay.c / tcc_hooks.c / att_tracking.c
 *   pattern: ignore callbacks while registering (g_rn_in_register) and
 *   defer any subsequent retry asynchronously via dispatch_async_f onto the
 *   main queue, outside _runtimeLock.
 *
 * Freestanding C11, no libc, no malloc, no static function-pointer tables.
 */
#include "rn_trace.h"

#ifndef RN_TRACE_HOST_TEST
#include "linux.h"
extern const char *lsk_getenv(const char *name);
#define RN_GAPIS_ADDR     0x1ec954040ULL
#define RN_GAPIS_OBJ_DISC 0x63faULL
#define RN_SLOT_DLSYM     16ULL
#define RN_DIV_DLSYM      0x839dULL
#endif

/* Track which RN classes have been probed so missing optional methods on an
 * already-loaded class (e.g. -[RCTInstance _handleError:] absent in Discord)
 * do not leave the image-load watcher needlessly armed. */
#define RN_TRACE_CLS_INST (1u << 0)
#define RN_TRACE_CLS_JST  (1u << 1)
#define RN_TRACE_CLS_TMM  (1u << 2)
#define RN_TRACE_CLS_DL   (1u << 3)
#define RN_TRACE_CLS_HOST (1u << 4)
#define RN_TRACE_CLS_EXC  (1u << 5)
#define RN_TRACE_CLS_ALL  ((1u << 6) - 1u)

/* Runtime function pointers resolved lazily only when IOSWINE_RN_TRACE=1. */
static void *(*rn_p_objc_getClass)(const char *name);
static void *(*rn_p_class_getSuperclass)(void *cls);
static void *(*rn_p_sel_registerName)(const char *name);
static void *(*rn_p_class_getInstanceMethod)(void *cls, void *sel);
static void *(*rn_p_class_getClassMethod)(void *cls, void *sel);
static void *(*rn_p_method_getImplementation)(void *method);
static void *(*rn_p_method_setImplementation)(void *method, void *imp);
static void *rn_p_objc_msgSend;
static void (*rn_p_objc_addLoadImageFunc)(void (*func)(const void *mh));
static void *(*rn_p_dispatch_get_main_queue)(void);
static void (*rn_p_dispatch_async_f)(void *queue, void *ctx, void (*work)(void *));
static void *g_rn_main_queue;
static void *(*rn_p_cf_runloop_current)(void);
static void *(*rn_p_cf_runloop_main)(void);

/* Cached ObjC selectors / classes. */
static void *g_rn_cls_nsthread;
static void *g_rn_sel_currentThread;
static void *g_rn_sel_isMainThread;
static void *g_rn_sel_name;
static void *g_rn_sel_utf8String;
static void *g_rn_sel_getCFRunLoop;
static void *g_rn_sel_respondsToSelector;
static void *g_rn_sel_localizedDescription;
static void *g_rn_sel_absoluteString;
static void *g_rn_sel_description;

/* Original IMPs saved per swizzled method (individual statics, no tables). */
static void *g_rn_orig_inst_start;
static void *g_rn_orig_inst_load_bundle;
static void *g_rn_orig_inst_handle_err;
static void *g_rn_orig_inst_bundle_err;
static void *g_rn_orig_inst_js_err;
static void *g_rn_orig_inst_invalidate;
static void *g_rn_orig_inst_dealloc;
static void *g_rn_orig_jst_run_runloop;
static void *g_rn_orig_jst_start;
static void *g_rn_orig_jst_dispatch;
static void *g_rn_orig_jst_handle_err;
static void *g_rn_orig_jst_try;
static void *g_rn_orig_tmm_install;
static void *g_rn_orig_dl_init;
static void *g_rn_orig_dl_add_runloop;
static void *g_rn_orig_dl_register;
static void *g_rn_orig_dl_js_update;
static void *g_rn_orig_dl_invalidate;
static void *g_rn_orig_host_start;
static void *g_rn_orig_host_did_init_rt;
static void *g_rn_orig_host_dealloc;
static void *g_rn_orig_exc_fatal;
static void *g_rn_orig_exc_fatal_ex;
static void *g_rn_orig_exc_js;

/* Install / telemetry state. */
static int g_rn_syms_resolved;
static uint32_t g_rn_hooks;
static uint32_t g_rn_hooks_pub;
static uint32_t g_rn_classes;
static uint32_t g_rn_classes_pub;
static uint32_t g_rn_events;
static uint32_t g_rn_dispatch_calls;
static uint32_t g_rn_try_calls;
static uint32_t g_rn_js_update_calls;
static int g_rn_watcher_registered;
static int g_rn_in_register;
static int g_rn_reinstall_queued;
static int g_rn_symbols_probed;
static void *g_rn_sym_rct_fatal;
static void *g_rn_sym_rct_set_fatal;
static volatile int g_rn_installing;

#ifdef RN_TRACE_HOST_TEST
static const rn_trace_ops_t *g_rn_ops;
#endif

/* ------------------------------------------------------------------ */
/* Platform helpers (freestanding, zero libc)                           */
/* ------------------------------------------------------------------ */

static const char *rn_getenv(const char *name) {
#ifdef RN_TRACE_HOST_TEST
    if (g_rn_ops && g_rn_ops->getenv_fn) return g_rn_ops->getenv_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return lsk_getenv(name);
#else
    (void)name;
    return NULL;
#endif
}

static uint64_t rn_gettid(void) {
#ifdef RN_TRACE_HOST_TEST
    if (g_rn_ops && g_rn_ops->gettid_fn) return g_rn_ops->gettid_fn();
    return 0;
#elif defined(__aarch64__)
    return (uint64_t)sys0(SYS_gettid);
#else
    return 0;
#endif
}

static void rn_write_raw(const char *s, size_t n) {
    if (!s || !n) return;
#ifdef RN_TRACE_HOST_TEST
    if (g_rn_ops && g_rn_ops->log_fn) g_rn_ops->log_fn(s, n);
#elif defined(__aarch64__)
    (void)sys_write(2, s, n);
#else
    (void)s;
    (void)n;
#endif
}

static void *rn_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && !defined(RN_TRACE_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
#else
    return p;
#endif
}

#if defined(__aarch64__) && !defined(RN_TRACE_HOST_TEST)
static __attribute__((noinline)) void *rn_gapis_dlsym(const char *name) {
    uint64_t obj = *(volatile uint64_t *)RN_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (RN_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + RN_SLOT_DLSYM * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (RN_DIV_DLSYM << 48);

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

static void *rn_dlsym(const char *name) {
    if (!name) return NULL;
#ifdef RN_TRACE_HOST_TEST
    if (g_rn_ops && g_rn_ops->dlsym_fn) return g_rn_ops->dlsym_fn(name);
    return NULL;
#elif defined(__aarch64__)
    return rn_gapis_dlsym(name);
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* Stack line buffer (single atomic write per trace line)               */
/* ------------------------------------------------------------------ */

struct rn_buf {
    char data[384];
    size_t len;
};

static void rn_buf_init(struct rn_buf *b) { b->len = 0; }

static void rn_buf_ch(struct rn_buf *b, char c) {
    if (b->len + 1 < sizeof(b->data)) b->data[b->len++] = c;
}

static void rn_buf_str(struct rn_buf *b, const char *s) {
    if (!s) return;
    while (*s && b->len + 1 < sizeof(b->data)) b->data[b->len++] = *s++;
}

static void rn_buf_sanitized(struct rn_buf *b, const char *s, size_t max_chars) {
    if (!s) {
        rn_buf_str(b, "(nil)");
        return;
    }
    size_t count = 0;
    while (s[count] && count < max_chars && b->len + 1 < sizeof(b->data)) {
        unsigned char c = (unsigned char)s[count++];
        if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        else if (c < 0x20u || c > 0x7eu) c = '?';
        b->data[b->len++] = (char)c;
    }
}

static void rn_buf_u64(struct rn_buf *b, uint64_t v) {
    char tmp[24];
    unsigned n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);
    while (n) rn_buf_ch(b, tmp[--n]);
}

static void rn_buf_hex(struct rn_buf *b, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    rn_buf_str(b, "0x");
    if (v == 0) {
        rn_buf_ch(b, '0');
        return;
    }
    int started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        unsigned d = (unsigned)((v >> shift) & 0xfu);
        if (!d && !started) continue;
        started = 1;
        rn_buf_ch(b, hex[d]);
    }
}

static void rn_buf_flush(struct rn_buf *b) {
    if (b->len < sizeof(b->data)) b->data[b->len++] = '\n';
    else b->data[sizeof(b->data) - 1] = '\n';
    rn_write_raw(b->data, b->len);
    b->len = 0;
}

/* ------------------------------------------------------------------ */
/* Safe ObjC / CFRunLoop inspection helpers                             */
/* ------------------------------------------------------------------ */

static void *rn_send0(void *obj, void *sel) {
    if (!obj || !sel || !rn_p_objc_msgSend) return NULL;
    return ((void *(*)(void *, void *))rn_p_objc_msgSend)(obj, sel);
}

static int rn_send_bool0(void *obj, void *sel) {
    if (!obj || !sel || !rn_p_objc_msgSend) return 0;
    return ((unsigned char (*)(void *, void *))rn_p_objc_msgSend)(obj, sel) != 0;
}

static int rn_responds(void *obj, void *target_sel) {
    if (!obj || !target_sel || !g_rn_sel_respondsToSelector || !rn_p_objc_msgSend) return 0;
    return ((unsigned char (*)(void *, void *, void *))rn_p_objc_msgSend)(
        obj, g_rn_sel_respondsToSelector, target_sel) != 0;
}

static const char *rn_nsstring_utf8(void *nsstr) {
    if (!nsstr || !g_rn_sel_utf8String) return NULL;
    if (!rn_responds(nsstr, g_rn_sel_utf8String)) return NULL;
    return (const char *)rn_send0(nsstr, g_rn_sel_utf8String);
}

static const char *rn_obj_text(void *obj, void *preferred_sel) {
    if (!obj) return NULL;
    const char *direct = rn_nsstring_utf8(obj);
    if (direct) return direct;
    if (preferred_sel && rn_responds(obj, preferred_sel)) {
        void *s = rn_send0(obj, preferred_sel);
        const char *u = rn_nsstring_utf8(s);
        if (u) return u;
    }
    if (g_rn_sel_description && rn_responds(obj, g_rn_sel_description)) {
        void *s = rn_send0(obj, g_rn_sel_description);
        const char *u = rn_nsstring_utf8(s);
        if (u) return u;
    }
    return NULL;
}

static void rn_buf_append_ctx(struct rn_buf *b, const char *label, void *self_ptr, int inspect_rl) {
    void *cur_rl = (inspect_rl && rn_p_cf_runloop_current) ? rn_p_cf_runloop_current() : NULL;
    void *main_rl = (inspect_rl && rn_p_cf_runloop_main) ? rn_p_cf_runloop_main() : NULL;
    int is_main = (cur_rl && main_rl) ? (cur_rl == main_rl) : -1;
    const char *thr_name = NULL;

    if (inspect_rl) {
        void *thr_cls = __atomic_load_n(&g_rn_cls_nsthread, __ATOMIC_ACQUIRE);
        if (!thr_cls && rn_p_objc_getClass) {
            thr_cls = rn_p_objc_getClass("NSThread");
            if (thr_cls) __atomic_store_n(&g_rn_cls_nsthread, thr_cls, __ATOMIC_RELEASE);
        }
        if (thr_cls && g_rn_sel_currentThread) {
            void *thr = rn_send0(thr_cls, g_rn_sel_currentThread);
            if (thr) {
                if (is_main < 0 && g_rn_sel_isMainThread && rn_responds(thr, g_rn_sel_isMainThread)) {
                    is_main = rn_send_bool0(thr, g_rn_sel_isMainThread);
                }
                if (g_rn_sel_name && rn_responds(thr, g_rn_sel_name)) {
                    thr_name = rn_nsstring_utf8(rn_send0(thr, g_rn_sel_name));
                }
            }
        }
    }

    rn_buf_init(b);
    rn_buf_str(b, "[rn-trace] ");
    rn_buf_str(b, label);
    rn_buf_str(b, " self=");
    rn_buf_hex(b, (uint64_t)(uintptr_t)self_ptr);
    rn_buf_str(b, " tid=");
    rn_buf_u64(b, rn_gettid());
    if (inspect_rl) {
        rn_buf_str(b, " main=");
        if (is_main < 0) rn_buf_ch(b, '?');
        else rn_buf_ch(b, is_main ? '1' : '0');
        rn_buf_str(b, " cfrl=");
        rn_buf_hex(b, (uint64_t)(uintptr_t)cur_rl);
        if (thr_name && thr_name[0]) {
            rn_buf_str(b, " thread=");
            rn_buf_sanitized(b, thr_name, 48u);
        }
    }
    __atomic_fetch_add(&g_rn_events, 1u, __ATOMIC_RELAXED);
}

static void rn_log_simple(const char *label, void *self_ptr) {
    struct rn_buf b;
    rn_buf_append_ctx(&b, label, self_ptr, 1);
    rn_buf_flush(&b);
}

static void rn_log_dealloc(const char *label, void *self_ptr) {
    struct rn_buf b;
    rn_buf_append_ctx(&b, label, self_ptr, 0);
    rn_buf_flush(&b);
}

static void rn_log_with_obj(const char *label, void *self_ptr,
                            const char *field, void *obj, void *preferred_sel) {
    struct rn_buf b;
    rn_buf_append_ctx(&b, label, self_ptr, 1);
    rn_buf_str(&b, " ");
    rn_buf_str(&b, field);
    rn_buf_str(&b, "=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)obj);
    const char *txt = rn_obj_text(obj, preferred_sel);
    if (txt) {
        rn_buf_str(&b, " \"");
        rn_buf_sanitized(&b, txt, 128u);
        rn_buf_ch(&b, '"');
    }
    rn_buf_flush(&b);
}

/* ------------------------------------------------------------------ */
/* Swizzled React Native hooks                                          */
/* ------------------------------------------------------------------ */

static void rn_hook_inst_start(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_start, __ATOMIC_ACQUIRE);
    rn_log_simple("-[RCTInstance _start] enter", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
    rn_log_simple("-[RCTInstance _start] exit", self);
}

static void rn_hook_inst_load_bundle(void *self, void *cmd, void *url) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_load_bundle, __ATOMIC_ACQUIRE);
    rn_log_with_obj("-[RCTInstance _loadJSBundle:]", self, "url", url, g_rn_sel_absoluteString);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, url);
}

static void rn_hook_inst_handle_err(void *self, void *cmd, void *err) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_handle_err, __ATOMIC_ACQUIRE);
    rn_log_with_obj("-[RCTInstance _handleError:]", self, "err", err, g_rn_sel_localizedDescription);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, err);
}

static void rn_hook_inst_bundle_err(void *self, void *cmd, void *err) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_bundle_err, __ATOMIC_ACQUIRE);
    rn_log_with_obj("-[RCTInstance handleBundleLoadingError:]", self, "err", err, g_rn_sel_localizedDescription);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, err);
}

/* Encoding in RN Bridgeless: v32@0:8r^v16^{Runtime=^^?}24
 * err is a C++ ProcessedError pointer (NOT an ObjC object): log address only. */
static void rn_hook_inst_js_err(void *self, void *cmd, const void *err, void *rt) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_js_err, __ATOMIC_ACQUIRE);
    struct rn_buf b;
    rn_buf_append_ctx(&b, "-[RCTInstance _handleJSError:withRuntime:]", self, 1);
    rn_buf_str(&b, " rt=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)rt);
    rn_buf_str(&b, " err_ptr=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)err);
    rn_buf_flush(&b);
    if (orig) ((void (*)(void *, void *, const void *, void *))orig)(self, cmd, err, rt);
}

static void rn_hook_inst_invalidate(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_invalidate, __ATOMIC_ACQUIRE);
    rn_log_simple("-[RCTInstance invalidate]", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
}

static void rn_hook_inst_dealloc(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_inst_dealloc, __ATOMIC_ACQUIRE);
    rn_log_dealloc("-[RCTInstance dealloc]", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
}

static void rn_hook_jst_run_runloop(void *cls, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_jst_run_runloop, __ATOMIC_ACQUIRE);
    rn_log_simple("+[RCTJSThreadManager runRunLoop] enter", cls);
    if (orig) ((void (*)(void *, void *))orig)(cls, cmd);
    rn_log_simple("+[RCTJSThreadManager runRunLoop] exit", cls);
}

static void rn_hook_jst_start(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_jst_start, __ATOMIC_ACQUIRE);
    rn_log_simple("-[RCTJSThreadManager startJSThread] enter", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
    rn_log_simple("-[RCTJSThreadManager startJSThread] exit", self);
}

static void rn_hook_jst_dispatch(void *self, void *cmd, void *block) {
    void *orig = __atomic_load_n(&g_rn_orig_jst_dispatch, __ATOMIC_ACQUIRE);
    uint32_t seq = __atomic_fetch_add(&g_rn_dispatch_calls, 1u, __ATOMIC_RELAXED);
    if (seq < 16u || (seq % 128u) == 0u) {
        struct rn_buf b;
        rn_buf_append_ctx(&b, "-[RCTJSThreadManager dispatchToJSThread:]", self, 1);
        rn_buf_str(&b, " n=");
        rn_buf_u64(&b, seq);
        rn_buf_str(&b, " blk=");
        rn_buf_hex(&b, (uint64_t)(uintptr_t)block);
        rn_buf_flush(&b);
    }
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, block);
}

static void rn_hook_jst_handle_err(void *self, void *cmd, void *err) {
    void *orig = __atomic_load_n(&g_rn_orig_jst_handle_err, __ATOMIC_ACQUIRE);
    rn_log_with_obj("-[RCTJSThreadManager _handleError:]", self, "err", err, g_rn_sel_localizedDescription);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, err);
}

/* Runs every performSelector:onThread: block, including the -init capture
 * that builds RCTMessageThread from [NSRunLoop currentRunLoop]. Logging
 * enter/exit with tid/cfrl shows whether that capture ran on the JS thread
 * and finished before -[RCTInstance _start] used jsMessageThread. */
static void rn_hook_jst_try(void *self, void *cmd, void *block) {
    void *orig = __atomic_load_n(&g_rn_orig_jst_try, __ATOMIC_ACQUIRE);
    uint32_t seq = __atomic_fetch_add(&g_rn_try_calls, 1u, __ATOMIC_RELAXED);
    int log = seq < 16u || (seq % 128u) == 0u;
    if (log) {
        struct rn_buf b;
        rn_buf_append_ctx(&b, "-[RCTJSThreadManager _tryAndHandleError:] enter", self, 1);
        rn_buf_str(&b, " n=");
        rn_buf_u64(&b, seq);
        rn_buf_str(&b, " blk=");
        rn_buf_hex(&b, (uint64_t)(uintptr_t)block);
        rn_buf_flush(&b);
    }
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, block);
    if (log) rn_log_simple("-[RCTJSThreadManager _tryAndHandleError:] exit", self);
}

static void rn_hook_tmm_install(void *self, void *cmd, void *rt) {
    void *orig = __atomic_load_n(&g_rn_orig_tmm_install, __ATOMIC_ACQUIRE);
    struct rn_buf b;
    rn_buf_append_ctx(&b, "-[RCTTurboModuleManager installJSBindings:] enter", self, 1);
    rn_buf_str(&b, " rt=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)rt);
    rn_buf_flush(&b);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, rt);
    rn_log_simple("-[RCTTurboModuleManager installJSBindings:] exit", self);
}

static void *rn_hook_dl_init(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_dl_init, __ATOMIC_ACQUIRE);
    void *res = orig ? ((void *(*)(void *, void *))orig)(self, cmd) : self;
    rn_log_simple("-[RCTDisplayLink init]", res);
    return res;
}

static void rn_hook_dl_add_runloop(void *self, void *cmd, void *nsrl) {
    void *orig = __atomic_load_n(&g_rn_orig_dl_add_runloop, __ATOMIC_ACQUIRE);
    void *arg_cfrl = NULL;
    if (nsrl && g_rn_sel_getCFRunLoop && rn_responds(nsrl, g_rn_sel_getCFRunLoop)) {
        arg_cfrl = rn_send0(nsrl, g_rn_sel_getCFRunLoop);
    }
    void *main_rl = rn_p_cf_runloop_main ? rn_p_cf_runloop_main() : NULL;
    int arg_is_main = (arg_cfrl && main_rl) ? (arg_cfrl == main_rl) : -1;

    struct rn_buf b;
    rn_buf_append_ctx(&b, "-[RCTDisplayLink addToRunLoop:]", self, 1);
    rn_buf_str(&b, " arg_rl=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)nsrl);
    rn_buf_str(&b, " arg_cfrl=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)arg_cfrl);
    rn_buf_str(&b, " arg_main=");
    if (arg_is_main < 0) rn_buf_ch(&b, '?');
    else rn_buf_ch(&b, arg_is_main ? '1' : '0');
    rn_buf_flush(&b);

    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, nsrl);
}

static void rn_hook_dl_register(void *self, void *cmd, void *mod, void *holder) {
    void *orig = __atomic_load_n(&g_rn_orig_dl_register, __ATOMIC_ACQUIRE);
    struct rn_buf b;
    rn_buf_append_ctx(&b, "-[RCTDisplayLink registerModuleForFrameUpdates:withModuleHolder:]", self, 1);
    rn_buf_str(&b, " mod=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)mod);
    rn_buf_str(&b, " holder=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)holder);
    rn_buf_flush(&b);
    if (orig) ((void (*)(void *, void *, void *, void *))orig)(self, cmd, mod, holder);
}

static void rn_hook_dl_js_update(void *self, void *cmd, void *link) {
    void *orig = __atomic_load_n(&g_rn_orig_dl_js_update, __ATOMIC_ACQUIRE);
    uint32_t seq = __atomic_fetch_add(&g_rn_js_update_calls, 1u, __ATOMIC_RELAXED);
    if (seq < 8u || (seq % 120u) == 0u) {
        struct rn_buf b;
        rn_buf_append_ctx(&b, "-[RCTDisplayLink _jsThreadUpdate:]", self, 1);
        rn_buf_str(&b, " n=");
        rn_buf_u64(&b, seq);
        rn_buf_str(&b, " link=");
        rn_buf_hex(&b, (uint64_t)(uintptr_t)link);
        rn_buf_flush(&b);
    }
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, link);
}

static void rn_hook_dl_invalidate(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_dl_invalidate, __ATOMIC_ACQUIRE);
    rn_log_simple("-[RCTDisplayLink invalidate]", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
}

static void rn_hook_host_start(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_host_start, __ATOMIC_ACQUIRE);
    rn_log_simple("-[RCTHost start] enter", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
    rn_log_simple("-[RCTHost start] exit", self);
}

static void rn_hook_host_did_init_rt(void *self, void *cmd, void *inst, void *rt) {
    void *orig = __atomic_load_n(&g_rn_orig_host_did_init_rt, __ATOMIC_ACQUIRE);
    struct rn_buf b;
    rn_buf_append_ctx(&b, "-[RCTHost instance:didInitializeRuntime:]", self, 1);
    rn_buf_str(&b, " inst=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)inst);
    rn_buf_str(&b, " rt=");
    rn_buf_hex(&b, (uint64_t)(uintptr_t)rt);
    rn_buf_flush(&b);
    if (orig) ((void (*)(void *, void *, void *, void *))orig)(self, cmd, inst, rt);
}

static void rn_hook_host_dealloc(void *self, void *cmd) {
    void *orig = __atomic_load_n(&g_rn_orig_host_dealloc, __ATOMIC_ACQUIRE);
    rn_log_dealloc("-[RCTHost dealloc]", self);
    if (orig) ((void (*)(void *, void *))orig)(self, cmd);
}

/* Encodings in RN (exceptionId is double -> d0 on arm64):
 *   reportFatal:stack:exceptionId:extraDataAsJSON:  v48@0:8@16@24d32@40
 *   reportFatalException:stack:exceptionId:         v40@0:8@16@24d32
 *   reportJsException:stack:exceptionId:isFatal:    v44@0:8@16@24d32B40 */
static void rn_hook_exc_fatal(void *self, void *cmd, void *msg, void *stack,
                              double eid, void *extra) {
    void *orig = __atomic_load_n(&g_rn_orig_exc_fatal, __ATOMIC_ACQUIRE);
    rn_log_with_obj("-[RCTExceptionsManager reportFatal:...]", self, "msg", msg, NULL);
    if (orig) ((void (*)(void *, void *, void *, void *, double, void *))orig)(
        self, cmd, msg, stack, eid, extra);
}

static void rn_hook_exc_fatal_ex(void *self, void *cmd, void *msg, void *stack, double eid) {
    void *orig = __atomic_load_n(&g_rn_orig_exc_fatal_ex, __ATOMIC_ACQUIRE);
    rn_log_with_obj("-[RCTExceptionsManager reportFatalException:...]", self, "msg", msg, NULL);
    if (orig) ((void (*)(void *, void *, void *, void *, double))orig)(
        self, cmd, msg, stack, eid);
}

static void rn_hook_exc_js(void *self, void *cmd, void *msg, void *stack,
                           double eid, unsigned char is_fatal) {
    void *orig = __atomic_load_n(&g_rn_orig_exc_js, __ATOMIC_ACQUIRE);
    struct rn_buf b;
    rn_buf_append_ctx(&b, "-[RCTExceptionsManager reportJsException:...]", self, 1);
    rn_buf_str(&b, " fatal=");
    rn_buf_ch(&b, is_fatal ? '1' : '0');
    const char *txt = rn_obj_text(msg, NULL);
    if (txt) {
        rn_buf_str(&b, " \"");
        rn_buf_sanitized(&b, txt, 128u);
        rn_buf_ch(&b, '"');
    }
    rn_buf_flush(&b);
    if (orig) ((void (*)(void *, void *, void *, void *, double, unsigned char))orig)(
        self, cmd, msg, stack, eid, is_fatal);
}

/* ------------------------------------------------------------------ */
/* Symbol resolution & lock-safe lazy swizzle installation              */
/* ------------------------------------------------------------------ */

static int rn_ensure_syms(void) {
    if (g_rn_syms_resolved) return 0;
    rn_p_objc_getClass = (void *(*)(const char *))rn_sign_fn(rn_dlsym("objc_getClass"));
    rn_p_class_getSuperclass = (void *(*)(void *))rn_sign_fn(rn_dlsym("class_getSuperclass"));
    rn_p_sel_registerName = (void *(*)(const char *))rn_sign_fn(rn_dlsym("sel_registerName"));
    rn_p_class_getInstanceMethod =
        (void *(*)(void *, void *))rn_sign_fn(rn_dlsym("class_getInstanceMethod"));
    rn_p_class_getClassMethod =
        (void *(*)(void *, void *))rn_sign_fn(rn_dlsym("class_getClassMethod"));
    rn_p_method_getImplementation =
        (void *(*)(void *))rn_sign_fn(rn_dlsym("method_getImplementation"));
    rn_p_method_setImplementation =
        (void *(*)(void *, void *))rn_sign_fn(rn_dlsym("method_setImplementation"));
    rn_p_objc_msgSend = rn_sign_fn(rn_dlsym("objc_msgSend"));
    rn_p_objc_addLoadImageFunc =
        (void (*)(void (*)(const void *)))rn_sign_fn(rn_dlsym("objc_addLoadImageFunc"));
    rn_p_dispatch_get_main_queue =
        (void *(*)(void))rn_sign_fn(rn_dlsym("dispatch_get_main_queue"));
    rn_p_dispatch_async_f =
        (void (*)(void *, void *, void (*)(void *)))rn_sign_fn(rn_dlsym("dispatch_async_f"));
    g_rn_main_queue = rn_p_dispatch_get_main_queue
                          ? rn_p_dispatch_get_main_queue()
                          : rn_dlsym("_dispatch_main_q");
    rn_p_cf_runloop_current = (void *(*)(void))rn_sign_fn(rn_dlsym("CFRunLoopGetCurrent"));
    rn_p_cf_runloop_main = (void *(*)(void))rn_sign_fn(rn_dlsym("CFRunLoopGetMain"));

    if (!rn_p_objc_getClass || !rn_p_sel_registerName ||
        !rn_p_class_getInstanceMethod || !rn_p_method_setImplementation) {
        return -1;
    }

    g_rn_sel_currentThread = rn_p_sel_registerName("currentThread");
    g_rn_sel_isMainThread = rn_p_sel_registerName("isMainThread");
    g_rn_sel_name = rn_p_sel_registerName("name");
    g_rn_sel_utf8String = rn_p_sel_registerName("UTF8String");
    g_rn_sel_getCFRunLoop = rn_p_sel_registerName("getCFRunLoop");
    g_rn_sel_respondsToSelector = rn_p_sel_registerName("respondsToSelector:");
    g_rn_sel_localizedDescription = rn_p_sel_registerName("localizedDescription");
    g_rn_sel_absoluteString = rn_p_sel_registerName("absoluteString");
    g_rn_sel_description = rn_p_sel_registerName("description");

    g_rn_syms_resolved = 1;
    return 0;
}

static void rn_swizzle_method(void *m, uint32_t bit, void *imp, void **orig_out) {
    void *wrapper = rn_sign_fn(imp);
    void *pre = rn_p_method_getImplementation
                    ? rn_sign_fn(rn_p_method_getImplementation(m))
                    : NULL;
    if (pre && pre == wrapper) return;
    if (pre) __atomic_store_n(orig_out, pre, __ATOMIC_RELEASE);
    void *old = rn_sign_fn(rn_p_method_setImplementation(m, wrapper));
    if (!old) return;
    if (old != wrapper && old != pre) __atomic_store_n(orig_out, old, __ATOMIC_RELEASE);
    g_rn_hooks |= bit;
    __atomic_store_n(&g_rn_hooks_pub, g_rn_hooks, __ATOMIC_RELEASE);
}

static void rn_swizzle_inst(void *cls, uint32_t bit, const char *sel_name,
                            void *imp, void **orig_out) {
    if ((g_rn_hooks & bit) || !cls) return;
    void *sel = rn_p_sel_registerName(sel_name);
    if (!sel) return;
    void *m = rn_p_class_getInstanceMethod(cls, sel);
    if (!m) return;
    /* Never mutate an inherited NSObject method (e.g. init/dealloc) if cls
     * does not override it directly. */
    if (rn_p_class_getSuperclass) {
        void *super_cls = rn_p_class_getSuperclass(cls);
        if (super_cls && rn_p_class_getInstanceMethod(super_cls, sel) == m) return;
    }
    rn_swizzle_method(m, bit, imp, orig_out);
}

static void rn_swizzle_class(void *cls, uint32_t bit, const char *sel_name,
                             void *imp, void **orig_out) {
    if ((g_rn_hooks & bit) || !cls || !rn_p_class_getClassMethod) return;
    void *sel = rn_p_sel_registerName(sel_name);
    if (!sel) return;
    void *m = rn_p_class_getClassMethod(cls, sel);
    if (!m) return;
    if (rn_p_class_getSuperclass) {
        void *super_cls = rn_p_class_getSuperclass(cls);
        if (super_cls && rn_p_class_getClassMethod(super_cls, sel) == m) return;
    }
    rn_swizzle_method(m, bit, imp, orig_out);
}

/* Runs asynchronously on the main queue, outside libobjc's _runtimeLock. */
static void rn_async_reinstall_cb(void *ctx) {
    (void)ctx;
    __atomic_store_n(&g_rn_reinstall_queued, 0, __ATOMIC_RELEASE);
    (void)rn_trace_install_hooks();
}

/* Invoked by libobjc while holding its non-recursive _runtimeLock.
 * NEVER call objc_getClass / class_* / method_* here. */
static void rn_on_load_image(const void *mh) {
    (void)mh;
    if (__atomic_load_n(&g_rn_in_register, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&g_rn_classes_pub, __ATOMIC_ACQUIRE) == RN_TRACE_CLS_ALL) return;
    if (!rn_p_dispatch_async_f || !g_rn_main_queue) return;
    if (__atomic_exchange_n(&g_rn_reinstall_queued, 1, __ATOMIC_ACQ_REL) == 0) {
        rn_p_dispatch_async_f(g_rn_main_queue, NULL,
                              (void (*)(void *))rn_sign_fn((void *)rn_async_reinstall_cb));
    }
}

int rn_trace_install_hooks(void) {
    const char *en = rn_getenv("IOSWINE_RN_TRACE");
    if (!en || en[0] != '1' || en[1] != '\0') return -1;
#ifndef RN_TRACE_HOST_TEST
    {
        /* [ipc-wake] lines: CFRunLoopWakeUp sends and who sleeps on the
         * destination's port sets (ipc.c, capped). */
        extern void ipc_set_wake_trace(int on);
        ipc_set_wake_trace(1);
    }
#endif

    if (__atomic_load_n(&g_rn_classes_pub, __ATOMIC_ACQUIRE) == RN_TRACE_CLS_ALL) {
        return __atomic_load_n(&g_rn_hooks_pub, __ATOMIC_ACQUIRE) ? 0 : -1;
    }
    if (__atomic_exchange_n(&g_rn_installing, 1, __ATOMIC_ACQ_REL) != 0) {
        return __atomic_load_n(&g_rn_hooks_pub, __ATOMIC_ACQUIRE) ? 0 : -1;
    }
    if (rn_ensure_syms() != 0) {
        __atomic_store_n(&g_rn_installing, 0, __ATOMIC_RELEASE);
        return -1;
    }

    uint32_t before = g_rn_hooks;

    if (!(g_rn_classes & RN_TRACE_CLS_INST)) {
        void *cls_inst = rn_p_objc_getClass("RCTInstance");
        if (cls_inst) {
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_START, "_start",
                            (void *)rn_hook_inst_start, &g_rn_orig_inst_start);
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_LOAD_BUNDLE, "_loadJSBundle:",
                            (void *)rn_hook_inst_load_bundle, &g_rn_orig_inst_load_bundle);
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_HANDLE_ERR, "_handleError:",
                            (void *)rn_hook_inst_handle_err, &g_rn_orig_inst_handle_err);
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_BUNDLE_ERR, "handleBundleLoadingError:",
                            (void *)rn_hook_inst_bundle_err, &g_rn_orig_inst_bundle_err);
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_JS_ERR, "_handleJSError:withRuntime:",
                            (void *)rn_hook_inst_js_err, &g_rn_orig_inst_js_err);
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_INVALIDATE, "invalidate",
                            (void *)rn_hook_inst_invalidate, &g_rn_orig_inst_invalidate);
            rn_swizzle_inst(cls_inst, RN_TRACE_HOOK_INST_DEALLOC, "dealloc",
                            (void *)rn_hook_inst_dealloc, &g_rn_orig_inst_dealloc);
            g_rn_classes |= RN_TRACE_CLS_INST;
        }
    }

    if (!(g_rn_classes & RN_TRACE_CLS_JST)) {
        void *cls_jst = rn_p_objc_getClass("RCTJSThreadManager");
        if (cls_jst) {
            rn_swizzle_class(cls_jst, RN_TRACE_HOOK_JST_RUN_RUNLOOP, "runRunLoop",
                             (void *)rn_hook_jst_run_runloop, &g_rn_orig_jst_run_runloop);
            rn_swizzle_inst(cls_jst, RN_TRACE_HOOK_JST_START, "startJSThread",
                            (void *)rn_hook_jst_start, &g_rn_orig_jst_start);
            rn_swizzle_inst(cls_jst, RN_TRACE_HOOK_JST_DISPATCH, "dispatchToJSThread:",
                            (void *)rn_hook_jst_dispatch, &g_rn_orig_jst_dispatch);
            rn_swizzle_inst(cls_jst, RN_TRACE_HOOK_JST_HANDLE_ERR, "_handleError:",
                            (void *)rn_hook_jst_handle_err, &g_rn_orig_jst_handle_err);
            rn_swizzle_inst(cls_jst, RN_TRACE_HOOK_JST_TRY, "_tryAndHandleError:",
                            (void *)rn_hook_jst_try, &g_rn_orig_jst_try);
            g_rn_classes |= RN_TRACE_CLS_JST;
        }
    }

    if (!(g_rn_classes & RN_TRACE_CLS_TMM)) {
        void *cls_tmm = rn_p_objc_getClass("RCTTurboModuleManager");
        if (cls_tmm) {
            rn_swizzle_inst(cls_tmm, RN_TRACE_HOOK_TMM_INSTALL, "installJSBindings:",
                            (void *)rn_hook_tmm_install, &g_rn_orig_tmm_install);
            g_rn_classes |= RN_TRACE_CLS_TMM;
        }
    }

    if (!(g_rn_classes & RN_TRACE_CLS_DL)) {
        void *cls_dl = rn_p_objc_getClass("RCTDisplayLink");
        if (cls_dl) {
            rn_swizzle_inst(cls_dl, RN_TRACE_HOOK_DL_INIT, "init",
                            (void *)rn_hook_dl_init, &g_rn_orig_dl_init);
            rn_swizzle_inst(cls_dl, RN_TRACE_HOOK_DL_ADD_RUNLOOP, "addToRunLoop:",
                            (void *)rn_hook_dl_add_runloop, &g_rn_orig_dl_add_runloop);
            rn_swizzle_inst(cls_dl, RN_TRACE_HOOK_DL_REGISTER,
                            "registerModuleForFrameUpdates:withModuleHolder:",
                            (void *)rn_hook_dl_register, &g_rn_orig_dl_register);
            rn_swizzle_inst(cls_dl, RN_TRACE_HOOK_DL_JS_UPDATE, "_jsThreadUpdate:",
                            (void *)rn_hook_dl_js_update, &g_rn_orig_dl_js_update);
            rn_swizzle_inst(cls_dl, RN_TRACE_HOOK_DL_INVALIDATE, "invalidate",
                            (void *)rn_hook_dl_invalidate, &g_rn_orig_dl_invalidate);
            g_rn_classes |= RN_TRACE_CLS_DL;
        }
    }

    if (!(g_rn_classes & RN_TRACE_CLS_HOST)) {
        void *cls_host = rn_p_objc_getClass("RCTHost");
        if (cls_host) {
            rn_swizzle_inst(cls_host, RN_TRACE_HOOK_HOST_START, "start",
                            (void *)rn_hook_host_start, &g_rn_orig_host_start);
            rn_swizzle_inst(cls_host, RN_TRACE_HOOK_HOST_DID_INIT_RT, "instance:didInitializeRuntime:",
                            (void *)rn_hook_host_did_init_rt, &g_rn_orig_host_did_init_rt);
            rn_swizzle_inst(cls_host, RN_TRACE_HOOK_HOST_DEALLOC, "dealloc",
                            (void *)rn_hook_host_dealloc, &g_rn_orig_host_dealloc);
            g_rn_classes |= RN_TRACE_CLS_HOST;
        }
    }

    if (!(g_rn_classes & RN_TRACE_CLS_EXC)) {
        void *cls_exc = rn_p_objc_getClass("RCTExceptionsManager");
        if (cls_exc) {
            rn_swizzle_inst(cls_exc, RN_TRACE_HOOK_EXC_FATAL,
                            "reportFatal:stack:exceptionId:extraDataAsJSON:",
                            (void *)rn_hook_exc_fatal, &g_rn_orig_exc_fatal);
            rn_swizzle_inst(cls_exc, RN_TRACE_HOOK_EXC_FATAL_EX,
                            "reportFatalException:stack:exceptionId:",
                            (void *)rn_hook_exc_fatal_ex, &g_rn_orig_exc_fatal_ex);
            rn_swizzle_inst(cls_exc, RN_TRACE_HOOK_EXC_JS,
                            "reportJsException:stack:exceptionId:isFatal:",
                            (void *)rn_hook_exc_js, &g_rn_orig_exc_js);
            g_rn_classes |= RN_TRACE_CLS_EXC;
        }
    }

    if (!g_rn_symbols_probed && g_rn_hooks != 0) {
        g_rn_symbols_probed = 1;
        g_rn_sym_rct_fatal = rn_dlsym("RCTFatal");
        g_rn_sym_rct_set_fatal = rn_dlsym("RCTSetFatalHandler");
    }

    uint32_t after = g_rn_hooks;
    uint32_t classes_after = g_rn_classes;
    __atomic_store_n(&g_rn_classes_pub, classes_after, __ATOMIC_RELEASE);

    void (*add_load)(void (*)(const void *)) = NULL;
    if (classes_after != RN_TRACE_CLS_ALL && !g_rn_watcher_registered &&
        rn_p_objc_addLoadImageFunc && rn_p_dispatch_async_f && g_rn_main_queue) {
        g_rn_watcher_registered = 1;
        add_load = rn_p_objc_addLoadImageFunc;
    }
    __atomic_store_n(&g_rn_installing, 0, __ATOMIC_RELEASE);

    if (after != before) {
        struct rn_buf b;
        rn_buf_init(&b);
        rn_buf_str(&b, "[rn-trace] hooks installed mask=");
        rn_buf_hex(&b, after);
        rn_buf_str(&b, " RCTFatal=");
        rn_buf_hex(&b, (uint64_t)(uintptr_t)g_rn_sym_rct_fatal);
        rn_buf_str(&b, " RCTSetFatalHandler=");
        rn_buf_hex(&b, (uint64_t)(uintptr_t)g_rn_sym_rct_set_fatal);
        rn_buf_flush(&b);
    }

    if (add_load) {
        __atomic_store_n(&g_rn_in_register, 1, __ATOMIC_RELEASE);
        add_load((void (*)(const void *))rn_sign_fn((void *)rn_on_load_image));
        __atomic_store_n(&g_rn_in_register, 0, __ATOMIC_RELEASE);
    }
    return after ? 0 : -1;
}

uint32_t rn_trace_installed_mask(void) {
    return __atomic_load_n(&g_rn_hooks_pub, __ATOMIC_ACQUIRE);
}

uint32_t rn_trace_event_count(void) {
    return __atomic_load_n(&g_rn_events, __ATOMIC_RELAXED);
}

#ifndef RN_TRACE_HOST_TEST
static __attribute__((constructor)) void rn_trace_ctor(void) {
    (void)rn_trace_install_hooks();
}
#else
void rn_trace_test_configure(const rn_trace_ops_t *ops) {
    g_rn_ops = ops;
    rn_p_objc_getClass = NULL;
    rn_p_class_getSuperclass = NULL;
    rn_p_sel_registerName = NULL;
    rn_p_class_getInstanceMethod = NULL;
    rn_p_class_getClassMethod = NULL;
    rn_p_method_getImplementation = NULL;
    rn_p_method_setImplementation = NULL;
    rn_p_objc_msgSend = NULL;
    rn_p_objc_addLoadImageFunc = NULL;
    rn_p_dispatch_get_main_queue = NULL;
    rn_p_dispatch_async_f = NULL;
    g_rn_main_queue = NULL;
    rn_p_cf_runloop_current = NULL;
    rn_p_cf_runloop_main = NULL;
    g_rn_cls_nsthread = NULL;
    g_rn_sel_currentThread = NULL;
    g_rn_sel_isMainThread = NULL;
    g_rn_sel_name = NULL;
    g_rn_sel_utf8String = NULL;
    g_rn_sel_getCFRunLoop = NULL;
    g_rn_sel_respondsToSelector = NULL;
    g_rn_sel_localizedDescription = NULL;
    g_rn_sel_absoluteString = NULL;
    g_rn_sel_description = NULL;
    g_rn_orig_inst_start = NULL;
    g_rn_orig_inst_load_bundle = NULL;
    g_rn_orig_inst_handle_err = NULL;
    g_rn_orig_inst_bundle_err = NULL;
    g_rn_orig_inst_js_err = NULL;
    g_rn_orig_inst_invalidate = NULL;
    g_rn_orig_inst_dealloc = NULL;
    g_rn_orig_jst_run_runloop = NULL;
    g_rn_orig_jst_start = NULL;
    g_rn_orig_jst_dispatch = NULL;
    g_rn_orig_jst_handle_err = NULL;
    g_rn_orig_jst_try = NULL;
    g_rn_orig_tmm_install = NULL;
    g_rn_orig_dl_init = NULL;
    g_rn_orig_dl_add_runloop = NULL;
    g_rn_orig_dl_register = NULL;
    g_rn_orig_dl_js_update = NULL;
    g_rn_orig_dl_invalidate = NULL;
    g_rn_orig_host_start = NULL;
    g_rn_orig_host_did_init_rt = NULL;
    g_rn_orig_host_dealloc = NULL;
    g_rn_orig_exc_fatal = NULL;
    g_rn_orig_exc_fatal_ex = NULL;
    g_rn_orig_exc_js = NULL;
    g_rn_syms_resolved = 0;
    g_rn_hooks = 0;
    g_rn_hooks_pub = 0;
    g_rn_classes = 0;
    g_rn_classes_pub = 0;
    g_rn_events = 0;
    g_rn_dispatch_calls = 0;
    g_rn_try_calls = 0;
    g_rn_js_update_calls = 0;
    g_rn_watcher_registered = 0;
    g_rn_in_register = 0;
    g_rn_reinstall_queued = 0;
    g_rn_symbols_probed = 0;
    g_rn_sym_rct_fatal = NULL;
    g_rn_sym_rct_set_fatal = NULL;
    g_rn_installing = 0;
}
#endif
