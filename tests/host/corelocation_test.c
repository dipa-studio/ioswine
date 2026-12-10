/* corelocation_test.c: host test for CoreLocation & background-GPS stub. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "corelocation_stub.h"

typedef struct { const char *sel; int is_cls; void *imp; } cl_m_t;
static cl_m_t g_methods[32];
static int g_nmethods;
static char g_home[256];
static const char *g_env_status = NULL;

static struct { int dummy; } g_cls_cl, g_cls_nsstring, g_cls_nserror, g_cls_nsset, g_mgr1, g_mgr2, g_delegate, g_empty_set, g_main_q;
static void *g_cur_delegate = &g_delegate;
static int g_delegate_has_modern = 1;
static int g_delegate_has_legacy = 1;
static int g_auth_modern_calls;
static int g_auth_legacy_calls;
static int32_t g_auth_legacy_last_status = -1;
static int g_fail_calls;
static int64_t g_fail_code = -1;
static char g_fail_domain[64];
static int g_mgr_retains;
static int g_mgr_releases;
static int g_del_retains;
static int g_del_releases;
static int g_orig_set_delegate_calls;

/* Optional deferred dispatch queue to verify async main-queue delivery. */
static int g_defer_dispatch;
static void (*g_queued_fn[16])(void *);
static void *g_queued_ctx[16];
static int g_queued_n;

static void drain_main_queue(void) {
    while (g_queued_n > 0) {
        void (*fn)(void *) = g_queued_fn[0];
        void *ctx = g_queued_ctx[0];
        for (int i = 1; i < g_queued_n; i++) {
            g_queued_fn[i - 1] = g_queued_fn[i];
            g_queued_ctx[i - 1] = g_queued_ctx[i];
        }
        g_queued_n--;
        fn(ctx);
    }
}

static void m_orig_setDelegate(void *self, void *sel, void *delegate) {
    (void)self;
    (void)sel;
    g_orig_set_delegate_calls++;
    g_cur_delegate = delegate;
}

static void *m_objc_getClass(const char *name) {
    if (!strcmp(name, "CLLocationManager")) return &g_cls_cl;
    if (!strcmp(name, "NSString")) return &g_cls_nsstring;
    if (!strcmp(name, "NSError")) return &g_cls_nserror;
    if (!strcmp(name, "NSSet")) return &g_cls_nsset;
    return NULL;
}
static void *m_sel(const char *s) { return (void *)s; }
static void *m_get_method(void *cls, void *sel, int is_cls) {
    if (cls != &g_cls_cl) return NULL;
    for (int i = 0; i < g_nmethods; i++) {
        if (!strcmp(g_methods[i].sel, (const char *)sel) && g_methods[i].is_cls == is_cls)
            return &g_methods[i];
    }
    assert(g_nmethods < 32);
    void *orig = !strcmp((const char *)sel, "setDelegate:") ? (void *)m_orig_setDelegate : (void *)1;
    g_methods[g_nmethods] = (cl_m_t){ (const char *)sel, is_cls, orig };
    return &g_methods[g_nmethods++];
}
static void *m_find_imp(const char *sel, int is_cls) {
    for (int i = 0; i < g_nmethods; i++) {
        if (!strcmp(g_methods[i].sel, sel) && g_methods[i].is_cls == is_cls)
            return g_methods[i].imp;
    }
    return NULL;
}
static void *m_class_getClassMethod(void *c, void *s) { return m_get_method(c, s, 1); }
static void *m_class_getInstanceMethod(void *c, void *s) { return m_get_method(c, s, 0); }
static void *m_method_setImplementation(void *m, void *imp) {
    cl_m_t *mm = (cl_m_t *)m;
    void *old = mm->imp;
    mm->imp = imp;
    return old;
}
static void m_dispatch_async_f(void *q, void *ctx, void (*fn)(void *)) {
    assert(q == &g_main_q);
    if (g_defer_dispatch) {
        assert(g_queued_n < 16);
        g_queued_fn[g_queued_n] = fn;
        g_queued_ctx[g_queued_n] = ctx;
        g_queued_n++;
        return;
    }
    fn(ctx);
}

