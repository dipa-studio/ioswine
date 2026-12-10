/* att_tracking_test.c: host test for AppTrackingTransparency & AdSupport bridge. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "att_tracking.h"
#include "tcc_hooks.h"

/* Minimal mock ObjC runtime */
typedef struct { const char *cls; const char *sel; int is_cls; void *imp; } mock_method_t;
static mock_method_t g_methods[16];
static int g_nmethods;
static char g_home[256];
static const char *g_env_default = NULL;
static int g_present_alert_ok = 1;
static int g_alert_presented = 0;
static void *g_allow_block = NULL;
static void *g_deny_block = NULL;
static char g_last_uuid[64];

static struct { int dummy; } g_cls_att, g_cls_enf, g_cls_as, g_cls_app, g_cls_alert, g_cls_action, g_cls_nsstring, g_cls_nsuuid, g_cls_bundle;
static struct { int dummy; } g_obj_app, g_obj_win, g_obj_vc, g_obj_view, g_obj_alert, g_obj_bundle, g_obj_stack_isa, g_main_q;

struct mock_nsstr { char text[256]; };
static struct mock_nsstr g_strs[32];
static int g_nstrs;

static void *m_objc_getClass(const char *name) {
    if (!strcmp(name, "ATTrackingManager")) return &g_cls_att;
    if (!strcmp(name, "ATTrackingEnforcementManager")) return &g_cls_enf;
    if (!strcmp(name, "ASIdentifierManager")) return &g_cls_as;
    if (!strcmp(name, "UIApplication")) return g_present_alert_ok ? &g_cls_app : NULL;
    if (!strcmp(name, "UIAlertController")) return g_present_alert_ok ? &g_cls_alert : NULL;
    if (!strcmp(name, "UIAlertAction")) return g_present_alert_ok ? &g_cls_action : NULL;
    if (!strcmp(name, "NSString")) return &g_cls_nsstring;
    if (!strcmp(name, "NSUUID")) return &g_cls_nsuuid;
    if (!strcmp(name, "NSBundle")) return &g_cls_bundle;
    return NULL;
}
static void *m_sel(const char *s) { return (void *)s; }
static void *m_get_method(void *cls, void *sel, int is_cls) {
    const char *cn = cls == &g_cls_att ? "ATTrackingManager" :
                     cls == &g_cls_enf ? "ATTrackingEnforcementManager" :
                     cls == &g_cls_as  ? "ASIdentifierManager" : NULL;
    if (!cn) return NULL;
    for (int i = 0; i < g_nmethods; i++) {
        if (!strcmp(g_methods[i].cls, cn) && !strcmp(g_methods[i].sel, (const char *)sel) && g_methods[i].is_cls == is_cls)
            return &g_methods[i];
    }
    assert(g_nmethods < 16);
    g_methods[g_nmethods] = (mock_method_t){ cn, (const char *)sel, is_cls, (void *)1 };
    return &g_methods[g_nmethods++];
}
static void *m_class_getClassMethod(void *c, void *s) { return m_get_method(c, s, 1); }
static void *m_class_getInstanceMethod(void *c, void *s) { return m_get_method(c, s, 0); }
static void *m_method_setImplementation(void *m, void *imp) {
    mock_method_t *mm = (mock_method_t *)m;
    void *old = mm->imp;
    mm->imp = imp;
    return old;
}
static void *m_block_copy(const void *b) { return (void *)b; }
static void m_block_release(const void *b) { (void)b; }
/* g_defer queues work to verify completions never run in the caller's frame. */
static int g_defer;
static void (*g_q_fn[16])(void *);
static void *g_q_ctx[16];
static int g_q_n;
static void m_dispatch_async_f(void *q, void *ctx, void (*fn)(void *)) {
    (void)q;
    if (!g_defer) { fn(ctx); return; }
    assert(g_q_n < 16);
    g_q_fn[g_q_n] = fn;
    g_q_ctx[g_q_n++] = ctx;
}
static int drain_q(void) {
    int n = 0;
    while (n < g_q_n) { g_q_fn[n](g_q_ctx[n]); n++; }
    g_q_n = 0;
    return n;
}

struct test_action_block {
    void *isa;
    int32_t flags, reserved;
    void (*invoke)(void *, void *);
    const void *desc;
    uint64_t decision_status;
    uint64_t request_gen;
};
static struct test_action_block g_allow_copy, g_deny_copy;

