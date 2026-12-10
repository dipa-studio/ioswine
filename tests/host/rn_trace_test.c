/* rn_trace_test.c: host unit test for opt-in React Native tracer (plain + ASan/UBSan). */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rn_trace.h"

/* --- Mock ObjC + libdispatch + CFRunLoop runtime ------------------- */

typedef struct {
    const char *kind;
    const char *text;
    void *cfrl;
    int is_main;
} mock_obj;

typedef struct {
    void *cls;
    int is_class;
    const char *sel;
    void *imp;
} mock_method;

static struct { int d; } g_cls_nsobject;
static struct { int d; } g_cls_nsthread;
static struct { int d; } g_cls_inst;
static struct { int d; } g_cls_jst;
static struct { int d; } g_cls_tmm;
static struct { int d; } g_cls_dl;
static struct { int d; } g_cls_host;
static struct { int d; } g_cls_exc;
static struct { int d; } g_mock_main_q;

/* Simulates libobjc's non-recursive _runtimeLock (os_unfair_lock).
 * Held during objc_addLoadImageFunc registration and during image loads;
 * any ObjC runtime call while held aborts (reproducing the zeus SIGTRAP). */
static int g_mock_runtime_lock;

static int g_rn_loaded;
static int g_host_loaded;
static int g_omit_inst_handle_err;
static int g_dlsym_calls;
static int g_add_load_calls;
static const char *g_env_trace;
static uint64_t g_cur_tid;
static void *g_main_cfrl = (void *)0x10001000;
static void *g_js_cfrl = (void *)0x20002000;
static void *g_cur_cfrl;
static mock_obj g_cur_thread;
static void (*g_load_cb)(const void *);

typedef struct {
    void (*fn)(void *);
    void *ctx;
} main_q_item;
static main_q_item g_main_q_items[16];
static int g_main_q_len;

static char g_log_buf[65536];
static size_t g_log_len;

/* Call counters + captured args for original IMPs */
static int g_orig_calls[24];
static const void *g_last_arg1;
static void *g_last_arg2;
static void *g_last_arg3;
static double g_last_eid;
static int g_last_fatal;

static void orig_inst_start(void *s, void *c) { (void)s; (void)c; g_orig_calls[0]++; }
static void orig_inst_load(void *s, void *c, void *u) { (void)s; (void)c; g_last_arg1 = u; g_orig_calls[1]++; }
static void orig_inst_herr(void *s, void *c, void *e) { (void)s; (void)c; g_last_arg1 = e; g_orig_calls[2]++; }
static void orig_inst_berr(void *s, void *c, void *e) { (void)s; (void)c; g_last_arg1 = e; g_orig_calls[3]++; }
static void orig_inst_jserr(void *s, void *c, const void *e, void *rt) { (void)s; (void)c; g_last_arg1 = e; g_last_arg2 = rt; g_orig_calls[4]++; }
static void orig_inst_inv(void *s, void *c) { (void)s; (void)c; g_orig_calls[5]++; }
static void orig_inst_dealloc(void *s, void *c) { (void)s; (void)c; g_orig_calls[6]++; }
static void orig_jst_run(void *s, void *c) { (void)s; (void)c; g_orig_calls[7]++; }
static void orig_jst_start(void *s, void *c) { (void)s; (void)c; g_orig_calls[8]++; }
static void orig_jst_disp(void *s, void *c, void *blk) { (void)s; (void)c; g_last_arg1 = blk; g_orig_calls[9]++; }
static void orig_jst_herr(void *s, void *c, void *e) { (void)s; (void)c; g_last_arg1 = e; g_orig_calls[10]++; }
static void orig_tmm_install(void *s, void *c, void *rt) { (void)s; (void)c; g_last_arg1 = rt; g_orig_calls[11]++; }
static void *orig_dl_init(void *s, void *c) { (void)c; g_orig_calls[12]++; return s; }
static void orig_dl_add(void *s, void *c, void *rl) { (void)s; (void)c; g_last_arg1 = rl; g_orig_calls[13]++; }
static void orig_dl_reg(void *s, void *c, void *m, void *h) { (void)s; (void)c; g_last_arg1 = m; g_last_arg2 = h; g_orig_calls[14]++; }
static void orig_dl_upd(void *s, void *c, void *l) { (void)s; (void)c; g_last_arg1 = l; g_orig_calls[15]++; }
static void orig_dl_inv(void *s, void *c) { (void)s; (void)c; g_orig_calls[16]++; }
static void orig_host_start(void *s, void *c) { (void)s; (void)c; g_orig_calls[17]++; }
static void orig_host_did_init(void *s, void *c, void *i, void *rt) { (void)s; (void)c; g_last_arg1 = i; g_last_arg2 = rt; g_orig_calls[18]++; }
static void orig_host_dealloc(void *s, void *c) { (void)s; (void)c; g_orig_calls[19]++; }
static void orig_exc_fatal(void *s, void *c, void *m, void *st, double eid, void *x) {
    (void)s; (void)c; (void)st; g_last_arg1 = m; g_last_eid = eid; g_last_arg3 = x; g_orig_calls[20]++;
}
static void orig_exc_fatal_ex(void *s, void *c, void *m, void *st, double eid) {
    (void)s; (void)c; (void)st; g_last_arg1 = m; g_last_eid = eid; g_orig_calls[21]++;
}
static void orig_exc_js(void *s, void *c, void *m, void *st, double eid, unsigned char f) {
    (void)s; (void)c; (void)st; g_last_arg1 = m; g_last_eid = eid; g_last_fatal = f; g_orig_calls[22]++;
}
static void orig_nsobject_dealloc(void *s, void *c) { (void)s; (void)c; g_orig_calls[23]++; }