static void *m_msgSend(void *obj, void *sel_p, void *a1, int64_t a2, void *a3) {
    const char *sel = (const char *)sel_p;
    (void)a3;
    if (!strcmp(sel, "respondsToSelector:")) {
        const char *q = (const char *)a1;
        if (obj == &g_delegate) {
            if (!strcmp(q, "locationManagerDidChangeAuthorization:"))
                return (void *)(uintptr_t)g_delegate_has_modern;
            if (!strcmp(q, "locationManager:didChangeAuthorizationStatus:"))
                return (void *)(uintptr_t)g_delegate_has_legacy;
        }
        return (void *)1;
    }
    if (!strcmp(sel, "retain")) {
        if (obj == &g_mgr1 || obj == &g_mgr2) g_mgr_retains++;
        if (obj == &g_delegate) g_del_retains++;
        return obj;
    }
    if (!strcmp(sel, "release")) {
        if (obj == &g_mgr1 || obj == &g_mgr2) g_mgr_releases++;
        if (obj == &g_delegate) g_del_releases++;
        return NULL;
    }
    if (!strcmp(sel, "delegate")) return g_cur_delegate;
    if (!strcmp(sel, "locationManagerDidChangeAuthorization:")) { g_auth_modern_calls++; return NULL; }
    if (!strcmp(sel, "locationManager:didChangeAuthorizationStatus:")) {
        g_auth_legacy_calls++;
        g_auth_legacy_last_status = (int32_t)a2;
        return NULL;
    }
    if (!strcmp(sel, "stringWithUTF8String:")) return a1;
    if (!strcmp(sel, "errorWithDomain:code:userInfo:")) {
        snprintf(g_fail_domain, sizeof(g_fail_domain), "%s", (const char *)a1);
        g_fail_code = a2;
        return &g_cls_nserror;
    }
    if (!strcmp(sel, "locationManager:didFailWithError:")) { g_fail_calls++; return NULL; }
    if (!strcmp(sel, "set")) return &g_empty_set;
    return NULL;
}

static int g_no_dispatch;
static void *m_dlsym(const char *name) {
    if (!strcmp(name, "objc_getClass")) return (void *)m_objc_getClass;
    if (!strcmp(name, "sel_registerName")) return (void *)m_sel;
    if (!strcmp(name, "class_getClassMethod")) return (void *)m_class_getClassMethod;
    if (!strcmp(name, "class_getInstanceMethod")) return (void *)m_class_getInstanceMethod;
    if (!strcmp(name, "method_setImplementation")) return (void *)m_method_setImplementation;
    if (!strcmp(name, "objc_msgSend")) return (void *)m_msgSend;
    if (!strcmp(name, "dispatch_async_f")) return g_no_dispatch ? NULL : (void *)m_dispatch_async_f;
    if (!strcmp(name, "_dispatch_main_q")) return &g_main_q;
    return NULL;
}
static const char *m_getenv(const char *name) {
    if (!strcmp(name, "IOSWINE_LOCATION_STATUS")) return g_env_status;
    return NULL;
}
static int home_available = 1;
static const char *m_home(void) { return home_available ? g_home : NULL; }

