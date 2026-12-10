/*
 * safari_bridge_test.c - End-to-end host test for the ISWS Safari Custom Tabs
 * URL bridge (081 Track A).
 *
 * Links the real production modules:
 *   - snapshot.c (+ safari_placeholder.h)
 *   - present.c + protocol.c + touch_input.c
 *   - hostpresent.c (-DHOSTPRESENT_LIB, real abstract Unix socket + ctl FIFO)
 *
 * Verifies:
 *   1. Default hostpresent (HOSTPRESENT_SAFARI unset, enable_safari=0) does NOT
 *      advertise ISWS_READY_FLAG_SAFARI; guest stays in offline placeholder mode
 *      and never sends ISWS_MSG_SAFARI_OPEN.
 *   2. Opt-in HOSTPRESENT_SAFARI=1 / enable_safari=1 advertises the capability;
 *      presenting SFSafariViewController reads initialURL, validates http/https,
 *      sends ISWS_MSG_SAFARI_OPEN over the real socket, and displays the local
 *      fallback Close button ("Opened in browser").
 *   3. Control FIFO `safari close <stale>` is ignored; `safari close <id>`
 *      delivers ISWS_MSG_SAFARI_CLOSED over the real socket (even through a
 *      touch flood via the dedicated non-lossy queue) and auto-dismisses via
 *      remoteViewControllerWillDismiss:nil exactly once.
 *   4. Control FIFO `safari unavailable <id>` swaps back to "In-app browser
 *      unavailable" without auto-dismissing; manual Close dismisses once.
 *   5. Reopen cycle sends a fresh monotonic request_id and dismisses cleanly.
 *   6. `safari error <id>` (presenter Activity destroyed) falls back to the
 *      local Close; a late CLOSED for the same id never dismisses.
 *   7. Presenter shutdown with the tab open swaps to the local fallback at
 *      once without resending; one manual Close finishes once.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hostpresent.h"
#include "present.h"
#include "protocol.h"

#define SNAPSHOT_HOST_TEST 1
#define SAFARI_AUTH_START_TEST 1
#include "snapshot.c"

extern void present_test_set_socket_name(const char *name);

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static char m_window, m_presenter, m_safari, m_root, m_placeholder, m_other;
static char m_button, m_config, m_placeholder_ivar, m_handler_ivar, m_callback_ivar;
static char m_nsurl, m_nsstr, m_auth_cb, m_auth_cfg;
static char m_scheme_nsstr, m_host_nsstr, m_path_nsstr;
static const char *m_top_class = "SFSafariViewController";
static int m_presented = 1;
static int m_added, m_enabled, m_finished, m_auth_opened;
static void *m_associated, *m_action, *m_target;
static void (*m_on_tap)(void *, void *, void *);
static char m_last_subtitle[128];
static char m_built_nsurl[ISWS_AUTH_MAX_URL + 1];
static char m_last_opened_url[ISWS_AUTH_MAX_URL + 1];
static const char *m_url = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
static uint64_t m_auth_cb_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
static const char *m_auth_scheme = "myapp";
static const char *m_auth_host = "auth.example.com";
static const char *m_auth_path = "/oauth/callback";
static int m_auth_ephemeral = 0;
static void (*m_will_initialize)(void *, void *);
static safari_sf_start_fn m_start_imp;
static char m_auth_vc_ivar;
static int m_started, m_present_requests;

static void *m_oid_resume_imp, *m_oid_should_imp, *m_oid_finish_imp;
static void *m_oid_tokreq_imp, *m_oid_update_imp;
static int m_oid_calls[5];
static uint8_t m_oid_resume_rc = 1, m_oid_should_rc = 1;
static char m_oid_fake_err;
static char m_trace_log[4096];
static size_t m_trace_log_len;

static void m_capture_log(const char *buf, size_t len) {
    if (m_trace_log_len + len < sizeof(m_trace_log)) {
        memcpy(m_trace_log + m_trace_log_len, buf, len);
        m_trace_log_len += len;
        m_trace_log[m_trace_log_len] = '\0';
    }
}

static uint8_t m_oid_resume_orig(void *self, void *cmd, void *url, void **err) {
    (void)self; (void)cmd; (void)url;
    m_oid_calls[0]++;
    if (err && !m_oid_resume_rc) *err = &m_oid_fake_err;
    return m_oid_resume_rc;
}
static uint8_t m_oid_should_orig(void *self, void *cmd, void *url) {
    (void)self; (void)cmd; (void)url;
    m_oid_calls[1]++;
    return m_oid_should_rc;
}
static void m_oid_finish_orig(void *self, void *cmd, void *resp, void *err) {
    (void)self; (void)cmd; (void)resp; (void)err;
    m_oid_calls[2]++;
}
static void m_oid_tokreq_orig(void *cls, void *cmd, void *req, void *auth_resp, void *cb) {
    (void)cls; (void)cmd; (void)req; (void)auth_resp; (void)cb;
    m_oid_calls[3]++;
}
static void m_oid_update_orig(void *self, void *cmd, void *resp, void *err) {
    (void)self; (void)cmd; (void)resp; (void)err;
    m_oid_calls[4]++;
}

static void m_observe(void (*observer)(void *, void *), void *context) {
    m_will_initialize = observer;
    observer(context, "AlreadyInitializedClass");
}
static const char *m_runtime_class_name(void *cls) { return cls; }
static void *m_auth_start_method(void *cls, void *sel) {
    if (!strcmp(cls, "SFAuthenticationSession")) {
        assert(!strcmp(sel, "_startRequestingFromWebAuthenticationSession:inWindow:dryRun:"));
        return &m_start_imp;
    }
    if (!strcmp(cls, "OIDAuthorizationSession")) {
        if (!strcmp(sel, "resumeExternalUserAgentFlowWithURL:error:")) return &m_oid_resume_imp;
        if (!strcmp(sel, "shouldHandleURL:")) return &m_oid_should_imp;
        if (!strcmp(sel, "didFinishWithResponse:error:")) return &m_oid_finish_imp;
    }
    if (!strcmp(cls, "OIDAuthState")) {
        if (!strcmp(sel, "updateWithTokenResponse:error:")) return &m_oid_update_imp;
    }
    return NULL;
}
static void *m_auth_class_method(void *cls, void *sel) {
    if (!strcmp(cls, "OIDAuthorizationService") &&
        !strcmp(sel, "performTokenRequest:originalAuthorizationResponse:callback:"))
        return &m_oid_tokreq_imp;
    return NULL;
}
static void *m_get_imp(void *method) { return *(void **)method; }
static void *m_set_imp(void *method, void *imp) {
    void *old = m_get_imp(method);
    *(void **)method = imp;
    return old;
}
static uint8_t m_sf_start(void *self, void *cmd, uint8_t from_as, void *window, uint8_t dry_run) {
    assert(self && from_as && cmd && window);
    m_started++;
    return 1;
}

static void *m_lookup(const char *name) { return (void *)name; }
static const char *m_class_name(void *obj) {
    if (obj == &m_safari) return m_top_class;
    if (obj == &m_placeholder) return "SFSafariLaunchPlaceholderView";
    return "Other";
}
static void *m_find_ivar(void *cls, const char *name) {
    if (!strcmp(cls, "SFAuthenticationSession") && !strcmp(name, "_authViewController")) return &m_auth_vc_ivar;
    if (!strcmp(name, "_launchPlaceholderView")) {
        assert(!strcmp(cls, "SFSafariViewController"));
        return &m_placeholder_ivar;
    }
    if (!strcmp(name, "_callback")) {
        assert(!strcmp(cls, "SFAuthenticationViewController"));
        return &m_callback_ivar;
    }
    assert(!strcmp(cls, "SFSafariLaunchPlaceholderView") && !strcmp(name, "_dismissalHandler"));
    return &m_handler_ivar;
}
static void *m_get_ivar(void *obj, void *slot) {
    (void)obj;
    if (slot == &m_placeholder_ivar) return &m_placeholder;
    if (slot == &m_callback_ivar) return &m_auth_cb;
    if (slot == &m_auth_vc_ivar) return &m_safari;
    return NULL;
}
static _Bool m_add_method(void *cls, void *sel, void *imp, const char *types) {
    (void)cls; (void)types;
    m_action = sel;
    m_on_tap = imp;
    return 1;
}
static void *m_get_assoc(void *obj, const void *key) {
    (void)obj; (void)key;
    return m_associated;
}
static void m_set_assoc(void *obj, const void *key, void *val, uintptr_t policy) {
    (void)obj; (void)key; (void)policy;
    m_associated = val;
}
static uintptr_t m_msg_send(void *obj, const char *sel, ...);
static void *m_resolve(const char *name) {
    if (!strcmp(name, "_objc_addWillInitializeClassFunc")) return m_observe;
    if (!strcmp(name, "class_getName")) return m_runtime_class_name;
    if (!strcmp(name, "class_getInstanceMethod")) return m_auth_start_method;
    if (!strcmp(name, "class_getClassMethod")) return m_auth_class_method;
    if (!strcmp(name, "method_getImplementation")) return m_get_imp;
    if (!strcmp(name, "method_setImplementation")) return m_set_imp;
    if (!strcmp(name, "sel_registerName")) return m_lookup;
    if (!strcmp(name, "objc_msgSend")) return m_msg_send;
    if (!strcmp(name, "class_getInstanceVariable")) return m_find_ivar;
    if (!strcmp(name, "object_getIvar")) return m_get_ivar;
    if (!strcmp(name, "class_addMethod")) return m_add_method;
    if (!strcmp(name, "objc_getAssociatedObject")) return m_get_assoc;
    if (!strcmp(name, "objc_setAssociatedObject")) return m_set_assoc;
    return NULL;
}

static uintptr_t m_msg_send(void *obj, const char *sel, ...) {
    if (!obj) return 0;
    va_list args;
    va_start(args, sel);
    uintptr_t r = 0;
    if (!strcmp(sel, "respondsToSelector:")) r = 1;
    else if (!strcmp(sel, "_presentViewController")) m_present_requests++;
    else if (!strcmp(sel, "rootViewController")) r = (uintptr_t)&m_presenter;
    else if (!strcmp(sel, "presentedViewController")) {
        if (obj == &m_presenter && m_presented) r = (uintptr_t)&m_safari;
    } else if (!strcmp(sel, "presentingViewController")) {
        r = m_presented ? (uintptr_t)&m_presenter : 0;
    } else if (!strcmp(sel, "viewIfLoaded")) r = (uintptr_t)&m_root;
    else if (!strcmp(sel, "window")) r = (uintptr_t)&m_window;
    else if (!strcmp(sel, "isHidden") || !strcmp(sel, "isBeingDismissed") ||
             !strcmp(sel, "_containedRemoteViewController")) r = 0;
    else if (!strcmp(sel, "initialURL")) r = (uintptr_t)&m_nsurl;
    else if (!strcmp(sel, "absoluteString")) r = (uintptr_t)&m_nsstr;
    else if (!strcmp(sel, "callbackType")) r = (uintptr_t)m_auth_cb_type;
    else if (!strcmp(sel, "customScheme")) r = m_auth_scheme ? (uintptr_t)&m_scheme_nsstr : 0;
    else if (!strcmp(sel, "host")) r = m_auth_host ? (uintptr_t)&m_host_nsstr : 0;
    else if (!strcmp(sel, "path")) r = m_auth_path ? (uintptr_t)&m_path_nsstr : 0;
    else if (!strcmp(sel, "configuration")) r = (uintptr_t)&m_auth_cfg;
    else if (!strcmp(sel, "_storageModeForAuthenticationSession")) r = m_auth_ephemeral;
    else if (!strcmp(sel, "UTF8String")) {
        if (obj == &m_scheme_nsstr) r = (uintptr_t)m_auth_scheme;
        else if (obj == &m_host_nsstr) r = (uintptr_t)m_auth_host;
        else if (obj == &m_path_nsstr) r = (uintptr_t)m_auth_path;
        else r = (uintptr_t)m_url;
    } else if (!strcmp(sel, "length")) {
        if (obj == &m_scheme_nsstr) r = (uintptr_t)strlen(m_auth_scheme);
        else if (obj == &m_host_nsstr) r = (uintptr_t)strlen(m_auth_host);
        else if (obj == &m_path_nsstr) r = (uintptr_t)strlen(m_auth_path);
        else r = (uintptr_t)strlen(m_url);
    } else if (!strcmp(sel, "superview")) {
        if (obj == &m_button) r = (uintptr_t)&m_placeholder;
        if (obj == &m_placeholder) r = (uintptr_t)&m_root;
    } else if (!strcmp(sel, "filledButtonConfiguration")) r = (uintptr_t)&m_config;
    else if (!strcmp(sel, "stringWithUTF8String:")) r = (uintptr_t)va_arg(args, char *);
    else if (!strcmp(sel, "URLWithString:")) {
        const char *s = va_arg(args, char *);
        snprintf(m_built_nsurl, sizeof(m_built_nsurl), "%s", s ? s : "");
        r = (uintptr_t)m_built_nsurl;
    } else if (!strcmp(sel, "setTitle:")) { (void)va_arg(args, char *); }
    else if (!strcmp(sel, "setSubtitle:")) {
        const char *sub = va_arg(args, char *);
        snprintf(m_last_subtitle, sizeof(m_last_subtitle), "%s", sub ? sub : "");
    } else if (!strcmp(sel, "buttonWithConfiguration:primaryAction:")) {
        (void)va_arg(args, void *); (void)va_arg(args, void *);
        m_enabled = 1;
        r = (uintptr_t)&m_button;
    } else if (!strcmp(sel, "addTarget:action:forControlEvents:")) {
        m_target = va_arg(args, void *);
        (void)va_arg(args, void *);
        (void)va_arg(args, uint64_t);
    } else if (!strcmp(sel, "addSubview:")) {
        (void)va_arg(args, void *);
        m_added++;
    } else if (!strcmp(sel, "removeFromSuperview")) {
        m_added--;
    } else if (!strcmp(sel, "centerXAnchor") || !strcmp(sel, "centerYAnchor") ||
               !strcmp(sel, "constraintEqualToAnchor:")) {
        r = (uintptr_t)&m_other;
    } else if (!strcmp(sel, "isEnabled")) r = m_enabled;
    else if (!strcmp(sel, "setEnabled:")) m_enabled = va_arg(args, int);
    else if (!strcmp(sel, "remoteViewControllerWillDismiss:")) {
        (void)va_arg(args, void *);
        m_finished++;
    } else if (!strcmp(sel, "remoteViewController:hostApplicationOpenURL:")) {
        (void)va_arg(args, void *);
        const char *u = va_arg(args, char *);
        snprintf(m_last_opened_url, sizeof(m_last_opened_url), "%s", u ? u : "");
        m_auth_opened++;
    }
    va_end(args);
    return r;
}

static void reset_ui(void) {
    m_presented = 0;
    snap_nav_settle(&m_window);
    m_associated = NULL;
    m_added = 0;
    m_enabled = 0;
    m_finished = 0;
    m_auth_opened = 0;
    m_last_subtitle[0] = '\0';
    m_last_opened_url[0] = '\0';
    m_presented = 1;
}

static int write_ctl(const char *path, const char *line) {
    int fd = open(path, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    size_t len = strlen(line);
    ssize_t n = write(fd, line, len);
    close(fd);
    return n == (ssize_t)len ? 0 : -1;
}

static const char *m_getenv(const char *name) { return getenv(name); }

static void init_mock_runtime(void) {
    static snapshot_test_ops_t ops = {
        .dlsym_default = m_resolve,
        .log_fn = m_capture_log,
        .getenv_fn = m_getenv,
    };
    snapshot_test_reset();
    g_test_ops = &ops;
    g_syms.objc_msgSend = m_msg_send;
    g_syms.sel_registerName = g_syms.objc_getClass = m_lookup;
    g_syms.object_getClassName = m_class_name;
    g_syms.sel_rootViewController = m_lookup("rootViewController");
    g_syms.sel_presentedViewController = m_lookup("presentedViewController");
    g_syms.sel_respondsToSelector = m_lookup("respondsToSelector:");
    g_syms.sel_isHidden = m_lookup("isHidden");
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char sock[64], ctl[256], out[256];
    int pid = (int)getpid();

    init_mock_runtime();

    /* No window or snapshot tick yet. SF is first initialized inside a lazy
     * framework load. The public canStart dry run must not present anything. */
    m_start_imp = m_sf_start;
    safari_auth_install_hooks();
    CHECK(m_will_initialize && m_start_imp == m_sf_start);
    m_will_initialize(NULL, "SFAuthenticationSession");
    CHECK(m_start_imp != m_sf_start);
    m_presented = 0;
    CHECK(m_start_imp(&m_auth_cb, "start", 1, &m_window, 1) && m_started == 1 && !m_present_requests);
    CHECK(m_start_imp(&m_auth_cb, "start", 1, &m_window, 0) && m_started == 2 && m_present_requests == 1);
    m_presented = 1;

    /* 1. Default hostpresent (HOSTPRESENT_SAFARI unset) must keep Safari bridge OFF. */
    unsetenv("HOSTPRESENT_SAFARI");
    snprintf(sock, sizeof(sock), "ioswine-safari-off-%d", pid);
    snprintf(ctl, sizeof(ctl), "%s/safari-off-%d.ctl", tmp, pid);
    snprintf(out, sizeof(out), "%s/safari-off-%d.png", tmp, pid);
    unlink(ctl); unlink(out);
    hostpresent_cfg_t cfg_off = {
        .socket_name = sock, .ctl_path = ctl, .out_path = out, .vsync_hz = 60
    };
    hostpresent_ctx_t *hp_off = hostpresent_start(&cfg_off);
    CHECK(hp_off != NULL);
    if (hp_off) {
        present_test_set_socket_name(sock);
        CHECK(present_init_timeout(64, 64, 5000) == 0);
        CHECK(present_peer_supports_safari() == 0);
        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(m_added == 1 && strcmp(m_last_subtitle, "In-app browser unavailable") == 0);
        CHECK(hostpresent_safari_open_count(hp_off) == 0);
        /* Even direct send is suppressed (-2) without killing the session. */
        isws_safari_open_t probe = { .request_id = 1, .flags = 0, .url_len = 19,
                                     .url = "https://example.com" };
        CHECK(present_send_safari_open(&probe) == -2);
        CHECK(present_connected() == 1);
        present_shutdown();
        present_test_set_socket_name(NULL);
        hostpresent_stop(hp_off);
    }
    unlink(ctl); unlink(out);

    /* 2. Opt-in HOSTPRESENT_SAFARI=1 end-to-end flow over real socket + ctl FIFO. */
    CHECK(setenv("HOSTPRESENT_SAFARI", "1", 1) == 0);
    snprintf(sock, sizeof(sock), "ioswine-safari-on-%d", pid);
    snprintf(ctl, sizeof(ctl), "%s/safari-on-%d.ctl", tmp, pid);
    snprintf(out, sizeof(out), "%s/safari-on-%d.png", tmp, pid);
    unlink(ctl); unlink(out);
    hostpresent_cfg_t cfg_on = {
        .socket_name = sock, .ctl_path = ctl, .out_path = out, .vsync_hz = 60
    };
    hostpresent_ctx_t *hp = hostpresent_start(&cfg_on);
    CHECK(hp != NULL);
    if (hp) {
        present_test_set_socket_name(sock);
        CHECK(present_init_timeout(64, 64, 5000) == 0);
        CHECK(present_peer_supports_safari() == 1);

        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(m_added == 1 && strcmp(m_last_subtitle, "Opened in browser") == 0);
        for (int i = 0; i < 200 && hostpresent_safari_open_count(hp) < 1; i++) usleep(1000);
        CHECK(hostpresent_safari_open_count(hp) == 1);
        isws_safari_open_t got = {0};
        CHECK(hostpresent_last_safari_open(hp, &got) == 1);
        CHECK(got.request_id == 1 && strcmp(got.url, m_url) == 0);

        /* Stale ctl command is ignored. */
        CHECK(write_ctl(ctl, "safari close 999\n") == 0);
        for (int i = 0; i < 50; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_finished == 0 && m_enabled == 1);

        /* Matching `safari close 1` triggers remoteViewControllerWillDismiss:nil once,
         * even across a burst of touch events (dedicated non-lossy queue). */
        for (int t = 0; t < 20; t++) {
            CHECK(write_ctl(ctl, "tap 720 1600\n") == 0);
        }
        CHECK(write_ctl(ctl, "safari close 1\nsafari close 1\n") == 0);
        for (int i = 0; i < 400 && m_finished == 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_finished == 1 && m_enabled == 0);
        for (int i = 0; i < 30; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_finished == 1);

        /* Reopen + `safari unavailable 2` -> fallback Close without auto-dismiss. */
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_safari_open_count(hp) < 2; i++) usleep(1000);
        CHECK(hostpresent_safari_open_count(hp) == 2);
        CHECK(hostpresent_last_safari_open(hp, &got) == 1 && got.request_id == 2);
        CHECK(write_ctl(ctl, "safari unavailable 2\n") == 0);
        for (int i = 0; i < 200 && strcmp(m_last_subtitle, "In-app browser unavailable") != 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(strcmp(m_last_subtitle, "In-app browser unavailable") == 0);
        CHECK(m_finished == 0 && m_enabled == 1);
        m_on_tap(m_target, m_action, &m_button);
        CHECK(m_finished == 1 && m_enabled == 0);

        /* Reopen #3 with http:// URL and auto-dismiss on `safari close 3`. */
        m_url = "http://127.0.0.1:8080/guide";
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_safari_open_count(hp) < 3; i++) usleep(1000);
        CHECK(hostpresent_safari_open_count(hp) == 3);
        CHECK(hostpresent_last_safari_open(hp, &got) == 1 &&
              got.request_id == 3 && strcmp(got.url, m_url) == 0);
        CHECK(write_ctl(ctl, "safari close 3\n") == 0);
        for (int i = 0; i < 200 && m_finished == 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_finished == 1 && m_enabled == 0);

        /* Reopen #4: Activity destroyed while the tab is open (`safari error 4`)
         * swaps to the local fallback; a late `safari close 4` never dismisses. */
        m_url = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_safari_open_count(hp) < 4; i++) usleep(1000);
        CHECK(hostpresent_safari_open_count(hp) == 4);
        CHECK(hostpresent_last_safari_open(hp, &got) == 1 && got.request_id == 4);
        CHECK(strcmp(m_last_subtitle, "Opened in browser") == 0);
        CHECK(write_ctl(ctl, "safari error 4\n") == 0);
        for (int i = 0; i < 200 && strcmp(m_last_subtitle, "In-app browser unavailable") != 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(strcmp(m_last_subtitle, "In-app browser unavailable") == 0);
        CHECK(write_ctl(ctl, "safari close 4\n") == 0);
        for (int i = 0; i < 50; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_finished == 0 && m_enabled == 1);
        m_on_tap(m_target, m_action, &m_button);
        m_on_tap(m_target, m_action, &m_button);
        CHECK(m_finished == 1 && m_enabled == 0);

        /* Reopen #5, then the presenter goes away with the tab open: the guest
         * falls back to Close at once and never resends. */
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_safari_open_count(hp) < 5; i++) usleep(1000);
        CHECK(hostpresent_safari_open_count(hp) == 5);
        CHECK(strcmp(m_last_subtitle, "Opened in browser") == 0);
        present_shutdown();
        snap_nav_settle(&m_window);
        CHECK(strcmp(m_last_subtitle, "In-app browser unavailable") == 0);
        CHECK(m_finished == 0 && m_enabled == 1);
        snap_nav_settle(&m_window);
        CHECK(hostpresent_safari_open_count(hp) == 5);
        m_on_tap(m_target, m_action, &m_button);
        CHECK(m_finished == 1 && m_enabled == 0);

        present_test_set_socket_name(NULL);
        hostpresent_stop(hp);
    }
    unsetenv("HOSTPRESENT_SAFARI");
    unlink(ctl); unlink(out);

    /* 3. Auth Tab wire codec + callback matching unit tests (083). */
    {
        uint8_t buf[ISWS_AUTH_OPEN_MAX_SIZE + 16];
        isws_auth_open_t req = {0}, req_out = {0};
        req.request_id = 42;
        req.flags = ISWS_AUTH_OPEN_FLAG_EPHEMERAL;
        req.callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
        const char *u = "https://idp.example.com/authorize?client_id=test&state=xyz";
        req.url_len = (uint16_t)strlen(u);
        memcpy(req.url, u, req.url_len + 1);
        req.callback_a_len = 5;
        memcpy(req.callback_a, "myapp", 6);
        size_t n = isws_encode_auth_open(buf, sizeof(buf), &req);
        CHECK(n == ISWS_AUTH_OPEN_MIN_SIZE + req.url_len + req.callback_a_len);
        CHECK(isws_decode_auth_open(buf, n, &req_out) == 0);
        CHECK(req_out.request_id == 42 && req_out.flags == ISWS_AUTH_OPEN_FLAG_EPHEMERAL &&
              req_out.callback_type == ISWS_AUTH_CALLBACK_CUSTOM_SCHEME &&
              strcmp(req_out.url, u) == 0 && strcmp(req_out.callback_a, "myapp") == 0 &&
              req_out.callback_b_len == 0);
        CHECK(isws_decode_auth_open(buf, n - 1, &req_out) == -1);

        /* Callback matching for custom scheme (case-insensitive) and rejection of mismatch/privileged. */
        CHECK(isws_auth_url_matches_callback(&req_out, "myapp://cb?code=1", 17) == 1);
        CHECK(isws_auth_url_matches_callback(&req_out, "MYAPP://cb?code=1", 17) == 1);
        CHECK(isws_auth_url_matches_callback(&req_out, "otherapp://cb?code=1", 20) == 0);
        CHECK(isws_auth_url_matches_callback(&req_out, "https://idp.example.com/cb", 26) == 0);
        CHECK(isws_auth_url_matches_callback(&req_out, "myapp:", 6) == 0);

        /* Disallowed custom schemes rejected by codec. */
        const char *bad_schemes[] = { "http", "https", "file", "content", "intent", "javascript", "data", "1bad" };
        for (size_t i = 0; i < sizeof(bad_schemes) / sizeof(bad_schemes[0]); i++) {
            isws_auth_open_t bad = req;
            bad.callback_a_len = (uint16_t)strlen(bad_schemes[i]);
            memcpy(bad.callback_a, bad_schemes[i], bad.callback_a_len + 1);
            CHECK(isws_encode_auth_open(buf, sizeof(buf), &bad) == 0);
        }

        /* HTTPS callback codec + matching (exact host/path, trailing slash, reject userinfo/port/wrong host). */
        isws_auth_open_t hreq = {0}, hreq_out = {0};
        hreq.request_id = 43;
        hreq.callback_type = ISWS_AUTH_CALLBACK_HTTPS;
        hreq.url_len = (uint16_t)strlen(u);
        memcpy(hreq.url, u, hreq.url_len + 1);
        memcpy(hreq.callback_a, "auth.example.com", 17);
        hreq.callback_a_len = 16;
        memcpy(hreq.callback_b, "/oauth/cb", 10);
        hreq.callback_b_len = 9;
        n = isws_encode_auth_open(buf, sizeof(buf), &hreq);
        CHECK(n == ISWS_AUTH_OPEN_MIN_SIZE + hreq.url_len + hreq.callback_a_len + hreq.callback_b_len);
        CHECK(isws_decode_auth_open(buf, n, &hreq_out) == 0);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "https://auth.example.com/oauth/cb?code=1", 40) == 1);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "HTTPS://AUTH.EXAMPLE.COM/oauth/cb/?code=1", 41) == 1);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "https://evil.example.com/oauth/cb?code=1", 40) == 0);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "https://auth.example.com/other?code=1", 37) == 0);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "https://auth.example.com:8443/oauth/cb", 38) == 0);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "https://user@auth.example.com/oauth/cb", 38) == 0);
        CHECK(isws_auth_url_matches_callback(&hreq_out, "http://auth.example.com/oauth/cb", 32) == 0);

        /* AUTH_DONE codec round-trip + rejection of URL on non-OK or empty URL on OK. */
        isws_auth_done_t done = {0}, done_out = {0};
        done.request_id = 42;
        done.status = ISWS_AUTH_STATUS_OK;
        memcpy(done.url, "myapp://cb?code=1", 18);
        done.url_len = 17;
        n = isws_encode_auth_done(buf, sizeof(buf), &done);
        CHECK(n == ISWS_AUTH_DONE_MIN_SIZE + 17);
        CHECK(isws_decode_auth_done(buf, n, &done_out) == 0);
        CHECK(done_out.request_id == 42 && done_out.status == ISWS_AUTH_STATUS_OK &&
              strcmp(done_out.url, "myapp://cb?code=1") == 0);
        done.url_len = 0;
        CHECK(isws_encode_auth_done(buf, sizeof(buf), &done) == 0);
        done.status = ISWS_AUTH_STATUS_CANCELED;
        done.url_len = 17;
        CHECK(isws_encode_auth_done(buf, sizeof(buf), &done) == 0);
        done.url_len = 0;
        n = isws_encode_auth_done(buf, sizeof(buf), &done);
        CHECK(n == ISWS_AUTH_DONE_MIN_SIZE && isws_decode_auth_done(buf, n, &done_out) == 0 &&
              done_out.status == ISWS_AUTH_STATUS_CANCELED && done_out.url_len == 0);
    }

    /* 4. Guest SFAuthenticationViewController offline fallback + Auth Tab E2E flow. */
    m_top_class = "SFAuthenticationViewController";
    m_url = "https://idp.example.com/authorize?client_id=demo";
    m_auth_cb_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
    m_auth_scheme = "myapp";
    m_auth_ephemeral = 0;

    /* 4a. Default hostpresent (HOSTPRESENT_AUTH unset): offline "Sign-in unavailable" Close. */
    unsetenv("HOSTPRESENT_AUTH");
    snprintf(sock, sizeof(sock), "ioswine-auth-off-%d", pid);
    snprintf(ctl, sizeof(ctl), "%s/auth-off-%d.ctl", tmp, pid);
    snprintf(out, sizeof(out), "%s/auth-off-%d.png", tmp, pid);
    unlink(ctl); unlink(out);
    hostpresent_cfg_t cfg_auth_off = {
        .socket_name = sock, .ctl_path = ctl, .out_path = out, .vsync_hz = 60
    };
    hostpresent_ctx_t *hp_aoff = hostpresent_start(&cfg_auth_off);
    CHECK(hp_aoff != NULL);
    if (hp_aoff) {
        present_test_set_socket_name(sock);
        CHECK(present_init_timeout(64, 64, 5000) == 0);
        CHECK(present_peer_supports_auth() == 0);
        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(m_added == 1 && strcmp(m_last_subtitle, "Sign-in unavailable") == 0);
        CHECK(hostpresent_auth_open_count(hp_aoff) == 0);
        /* Direct send suppressed (-2) without killing session. */
        isws_auth_open_t probe = {0};
        probe.request_id = 1;
        probe.callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
        probe.url_len = 19; memcpy(probe.url, "https://example.com", 20);
        probe.callback_a_len = 5; memcpy(probe.callback_a, "myapp", 6);
        CHECK(present_send_auth_open(&probe) == -2);
        CHECK(present_connected() == 1);
        m_on_tap(m_target, m_action, &m_button);
        m_on_tap(m_target, m_action, &m_button);
        CHECK(m_finished == 1 && m_auth_opened == 0 && m_enabled == 0);
        present_shutdown();
        present_test_set_socket_name(NULL);
        hostpresent_stop(hp_aoff);
    }
    unlink(ctl); unlink(out);

    /* 4b. Opt-in HOSTPRESENT_AUTH=1: open, callback match/mismatch, cancel, unavailable. */
    CHECK(setenv("HOSTPRESENT_AUTH", "1", 1) == 0);
    snprintf(sock, sizeof(sock), "ioswine-auth-on-%d", pid);
    snprintf(ctl, sizeof(ctl), "%s/auth-on-%d.ctl", tmp, pid);
    snprintf(out, sizeof(out), "%s/auth-on-%d.png", tmp, pid);
    unlink(ctl); unlink(out);
    hostpresent_cfg_t cfg_auth_on = {
        .socket_name = sock, .ctl_path = ctl, .out_path = out, .vsync_hz = 60
    };
    hostpresent_ctx_t *hp_a = hostpresent_start(&cfg_auth_on);
    CHECK(hp_a != NULL);
    if (hp_a) {
        present_test_set_socket_name(sock);
        CHECK(present_init_timeout(64, 64, 5000) == 0);
        CHECK(present_peer_supports_auth() == 1);

        /* Open #1: custom scheme, deliver mismatched callback -> rejected -> local Close fallback. */
        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(m_added == 1 && strcmp(m_last_subtitle, "Opened in browser") == 0);
        for (int i = 0; i < 200 && hostpresent_auth_open_count(hp_a) < 1; i++) usleep(1000);
        CHECK(hostpresent_auth_open_count(hp_a) == 1);
        isws_auth_open_t agot = {0};
        CHECK(hostpresent_last_auth_open(hp_a, &agot) == 1);
        uint64_t aid1 = agot.request_id;
        CHECK(aid1 != 0 && agot.flags == 0 &&
              agot.callback_type == ISWS_AUTH_CALLBACK_CUSTOM_SCHEME &&
              strcmp(agot.callback_a, "myapp") == 0 && strcmp(agot.url, m_url) == 0);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "auth ok %llu otherapp://cb?code=evil\n", (unsigned long long)aid1);
        CHECK(write_ctl(ctl, cmd) == 0);
        for (int i = 0; i < 200 && strcmp(m_last_subtitle, "Sign-in unavailable") != 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(strcmp(m_last_subtitle, "Sign-in unavailable") == 0);
        CHECK(m_auth_opened == 0 && m_finished == 0 && m_enabled == 1);
        m_on_tap(m_target, m_action, &m_button);
        CHECK(m_finished == 1 && m_auth_opened == 0 && m_enabled == 0);

        /* Open #2: custom scheme, deliver matching callback through touch flood -> hostApplicationOpenURL once. */
        m_auth_scheme = "com.googleusercontent.apps.123456789012-abcdefghijklmnopqrstuvwxyz0123456";
        CHECK(strlen(m_auth_scheme) == 73);
        /* Google OIDC callback longer than ISWS_SAFARI_MAX_URL; '%' kept verbatim. */
        static char redirect[3200];
        {
            int rl = snprintf(redirect, sizeof(redirect),
                              "%s:/oauth2redirect/google?state=s1&code=4%%2F0AVG7fiQ&scope=email", m_auth_scheme);
            while (rl < 3000)
                rl += snprintf(redirect + rl, sizeof(redirect) - (size_t)rl,
                               "%%20https%%3A%%2F%%2Fwww.googleapis.com%%2Fauth%%2Fuserinfo.email");
            snprintf(redirect + rl, sizeof(redirect) - (size_t)rl, "&authuser=0&prompt=consent");
        }
        CHECK(strlen(redirect) > ISWS_SAFARI_MAX_URL && strlen(redirect) < ISWS_AUTH_MAX_URL);
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_auth_open_count(hp_a) < 2; i++) usleep(1000);
        CHECK(hostpresent_auth_open_count(hp_a) == 2);
        CHECK(hostpresent_last_auth_open(hp_a, &agot) == 1);
        uint64_t aid2 = agot.request_id;
        CHECK(aid2 == aid1 + 1);
        CHECK(agot.callback_a_len == 73 && !strcmp(agot.callback_a, m_auth_scheme));
        for (int t = 0; t < 20; t++) CHECK(write_ctl(ctl, "tap 720 1600\n") == 0);
        /* The URL exceeds the 1 KiB ctl line, so it goes through the library
         * API; let the ctl reader drain the tap flood and stale reply first. */
        CHECK(write_ctl(ctl, "auth ok 999999 myapp://stale\n") == 0);
        for (int i = 0; i < 300; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_auth_opened == 0 && m_finished == 0);
        {
            static isws_auth_done_t done2;
            memset(&done2, 0, sizeof(done2));
            done2.request_id = aid2;
            done2.status = ISWS_AUTH_STATUS_OK;
            done2.url_len = (uint16_t)strlen(redirect);
            memcpy(done2.url, redirect, done2.url_len);
            CHECK(hostpresent_send_auth_done(hp_a, &done2) == 0);
        }
        for (int i = 0; i < 400 && m_auth_opened == 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_auth_opened == 1 && m_finished == 0 && m_enabled == 0 &&
              strcmp(m_last_opened_url, redirect) == 0);

        /* Open #3: HTTPS callback + ephemeral flag, canceled -> remoteViewControllerWillDismiss:nil once. */
        m_auth_cb_type = ISWS_AUTH_CALLBACK_HTTPS;
        m_auth_host = "auth.example.com";
        m_auth_path = "/oauth/cb";
        m_auth_ephemeral = 1;
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_auth_open_count(hp_a) < 3; i++) usleep(1000);
        CHECK(hostpresent_auth_open_count(hp_a) == 3);
        CHECK(hostpresent_last_auth_open(hp_a, &agot) == 1);
        uint64_t aid3 = agot.request_id;
        CHECK(aid3 == aid2 + 1 && agot.flags == ISWS_AUTH_OPEN_FLAG_EPHEMERAL &&
              agot.callback_type == ISWS_AUTH_CALLBACK_HTTPS &&
              strcmp(agot.callback_a, "auth.example.com") == 0 &&
              strcmp(agot.callback_b, "/oauth/cb") == 0);
        snprintf(cmd, sizeof(cmd), "auth cancel %llu\n", (unsigned long long)aid3);
        CHECK(write_ctl(ctl, cmd) == 0);
        for (int i = 0; i < 200 && m_finished == 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(m_finished == 1 && m_auth_opened == 0 && m_enabled == 0);

        /* Open #4: auth unavailable -> fallback to "Sign-in unavailable" Close without auto-dismiss. */
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_auth_open_count(hp_a) < 4; i++) usleep(1000);
        CHECK(hostpresent_auth_open_count(hp_a) == 4);
        CHECK(hostpresent_last_auth_open(hp_a, &agot) == 1);
        uint64_t aid4 = agot.request_id;
        snprintf(cmd, sizeof(cmd), "auth unavailable %llu\n", (unsigned long long)aid4);
        CHECK(write_ctl(ctl, cmd) == 0);
        for (int i = 0; i < 200 && strcmp(m_last_subtitle, "Sign-in unavailable") != 0; i++) {
            usleep(1000);
            snap_nav_settle(&m_window);
        }
        CHECK(strcmp(m_last_subtitle, "Sign-in unavailable") == 0);
        CHECK(m_finished == 0 && m_auth_opened == 0 && m_enabled == 1);
        m_on_tap(m_target, m_action, &m_button);
        CHECK(m_finished == 1 && m_enabled == 0);

        /* Open #5: disallowed custom scheme rejected locally, never sent. */
        m_auth_cb_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
        m_auth_scheme = "javascript";
        m_auth_ephemeral = 0;
        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(strcmp(m_last_subtitle, "Sign-in unavailable") == 0);
        CHECK(hostpresent_auth_open_count(hp_a) == 4);

        /* An unrecognized storage mode cannot downgrade to shared Chrome cookies. */
        m_auth_scheme = "myapp";
        m_auth_ephemeral = 2;
        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(strcmp(m_last_subtitle, "Sign-in unavailable") == 0);
        CHECK(hostpresent_auth_open_count(hp_a) == 4);

        /* Open #6: retry after cancel with an 8000-byte authorize URL (PKCE,
         * long scope/state/nonce) is sent intact; 8193 bytes stays local. */
        static char long_auth[ISWS_AUTH_MAX_URL + 2];
        {
            int ll = snprintf(long_auth, sizeof(long_auth),
                              "https://accounts.google.com/o/oauth2/v2/auth?code_challenge_method=S256&scope=");
            while (ll < 8000) long_auth[ll++] = 's';
            long_auth[ll] = '\0';
        }
        const char *saved_url = m_url;
        m_url = long_auth;
        m_auth_ephemeral = 0;
        reset_ui();
        snap_nav_settle(&m_window);
        for (int i = 0; i < 200 && hostpresent_auth_open_count(hp_a) < 5; i++) usleep(1000);
        CHECK(hostpresent_auth_open_count(hp_a) == 5);
        CHECK(hostpresent_last_auth_open(hp_a, &agot) == 1);
        CHECK(agot.url_len == 8000 && strcmp(agot.url, long_auth) == 0 &&
              agot.request_id > aid4);
        CHECK(strcmp(m_last_subtitle, "Opened in browser") == 0);
        memset(long_auth + 8000, 's', ISWS_AUTH_MAX_URL + 1 - 8000);
        long_auth[ISWS_AUTH_MAX_URL + 1] = '\0';
        reset_ui();
        snap_nav_settle(&m_window);
        CHECK(strcmp(m_last_subtitle, "Sign-in unavailable") == 0);
        CHECK(hostpresent_auth_open_count(hp_a) == 5);
        m_url = saved_url;

        present_shutdown();
        present_test_set_socket_name(NULL);
        hostpresent_stop(hp_a);
    }
    unsetenv("HOSTPRESENT_AUTH");
    unlink(ctl); unlink(out);

    /* 5. AppAuth (OID*) post-OAuth spin tracer under IOSWINE_AUTH_TRACE=1. */
    {
        m_oid_resume_imp = (void *)m_oid_resume_orig;
        m_oid_should_imp = (void *)m_oid_should_orig;
        m_oid_finish_imp = (void *)m_oid_finish_orig;
        m_oid_tokreq_imp = (void *)m_oid_tokreq_orig;
        m_oid_update_imp = (void *)m_oid_update_orig;

        /* 5a. With IOSWINE_AUTH_TRACE unset: zero swizzles installed. */
        unsetenv("IOSWINE_AUTH_TRACE");
        m_will_initialize(NULL, "OIDAuthorizationSession");
        m_will_initialize(NULL, "OIDAuthorizationService");
        m_will_initialize(NULL, "OIDAuthState");
        CHECK(m_oid_resume_imp == (void *)m_oid_resume_orig);
        CHECK(m_oid_should_imp == (void *)m_oid_should_orig);
        CHECK(m_oid_finish_imp == (void *)m_oid_finish_orig);
        CHECK(m_oid_tokreq_imp == (void *)m_oid_tokreq_orig);
        CHECK(m_oid_update_imp == (void *)m_oid_update_orig);

        /* 5b. With IOSWINE_AUTH_TRACE=1: all 5 hooks install cleanly, unrelated classes are no-ops. */
        CHECK(setenv("IOSWINE_AUTH_TRACE", "1", 1) == 0);
        m_will_initialize(NULL, "SomeUnrelatedClass");
        m_will_initialize(NULL, "OIDAuthorizationSession");
        m_will_initialize(NULL, "OIDAuthorizationService");
        m_will_initialize(NULL, "OIDAuthState");
        CHECK(m_oid_resume_imp != (void *)m_oid_resume_orig);
        CHECK(m_oid_should_imp != (void *)m_oid_should_orig);
        CHECK(m_oid_finish_imp != (void *)m_oid_finish_orig);
        CHECK(m_oid_tokreq_imp != (void *)m_oid_tokreq_orig);
        CHECK(m_oid_update_imp != (void *)m_oid_update_orig);

        /* Invoke each hook and verify strictly boolean-only logs (no secret strings). */
        m_trace_log_len = 0;
        m_trace_log[0] = '\0';
        const char *secret_url = "https://secret.reddit.invalid/cb?code=TOPSECRET_CODE&state=SECRET_STATE";
        const char *secret_tok = "SECRET_ACCESS_TOKEN_12345";
        void *out_err = NULL;

        m_oid_resume_rc = 1;
        CHECK(((oid_resume_err_fn)m_oid_resume_imp)(&m_other, "sel", (void *)secret_url, &out_err) == 1);
        m_oid_resume_rc = 0;
        CHECK(((oid_resume_err_fn)m_oid_resume_imp)(&m_other, "sel", NULL, &out_err) == 0);

        m_oid_should_rc = 1;
        CHECK(((oid_should_handle_fn)m_oid_should_imp)(&m_other, "sel", (void *)secret_url) == 1);
        m_oid_should_rc = 0;
        CHECK(((oid_should_handle_fn)m_oid_should_imp)(&m_other, "sel", (void *)secret_url) == 0);

        ((oid_did_finish_fn)m_oid_finish_imp)(&m_other, "sel", (void *)secret_tok, NULL);
        ((oid_did_finish_fn)m_oid_finish_imp)(&m_other, "sel", NULL, &m_oid_fake_err);

        ((oid_token_req_fn)m_oid_tokreq_imp)(&m_other, "sel", (void *)secret_tok, &m_other, NULL);
        ((oid_token_req_fn)m_oid_tokreq_imp)(&m_other, "sel", NULL, NULL, NULL);

        ((oid_auth_state_update_fn)m_oid_update_imp)(&m_other, "sel", (void *)secret_tok, NULL);
        ((oid_auth_state_update_fn)m_oid_update_imp)(&m_other, "sel", NULL, &m_oid_fake_err);

        CHECK(m_oid_calls[0] == 2 && m_oid_calls[1] == 2 && m_oid_calls[2] == 2 &&
              m_oid_calls[3] == 2 && m_oid_calls[4] == 2);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.resume_err has_url=1 rc=1 out_err=0\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.resume_err has_url=0 rc=0 out_err=1\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.should_handle rc=1\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.should_handle rc=0\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.did_finish has_resp=1 has_err=0\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.did_finish has_resp=0 has_err=1\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.token_req has_req=1 has_authresp=1\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.token_req has_req=0 has_authresp=0\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.auth_state_update has_resp=1 has_err=0\n") != NULL);
        CHECK(strstr(m_trace_log, "[auth-trace] oid.auth_state_update has_resp=0 has_err=1\n") != NULL);
        CHECK(strstr(m_trace_log, "TOPSECRET") == NULL);
        CHECK(strstr(m_trace_log, "SECRET_STATE") == NULL);
        CHECK(strstr(m_trace_log, "SECRET_ACCESS_TOKEN") == NULL);
        CHECK(strstr(m_trace_log, "reddit.invalid") == NULL);
        unsetenv("IOSWINE_AUTH_TRACE");
    }

    printf("safari_bridge_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