static mock_method g_methods[32];
static size_t g_nmethods;
static int g_inst_dealloc_inherited;

static void init_methods(void) {
    size_t n = 0;
#define ADD_M(cl, isc, sname, fn) \
    do { g_methods[n++] = (mock_method){ (cl), (isc), (sname), (void *)(fn) }; } while (0)
    ADD_M(&g_cls_inst, 0, "_start", orig_inst_start);
    ADD_M(&g_cls_inst, 0, "_loadJSBundle:", orig_inst_load);
    if (!g_omit_inst_handle_err) {
        ADD_M(&g_cls_inst, 0, "_handleError:", orig_inst_herr);
    }
    ADD_M(&g_cls_inst, 0, "handleBundleLoadingError:", orig_inst_berr);
    ADD_M(&g_cls_inst, 0, "_handleJSError:withRuntime:", orig_inst_jserr);
    ADD_M(&g_cls_inst, 0, "invalidate", orig_inst_inv);
    if (!g_inst_dealloc_inherited) {
        ADD_M(&g_cls_inst, 0, "dealloc", orig_inst_dealloc);
    }
    ADD_M(&g_cls_nsobject, 0, "dealloc", orig_nsobject_dealloc);
    ADD_M(&g_cls_jst, 1, "runRunLoop", orig_jst_run);
    ADD_M(&g_cls_jst, 0, "startJSThread", orig_jst_start);
    ADD_M(&g_cls_jst, 0, "dispatchToJSThread:", orig_jst_disp);
    ADD_M(&g_cls_jst, 0, "_handleError:", orig_jst_herr);
    ADD_M(&g_cls_tmm, 0, "installJSBindings:", orig_tmm_install);
    ADD_M(&g_cls_dl, 0, "init", orig_dl_init);
    ADD_M(&g_cls_dl, 0, "addToRunLoop:", orig_dl_add);
    ADD_M(&g_cls_dl, 0, "registerModuleForFrameUpdates:withModuleHolder:", orig_dl_reg);
    ADD_M(&g_cls_dl, 0, "_jsThreadUpdate:", orig_dl_upd);
    ADD_M(&g_cls_dl, 0, "invalidate", orig_dl_inv);
    ADD_M(&g_cls_host, 0, "start", orig_host_start);
    ADD_M(&g_cls_host, 0, "instance:didInitializeRuntime:", orig_host_did_init);
    ADD_M(&g_cls_host, 0, "dealloc", orig_host_dealloc);
    ADD_M(&g_cls_exc, 0, "reportFatal:stack:exceptionId:extraDataAsJSON:", orig_exc_fatal);
    ADD_M(&g_cls_exc, 0, "reportFatalException:stack:exceptionId:", orig_exc_fatal_ex);
    ADD_M(&g_cls_exc, 0, "reportJsException:stack:exceptionId:isFatal:", orig_exc_js);
#undef ADD_M
    g_nmethods = n;
}

