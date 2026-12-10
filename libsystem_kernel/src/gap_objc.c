/* gap_objc.c: ObjC sources of [gap] telemetry (gap_log.h).
 *
 *   kind=unrecognized-selector name=<class> detail=<-|+><selector>
 *     -[NSObject doesNotRecognizeSelector:] and its class-side twin are
 *     wrapped: log, then tail into the original (which raises as before).
 *   kind=objc-exception name=<NSException name> detail=<reason>
 *     objc_setUncaughtExceptionHandler is chained: log, flush the gap
 *     counts (the process is about to terminate), then call the previous
 *     handler (CoreFoundation's, which runs NSSetUncaughtExceptionHandler).
 *
 * Installed from __libkernel_init_late and re-checked once on the main
 * queue, after CoreFoundation has attached its NSObject category and set
 * its own uncaught handler. IOSWINE_GAP_LOG=0 skips the install. */
#include "gap_log.h"

#if defined(__aarch64__) && !defined(__linux__)
#include "linux.h"

extern const char *lsk_getenv(const char *name);

#define GAPOBJC_GAPIS_ADDR     0x1ec954040ULL
#define GAPOBJC_GAPIS_OBJ_DISC 0x63faULL
#define GAPOBJC_SLOT_DLSYM     16ULL
#define GAPOBJC_DIV_DLSYM      0x839dULL

typedef void (*gapobjc_uncaught_fn)(void *exc);

static void *(*go_objc_getClass)(const char *);
static void *(*go_sel_registerName)(const char *);
static const char *(*go_sel_getName)(void *);
static void *(*go_class_getInstanceMethod)(void *, void *);
static void *(*go_method_getImplementation)(void *);
static void *(*go_method_setImplementation)(void *, void *);
static const char *(*go_object_getClassName)(void *);
static void *(*go_object_getClass)(void *);
static int (*go_class_isMetaClass)(void *);
static gapobjc_uncaught_fn (*go_set_uncaught)(gapobjc_uncaught_fn);
static void *go_msgSend;
static void (*go_dispatch_async_f)(void *, void *, void (*)(void *));
static void *go_main_q;

static void *g_orig_dnrs_inst;
static void *g_orig_dnrs_cls;
static gapobjc_uncaught_fn g_prev_uncaught;
static int g_resolved;

static uint64_t go_strip(const void *p) {
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0" : "+r"(v));
    return v;
}

static void *go_sign_fn(void *p) {
    if (!p) return 0;
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
}

