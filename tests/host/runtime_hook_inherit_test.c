/*
 * tests/host/runtime_hook_inherit_test.c - Regression: CADisplayLink inherits
 * -init from NSObject in 23G90 QuartzCore. The cadisplay hook must add its own
 * -[CADisplayLink init] and leave -[NSObject init] untouched for every other
 * class. (The TLV table part lives in tlv_table_test.c.)
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* ---- Part 1: cadisplay.c NSObject -init inheritance clobber proof ---- */
#include "cadisplay.h"
#include "iosurface.h"

/* Minimal present.c / iosurface.c stubs required by cadisplay.c */
int present_connected(void) { return 0; }
uint8_t *present_framebuffer(int index) { (void)index; return NULL; }
uint32_t present_stride(void) { return 0; }
int present_present(int index, const isws_rect_t *d, uint32_t c) { (void)index; (void)d; (void)c; return -1; }
uint64_t present_present_count(void) { return 0; }
void present_last_vsync(int64_t *t, uint64_t *f) { if (t) *t = -1; if (f) *f = 0; }
int present_wait_vsync(int64_t *vsync_ns_out, int timeout_ms) { (void)vsync_ns_out; (void)timeout_ms; return -1; }
uint64_t present_last_frame_id(void) { return 0; }
int ag_note_display_tick(int64_t t) { (void)t; return 0; }
int iosurface_find_by_id(uint32_t id, uint32_t *w, uint32_t *h, uint32_t *bpr, uint32_t *fmt, void **addr, size_t *sz) {
    (void)id; (void)w; (void)h; (void)bpr; (void)fmt; (void)addr; (void)sz; return -1;
}
int iosurface_get_surface(uint32_t surface_id, iosurface_surface *out) { (void)surface_id; (void)out; return -1; }
int iosurface_fd(uint32_t surface_id, int *fd_out) { (void)surface_id; (void)fd_out; return -1; }
uint32_t iosurface_surface_count(void) { return 0; }

typedef struct fake_method {
    const char *name;
    void *imp;
} fake_method_t;

typedef struct fake_class {
    const char *name;
    struct fake_class *super;
    fake_method_t inst[64];
    size_t n_inst;
    fake_method_t cls[16];
    size_t n_cls;
} fake_class_t;

static int g_nsobject_init_calls = 0;
static void *orig_nsobject_init(void *self, void *sel) {
    (void)sel;
    g_nsobject_init_calls++;
    return self;
}
static void *orig_noop(void *self, void *sel) { (void)sel; return self; }
static int g_dummy_main_q = 1;

static fake_class_t g_cls_nsobject = { .name = "NSObject", .super = NULL };
static fake_class_t g_cls_cadisplaylink = { .name = "CADisplayLink", .super = &g_cls_nsobject };

static void *mock_sel(const char *name) {
    static char sels[128][64];
    static size_t nsels = 0;
    for (size_t i = 0; i < nsels; i++) if (!strcmp(sels[i], name)) return sels[i];
    assert(nsels < 128);
    snprintf(sels[nsels], sizeof(sels[0]), "%s", name);
    return sels[nsels++];
}
static const char *mock_sel_name(void *s) { return (const char *)s; }
static void *mock_get_class(const char *n) {
    if (!strcmp(n, "NSObject")) return &g_cls_nsobject;
    if (!strcmp(n, "CADisplayLink")) return &g_cls_cadisplaylink;
    return NULL;
}
static void *mock_inst_method(void *c, void *sel) {
    const char *name = (const char *)sel;
    for (fake_class_t *cur = (fake_class_t *)c; cur; cur = cur->super) {
        for (size_t i = 0; i < cur->n_inst; i++) {
            if (!strcmp(cur->inst[i].name, name)) return &cur->inst[i];
        }
    }
    return NULL;
}
static void *mock_cls_method(void *c, void *sel) {
    const char *name = (const char *)sel;
    for (fake_class_t *cur = (fake_class_t *)c; cur; cur = cur->super) {
        for (size_t i = 0; i < cur->n_cls; i++) {
            if (!strcmp(cur->cls[i].name, name)) return &cur->cls[i];
        }
    }
    return NULL;
}
static void *mock_get_imp(void *m) { return ((fake_method_t *)m)->imp; }
static void *mock_set_imp(void *m, void *imp) {
    void *prev = ((fake_method_t *)m)->imp;
    ((fake_method_t *)m)->imp = imp;
    return prev;
}
static int mock_add_method(void *c, void *sel, void *imp, const char *types) {
    (void)types;
    fake_class_t *fc = (fake_class_t *)c;
    const char *name = (const char *)sel;
    for (size_t i = 0; i < fc->n_inst; i++) if (!strcmp(fc->inst[i].name, name)) return 0;
    fc->inst[fc->n_inst++] = (fake_method_t){ name, imp };
    return 1;
}
static void *mock_create_inst(void *c, size_t extra) { (void)c; (void)extra; return calloc(1, 32); }
static void *mock_retain(void *o) { return o; }
static void mock_release(void *o) { (void)o; }
static void mock_async(void *q, void *ctx, void (*fn)(void *)) { (void)q; (void)ctx; (void)fn; }
static void *mock_dlsym(const char *sym) {
    if (!strcmp(sym, "objc_getClass")) return (void *)mock_get_class;
    if (!strcmp(sym, "sel_registerName")) return (void *)mock_sel;
    if (!strcmp(sym, "sel_getName")) return (void *)mock_sel_name;
    if (!strcmp(sym, "class_getClassMethod")) return (void *)mock_cls_method;
    if (!strcmp(sym, "class_getInstanceMethod")) return (void *)mock_inst_method;
    if (!strcmp(sym, "method_setImplementation")) return (void *)mock_set_imp;
    if (!strcmp(sym, "method_getImplementation")) return (void *)mock_get_imp;
    if (!strcmp(sym, "class_addMethod")) return (void *)mock_add_method;
    if (!strcmp(sym, "class_createInstance")) return (void *)mock_create_inst;
    if (!strcmp(sym, "objc_retain")) return (void *)mock_retain;
    if (!strcmp(sym, "objc_release")) return (void *)mock_release;
    if (!strcmp(sym, "_dispatch_main_q")) return &g_dummy_main_q;
    if (!strcmp(sym, "dispatch_async_f")) return (void *)mock_async;
    if (!strcmp(sym, "objc_msgSend")) return (void *)orig_noop;
    return NULL;
}