static const char *g_sels[64];
static int g_nsels;
static void *m_sel_registerName(const char *name) {
    for (int i = 0; i < g_nsels; ++i)
        if (!strcmp(g_sels[i], name)) return (void *)g_sels[i];
    assert(g_nsels < 64);
    g_sels[g_nsels] = strdup(name);
    return (void *)g_sels[g_nsels++];
}

static void *m_objc_getClass(const char *name) {
    assert(!g_mock_runtime_lock); /* non-recursive _runtimeLock check */
    if (!strcmp(name, "NSThread")) return &g_cls_nsthread;
    if (!g_rn_loaded) return NULL;
    if (!strcmp(name, "RCTInstance")) return &g_cls_inst;
    if (!strcmp(name, "RCTJSThreadManager")) return &g_cls_jst;
    if (!strcmp(name, "RCTTurboModuleManager")) return &g_cls_tmm;
    if (!strcmp(name, "RCTDisplayLink")) return &g_cls_dl;
    if (!strcmp(name, "RCTHost")) return g_host_loaded ? &g_cls_host : NULL;
    if (!strcmp(name, "RCTExceptionsManager")) return &g_cls_exc;
    return NULL;
}

static void *m_class_getSuperclass(void *cls) {
    assert(!g_mock_runtime_lock);
    if (cls == &g_cls_nsobject) return NULL;
    return &g_cls_nsobject;
}

static mock_method *find_method(void *cls, int is_class, const char *sel) {
    for (size_t i = 0; i < g_nmethods; ++i) {
        if (g_methods[i].cls == cls && g_methods[i].is_class == is_class &&
            !strcmp(g_methods[i].sel, sel)) {
            return &g_methods[i];
        }
    }
    if (cls != &g_cls_nsobject) return find_method(&g_cls_nsobject, is_class, sel);
    return NULL;
}

static void *m_class_getInstanceMethod(void *cls, void *sel) {
    assert(!g_mock_runtime_lock);
    return find_method(cls, 0, (const char *)sel);
}

static void *m_class_getClassMethod(void *cls, void *sel) {
    assert(!g_mock_runtime_lock);
    return find_method(cls, 1, (const char *)sel);
}

static void *m_method_getImplementation(void *m) {
    assert(!g_mock_runtime_lock);
    mock_method *mm = m;
    return mm->imp;
}

static void *m_method_setImplementation(void *m, void *imp) {
    assert(!g_mock_runtime_lock);
    mock_method *mm = m;
    void *old = mm->imp;
    mm->imp = imp;
    return old;
}

static mock_obj g_tmp_strs[16];
static unsigned g_tmp_idx;
static mock_obj *make_str(const char *s) {
    mock_obj *o = &g_tmp_strs[g_tmp_idx++ & 15u];
    o->kind = "NSString";
    o->text = s;
    o->cfrl = NULL;
    o->is_main = 0;
    return o;
}

static void *m_objc_msgSend(void *obj, void *sel, void *a1) {
    assert(obj != (void *)0xdeadbeef); /* must never send ObjC msg to C++ pointer */
    const char *s = sel;
    if (obj == &g_cls_nsthread && !strcmp(s, "currentThread")) return &g_cur_thread;
    mock_obj *o = obj;
    if (!strcmp(s, "respondsToSelector:")) {
        const char *q = a1;
        if (!strcmp(o->kind, "NSString")) return (void *)(uintptr_t)(!strcmp(q, "UTF8String"));
        if (!strcmp(o->kind, "NSError"))
            return (void *)(uintptr_t)(!strcmp(q, "localizedDescription") || !strcmp(q, "description"));
        if (!strcmp(o->kind, "NSURL"))
            return (void *)(uintptr_t)(!strcmp(q, "absoluteString") || !strcmp(q, "description"));
        if (!strcmp(o->kind, "NSRunLoop")) return (void *)(uintptr_t)(!strcmp(q, "getCFRunLoop"));
        if (!strcmp(o->kind, "NSThread"))
            return (void *)(uintptr_t)(!strcmp(q, "name") || !strcmp(q, "isMainThread"));
        return (void *)0;
    }
    if (!strcmp(s, "UTF8String")) return (void *)o->text;
    if (!strcmp(s, "localizedDescription") || !strcmp(s, "absoluteString") || !strcmp(s, "description"))
        return make_str(o->text);
    if (!strcmp(s, "getCFRunLoop")) return o->cfrl;
    if (!strcmp(s, "name")) return o->text ? make_str(o->text) : NULL;
    if (!strcmp(s, "isMainThread")) return (void *)(uintptr_t)(o->is_main ? 1 : 0);
    return NULL;
}

