/* bg_urlsession_test.c: host test for the background NSURLSession shim. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bg_urlsession.h"

/* --- Mock CFNetwork model ------------------------------------------ */
#define DISP_DEFAULT    "default"
#define DISP_BACKGROUND "background"

typedef struct {
    const char *identifier;
    const char *disposition;
    int background_session;
    int supports_av_downloads;
    const char *shared_container;
    int sends_launch_events;
    int discretionary;
    const char *extra_header;
    int retain_count;
} mock_cfg;

typedef struct {
    mock_cfg cfg_snapshot;
    void *delegate;
    void *queue;
    int is_local_session;
} mock_session;

static mock_cfg g_cfgs[32];
static int g_ncfgs;
static mock_session g_sessions[32];
static int g_nsessions;
static struct { int d; } g_cls_cfg;
static struct { int d; } g_cls_session;
static struct { int d; } g_cls_av_session;
static int g_cfnet_loaded = 1;
static int g_default_fails;
static int g_releases;

static mock_cfg *new_cfg(const char *disp) {
    assert(g_ncfgs < 32);
    mock_cfg *c = &g_cfgs[g_ncfgs++];
    memset(c, 0, sizeof(*c));
    c->disposition = disp;
    c->retain_count = 1;
    return c;
}

static mock_cfg *make_bg_config(const char *ident) {
    mock_cfg *c = new_cfg(DISP_BACKGROUND);
    c->identifier = ident;
    c->background_session = 1;
    c->sends_launch_events = 1;
    return c;
}

/* Apple's original +[NSURLSession sessionWithConfiguration:delegate:delegateQueue:]
 * and +[NSURLSession _sessionWithConfiguration:delegate:delegateDispatchQueue:]. */
static void *orig_create_session(void *self, void *cmd, void *cfg_p,
                                 void *delegate, void *queue) {
    (void)self; (void)cmd;
    assert(g_nsessions < 32);
    mock_cfg *cfg = cfg_p;
    mock_session *s = &g_sessions[g_nsessions++];
    memset(s, 0, sizeof(*s));
    if (cfg) s->cfg_snapshot = *cfg;
    s->delegate = delegate;
    s->queue = queue;
    s->is_local_session = (!cfg || strcmp(cfg->disposition, DISP_BACKGROUND) != 0);
    return s;
}

/* Mirror of 23G90 +[AVAssetDownloadURLSession sessionWithConfiguration:
 * assetDownloadDelegate:delegateQueue:] (YouTube 21.49.5 regression). */
static mock_session *create_av_download_session(mock_cfg *cfg, void *delegate, void *queue) {
    if (!cfg || strcmp(cfg->disposition, DISP_BACKGROUND) != 0) {
        return NULL; /* real CFNetwork throws NSInvalidArgumentException here */
    }
    mock_cfg copy = *cfg;
    copy.supports_av_downloads = 1;
    return orig_create_session(&g_cls_av_session, NULL, &copy, delegate, queue);
}

typedef struct { const char *sel; void *imp; } mock_method;
static mock_method g_methods[] = {
    {"sessionWithConfiguration:delegate:delegateQueue:", (void *)orig_create_session},
    {"_sessionWithConfiguration:delegate:delegateDispatchQueue:", (void *)orig_create_session},
};

static const char *g_sels[64];
static int g_nsels;
static void *m_sel_registerName(const char *name) {
    for (int i = 0; i < g_nsels; i++) if (!strcmp(g_sels[i], name)) return (void *)g_sels[i];
    assert(g_nsels < 64);
    g_sels[g_nsels] = strdup(name);
    return (void *)g_sels[g_nsels++];
}
static void *m_objc_getClass(const char *name) {
    if (!g_cfnet_loaded) return NULL;
    if (!strcmp(name, "NSURLSession")) return &g_cls_session;
    if (!strcmp(name, "NSURLSessionConfiguration")) return &g_cls_cfg;
    return NULL;
}
static void *m_class_getClassMethod(void *cls, void *sel) {
    if (cls != &g_cls_session) return NULL;
    for (size_t i = 0; i < sizeof(g_methods) / sizeof(g_methods[0]); i++)
        if (!strcmp(g_methods[i].sel, (const char *)sel)) return &g_methods[i];
    return NULL;
}
static void *m_method_setImplementation(void *m, void *imp) {
    mock_method *mm = m;
    void *old = mm->imp;
    mm->imp = imp;
    return old;
}
static mock_session *call_session(void *cls, const char *sel, mock_cfg *cfg,
                                  void *delegate, void *queue) {
    mock_method *m = m_class_getClassMethod(&g_cls_session, m_sel_registerName(sel));
    assert(m);
    return ((void *(*)(void *, void *, void *, void *, void *))m->imp)(
        cls, m_sel_registerName(sel), cfg, delegate, queue);
}