int main(void) {
    char tmp[] = "/tmp/opencode/cl-test-XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    snprintf(g_home, sizeof(g_home), "%s", tmp);

    cl_ops_t ops = { m_dlsym, m_getenv, m_home, NULL };
    /* W13 L1: without dispatch_async_f the delegate callback would have to
     * run synchronously, so nothing is hooked. */
    g_no_dispatch = 1;
    corelocation_test_configure(&ops);
    assert(corelocation_install_hooks() == -1);
    assert(corelocation_installed_mask() == 0);
    g_no_dispatch = 0;
    corelocation_test_configure(&ops);
    assert(corelocation_install_hooks() == 0);
    assert(corelocation_installed_mask() == CL_HOOK_ALL);

    uint8_t (*fn_en)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_CLS_SERVICES_ENABLED);
    int32_t (*fn_auth)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_INST_AUTH_STATUS);
    void (*fn_set_bg)(void *, void *, uint8_t) = corelocation_test_hook_imp(CL_HOOK_SET_ALLOWS_BG);
    uint8_t (*fn_get_bg)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_GET_ALLOWS_BG);
    void (*fn_set_pause)(void *, void *, uint8_t) = corelocation_test_hook_imp(CL_HOOK_SET_PAUSES);
    uint8_t (*fn_get_pause)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_GET_PAUSES);
    void (*fn_req_wiu)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_REQ_WHEN_IN_USE);
    void (*fn_req_alw)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_REQ_ALWAYS);
    void (*fn_req_loc)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_REQ_LOCATION);
    void *(*fn_loc)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_GET_LOCATION);
    void *(*fn_regions)(void *, void *) = corelocation_test_hook_imp(CL_HOOK_GET_REGIONS);
    void (*fn_set_del)(void *, void *, void *) = m_find_imp("setDelegate:", 0);
    uint8_t (*fn_widget)(void *, void *) = m_find_imp("isAuthorizedForWidgetUpdates", 0);
    assert(fn_set_del != NULL && fn_widget != NULL);

    assert(fn_en(&g_cls_cl, NULL) == 1);
    assert(fn_widget(&g_mgr1, NULL) == 0);
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_NOT_DETERMINED);

    /* Background updates toggle safely per-instance without assertion */
    assert(fn_get_bg(&g_mgr1, NULL) == 0);
    fn_set_bg(&g_mgr1, NULL, 1);
    assert(fn_get_bg(&g_mgr1, NULL) == 1);
    assert(fn_get_bg(&g_mgr2, NULL) == 0);
    assert(fn_get_pause(&g_mgr1, NULL) == 1);
    fn_set_pause(&g_mgr1, NULL, 0);
    assert(fn_get_pause(&g_mgr1, NULL) == 0);

    /* WhenInUse -> repeated WhenInUse (SpeedTest onboarding) -> Always upgrade */
    fn_req_wiu(&g_mgr1, NULL);
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_AUTHORIZED_WHENINUSE);
    assert(g_auth_modern_calls == 1);

    /* Calling requestWhenInUseAuthorization again when already WhenInUse MUST still notify delegate */
    fn_req_wiu(&g_mgr1, NULL);
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_AUTHORIZED_WHENINUSE);
    assert(g_auth_modern_calls == 2);

    corelocation_test_reset_memory_state();
    home_available = 0;
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_NOT_DETERMINED);
    home_available = 1;
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_AUTHORIZED_WHENINUSE);

    fn_req_alw(&g_mgr1, NULL);
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_AUTHORIZED_ALWAYS);
    assert(g_auth_modern_calls == 3);

    corelocation_test_reset_memory_state();
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_AUTHORIZED_ALWAYS);

    /* Legacy-only delegate + deferred main-queue delivery (SpeedTest updateLocationAuthorizationDelegate) */
    g_delegate_has_modern = 0;
    g_delegate_has_legacy = 1;
    g_defer_dispatch = 1;
    g_cur_delegate = NULL;
    fn_req_wiu(&g_mgr1, NULL);
    assert(g_auth_legacy_calls == 0); /* not delivered synchronously */
    assert(g_queued_n == 1);
    g_cur_delegate = &g_delegate; /* attached after requestWhenInUseAuthorization, before main queue drains */
    drain_main_queue();
    assert(g_auth_legacy_calls == 1);
    assert(g_auth_legacy_last_status == CL_AUTH_AUTHORIZED_ALWAYS);

    /* setDelegate:nonNil invokes original setter and schedules async auth callback; nil does not schedule */
    fn_set_del(&g_mgr1, NULL, NULL);
    assert(g_orig_set_delegate_calls == 1 && g_cur_delegate == NULL && g_queued_n == 0);
    fn_set_del(&g_mgr1, NULL, &g_delegate);
    assert(g_orig_set_delegate_calls == 2 && g_cur_delegate == &g_delegate && g_queued_n == 1);
    drain_main_queue();
    assert(g_auth_legacy_calls == 2);
    g_defer_dispatch = 0;

    /* Honest no-fix behavior: nil location, empty regions, kCLErrorLocationUnknown on requestLocation */
    assert(fn_loc(&g_mgr1, NULL) == NULL);
    assert(fn_regions(&g_mgr1, NULL) == &g_empty_set);
    g_defer_dispatch = 1;
    fn_req_loc(&g_mgr1, NULL);
    assert(g_fail_calls == 0 && g_queued_n == 1); /* never in the caller's frame */
    drain_main_queue();
    g_defer_dispatch = 0;
    assert(g_fail_calls == 1 && g_fail_code == CL_ERROR_LOCATION_UNKNOWN && !strcmp(g_fail_domain, "kCLErrorDomain"));

    /* Env override preserves Denied and still dispatches callback on requestWhenInUseAuthorization */
    g_env_status = "denied";
    assert(fn_auth(&g_mgr1, NULL) == CL_AUTH_DENIED);
    fn_req_wiu(&g_mgr1, NULL);
    assert(g_auth_legacy_calls == 3 && g_auth_legacy_last_status == CL_AUTH_DENIED);

    /* Balanced retain/release on both manager and delegate */
    assert(g_mgr_retains == g_mgr_releases && g_mgr_retains > 0);
    assert(g_del_retains == g_del_releases && g_del_retains > 0);

    puts("PASS corelocation_test");
    return 0;
}