static void *m_msgSend(void *obj, void *sel_p, void *a1, void *a2, void *a3) {
    const char *sel = (const char *)sel_p;
    if (!strcmp(sel, "respondsToSelector:")) return (void *)1;
    if (!strcmp(sel, "stringWithUTF8String:")) {
        struct mock_nsstr *s = &g_strs[g_nstrs++ % 32];
        snprintf(s->text, sizeof(s->text), "%s", (const char *)a1);
        return s;
    }
    if (!strcmp(sel, "UTF8String")) return ((struct mock_nsstr *)obj)->text;
    if (!strcmp(sel, "mainBundle")) return &g_obj_bundle;
    if (!strcmp(sel, "objectForInfoDictionaryKey:")) {
        const char *k = ((struct mock_nsstr *)a1)->text;
        struct mock_nsstr *s = &g_strs[g_nstrs++ % 32];
        if (!strcmp(k, "CFBundleDisplayName")) strcpy(s->text, "Speedtest");
        else if (!strcmp(k, "NSUserTrackingUsageDescription")) strcpy(s->text, "Used for test.");
        else return NULL;
        return s;
    }
    if (!strcmp(sel, "sharedApplication")) return &g_obj_app;
    if (!strcmp(sel, "connectedScenes")) return NULL;
    if (!strcmp(sel, "keyWindow")) return &g_obj_win;
    if (!strcmp(sel, "isHidden")) return (void *)0;
    if (!strcmp(sel, "isKeyWindow")) return (void *)1;
    if (!strcmp(sel, "rootViewController")) return &g_obj_vc;
    if (!strcmp(sel, "presentedViewController")) return NULL;
    if (!strcmp(sel, "isBeingDismissed") || !strcmp(sel, "isBeingPresented")) return (void *)0;
    if (!strcmp(sel, "viewIfLoaded") || !strcmp(sel, "view")) return &g_obj_view;
    if (!strcmp(sel, "window")) return &g_obj_win;
    if (!strcmp(sel, "alertControllerWithTitle:message:preferredStyle:")) return &g_obj_alert;
    if (!strcmp(sel, "actionWithTitle:style:handler:")) {
        const char *title = ((struct mock_nsstr *)a1)->text;
        struct test_action_block *blk = (struct test_action_block *)a3;
        if (!strcmp(title, "Allow")) { g_allow_copy = *blk; g_allow_block = &g_allow_copy; }
        else { g_deny_copy = *blk; g_deny_block = &g_deny_copy; }
        return blk;
    }
    if (!strcmp(sel, "addAction:")) return NULL;
    if (!strcmp(sel, "presentViewController:animated:completion:")) { g_alert_presented++; return NULL; }
    if (!strcmp(sel, "alloc")) return &g_cls_nsuuid;
    if (!strcmp(sel, "initWithUUIDString:")) {
        snprintf(g_last_uuid, sizeof(g_last_uuid), "%s", ((struct mock_nsstr *)a1)->text);
        return g_last_uuid;
    }
    if (!strcmp(sel, "autorelease")) return obj;
    return NULL;
}

static void *m_dlsym(const char *name) {
    if (!strcmp(name, "objc_getClass")) return (void *)m_objc_getClass;
    if (!strcmp(name, "sel_registerName")) return (void *)m_sel;
    if (!strcmp(name, "class_getClassMethod")) return (void *)m_class_getClassMethod;
    if (!strcmp(name, "class_getInstanceMethod")) return (void *)m_class_getInstanceMethod;
    if (!strcmp(name, "method_setImplementation")) return (void *)m_method_setImplementation;
    if (!strcmp(name, "objc_msgSend")) return (void *)m_msgSend;
    if (!strcmp(name, "dispatch_async_f")) return (void *)m_dispatch_async_f;
    if (!strcmp(name, "_dispatch_main_q")) return &g_main_q;
    if (!strcmp(name, "_Block_copy")) return (void *)m_block_copy;
    if (!strcmp(name, "_Block_release")) return (void *)m_block_release;
    if (!strcmp(name, "_NSConcreteStackBlock")) return &g_obj_stack_isa;
    return NULL;
}
static const char *m_getenv(const char *name) {
    if (!strcmp(name, "IOSWINE_ATT_DEFAULT")) return g_env_default;
    return NULL;
}
static const char *m_home(void) { return g_home; }

