/* tcc_hooks_test.c: host test for the W13 unified permission hooks.
 *
 * Checks, for every hooked framework: the first call, a repeated call,
 * that the completion runs only after the hook returned (deferred queue),
 * the exact reply values, NULL completion safety, block copy/release
 * balance, and late framework loading through objc_addLoadImageFunc. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tcc_hooks.h"

static int g_failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_failures++; } } while (0)

/* ---------------- mock ObjC runtime ---------------- */

typedef struct { const char *name; int loaded; } mock_cls;
static mock_cls g_classes[] = {
    {"DCDevice", 0}, {"DCAppAttestService", 0}, {"UNUserNotificationCenter", 1},
    {"UNNotificationSettings", 1}, {"UIApplication", 1}, {"AVCaptureDevice", 1},
    {"AVAudioSession", 1}, {"AVAudioApplication", 1}, {"LAContext", 1},
    {"CNContactStore", 1}, {"EKEventStore", 1}, {"SKPaymentQueue", 1},
    {"NSError", 1}, {"NSString", 1}, {"NSArray", 1},
    {"UIAlertController", 1}, {"UIAlertAction", 1}, {"NSBundle", 1},
};
#define NCLS (sizeof(g_classes) / sizeof(g_classes[0]))

static mock_cls *find_cls(const char *name) {
    for (size_t i = 0; i < NCLS; i++)
        if (!strcmp(g_classes[i].name, name)) return &g_classes[i];
    return NULL;
}

typedef struct { mock_cls *cls; const char *sel; int is_cls; void *imp; } mock_method;
static mock_method g_methods[64];
static int g_nmethods;

static void *m_objc_getClass(const char *name) {
    mock_cls *c = find_cls(name);
    return (c && c->loaded) ? c : NULL;
}
static const char *g_sels[128];
static int g_nsels;
static void *m_sel(const char *s) {
    for (int i = 0; i < g_nsels; i++)
        if (!strcmp(g_sels[i], s)) return (void *)g_sels[i];
    assert(g_nsels < 128);
    g_sels[g_nsels] = strdup(s);
    return (void *)g_sels[g_nsels++];
}
static void *m_get_method(void *cls, void *sel, int is_cls) {
    for (int i = 0; i < g_nmethods; i++)
        if (g_methods[i].cls == cls && g_methods[i].sel == sel && g_methods[i].is_cls == is_cls)
            return &g_methods[i];
    assert(g_nmethods < 64);
    g_methods[g_nmethods] = (mock_method){cls, sel, is_cls, (void *)1};
    return &g_methods[g_nmethods++];
}
static void *m_cm(void *c, void *s) { return m_get_method(c, s, 1); }
static void *m_im(void *c, void *s) { return m_get_method(c, s, 0); }
static void *m_set_imp(void *m, void *imp) {
    mock_method *mm = m;
    void *old = mm->imp;
    mm->imp = imp;
    return old;
}
static void *imp_of(const char *cls, int is_cls, const char *sel) {
    mock_cls *c = find_cls(cls);
    void *s = m_sel(sel);
    for (int i = 0; i < g_nmethods; i++)
        if (g_methods[i].cls == c && g_methods[i].sel == s && g_methods[i].is_cls == is_cls &&
            g_methods[i].imp != (void *)1)
            return g_methods[i].imp;
    return NULL;
}

/* Objects */
enum { O_STR = 1, O_ERR, O_ARRAY, O_SETTINGS, O_APP, O_DELEGATE,
       O_UIAPP, O_WIN, O_VC, O_VIEW, O_ALERT, O_ACTION, O_BUNDLE };
typedef struct mobj {
    int kind;
    char text[256];
    int64_t code;
    int refs;
    struct mobj *delegate;
    int implements_fail;
    /* UI mocks */
    struct mobj *presented;
    struct mobj *actions[4];
    int nactions;
    struct mobj *preferred;
    char msg[256];
    unsigned char blk[64];
} mobj;
static mobj g_objs[1024];
static int g_nobjs;
static mobj *new_obj(int kind) {
    assert(g_nobjs < 1024);
    mobj *o = &g_objs[g_nobjs++];
    memset(o, 0, sizeof(*o));
    o->kind = kind;
    return o;
}
static mobj g_app = {.kind = O_APP};
static mobj g_delegate = {.kind = O_DELEGATE, .implements_fail = 1};
static mobj g_uiapp = {.kind = O_UIAPP};
static mobj g_win = {.kind = O_WIN};
static mobj g_vc = {.kind = O_VC};
static mobj g_view = {.kind = O_VIEW};
static mobj g_bundle = {.kind = O_BUNDLE};
static int g_have_window;
static int g_presents, g_double_present;
static mobj *g_cur_alert;
/* Info.plist */
static const char *g_info_keys[8], *g_info_vals[8];
static int g_ninfo;
static void info_set(const char *k, const char *v) { g_info_keys[g_ninfo] = k; g_info_vals[g_ninfo++] = v; }
static int is_ui(void *o) {
    for (int i = 0; i < 1024; i++) if (o == &g_objs[i]) return 1; /* any pool object */
    return o == &g_uiapp || o == &g_win || o == &g_vc || o == &g_view || o == &g_bundle;
}
static int g_apns_fail_calls;
static mobj *g_apns_err;
static int g_has_empty_settings = 1;