static void m_objc_release(void *obj) {
    mock_cfg *c = obj;
    assert(c && c->retain_count > 0);
    c->retain_count--;
    g_releases++;
}

static void *m_objc_msgSend(void *obj, void *sel, void *a1) {
    const char *s = sel;
    if (obj == &g_cls_cfg && !strcmp(s, "defaultSessionConfiguration"))
        return g_default_fails ? NULL : new_cfg(DISP_DEFAULT);
    mock_cfg *c = obj;
    if (!strcmp(s, "respondsToSelector:")) {
        const char *q = a1;
        int ok = !strcmp(q, "isBackgroundSession") ||
                 !strcmp(q, "_supportsAVAssetDownloads");
        return (void *)(uintptr_t)ok;
    }
    if (!strcmp(s, "isBackgroundSession"))
        return (void *)(uintptr_t)(c->background_session ? 1 : 0);
    if (!strcmp(s, "_supportsAVAssetDownloads"))
        return (void *)(uintptr_t)(c->supports_av_downloads ? 1 : 0);
    if (!strcmp(s, "disposition"))
        return (void *)c->disposition;
    if (!strcmp(s, "copy")) {
        mock_cfg *cp = new_cfg(c->disposition);
        *cp = *c;
        cp->retain_count = 1;
        return cp;
    }
    if (!strcmp(s, "setDisposition:")) {
        c->disposition = a1;
        return NULL;
    }
    if (!strcmp(s, "setBackgroundSession:")) {
        c->background_session = ((uintptr_t)a1 & 0xff) != 0;
        return NULL;
    }
    if (!strcmp(s, "release")) {
        m_objc_release(obj);
        return NULL;
    }
    fprintf(stderr, "unexpected msgSend %s\n", s);
    abort();
}

static void (*g_load_cb)(const void *);
static void m_addLoadImageFunc(void (*f)(const void *)) { g_load_cb = f; f(NULL); }

static void *m_dlsym(const char *n) {
    if (!strcmp(n, "objc_getClass")) return (void *)m_objc_getClass;
    if (!strcmp(n, "sel_registerName")) return (void *)m_sel_registerName;
    if (!strcmp(n, "class_getClassMethod")) return (void *)m_class_getClassMethod;
    if (!strcmp(n, "method_setImplementation")) return (void *)m_method_setImplementation;
    if (!strcmp(n, "objc_msgSend")) return (void *)m_objc_msgSend;
    if (!strcmp(n, "objc_release")) return (void *)m_objc_release;
    if (!strcmp(n, "objc_addLoadImageFunc")) return (void *)m_addLoadImageFunc;
    return NULL;
}
static const char *g_env_off;
static const char *m_getenv(const char *n) {
    return !strcmp(n, "IOSWINE_NO_BG_URLSESSION") ? g_env_off : NULL;
}
static int g_logs;
static void m_log(const char *s, size_t n) { (void)s; (void)n; g_logs++; }

static const bgus_ops_t g_ops = { m_dlsym, m_getenv, m_log };

static void reset(void) {
    g_methods[0].imp = (void *)orig_create_session;
    g_methods[1].imp = (void *)orig_create_session;
    g_ncfgs = 0;
    g_nsessions = 0;
    g_cfnet_loaded = 1;
    g_default_fails = 0;
    g_releases = 0;
    g_env_off = NULL;
    g_load_cb = NULL;
    g_logs = 0;
    bg_urlsession_test_configure(&g_ops);
}