struct comp_block {
    void *isa;
    int32_t flags, reserved;
    void (*invoke)(void *, uint64_t);
    const void *desc;
    uint64_t got;
    int calls;
};
static void on_comp(void *b, uint64_t st) {
    struct comp_block *cb = (struct comp_block *)b;
    cb->got = st;
    cb->calls++;
}

/* Shared tcc_hooks prompt queue stand-in (overrides the weak reference in
 * att_tracking.c). Off by default: ATT then uses its own presenter. */
static int g_shared_on, g_shared_calls, g_shared_kind;
static tcc_prompt_done_fn g_shared_done;
static void *g_shared_ctx;
int tcc_prompt_user_async(int kind, tcc_prompt_done_fn done, void *ctx) {
    if (!g_shared_on) return -1;
    g_shared_calls++;
    g_shared_kind = kind;
    g_shared_done = done;
    g_shared_ctx = ctx;
    return 0;
}

int main(void) {
    char tmp[] = "/tmp/opencode/att-test-XXXXXX";
    assert(mkdtemp(tmp) != NULL);
    snprintf(g_home, sizeof(g_home), "%s", tmp);

    att_ops_t ops = { m_dlsym, m_getenv, m_home, NULL, NULL, NULL };
    att_tracking_test_configure(&ops);
    assert(att_tracking_install_hooks() == 0);
    assert(att_tracking_installed_mask() == ATT_HOOK_ALL);

    uint64_t (*fn_status)(void *, void *) = att_tracking_test_hook_imp(ATT_HOOK_TM_STATUS);
    void (*fn_req)(void *, void *, void *) = att_tracking_test_hook_imp(ATT_HOOK_TM_REQUEST);
    void *(*fn_idfa)(void *, void *) = att_tracking_test_hook_imp(ATT_HOOK_AS_ID);
    uint8_t (*fn_enabled)(void *, void *) = att_tracking_test_hook_imp(ATT_HOOK_AS_ENABLED);

    /* Initial: NotDetermined + zero IDFA */
    assert(fn_status(&g_cls_att, NULL) == ATT_STATUS_NOT_DETERMINED);
    assert(fn_enabled(NULL, NULL) == 0);
    assert(fn_idfa(NULL, NULL) != NULL);
    assert(!strcmp(g_last_uuid, "00000000-0000-0000-0000-000000000000"));

    /* Interactive request presents alert, tapping Allow -> Authorized + persisted v4 UUID */
    struct comp_block cb = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
    fn_req(&g_cls_att, NULL, &cb);
    assert(g_alert_presented == 1 && att_tracking_test_prompt_active() == 1);
    assert(g_allow_block != NULL && g_deny_block != NULL);
    g_allow_copy.invoke(&g_allow_copy, NULL);
    assert(cb.calls == 1 && cb.got == ATT_STATUS_AUTHORIZED);
    assert(fn_status(&g_cls_att, NULL) == ATT_STATUS_AUTHORIZED);
    assert(fn_enabled(NULL, NULL) == 1);
    assert(fn_idfa(NULL, NULL) != NULL);
    assert(strcmp(g_last_uuid, "00000000-0000-0000-0000-000000000000") != 0);
    char saved_uuid[37];
    snprintf(saved_uuid, sizeof(saved_uuid), "%s", g_last_uuid);
    assert(att_tracking_validate_uuid(saved_uuid, NULL) == 1);

    /* Reload from disk preserves Authorized + exact same IDFA UUID */
    att_tracking_test_reset_memory_state();
    assert(fn_status(&g_cls_att, NULL) == ATT_STATUS_AUTHORIZED);
    assert(fn_idfa(NULL, NULL) != NULL);
    assert(!strcmp(g_last_uuid, saved_uuid));

    /* Fresh home + headless fallback resolves cleanly to Denied without hanging */
    char tmp2[] = "/tmp/opencode/att-test2-XXXXXX";
    assert(mkdtemp(tmp2) != NULL);
    snprintf(g_home, sizeof(g_home), "%s", tmp2);
    g_present_alert_ok = 0;
    att_tracking_test_reset_memory_state();
    struct comp_block cb2 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
    fn_req(&g_cls_att, NULL, &cb2);
    assert(cb2.calls == 1 && cb2.got == ATT_STATUS_DENIED);

    g_defer = 1;
    /* NotDetermined on the main thread: the prompt is driven from a later
     * main-queue turn, the Denied fallback never runs in the caller. */
    char tmp3[] = "/tmp/opencode/att-test3-XXXXXX";
    assert(mkdtemp(tmp3) != NULL);
    snprintf(g_home, sizeof(g_home), "%s", tmp3);
    att_tracking_test_reset_memory_state();
    struct comp_block cb5 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
    fn_req(&g_cls_att, NULL, &cb5);
    assert(cb5.calls == 0);
    for (int i = 0; i < 8 && g_q_n; i++) drain_q();
    assert(cb5.calls == 1 && cb5.got == ATT_STATUS_DENIED);

    /* IOSWINE_ATT_DEFAULT path is asynchronous too. */
    char tmp4[] = "/tmp/opencode/att-test4-XXXXXX";
    assert(mkdtemp(tmp4) != NULL);
    snprintf(g_home, sizeof(g_home), "%s", tmp4);
    att_tracking_test_reset_memory_state();
    g_env_default = "denied";
    struct comp_block cb6 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
    fn_req(&g_cls_att, NULL, &cb6);
    assert(cb6.calls == 0 && g_q_n == 1);
    drain_q();
    assert(cb6.calls == 1 && cb6.got == ATT_STATUS_DENIED);
    g_env_default = NULL;

    /* W13 L2: a repeated request after the decision (e.g. while the app
     * holds a lock) still calls back once per call, but only after return. */
    struct comp_block cb3 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
    struct comp_block cb4 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
    fn_req(&g_cls_att, NULL, &cb3);
    fn_req(&g_cls_att, NULL, &cb3);
    fn_req(&g_cls_att, NULL, &cb4);
    assert(cb3.calls == 0 && cb4.calls == 0 && g_q_n == 3);
    assert(drain_q() == 3);
    assert(cb3.calls == 2 && cb3.got == ATT_STATUS_DENIED);
    assert(cb4.calls == 1 && cb4.got == ATT_STATUS_DENIED);
    fn_req(&g_cls_att, NULL, NULL);
    assert(drain_q() == 0);

    g_defer = 0;

    /* W15: with the shared queue attached the ATT prompt goes through it
     * (no second alert of its own) and the decision is persisted. */
    {
        char tmp5[] = "/tmp/opencode/att-test5-XXXXXX";
        assert(mkdtemp(tmp5) != NULL);
        snprintf(g_home, sizeof(g_home), "%s", tmp5);
        att_tracking_test_reset_memory_state();
        g_present_alert_ok = 1;
        g_shared_on = 1;
        int presented_before = g_alert_presented;
        struct comp_block cb7 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
        struct comp_block cb8 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
        fn_req(&g_cls_att, NULL, &cb7);
        fn_req(&g_cls_att, NULL, &cb8);
        assert(g_shared_calls == 1 && g_shared_kind == TCC_PROMPT_TRACKING);
        assert(g_alert_presented == presented_before && cb7.calls == 0 && cb8.calls == 0);
        g_shared_done(g_shared_ctx, TCC_CHOICE_DENY);
        assert(cb7.calls == 1 && cb7.got == ATT_STATUS_DENIED);
        assert(cb8.calls == 1 && cb8.got == ATT_STATUS_DENIED);
        att_tracking_test_reset_memory_state();
        assert(fn_status(&g_cls_att, NULL) == ATT_STATUS_DENIED);

        /* No window in the shared queue: headless Denied, not persisted. */
        char tmp6[] = "/tmp/opencode/att-test6-XXXXXX";
        assert(mkdtemp(tmp6) != NULL);
        snprintf(g_home, sizeof(g_home), "%s", tmp6);
        att_tracking_test_reset_memory_state();
        struct comp_block cb9 = { &g_obj_stack_isa, 0, 0, on_comp, NULL, 99, 0 };
        fn_req(&g_cls_att, NULL, &cb9);
        assert(g_shared_calls == 2);
        g_shared_done(g_shared_ctx, TCC_CHOICE_FALLBACK);
        assert(cb9.calls == 1 && cb9.got == ATT_STATUS_DENIED);
        att_tracking_test_reset_memory_state();
        assert(fn_status(&g_cls_att, NULL) == ATT_STATUS_NOT_DETERMINED);
        g_shared_on = 0;
    }

    puts("PASS att_tracking_test");
    return 0;
}