__attribute__((no_sanitize("function")))
static void *m_msgSend(void *obj, void *sel_p, void *a1, void *a2, void *a3) {
    const char *sel = sel_p;
    (void)a3;
    if (!strcmp(sel, "respondsToSelector:")) {
        if (obj == find_cls("UIApplication")) return (void *)(intptr_t)!strcmp(a1, "sharedApplication");
        if (obj == &g_uiapp) return (void *)(intptr_t)!strcmp(a1, "keyWindow");
        if (obj == &g_win || obj == &g_vc || obj == &g_view || obj == &g_bundle) return (void *)1;
        if (obj && is_ui(obj) && ((mobj *)obj)->kind == O_STR) return (void *)1;
        if (obj && is_ui(obj) && ((mobj *)obj)->kind == O_ALERT) return (void *)1;
        if (obj == find_cls("UNNotificationSettings")) return (void *)(intptr_t)(g_has_empty_settings && !strcmp(a1, "emptySettings"));
        if (obj == &g_delegate) return (void *)(intptr_t)(g_delegate.implements_fail &&
                                       !strcmp(a1, "application:didFailToRegisterForRemoteNotificationsWithError:"));
        return NULL;
    }
    if (!strcmp(sel, "stringWithUTF8String:")) {
        mobj *s = new_obj(O_STR);
        snprintf(s->text, sizeof(s->text), "%s", (const char *)a1);
        return s;
    }
    if (!strcmp(sel, "errorWithDomain:code:userInfo:")) {
        mobj *e = new_obj(O_ERR);
        snprintf(e->text, sizeof(e->text), "%s", ((mobj *)a1)->text);
        e->code = (int64_t)(intptr_t)a2;
        return e;
    }
    if (!strcmp(sel, "sharedApplication")) return &g_uiapp;
    if (!strcmp(sel, "keyWindow")) return g_have_window ? &g_win : NULL;
    if (!strcmp(sel, "isKeyWindow")) return (void *)1;
    if (!strcmp(sel, "rootViewController")) return &g_vc;
    if (!strcmp(sel, "presentedViewController")) return ((mobj *)obj)->presented;
    if (!strcmp(sel, "viewIfLoaded") || !strcmp(sel, "view")) return &g_view;
    if (!strcmp(sel, "window")) return &g_win;
    if (!strcmp(sel, "mainBundle")) return &g_bundle;
    if (!strcmp(sel, "objectForInfoDictionaryKey:")) {
        for (int i = 0; i < g_ninfo; i++)
            if (!strcmp(g_info_keys[i], ((mobj *)a1)->text)) {
                mobj *v = new_obj(O_STR);
                snprintf(v->text, sizeof(v->text), "%s", g_info_vals[i]);
                return v;
            }
        return NULL;
    }
    if (!strcmp(sel, "length")) return (void *)(uintptr_t)strlen(((mobj *)obj)->text);
    if (!strcmp(sel, "UTF8String")) return ((mobj *)obj)->text;
    if (!strcmp(sel, "alertControllerWithTitle:message:preferredStyle:")) {
        mobj *al = new_obj(O_ALERT);
        snprintf(al->text, sizeof(al->text), "%s", ((mobj *)a1)->text);
        snprintf(al->msg, sizeof(al->msg), "%s", ((mobj *)a2)->text);
        al->code = (int64_t)(intptr_t)a3;
        return al;
    }
    if (!strcmp(sel, "actionWithTitle:style:handler:")) {
        mobj *ac = new_obj(O_ACTION);
        const struct { void *isa; int32_t f, r; void *inv; const unsigned long *desc; } *b = a3;
        snprintf(ac->text, sizeof(ac->text), "%s", ((mobj *)a1)->text);
        CHECK(b && b->isa && b->desc && b->desc[1] <= sizeof(ac->blk));
        if (b && b->desc && b->desc[1] <= sizeof(ac->blk)) memcpy(ac->blk, b, b->desc[1]); /* _Block_copy */
        return ac;
    }
    if (!strcmp(sel, "addAction:")) { mobj *al = obj; al->actions[al->nactions++] = a1; return NULL; }
    if (!strcmp(sel, "setPreferredAction:")) { ((mobj *)obj)->preferred = a1; return NULL; }
    if (!strcmp(sel, "presentViewController:animated:completion:")) {
        if (((mobj *)obj)->presented) g_double_present++;
        ((mobj *)obj)->presented = a1;
        g_cur_alert = a1;
        g_presents++;
        return NULL;
    }
    if (!strcmp(sel, "retain")) { ((mobj *)obj)->refs++; return obj; }
    if (!strcmp(sel, "release")) { ((mobj *)obj)->refs--; return NULL; }
    if (!strcmp(sel, "emptySettings")) return new_obj(O_SETTINGS);
    if (!strcmp(sel, "alloc")) return new_obj(O_SETTINGS);
    if (!strcmp(sel, "init") || !strcmp(sel, "autorelease")) return obj;
    if (!strcmp(sel, "array")) return new_obj(O_ARRAY);
    if (!strcmp(sel, "delegate")) return ((mobj *)obj)->delegate;
    if (!strcmp(sel, "application:didFailToRegisterForRemoteNotificationsWithError:")) {
        CHECK(obj == &g_delegate && a1 == &g_app);
        g_apns_fail_calls++;
        g_apns_err = a2;
        return NULL;
    }
    return NULL;
}

/* Dispatch: deferred queue */
static int g_main_q, g_global_q;
typedef struct { void *q; void *ctx; void (*fn)(void *); } work;
static work g_work[256];
static int g_nwork;
static void m_async(void *q, void *ctx, void (*fn)(void *)) {
    assert(g_nwork < 256);
    g_work[g_nwork++] = (work){q, ctx, fn};
}
static int drain(void) {
    int n = 0;
    while (g_nwork) {
        work w = g_work[0];
        memmove(g_work, g_work + 1, sizeof(work) * (size_t)(--g_nwork));
        w.fn(w.ctx);
        n++;
    }
    return n;
}
static int g_afters;
static uint64_t m_time(uint64_t w, int64_t d) { return w + (uint64_t)d; }
static void m_after(uint64_t when, void *q, void *ctx, void (*fn)(void *)) {
    (void)when;
    g_afters++;
    m_async(q, ctx, fn);
}
static int g_stack_isa;
static void *m_global(long a, unsigned long b) { (void)a; (void)b; return &g_global_q; }
static int g_copies, g_releases;
static void *m_copy(const void *b) { g_copies++; return (void *)b; }
static void m_release(const void *b) { (void)b; g_releases++; }
static int g_pool_depth;
static void *m_push(void) { g_pool_depth++; return &g_pool_depth; }
static void m_pop(void *p) { (void)p; g_pool_depth--; }
static void (*g_load_fn)(const void *);
static void m_add_load(void (*fn)(const void *)) { g_load_fn = fn; }