static void m_dispatch_async_f(void *q, void *ctx, void (*work)(void *)) {
    assert(q == &g_mock_main_q && work != NULL);
    assert(g_main_q_len < 16);
    g_main_q_items[g_main_q_len++] = (main_q_item){ work, ctx };
}

static int drain_main_queue(void) {
    int ran = 0;
    while (ran < g_main_q_len) {
        main_q_item item = g_main_q_items[ran++];
        item.fn(item.ctx);
    }
    g_main_q_len = 0;
    return ran;
}

static void m_addLoadImageFunc(void (*f)(const void *)) {
    g_add_load_calls++;
    g_load_cb = f;
    /* Mirrors real 23G90 libobjc: holds _runtimeLock across synchronous
     * notification of already-loaded images. */
    g_mock_runtime_lock = 1;
    f((const void *)0x180000000ULL);
    f((const void *)0x100000000ULL);
    g_mock_runtime_lock = 0;
}

static void fire_image_load(const void *mh) {
    assert(g_load_cb != NULL);
    g_mock_runtime_lock = 1;
    g_load_cb(mh);
    g_mock_runtime_lock = 0;
}

static void *m_cf_current(void) { return g_cur_cfrl; }
static void *m_cf_main(void) { return g_main_cfrl; }
static void m_rct_fatal_dummy(void) {}

static void *m_dlsym(const char *n) {
    g_dlsym_calls++;
    if (!strcmp(n, "objc_getClass")) return (void *)m_objc_getClass;
    if (!strcmp(n, "class_getSuperclass")) return (void *)m_class_getSuperclass;
    if (!strcmp(n, "sel_registerName")) return (void *)m_sel_registerName;
    if (!strcmp(n, "class_getInstanceMethod")) return (void *)m_class_getInstanceMethod;
    if (!strcmp(n, "class_getClassMethod")) return (void *)m_class_getClassMethod;
    if (!strcmp(n, "method_getImplementation")) return (void *)m_method_getImplementation;
    if (!strcmp(n, "method_setImplementation")) return (void *)m_method_setImplementation;
    if (!strcmp(n, "objc_msgSend")) return (void *)m_objc_msgSend;
    if (!strcmp(n, "objc_addLoadImageFunc")) return (void *)m_addLoadImageFunc;
    if (!strcmp(n, "dispatch_async_f")) return (void *)m_dispatch_async_f;
    if (!strcmp(n, "_dispatch_main_q")) return (void *)&g_mock_main_q;
    if (!strcmp(n, "CFRunLoopGetCurrent")) return (void *)m_cf_current;
    if (!strcmp(n, "CFRunLoopGetMain")) return (void *)m_cf_main;
    if (!strcmp(n, "RCTFatal")) return (void *)m_rct_fatal_dummy;
    return NULL;
}

static const char *m_getenv(const char *n) {
    return !strcmp(n, "IOSWINE_RN_TRACE") ? g_env_trace : NULL;
}

static void m_log(const char *s, size_t n) {
    assert(g_log_len + n + 1 < sizeof(g_log_buf));
    memcpy(g_log_buf + g_log_len, s, n);
    g_log_len += n;
    g_log_buf[g_log_len] = '\0';
}

static uint64_t m_gettid(void) { return g_cur_tid; }

static const rn_trace_ops_t g_ops = { m_dlsym, m_getenv, m_log, m_gettid };

static void reset(void) {
    memset(g_orig_calls, 0, sizeof(g_orig_calls));
    g_last_arg1 = NULL;
    g_last_arg2 = NULL;
    g_last_arg3 = NULL;
    g_last_eid = 0.0;
    g_last_fatal = 0;
    g_mock_runtime_lock = 0;
    g_rn_loaded = 1;
    g_host_loaded = 1;
    g_omit_inst_handle_err = 0;
    g_dlsym_calls = 0;
    g_add_load_calls = 0;
    g_env_trace = NULL;
    g_cur_tid = 4201;
    g_cur_cfrl = g_main_cfrl;
    g_cur_thread = (mock_obj){ "NSThread", "main", NULL, 1 };
    g_load_cb = NULL;
    g_main_q_len = 0;
    g_log_len = 0;
    g_log_buf[0] = '\0';
    g_inst_dealloc_inherited = 0;
    init_methods();
    rn_trace_test_configure(&g_ops);
}