static void add_inst(fake_class_t *fc, const char *name, void *imp) {
    fc->inst[fc->n_inst++] = (fake_method_t){ name, imp };
}
static void add_cls(fake_class_t *fc, const char *name, void *imp) {
    fc->cls[fc->n_cls++] = (fake_method_t){ name, imp };
}

static void test_cadisplay_keeps_nsobject_init(void) {
    static const cdl_ops_t ops = { .dlsym_fn = mock_dlsym };
    g_cls_nsobject.n_inst = 0;
    g_cls_cadisplaylink.n_inst = 0;
    g_cls_cadisplaylink.n_cls = 0;

    /* Real 23G90 layout: NSObject defines -init & -dealloc; CADisplayLink does NOT define -init! */
    add_inst(&g_cls_nsobject, "init", (void *)orig_nsobject_init);
    add_inst(&g_cls_nsobject, "dealloc", (void *)orig_noop);

    add_cls(&g_cls_cadisplaylink, "displayLinkWithDisplay:target:selector:", (void *)orig_noop);
    add_cls(&g_cls_cadisplaylink, "displayLinkWithTarget:selector:", (void *)orig_noop);
    const char *req_inst[] = {
        "addToRunLoop:forMode:", "removeFromRunLoop:forMode:", "invalidate",
        "timestamp", "duration", "targetTimestamp", "isPaused", "setPaused:",
        "preferredFramesPerSecond", "setPreferredFramesPerSecond:",
    };
    for (size_t i = 0; i < sizeof(req_inst) / sizeof(req_inst[0]); i++) {
        add_inst(&g_cls_cadisplaylink, req_inst[i], (void *)orig_noop);
    }

    cadisplay_link_test_configure(&ops);
    assert(cadisplay_link_install_hooks() == 0);

    /* -[NSObject init] keeps its IMP and still runs for any other class. */
    void *ns_init_m = mock_inst_method(&g_cls_nsobject, mock_sel("init"));
    assert(mock_get_imp(ns_init_m) == (void *)orig_nsobject_init);
    ((void *(*)(void *, void *))mock_get_imp(ns_init_m))((void *)0x1234, mock_sel("init"));
    assert(g_nsobject_init_calls == 1);
    /* CADisplayLink now owns an -init of its own. */
    int own = 0;
    for (size_t i = 0; i < g_cls_cadisplaylink.n_inst; i++)
        if (!strcmp(g_cls_cadisplaylink.inst[i].name, "init")) own = 1;
    assert(own);
    void *cdl_init = mock_get_imp(mock_inst_method(&g_cls_cadisplaylink, mock_sel("init")));
    assert(cdl_init != (void *)orig_nsobject_init);
    printf("runtime_hook_inherit: -[NSObject init] intact, CADisplayLink has its own -init\n");
}

int main(void) {
    test_cadisplay_keeps_nsobject_init();
    return 0;
}