static int g_no_dispatch;
static int g_use_malloc = 1;
static void *m_dlsym(const char *n) {
    if (!strcmp(n, "objc_getClass")) return (void *)m_objc_getClass;
    if (!strcmp(n, "sel_registerName")) return (void *)m_sel;
    if (!strcmp(n, "class_getClassMethod")) return (void *)m_cm;
    if (!strcmp(n, "class_getInstanceMethod")) return (void *)m_im;
    if (!strcmp(n, "method_setImplementation")) return (void *)m_set_imp;
    if (!strcmp(n, "objc_msgSend")) return (void *)m_msgSend;
    if (!strcmp(n, "dispatch_async_f")) return g_no_dispatch ? NULL : (void *)m_async;
    if (!strcmp(n, "dispatch_get_global_queue")) return (void *)m_global;
    if (!strcmp(n, "_dispatch_main_q")) return &g_main_q;
    if (!strcmp(n, "_Block_copy")) return (void *)m_copy;
    if (!strcmp(n, "_Block_release")) return (void *)m_release;
    if (!strcmp(n, "objc_autoreleasePoolPush")) return (void *)m_push;
    if (!strcmp(n, "objc_autoreleasePoolPop")) return (void *)m_pop;
    if (!strcmp(n, "objc_addLoadImageFunc")) return (void *)m_add_load;
    if (!strcmp(n, "dispatch_after_f")) return (void *)m_after;
    if (!strcmp(n, "dispatch_time")) return (void *)m_time;
    if (!strcmp(n, "_NSConcreteStackBlock")) return &g_stack_isa;
    if (!strcmp(n, "malloc")) return g_use_malloc ? (void *)malloc : NULL;
    if (!strcmp(n, "free")) return g_use_malloc ? (void *)free : NULL;
    return NULL;
}
static const char *g_env_off;
static const char *m_getenv(const char *n) {
    return !strcmp(n, "IOSWINE_NO_TCC_HOOKS") ? g_env_off : NULL;
}
static void m_log(const char *s, size_t n) { (void)s; (void)n; }
static const tcc_ops_t g_ops = {m_dlsym, m_getenv, m_log, NULL};

/* Interactive presenter environment. */
static const char *g_env_dialogs, *g_env_auto, *g_env_touch = "1", *g_env_layers = "1", *g_env_snap;
static const char *m_getenv_ui(const char *n) {
    if (!strcmp(n, "IOSWINE_TCC_DIALOGS")) return g_env_dialogs;
    if (!strcmp(n, "IOSWINE_TCC_AUTO")) return g_env_auto;
    if (!strcmp(n, "IOSWINE_TOUCH")) return g_env_touch;
    if (!strcmp(n, "IOSWINE_CA_LAYERS")) return g_env_layers;
    if (!strcmp(n, "IOSWINE_SNAPSHOT")) return g_env_snap;
    return NULL;
}
static char g_home[256];
static int home_available = 1;
static const char *m_home(void) { return home_available ? g_home : NULL; }
static const tcc_ops_t g_ops_ui = {m_dlsym, m_getenv_ui, m_log, m_home};

/* ---------------- fake blocks ---------------- */

typedef struct {
    void *isa;
    int32_t flags, reserved;
    void (*invoke)(void);
    const void *desc;
} fblock;

static int g_in_caller; /* set while the hook is on the stack */
static int g_calls, g_sync_calls;
static int g_bool;
static mobj *g_arg0, *g_arg1;
static void *g_last_queue;

static void note(void) {
    g_calls++;
    if (g_in_caller) g_sync_calls++;
}
static void inv_bool(const void *b, _Bool v) { (void)b; note(); g_bool = v; }
static void inv_bool_obj(const void *b, _Bool v, void *e) { (void)b; note(); g_bool = v; g_arg1 = e; }
static void inv_obj_obj(const void *b, void *o, void *e) { (void)b; note(); g_arg0 = o; g_arg1 = e; }
static void inv_obj(const void *b, void *o) { (void)b; note(); g_arg0 = o; }

static fblock B_BOOL = {NULL, 0, 0, (void (*)(void))inv_bool, NULL};
static fblock B_BOOL_OBJ = {NULL, 0, 0, (void (*)(void))inv_bool_obj, NULL};
static fblock B_OBJ_OBJ = {NULL, 0, 0, (void (*)(void))inv_obj_obj, NULL};
static fblock B_OBJ = {NULL, 0, 0, (void (*)(void))inv_obj, NULL};

static void reset_cb(void) {
    g_calls = g_sync_calls = 0;
    g_bool = 7;
    g_arg0 = g_arg1 = (mobj *)(uintptr_t)1;
}

/* Runs `call` twice; each time the completion must not run before
 * return, then exactly once after draining. */