int main(void) {
    /* 1. Baseline: without shim, background NSURLSession routes to missing daemon. */
    reset();
    mock_cfg *bg = make_bg_config("com.app.bg");
    mock_session *s = call_session(&g_cls_session,
        "sessionWithConfiguration:delegate:delegateQueue:", bg, (void *)0x1, (void *)0x2);
    assert(s && !s->is_local_session);

    /* 2. With shim: NSURLSession routes background config to local in-process
     *    session while preserving all app properties and NOT mutating caller's cfg. */
    reset();
    assert(bg_urlsession_install_hooks() == 0);
    assert(bg_urlsession_installed_mask() == BGUS_HOOK_ALL);
    bg = make_bg_config("com.app.bg");
    bg->shared_container = "group.app";
    bg->discretionary = 1;
    bg->extra_header = "X-Test: 1";
    s = call_session(&g_cls_session,
        "sessionWithConfiguration:delegate:delegateQueue:", bg, (void *)0x11, (void *)0x22);
    assert(s && s->is_local_session);
    assert(!strcmp(s->cfg_snapshot.identifier, "com.app.bg"));
    assert(!strcmp(s->cfg_snapshot.disposition, DISP_DEFAULT));
    assert(s->cfg_snapshot.background_session == 0);
    assert(!strcmp(s->cfg_snapshot.shared_container, "group.app"));
    assert(s->cfg_snapshot.discretionary == 1);
    assert(!strcmp(s->cfg_snapshot.extra_header, "X-Test: 1"));
    assert(s->delegate == (void *)0x11 && s->queue == (void *)0x22);
    /* Caller's original config stays untouched and copy was released. */
    assert(!strcmp(bg->disposition, DISP_BACKGROUND) && bg->background_session == 1);
    assert(g_releases == 1);

    /* 3. YouTube regression: AVAssetDownloadURLSession still sees genuine
     *    background disposition on the same config and succeeds without throwing! */
    mock_session *av = create_av_download_session(bg, (void *)0x33, (void *)0x44);
    assert(av != NULL && !av->is_local_session && av->cfg_snapshot.supports_av_downloads == 1);
    /* Subclass calling NSURLSession factory directly is also left alone. */
    mock_session *sub = call_session(&g_cls_av_session,
        "sessionWithConfiguration:delegate:delegateQueue:", bg, NULL, NULL);
    assert(sub && !sub->is_local_session);
    /* Config with _supportsAVAssetDownloads=1 passed directly is left alone. */
    bg->supports_av_downloads = 1;
    mock_session *av_cfg = call_session(&g_cls_session,
        "sessionWithConfiguration:delegate:delegateQueue:", bg, NULL, NULL);
    assert(av_cfg && !av_cfg->is_local_session);
    bg->supports_av_downloads = 0;

    /* 4. Dispatch-queue internal factory also converts background configs. */
    mock_session *s2 = call_session(&g_cls_session,
        "_sessionWithConfiguration:delegate:delegateDispatchQueue:", bg, (void *)0x55, (void *)0x66);
    assert(s2 && s2->is_local_session && !strcmp(s2->cfg_snapshot.identifier, "com.app.bg"));
    assert(bg_urlsession_converted_count() == 2 && g_releases == 2 && g_logs >= 2);

    /* 5. Ordinary default configuration is untouched (no copy, no conversion). */
    mock_cfg *def = new_cfg(DISP_DEFAULT);
    mock_session *sdef = call_session(&g_cls_session,
        "sessionWithConfiguration:delegate:delegateQueue:", def, NULL, NULL);
    assert(sdef && sdef->is_local_session && bg_urlsession_converted_count() == 2 && g_releases == 2);

    /* 6. Idempotent install. */
    assert(bg_urlsession_install_hooks() == 0);
    assert(bg_urlsession_converted_count() == 2);

    /* 7. Fallback if defaultSessionConfiguration fails before disposition cached. */
    reset();
    assert(bg_urlsession_install_hooks() == 0);
    g_default_fails = 1;
    bg = make_bg_config("fb");
    s = call_session(&g_cls_session,
        "sessionWithConfiguration:delegate:delegateQueue:", bg, NULL, NULL);
    assert(s && !s->is_local_session && bg_urlsession_converted_count() == 0);

    /* 8. Kill switch. */
    reset();
    g_env_off = "1";
    assert(bg_urlsession_install_hooks() == -1);
    assert(bg_urlsession_installed_mask() == 0);

    /* 9. Lazy load: CFNetwork appears after first install attempt. */
    reset();
    g_cfnet_loaded = 0;
    assert(bg_urlsession_install_hooks() == -1);
    assert(g_load_cb != NULL);
    g_cfnet_loaded = 1;
    g_load_cb(NULL);
    assert(bg_urlsession_installed_mask() == BGUS_HOOK_ALL);
    bg = make_bg_config("late");
    s = call_session(&g_cls_session,
        "sessionWithConfiguration:delegate:delegateQueue:", bg, NULL, NULL);
    assert(s && s->is_local_session && !strcmp(s->cfg_snapshot.identifier, "late"));

    /* 10. No runtime: clean no-op. */
    bg_urlsession_test_configure(NULL);
    assert(bg_urlsession_install_hooks() == -1);

    printf("bg_urlsession_test: OK\n");
    return 0;
}