static __attribute__((noinline)) void *go_dlsym(const char *name) {
    uint64_t obj = *(volatile uint64_t *)GAPOBJC_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return 0;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (GAPOBJC_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + GAPOBJC_SLOT_DLSYM * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (GAPOBJC_DIV_DLSYM << 48);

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

#define GO_RESOLVE(var, sym) (var = (__typeof__(var))go_sign_fn(go_dlsym(sym)))

static int go_resolve(void) {
    if (g_resolved) return g_resolved > 0;
    GO_RESOLVE(go_objc_getClass, "objc_getClass");
    GO_RESOLVE(go_sel_registerName, "sel_registerName");
    GO_RESOLVE(go_sel_getName, "sel_getName");
    GO_RESOLVE(go_class_getInstanceMethod, "class_getInstanceMethod");
    GO_RESOLVE(go_method_getImplementation, "method_getImplementation");
    GO_RESOLVE(go_method_setImplementation, "method_setImplementation");
    GO_RESOLVE(go_object_getClassName, "object_getClassName");
    GO_RESOLVE(go_object_getClass, "object_getClass");
    GO_RESOLVE(go_class_isMetaClass, "class_isMetaClass");
    GO_RESOLVE(go_set_uncaught, "objc_setUncaughtExceptionHandler");
    go_msgSend = go_sign_fn(go_dlsym("objc_msgSend"));
    GO_RESOLVE(go_dispatch_async_f, "dispatch_async_f");
    go_main_q = go_dlsym("_dispatch_main_q");
    g_resolved = (go_objc_getClass && go_sel_registerName && go_sel_getName && go_class_getInstanceMethod &&
                  go_method_getImplementation && go_method_setImplementation && go_object_getClassName &&
                  go_object_getClass && go_class_isMetaClass && go_set_uncaught && go_msgSend) ? 1 : -1;
    return g_resolved > 0;
}

/* ---------------- unrecognized selector ---------------- */

static void go_log_dnrs(void *self, void *sel, int class_side) {
    char detail[100];
    const char *s = sel ? go_sel_getName(sel) : 0;
    size_t n = 0;
    detail[n++] = class_side ? '+' : '-';
    while (s && *s && n + 1 < sizeof(detail)) detail[n++] = *s++;
    detail[n] = '\0';
    iosw_gap("unrecognized-selector", self ? go_object_getClassName(self) : "nil", detail, 0);
}

static void go_dnrs_inst(void *self, void *cmd, void *sel) {
    go_log_dnrs(self, sel, 0);
    void *orig = __atomic_load_n(&g_orig_dnrs_inst, __ATOMIC_ACQUIRE);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, sel);
}

static void go_dnrs_cls(void *self, void *cmd, void *sel) {
    go_log_dnrs(self, sel, 1);
    void *orig = __atomic_load_n(&g_orig_dnrs_cls, __ATOMIC_ACQUIRE);
    if (orig) ((void (*)(void *, void *, void *))orig)(self, cmd, sel);
}

/* Idempotent: wraps whatever IMP is current (CoreFoundation replaces
 * libobjc's root implementation when it attaches its NSObject category). */
static void go_hook_method(void *cls, void *sel, void *hook, void **orig_out) {
    void *m = cls ? go_class_getInstanceMethod(cls, sel) : 0;
    if (!m) return;
    void *wrapper = go_sign_fn(hook);
    void *cur = go_method_getImplementation(m);
    if (!cur || go_strip(cur) == go_strip(wrapper)) return;
    __atomic_store_n(orig_out, go_sign_fn(cur), __ATOMIC_RELEASE);
    void *old = go_method_setImplementation(m, wrapper);
    if (old && go_strip(old) != go_strip(cur) && go_strip(old) != go_strip(wrapper))
        __atomic_store_n(orig_out, go_sign_fn(old), __ATOMIC_RELEASE);
}

static void go_hook_dnrs(void) {
    void *nsobject = go_objc_getClass("NSObject");
    void *sel = go_sel_registerName("doesNotRecognizeSelector:");
    if (!nsobject || !sel) return;
    void *meta = go_object_getClass(nsobject);
    go_hook_method(nsobject, sel, (void *)go_dnrs_inst, &g_orig_dnrs_inst);
    /* The root metaclass inherits instance methods: only wrap a distinct
     * class-side method, never the instance one a second time. */
    if (meta && go_class_getInstanceMethod(meta, sel) != go_class_getInstanceMethod(nsobject, sel))
        go_hook_method(meta, sel, (void *)go_dnrs_cls, &g_orig_dnrs_cls);
}

/* ---------------- uncaught NSException ---------------- */

static const char *go_nsstring_utf8(void *obj, const char *getter) {
    void *(*send)(void *, void *) = (void *(*)(void *, void *))go_msgSend;
    void *str = obj ? send(obj, go_sel_registerName(getter)) : 0;
    return str ? (const char *)send(str, go_sel_registerName("UTF8String")) : 0;
}

static void go_uncaught(void *exc) {
    const char *name = go_nsstring_utf8(exc, "name");
    const char *reason = go_nsstring_utf8(exc, "reason");
    iosw_gap("objc-exception", name ? name : (exc ? go_object_getClassName(exc) : "nil"), reason, 0);
    iosw_gap_exit_flush();
    gapobjc_uncaught_fn prev = __atomic_load_n(&g_prev_uncaught, __ATOMIC_ACQUIRE);
    if (prev) prev(exc);
}

static void go_hook_uncaught(void) {
    gapobjc_uncaught_fn prev = go_set_uncaught(go_uncaught);
    if (prev && go_strip((const void *)prev) != go_strip((const void *)go_uncaught))
        __atomic_store_n(&g_prev_uncaught, prev, __ATOMIC_RELEASE);
}

static void go_main_recheck(void *unused) {
    (void)unused;
    go_hook_dnrs();
    go_hook_uncaught();
}

__attribute__((visibility("hidden"))) int gap_objc_install(void) {
    static int done;
    const char *v = lsk_getenv("IOSWINE_GAP_LOG");
    if (v && v[0] == '0' && !v[1]) return 0;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) return 0;
    if (!go_resolve()) return -1;
    go_hook_dnrs();
    go_hook_uncaught();
    if (go_dispatch_async_f && go_main_q)
        go_dispatch_async_f(go_main_q, 0, go_main_recheck);
    return 0;
}

#else

__attribute__((visibility("hidden"))) int gap_objc_install(void) { return 0; }

#endif