#define ASYNC_TWICE(call, post)                                         \
    for (int rep = 0; rep < 2; rep++) {                                 \
        reset_cb();                                                     \
        int c0 = g_copies, r0 = g_releases;                             \
        g_in_caller = 1;                                                \
        call;                                                           \
        g_in_caller = 0;                                                \
        CHECK(g_calls == 0);                                            \
        CHECK(g_nwork == 1);                                            \
        CHECK(g_copies == c0 + 1);                                      \
        g_last_queue = g_nwork ? g_work[0].q : NULL;                    \
        CHECK(drain() == 1);                                            \
        CHECK(g_calls == 1 && g_sync_calls == 0);                       \
        CHECK(g_releases == r0 + 1);                                    \
        CHECK(g_pool_depth == 0);                                       \
        post;                                                           \
    }

static int is_err(mobj *e, const char *domain, int64_t code) {
    return e && e != (mobj *)(uintptr_t)1 && e->kind == O_ERR && !strcmp(e->text, domain) && e->code == code;
}

/* Mach-O header with LC_ID_DYLIB */
static uint32_t g_mh[64];
static const void *make_mh(const char *path) {
    memset(g_mh, 0, sizeof(g_mh));
    g_mh[0] = 0xfeedfacf;
    g_mh[4] = 1;      /* ncmds */
    uint32_t cmdsize = (uint32_t)((24 + strlen(path) + 1 + 7) & ~7u);
    g_mh[5] = cmdsize; /* sizeofcmds */
    g_mh[8] = 0x0d;
    g_mh[9] = cmdsize;
    g_mh[10] = 24;
    memcpy((char *)g_mh + 32 + 24, path, strlen(path) + 1);
    return g_mh;
}

static void set_loaded(const char *name, int v) { find_cls(name)->loaded = v; }


/* ---------------- interactive prompt helpers ---------------- */

static int tap(const char *title) {
    mobj *al = g_cur_alert;
    if (!al) return 0;
    for (int i = 0; i < al->nactions; i++) {
        mobj *ac = al->actions[i];
        if (!strcmp(ac->text, title)) {
            void (*inv)(void *, void *);
            memcpy(&inv, ac->blk + 16, sizeof(inv));
            g_vc.presented = NULL; /* UIKit dismisses the alert */
            g_cur_alert = NULL;
            inv(ac->blk, ac);
            return 1;
        }
    }
    return 0;
}

static int g_done_calls, g_done_choice;
static void on_done(void *ctx, int choice) {
    CHECK(ctx == (void *)0x1234);
    g_done_calls++;
    g_done_choice = choice;
}

static void read_file(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "r");
    size_t n = 0;
    if (f) { n = fread(buf, 1, cap - 1, f); fclose(f); }
    buf[n] = 0;
}

#define DQ "\xE2\x80\x9C"
#define DQE "\xE2\x80\x9D"
#define DONT "Don\xE2\x80\x99t Allow"