int main(void) {
    /* 1. Strict env gate: unset or non-"1" -> zero dlsym calls, zero hooks, zero logs. */
    static const char *const disabled_vals[] = { NULL, "", "0", "true", "10", " 1" };
    for (size_t i = 0; i < sizeof(disabled_vals) / sizeof(disabled_vals[0]); ++i) {
        reset();
        g_env_trace = disabled_vals[i];
        assert(rn_trace_install_hooks() == -1);
        assert(g_dlsym_calls == 0);
        assert(rn_trace_installed_mask() == 0);
        assert(g_log_len == 0);
    }

    /* 2. Exact Discord 357.0 zeus crash regression:
     *    All 6 classes are already loaded, but -[RCTInstance _handleError:] is absent
     *    (mask = 0x7ffffb). Must NOT re-enter libobjc or even register a watcher. */
    reset();
    g_env_trace = "1";
    g_omit_inst_handle_err = 1;
    init_methods();
    assert(rn_trace_install_hooks() == 0);
    assert(rn_trace_installed_mask() == (RN_TRACE_HOOK_ALL & ~RN_TRACE_HOOK_INST_HANDLE_ERR));
    assert(g_add_load_calls == 0);
    assert(g_main_q_len == 0);

    /* 3. Lazy image load with non-recursive _runtimeLock held during BOTH
     *    objc_addLoadImageFunc registration and later dynamic image load. */
    reset();
    g_env_trace = "1";
    g_rn_loaded = 0;
    assert(rn_trace_install_hooks() == -1);
    assert(rn_trace_installed_mask() == 0);
    assert(g_add_load_calls == 1);
    assert(g_load_cb != NULL);
    /* Registration callbacks must be ignored (zero queued async retries). */
    assert(g_main_q_len == 0);

    /* Simulate partial framework load (5/6 classes, RCTHost still absent) under _runtimeLock. */
    g_rn_loaded = 1;
    g_host_loaded = 0;
    fire_image_load((const void *)0x100000000ULL);
    fire_image_load((const void *)0x100004000ULL); /* coalesced to 1 main-queue item */
    assert(g_main_q_len == 1);
    assert(rn_trace_installed_mask() == 0); /* nothing touched inside _runtimeLock */
    assert(drain_main_queue() == 1);
    assert((rn_trace_installed_mask() & RN_TRACE_HOOK_INST_START) != 0);
    assert((rn_trace_installed_mask() & RN_TRACE_HOOK_HOST_START) == 0);

    /* Now RCTHost loads later under _runtimeLock -> queued on main queue -> installs rest. */
    g_host_loaded = 1;
    fire_image_load((const void *)0x100008000ULL);
    assert(g_main_q_len == 1);
    assert(drain_main_queue() == 1);
    assert(rn_trace_installed_mask() == RN_TRACE_HOOK_ALL);
    assert(strstr(g_log_buf, "[rn-trace] hooks installed mask=0x7fffff") != NULL);
    assert(strstr(g_log_buf, "RCTFatal=0x") != NULL);
    assert(strstr(g_log_buf, "RCTFatal=0x0 ") == NULL);
    /* Once all 6 classes are probed, further image loads do not enqueue work. */
    fire_image_load((const void *)0x10000c000ULL);
    assert(g_main_q_len == 0);

    /* 4. Invoke hooked lifecycle, runloop, display-link, and error methods on JS + main threads. */
    g_log_len = 0;
    g_log_buf[0] = '\0';

    /* Main thread: RCTHost start, RCTInstance _start */
    mock_method *m = find_method(&g_cls_host, 0, "start");
    ((void (*)(void *, void *))m->imp)((void *)0xaaa1, m_sel_registerName("start"));
    m = find_method(&g_cls_inst, 0, "_start");
    ((void (*)(void *, void *))m->imp)((void *)0xbbb1, m_sel_registerName("_start"));
    assert(g_orig_calls[17] == 1 && g_orig_calls[0] == 1);
    assert(strstr(g_log_buf, "[rn-trace] -[RCTHost start] enter self=0xaaa1 tid=4201 main=1 cfrl=0x10001000 thread=main") != NULL);
    assert(strstr(g_log_buf, "[rn-trace] -[RCTInstance _start] enter self=0xbbb1 tid=4201 main=1 cfrl=0x10001000 thread=main") != NULL);

    /* Switch to JS thread */
    g_cur_tid = 4202;
    g_cur_cfrl = g_js_cfrl;
    g_cur_thread = (mock_obj){ "NSThread", "com.facebook.react.runtime.JavaScript", NULL, 0 };

    /* +[RCTJSThreadManager runRunLoop] */
    m = find_method(&g_cls_jst, 1, "runRunLoop");
    ((void (*)(void *, void *))m->imp)(&g_cls_jst, m_sel_registerName("runRunLoop"));
    assert(g_orig_calls[7] == 1);
    assert(strstr(g_log_buf, "+[RCTJSThreadManager runRunLoop] enter") != NULL);
    assert(strstr(g_log_buf, "tid=4202 main=0 cfrl=0x20002000 thread=com.facebook.react.runtime.JavaScript") != NULL);

    /* -[RCTTurboModuleManager installJSBindings:] */
    m = find_method(&g_cls_tmm, 0, "installJSBindings:");
    ((void (*)(void *, void *, void *))m->imp)((void *)0xccc1, m_sel_registerName("installJSBindings:"), (void *)0x5555);
    assert(g_orig_calls[11] == 1 && g_last_arg1 == (void *)0x5555);
    assert(strstr(g_log_buf, "-[RCTTurboModuleManager installJSBindings:] enter") != NULL);

    /* -[RCTDisplayLink init] + -[RCTDisplayLink addToRunLoop:] */
    m = find_method(&g_cls_dl, 0, "init");
    void *dl_res = ((void *(*)(void *, void *))m->imp)((void *)0xddd1, m_sel_registerName("init"));
    assert(dl_res == (void *)0xddd1 && g_orig_calls[12] == 1);

    mock_obj js_nsrl = { "NSRunLoop", NULL, g_js_cfrl, 0 };
    m = find_method(&g_cls_dl, 0, "addToRunLoop:");
    ((void (*)(void *, void *, void *))m->imp)((void *)0xddd1, m_sel_registerName("addToRunLoop:"), &js_nsrl);
    assert(g_orig_calls[13] == 1 && g_last_arg1 == &js_nsrl);
    assert(strstr(g_log_buf, "-[RCTDisplayLink addToRunLoop:] self=0xddd1 tid=4202 main=0 cfrl=0x20002000") != NULL);
    assert(strstr(g_log_buf, "arg_cfrl=0x20002000 arg_main=0") != NULL);

    /* -[RCTInstance _loadJSBundle:] */
    mock_obj bundle_url = { "NSURL", "file:///Discord.app/main.jsbundle", NULL, 0 };
    m = find_method(&g_cls_inst, 0, "_loadJSBundle:");
    ((void (*)(void *, void *, void *))m->imp)((void *)0xbbb1, m_sel_registerName("_loadJSBundle:"), &bundle_url);
    assert(g_orig_calls[1] == 1 && g_last_arg1 == &bundle_url);
    assert(strstr(g_log_buf, "\"file:///Discord.app/main.jsbundle\"") != NULL);

    /* Error hooks: NSError description sanitization + C++ pointer safety + double eid ABI */
    mock_obj err1 = { "NSError", "JSI bind failed\nline2", NULL, 0 };
    m = find_method(&g_cls_jst, 0, "_handleError:");
    ((void (*)(void *, void *, void *))m->imp)((void *)0xeee1, m_sel_registerName("_handleError:"), &err1);
    assert(g_orig_calls[10] == 1 && g_last_arg1 == &err1);
    assert(strstr(g_log_buf, "-[RCTJSThreadManager _handleError:]") != NULL);
    assert(strstr(g_log_buf, "\"JSI bind failed line2\"") != NULL);

    m = find_method(&g_cls_inst, 0, "_handleError:");
    ((void (*)(void *, void *, void *))m->imp)((void *)0xbbb1, m_sel_registerName("_handleError:"), &err1);
    assert(g_orig_calls[2] == 1);

    m = find_method(&g_cls_inst, 0, "handleBundleLoadingError:");
    ((void (*)(void *, void *, void *))m->imp)((void *)0xbbb1, m_sel_registerName("handleBundleLoadingError:"), &err1);
    assert(g_orig_calls[3] == 1);

    /* C++ ProcessedError pointer (0xdeadbeef): must NOT be sent ObjC messages! */
    m = find_method(&g_cls_inst, 0, "_handleJSError:withRuntime:");
    ((void (*)(void *, void *, const void *, void *))m->imp)(
        (void *)0xbbb1, m_sel_registerName("_handleJSError:withRuntime:"),
        (const void *)0xdeadbeef, (void *)0x9999);
    assert(g_orig_calls[4] == 1 && g_last_arg1 == (const void *)0xdeadbeef && g_last_arg2 == (void *)0x9999);
    assert(strstr(g_log_buf, "err_ptr=0xdeadbeef") != NULL);

    /* RCTExceptionsManager double exceptionId ABI preservation */
    mock_obj exc_msg = { "NSString", "TypeError: undefined is not a function", NULL, 0 };
    m = find_method(&g_cls_exc, 0, "reportFatal:stack:exceptionId:extraDataAsJSON:");
    ((void (*)(void *, void *, void *, void *, double, void *))m->imp)(
        (void *)0xfff1, m_sel_registerName("reportFatal:stack:exceptionId:extraDataAsJSON:"),
        &exc_msg, NULL, 12.5, (void *)0x4321);
    assert(g_orig_calls[20] == 1 && g_last_eid == 12.5 && g_last_arg3 == (void *)0x4321);

    m = find_method(&g_cls_exc, 0, "reportFatalException:stack:exceptionId:");
    ((void (*)(void *, void *, void *, void *, double))m->imp)(
        (void *)0xfff1, m_sel_registerName("reportFatalException:stack:exceptionId:"),
        &exc_msg, NULL, 99.0);
    assert(g_orig_calls[21] == 1 && g_last_eid == 99.0);

    m = find_method(&g_cls_exc, 0, "reportJsException:stack:exceptionId:isFatal:");
    ((void (*)(void *, void *, void *, void *, double, unsigned char))m->imp)(
        (void *)0xfff1, m_sel_registerName("reportJsException:stack:exceptionId:isFatal:"),
        &exc_msg, NULL, 42.0, 1);
    assert(g_orig_calls[22] == 1 && g_last_eid == 42.0 && g_last_fatal == 1);
    assert(strstr(g_log_buf, "fatal=1 \"TypeError: undefined is not a function\"") != NULL);

    /* Dealloc logging works without touching CFRunLoop/NSThread */
    m = find_method(&g_cls_inst, 0, "dealloc");
    ((void (*)(void *, void *))m->imp)((void *)0xbbb1, m_sel_registerName("dealloc"));
    assert(g_orig_calls[6] == 1);
    assert(strstr(g_log_buf, "-[RCTInstance dealloc] self=0xbbb1 tid=4202\n") != NULL);

    /* 5. Rate limiting on high-frequency hooks */
    uint32_t ev_before = rn_trace_event_count();
    m = find_method(&g_cls_dl, 0, "_jsThreadUpdate:");
    for (int i = 0; i < 200; ++i) {
        ((void (*)(void *, void *, void *))m->imp)((void *)0xddd1, m_sel_registerName("_jsThreadUpdate:"), (void *)0x7777);
    }
    assert(g_orig_calls[15] == 200);
    /* Expect exactly 9 logged events: n=0..7 (8) + n=120 (1) */
    assert(rn_trace_event_count() - ev_before == 9u);

    /* 6. Inherited NSObject method protection: never swizzle NSObject's dealloc! */
    reset();
    g_env_trace = "1";
    g_inst_dealloc_inherited = 1;
    init_methods();
    assert(rn_trace_install_hooks() == 0);
    assert((rn_trace_installed_mask() & RN_TRACE_HOOK_INST_DEALLOC) == 0);
    mock_method *nso_dealloc = find_method(&g_cls_nsobject, 0, "dealloc");
    assert(nso_dealloc->imp == (void *)orig_nsobject_dealloc);

    /* 7. Idempotency + missing runtime symbols clean no-op */
    assert(rn_trace_install_hooks() == 0);
    rn_trace_test_configure(NULL);
    assert(rn_trace_install_hooks() == -1);

    printf("rn_trace_test: OK (all checks passed)\n");
    return 0;
}