static void interactive_tests(void) {
    char path[400], buf[600];
    struct stat st;
    snprintf(g_home, sizeof(g_home), "/tmp/tcc_hooks_test.XXXXXX");
    CHECK(mkdtemp(g_home) != NULL);
    snprintf(path, sizeof(path), "%s/Library/Preferences/" TCC_CHOICES_FILENAME, g_home);
    g_ninfo = 0;
    info_set("CFBundleDisplayName", "Telegram");
    info_set("NSLocationWhenInUseUsageDescription", "Share your location with friends.");
    info_set("NSCameraUsageDescription", "Take photos for chats.");
    g_have_window = 1;
    g_vc.presented = NULL;
    g_presents = g_double_present = 0;

    /* ---- gates: every missing condition keeps the headless reply ---- */
    tcc_hooks_test_configure(&g_ops_ui);
    CHECK(tcc_hooks_install() == 0);
    CHECK(tcc_prompt_dialogs_enabled() == 1);
    g_env_dialogs = "0"; CHECK(!tcc_prompt_dialogs_enabled()); g_env_dialogs = NULL;
    g_env_auto = "1"; CHECK(!tcc_prompt_dialogs_enabled()); g_env_auto = NULL;
    g_env_touch = NULL; CHECK(!tcc_prompt_dialogs_enabled()); g_env_touch = "1";
    g_env_layers = "0"; CHECK(!tcc_prompt_dialogs_enabled());
    g_env_snap = "1"; CHECK(tcc_prompt_dialogs_enabled()); g_env_snap = NULL;
    g_env_layers = "1";
    {
        void (*unreq)(void *, void *, uint64_t, void *) =
            imp_of("UNUserNotificationCenter", 0, "requestAuthorizationWithOptions:completionHandler:");
        int64_t (*cn_st)(void *, void *, void *) = imp_of("CNContactStore", 1, "authorizationStatusForEntityType:");
        g_env_dialogs = "0";
        reset_cb();
        unreq(NULL, NULL, 7, &B_BOOL_OBJ);
        CHECK(drain() == 1 && g_calls == 1 && g_bool == 0 && g_presents == 0);
        CHECK(cn_st(NULL, NULL, 0) == 2);
        CHECK(tcc_prompt_user_async(TCC_PROMPT_LOCATION, on_done, (void *)0x1234) == -1);
        g_env_dialogs = NULL;
        CHECK(cn_st(NULL, NULL, 0) == 0); /* NotDetermined once prompts are possible */
    }

    /* ---- three prompts at once are shown one after another ---- */
    void (*unreq)(void *, void *, uint64_t, void *) =
        imp_of("UNUserNotificationCenter", 0, "requestAuthorizationWithOptions:completionHandler:");
    void (*avreq)(void *, void *, void *, void *) =
        imp_of("AVCaptureDevice", 1, "requestAccessForMediaType:completionHandler:");
    int64_t (*avst)(void *, void *, void *) = imp_of("AVCaptureDevice", 1, "authorizationStatusForMediaType:");
    int64_t (*unst)(void *, void *) = imp_of("UNNotificationSettings", 0, "authorizationStatus");
    uint64_t (*rp)(void *, void *) = imp_of("AVAudioSession", 0, "recordPermission");
    mobj *vide = new_obj(O_STR), *soun = new_obj(O_STR);
    strcpy(vide->text, "vide");
    strcpy(soun->text, "soun");
    CHECK(unst(NULL, NULL) == 0 && avst(NULL, NULL, vide) == 0 && rp(NULL, NULL) == 0x756e6474u);

    reset_cb();
    g_done_calls = 0;
    g_in_caller = 1;
    unreq(NULL, NULL, 7, &B_BOOL_OBJ);
    CHECK(tcc_prompt_user_async(TCC_PROMPT_LOCATION, on_done, (void *)0x1234) == 0);
    avreq(NULL, NULL, vide, &B_BOOL);
    g_in_caller = 0;
    CHECK(g_presents == 0 && g_calls == 0);
    drain();
    CHECK(g_presents == 1 && g_cur_alert && g_calls == 0);
    CHECK(g_cur_alert && !strcmp(g_cur_alert->text, DQ "Telegram" DQE " Would Like to Send You Notifications"));
    CHECK(g_cur_alert && !strcmp(g_cur_alert->msg, "Notifications may include alerts, sounds, and icon badges. "
                                                   "These can be configured in Settings."));
    CHECK(g_cur_alert && g_cur_alert->code == 1 && g_cur_alert->nactions == 2);
    CHECK(g_cur_alert && !strcmp(g_cur_alert->actions[0]->text, DONT) &&
          !strcmp(g_cur_alert->actions[1]->text, "Allow"));
    CHECK(tap("Allow"));
    drain();
    CHECK(g_calls == 1 && g_bool == 1 && g_arg1 == NULL && g_sync_calls == 0);
    CHECK(g_presents == 2 && g_double_present == 0);
    CHECK(g_cur_alert && !strcmp(g_cur_alert->text, "Allow " DQ "Telegram" DQE " to use your location?"));
    CHECK(g_cur_alert && !strcmp(g_cur_alert->msg, "Share your location with friends."));
    CHECK(g_cur_alert && g_cur_alert->nactions == 3 &&
          !strcmp(g_cur_alert->actions[1]->text, "Allow Once") &&
          !strcmp(g_cur_alert->actions[2]->text, "Allow While Using App"));
    CHECK(tap("Allow Once"));
    drain();
    CHECK(g_done_calls == 1 && g_done_choice == TCC_CHOICE_ONCE);
    CHECK(g_presents == 3 && g_cur_alert &&
          !strcmp(g_cur_alert->text, DQ "Telegram" DQE " Would Like to Access the Camera"));
    CHECK(g_cur_alert && !strcmp(g_cur_alert->msg, "Take photos for chats.") &&
          !strcmp(g_cur_alert->actions[1]->text, "OK"));
    /* A helper sharing the same app home saved another choice after the
     * parent loaded its snapshot. The next camera decision must preserve it. */
    FILE *helper = fopen(path, "a");
    CHECK(helper && fputs("photos=0\n", helper) >= 0 && fclose(helper) == 0);
    reset_cb();
    CHECK(tap(DONT));
    drain();
    CHECK(g_calls == 1 && g_bool == 0);
    CHECK(g_cur_alert == NULL && g_presents == 3 && g_double_present == 0);
    CHECK(tcc_hooks_test_ctx_in_use() == 0 && g_copies == g_releases);

    /* ---- persistence ---- */
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    read_file(path, buf, sizeof(buf));
    CHECK(!strcmp(buf, "notifications=1\ncamera=0\nphotos=0\n")); /* Allow Once is not stored */
    CHECK(unst(NULL, NULL) == 2 && avst(NULL, NULL, vide) == 2 && avst(NULL, NULL, soun) == 0);
    CHECK(tcc_prompt_stored_choice(TCC_PROMPT_LOCATION) == TCC_CHOICE_ONCE);
    reset_cb();
    unreq(NULL, NULL, 7, &B_BOOL_OBJ);
    avreq(NULL, NULL, vide, &B_BOOL);
    CHECK(drain() == 2 && g_presents == 3);
    /* relaunch: choices come back from disk, Allow Once does not */
    tcc_hooks_test_configure(&g_ops_ui);
    home_available = 0;
    CHECK(tcc_prompt_stored_choice(TCC_PROMPT_PHOTOS) == TCC_CHOICE_UNKNOWN);
    home_available = 1;
    CHECK(tcc_prompt_stored_choice(TCC_PROMPT_PHOTOS) == TCC_CHOICE_DENY);
    CHECK(tcc_hooks_install() == 0);
    unreq = imp_of("UNUserNotificationCenter", 0, "requestAuthorizationWithOptions:completionHandler:");
    reset_cb();
    unreq(NULL, NULL, 7, &B_BOOL_OBJ);
    CHECK(drain() == 1 && g_calls == 1 && g_bool == 1 && g_presents == 3);
    CHECK(tcc_prompt_stored_choice(TCC_PROMPT_LOCATION) == TCC_CHOICE_UNKNOWN);
    CHECK(tcc_prompt_stored_choice(TCC_PROMPT_CAMERA) == TCC_CHOICE_DENY);

    /* ---- duplicate requests while queued: one alert ---- */
    {
        void (*cnreq)(void *, void *, int64_t, void *) =
            imp_of("CNContactStore", 0, "requestAccessForEntityType:completionHandler:");
        reset_cb();
        cnreq(NULL, NULL, 0, &B_BOOL_OBJ);
        cnreq(NULL, NULL, 0, &B_BOOL_OBJ);
        drain();
        CHECK(g_presents == 4 && g_cur_alert &&
              !strcmp(g_cur_alert->text, DQ "Telegram" DQE " Would Like to Access Your Contacts"));
        CHECK(tap("Allow"));
        drain();
        CHECK(g_calls == 2 && g_bool == 1 && g_presents == 4);
    }

    /* ---- app name fallback and Face ID ---- */
    g_ninfo = 0;
    info_set("CFBundleName", "Reddit");
    {
        void (*ev)(void *, void *, int64_t, void *, void *) =
            imp_of("LAContext", 0, "evaluatePolicy:localizedReason:reply:");
        reset_cb();
        ev(NULL, NULL, 1, NULL, &B_BOOL_OBJ);
        drain();
        CHECK(g_cur_alert && !strcmp(g_cur_alert->text,
              "Do you want to allow " DQ "Reddit" DQE " to use Face ID?"));
        CHECK(tap("OK"));
        drain();
        CHECK(g_calls == 1 && g_bool == 0 && is_err(g_arg1, "com.apple.LocalAuthentication", -6));
    }
    g_ninfo = 0;
    CHECK(tcc_prompt_user_async(TCC_PROMPT_TRACKING, on_done, (void *)0x1234) == 0);
    drain();
    CHECK(g_cur_alert && !strcmp(g_cur_alert->text, "Allow " DQ "This App" DQE
          " to track your activity across other companies\xE2\x80\x99 apps and websites?"));
    CHECK(g_cur_alert && !strcmp(g_cur_alert->actions[0]->text, "Ask App Not to Track"));
    g_done_calls = 0;
    CHECK(tap("Ask App Not to Track"));
    drain();
    CHECK(g_done_calls == 1 && g_done_choice == TCC_CHOICE_DENY);

    /* ---- no window: bounded retries, then headless reply, nothing stored ---- */
    g_have_window = 0;
    g_afters = 0;
    {
        void (*ekreq)(void *, void *, void *) =
            imp_of("EKEventStore", 0, "requestFullAccessToRemindersWithCompletion:");
        int presents = g_presents;
        reset_cb();
        ekreq(NULL, NULL, &B_BOOL_OBJ);
        drain();
        CHECK(g_afters == 40 && g_calls == 1 && g_bool == 0 && g_presents == presents);
        CHECK(tcc_prompt_stored_choice(TCC_PROMPT_REMINDERS) == TCC_CHOICE_UNKNOWN);
    }
    g_have_window = 1;

    /* ---- queue overflow falls back without dropping callbacks ---- */
    g_done_calls = 0;
    for (int i = 0; i < (int)TCC_PROMPT_QUEUE_CAP; i++)
        CHECK(tcc_prompt_user_async(TCC_PROMPT_CALENDAR, on_done, (void *)0x1234) == 0);
    CHECK(tcc_prompt_user_async(TCC_PROMPT_CALENDAR, on_done, (void *)0x1234) == -1);
    drain();
    CHECK(tap("Allow"));
    drain();
    CHECK(g_done_calls == (int)TCC_PROMPT_QUEUE_CAP && g_done_choice == TCC_CHOICE_ALLOW);
    CHECK(g_double_present == 0);

    /* ---- codec ---- */
    {
        int c[TCC_PROMPT_KIND_COUNT];
        const char *in = "camera=1\nbogus=1\nphotos=7\nfaceid=0\nlocation=1x\n";
        CHECK(tcc_choices_parse(in, strlen(in), c) == 2);
        CHECK(c[TCC_PROMPT_CAMERA] == 1 && c[TCC_PROMPT_FACEID] == 0 &&
              c[TCC_PROMPT_PHOTOS] == -1 && c[TCC_PROMPT_LOCATION] == -1);
        c[TCC_PROMPT_LOCATION] = TCC_CHOICE_ONCE;
        CHECK(tcc_choices_format(c, buf, sizeof(buf)) == strlen("camera=1\nfaceid=0\n"));
        CHECK(!strcmp(buf, "camera=1\nfaceid=0\n"));
        CHECK(tcc_choices_format(c, buf, 8) == 0);
    }
    unlink(path);
    snprintf(path, sizeof(path), "%s/Library/Preferences", g_home); rmdir(path);
    snprintf(path, sizeof(path), "%s/Library", g_home); rmdir(path);
    rmdir(g_home);
}

int main(void) {
    int checks_before;
    /* ---- opt-out and missing dispatch ---- */
    tcc_hooks_test_configure(&g_ops);
    g_env_off = "1";
    CHECK(tcc_hooks_install() == -1 && tcc_hooks_installed_mask() == 0);
    g_env_off = NULL;
    g_no_dispatch = 1;
    CHECK(tcc_hooks_install() == -1 && tcc_hooks_installed_mask() == 0);
    g_no_dispatch = 0;
    CHECK(g_nmethods == 0 || imp_of("SKPaymentQueue", 1, "canMakePayments") == NULL);

    /* ---- install with DeviceCheck not yet loaded ---- */
    tcc_hooks_test_configure(&g_ops);
    CHECK(tcc_hooks_install() == 0);
    uint64_t m = tcc_hooks_installed_mask();
    CHECK(!(m & (TCC_HOOK_DC_SUPPORTED | TCC_HOOK_DC_TOKEN | TCC_HOOK_AA_SUPPORTED |
                 TCC_HOOK_AA_GENKEY | TCC_HOOK_AA_ATTEST | TCC_HOOK_AA_ASSERT)));
    CHECK((m & TCC_HOOK_UN_REQUEST) && (m & TCC_HOOK_SK_CAN_PAY));
    CHECK(g_load_fn != NULL);
    /* Unrelated image: no reinstall. */
    g_load_fn(make_mh("/System/Library/Frameworks/Foundation.framework/Foundation"));
    CHECK(g_nwork == 0);
    tcc_hooks_test_simulate_image_load(make_mh("/usr/lib/libz.1.dylib"));
    CHECK(g_nwork == 0);
    /* DeviceCheck loads late. */
    set_loaded("DCDevice", 1);
    set_loaded("DCAppAttestService", 1);
    g_load_fn(make_mh("/System/Library/Frameworks/DeviceCheck.framework/DeviceCheck"));
    g_load_fn(make_mh("/System/Library/Frameworks/DeviceCheck.framework/DeviceCheck"));
    CHECK(g_nwork == 1 && g_work[0].q == &g_main_q); /* coalesced */
    drain();
    CHECK(tcc_hooks_installed_mask() == TCC_HOOK_ALL);
    /* All installed: watcher is a no-op. */
    g_load_fn(make_mh("/System/Library/Frameworks/DeviceCheck.framework/DeviceCheck"));
    CHECK(g_nwork == 0);
    CHECK(tcc_hooks_install() == 0);
    checks_before = g_failures;

    /* ---- DeviceCheck ---- */
    uint8_t (*no)(void *, void *) = imp_of("DCDevice", 0, "isSupported");
    CHECK(no && no(NULL, NULL) == 0 && no(NULL, NULL) == 0);
    no = imp_of("DCAppAttestService", 0, "isSupported");
    CHECK(no && no(NULL, NULL) == 0);
    void (*b1)(void *, void *, void *) = imp_of("DCDevice", 0, "generateTokenWithCompletionHandler:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_OBJ_OBJ),
                CHECK(g_arg0 == NULL && is_err(g_arg1, "com.apple.devicecheck.error", 1) &&
                      g_last_queue == &g_global_q));
    b1 = imp_of("DCAppAttestService", 0, "generateKeyWithCompletionHandler:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_OBJ_OBJ),
                CHECK(g_arg0 == NULL && is_err(g_arg1, "com.apple.devicecheck.error", 1)));
    void (*b3)(void *, void *, void *, void *, void *) =
        imp_of("DCAppAttestService", 0, "attestKey:clientDataHash:completionHandler:");
    CHECK(b3);
    ASYNC_TWICE(b3(NULL, NULL, NULL, NULL, &B_OBJ_OBJ),
                CHECK(g_arg0 == NULL && is_err(g_arg1, "com.apple.devicecheck.error", 1)));
    b3 = imp_of("DCAppAttestService", 0, "generateAssertion:clientDataHash:completionHandler:");
    CHECK(b3);
    ASYNC_TWICE(b3(NULL, NULL, NULL, NULL, &B_OBJ_OBJ),
                CHECK(g_arg0 == NULL && is_err(g_arg1, "com.apple.devicecheck.error", 1)));

    /* ---- UserNotifications ---- */
    void (*unreq)(void *, void *, uint64_t, void *) =
        imp_of("UNUserNotificationCenter", 0, "requestAuthorizationWithOptions:completionHandler:");
    CHECK(unreq);
    ASYNC_TWICE(unreq(NULL, NULL, 7, &B_BOOL_OBJ), CHECK(g_bool == 0 && g_arg1 == NULL));
    b1 = imp_of("UNUserNotificationCenter", 0, "getNotificationSettingsWithCompletionHandler:");
    CHECK(b1);
    int64_t (*un_status)(void *, void *) = imp_of("UNNotificationSettings", 0, "authorizationStatus");
    CHECK(un_status);
    ASYNC_TWICE(b1(NULL, NULL, &B_OBJ),
                CHECK(g_arg0 && g_arg0->kind == O_SETTINGS && un_status(g_arg0, NULL) == 1));
    g_has_empty_settings = 0; /* alloc/init fallback */
    ASYNC_TWICE(b1(NULL, NULL, &B_OBJ), CHECK(g_arg0 && g_arg0->kind == O_SETTINGS));
    g_has_empty_settings = 1;
    void (*b2)(void *, void *, void *, void *) =
        imp_of("UNUserNotificationCenter", 0, "addNotificationRequest:withCompletionHandler:");
    CHECK(b2);
    ASYNC_TWICE(b2(NULL, NULL, NULL, &B_OBJ), CHECK(g_arg0 == NULL));
    b1 = imp_of("UNUserNotificationCenter", 0, "getPendingNotificationRequestsWithCompletionHandler:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_OBJ), CHECK(g_arg0 && g_arg0->kind == O_ARRAY));
    b1 = imp_of("UNUserNotificationCenter", 0, "getDeliveredNotificationsWithCompletionHandler:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_OBJ), CHECK(g_arg0 && g_arg0->kind == O_ARRAY));

    /* ---- APNs registration ---- */
    void (*apns)(void *, void *) = imp_of("UIApplication", 0, "registerForRemoteNotifications");
    CHECK(apns);
    g_app.delegate = &g_delegate;
    for (int rep = 0; rep < 2; rep++) {
        g_apns_fail_calls = 0;
        apns(&g_app, NULL);
        CHECK(g_apns_fail_calls == 0 && g_nwork == 1 && g_work[0].q == &g_main_q);
        CHECK(g_app.refs == 1); /* app retained across the hop */
        drain();
        CHECK(g_apns_fail_calls == 1 && is_err(g_apns_err, "NSCocoaErrorDomain", 3010));
        CHECK(g_app.refs == 0 && g_delegate.refs == 0);
    }
    g_delegate.implements_fail = 0;
    apns(&g_app, NULL);
    drain();
    CHECK(g_apns_fail_calls == 1 && g_app.refs == 0);
    g_app.delegate = NULL;
    apns(&g_app, NULL);
    drain();
    CHECK(g_app.refs == 0);
    apns(NULL, NULL);
    CHECK(g_nwork == 0);

    /* ---- AVFoundation ---- */
    int64_t (*st)(void *, void *, void *) = imp_of("AVCaptureDevice", 1, "authorizationStatusForMediaType:");
    CHECK(st && st(NULL, NULL, "vide") == 2 && st(NULL, NULL, "soun") == 2);
    b2 = imp_of("AVCaptureDevice", 1, "requestAccessForMediaType:completionHandler:");
    CHECK(b2);
    ASYNC_TWICE(b2(NULL, NULL, "vide", &B_BOOL), CHECK(g_bool == 0));
    uint64_t (*rp)(void *, void *) = imp_of("AVAudioSession", 0, "recordPermission");
    CHECK(rp && rp(NULL, NULL) == 0x64656e79u);
    rp = imp_of("AVAudioApplication", 0, "recordPermission");
    CHECK(rp && rp(NULL, NULL) == 0x64656e79u);
    b1 = imp_of("AVAudioSession", 0, "requestRecordPermission:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_BOOL), CHECK(g_bool == 0));
    b1 = imp_of("AVAudioApplication", 1, "requestRecordPermissionWithCompletionHandler:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_BOOL), CHECK(g_bool == 0));

    /* ---- LocalAuthentication ---- */
    uint8_t (*can)(void *, void *, int64_t, void **) = imp_of("LAContext", 0, "canEvaluatePolicy:error:");
    CHECK(can);
    for (int rep = 0; rep < 2; rep++) {
        void *err = NULL;
        CHECK(can(NULL, NULL, 1, &err) == 0 && is_err(err, "com.apple.LocalAuthentication", -6));
        CHECK(can(NULL, NULL, 2, &err) == 0 && is_err(err, "com.apple.LocalAuthentication", -5));
        CHECK(can(NULL, NULL, 1, NULL) == 0);
    }
    void (*ev)(void *, void *, int64_t, void *, void *) =
        imp_of("LAContext", 0, "evaluatePolicy:localizedReason:reply:");
    CHECK(ev);
    ASYNC_TWICE(ev(NULL, NULL, 1, NULL, &B_BOOL_OBJ),
                CHECK(g_bool == 0 && is_err(g_arg1, "com.apple.LocalAuthentication", -6)));
    int64_t (*bt)(void *, void *) = imp_of("LAContext", 0, "biometryType");
    CHECK(bt && bt(NULL, NULL) == 0);

    /* ---- Contacts / EventKit ---- */
    st = imp_of("CNContactStore", 1, "authorizationStatusForEntityType:");
    CHECK(st && st(NULL, NULL, 0) == 2);
    st = imp_of("EKEventStore", 1, "authorizationStatusForEntityType:");
    CHECK(st && st(NULL, NULL, 0) == 2 && st(NULL, NULL, (void *)1) == 2);
    void (*ent)(void *, void *, int64_t, void *) =
        imp_of("CNContactStore", 0, "requestAccessForEntityType:completionHandler:");
    CHECK(ent);
    ASYNC_TWICE(ent(NULL, NULL, 0, &B_BOOL_OBJ), CHECK(g_bool == 0 && g_arg1 == NULL));
    ent = imp_of("EKEventStore", 0, "requestAccessToEntityType:completion:");
    CHECK(ent);
    ASYNC_TWICE(ent(NULL, NULL, 0, &B_BOOL_OBJ), CHECK(g_bool == 0 && g_arg1 == NULL));
    b1 = imp_of("EKEventStore", 0, "requestFullAccessToEventsWithCompletion:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_BOOL_OBJ), CHECK(g_bool == 0 && g_arg1 == NULL));
    b1 = imp_of("EKEventStore", 0, "requestWriteOnlyAccessToEventsWithCompletion:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_BOOL_OBJ), CHECK(g_bool == 0 && g_arg1 == NULL));
    b1 = imp_of("EKEventStore", 0, "requestFullAccessToRemindersWithCompletion:");
    CHECK(b1);
    ASYNC_TWICE(b1(NULL, NULL, &B_BOOL_OBJ), CHECK(g_bool == 0 && g_arg1 == NULL));

    /* ---- StoreKit ---- */
    no = imp_of("SKPaymentQueue", 1, "canMakePayments");
    CHECK(no && no(NULL, NULL) == 0 && no(NULL, NULL) == 0);

    /* ---- NULL completion safety ---- */
    {
        int c0 = g_copies;
        b1 = imp_of("DCDevice", 0, "generateTokenWithCompletionHandler:");
        b1(NULL, NULL, NULL);
        unreq(NULL, NULL, 0, NULL);
        b2 = imp_of("AVCaptureDevice", 1, "requestAccessForMediaType:completionHandler:");
        b2(NULL, NULL, "vide", NULL);
        ev(NULL, NULL, 1, NULL, NULL);
        ent(NULL, NULL, 0, NULL);
        CHECK(g_nwork == 0 && g_copies == c0);
    }

    /* ---- many in flight: pool + malloc overflow, each delivered once ---- */
    {
        b1 = imp_of("DCDevice", 0, "generateTokenWithCompletionHandler:");
        reset_cb();
        for (int i = 0; i < 100; i++) b1(NULL, NULL, &B_OBJ_OBJ);
        CHECK(g_calls == 0 && g_nwork == 100 && tcc_hooks_test_ctx_in_use() == 100);
        CHECK(drain() == 100 && g_calls == 100 && tcc_hooks_test_ctx_in_use() == 0);
        CHECK(g_copies == g_releases);
    }
    CHECK(g_copies == g_releases);

    interactive_tests();
    CHECK(g_copies == g_releases);

    if (g_failures) {
        fprintf(stderr, "tcc_hooks_test: %d failure(s)\n", g_failures);
        return 1;
    }
    (void)checks_before;
    printf("tcc_hooks_test: OK (%d hooks, copies=%d releases=%d)\n", TCC_HOOK_COUNT, g_copies, g_releases);
    return 0;
}
