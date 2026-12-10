/* Included by snapshot.c: use its main-queue UIKit access, typed objc_msgSend
 * helpers and PAC-signed symbol lookup. No UIKit or SafariServices load at boot.
 * Handles the 23G90 Safari view and authentication session entry points. */
#include "present.h"

#ifdef SNAPSHOT_HOST_TEST
#ifndef SNAP_PRESENT_WEAK_COMMON_DEFINED
#define SNAP_PRESENT_WEAK_COMMON_DEFINED 1
__attribute__((weak)) uint64_t present_session_gen(void) { return 0; }
__attribute__((weak)) int present_pump(void) { return 0; }
#endif
#ifndef SAFARI_BRIDGE_TEST_MOCKS
__attribute__((weak)) int present_peer_supports_safari(void) { return 0; }
__attribute__((weak)) int present_send_safari_open(const isws_safari_open_t *req) {
    (void)req;
    return -2;
}
__attribute__((weak)) int present_poll_safari_closed(isws_safari_closed_t *out) {
    (void)out;
    return 0;
}
#endif
#ifndef SAFARI_AUTH_BRIDGE_TEST_MOCKS
__attribute__((weak)) int present_peer_supports_auth(void) { return 0; }
__attribute__((weak)) int present_send_auth_open(const isws_auth_open_t *req) {
    (void)req;
    return -2;
}
__attribute__((weak)) int present_poll_auth_done(isws_auth_done_t *out) {
    (void)out;
    return 0;
}
#endif
#endif

static int safari_has_no_remote(void *vc) {
    void *remote = snap_sel("_containedRemoteViewController");
    return objc_responds(vc, remote) && !msg_id(vc, remote);
}

/* These are object ivars in 23G90. Ask libobjc for their layout instead of
 * embedding offsets or walking arbitrary app subviews each frame. */
static void *safari_placeholder_ivar, *safari_handler_ivar;
static void *safari_auth_callback_ivar;
static void *(*safari_get_ivar)(void *, void *);

static int safari_resolve_ivars(void) {
    if (safari_placeholder_ivar && safari_handler_ivar) return 1;
    void *(*find)(void *, const char *) = lsk_sign_fn(snap_dlsym("class_getInstanceVariable"));
    safari_get_ivar = lsk_sign_fn(snap_dlsym("object_getIvar"));
    if (!find || !safari_get_ivar) return 0;
    safari_placeholder_ivar = find(g_syms.objc_getClass("SFSafariViewController"), "_launchPlaceholderView");
    safari_handler_ivar = find(g_syms.objc_getClass("SFSafariLaunchPlaceholderView"), "_dismissalHandler");
    return safari_placeholder_ivar && safari_handler_ivar;
}

static int safari_resolve_auth_callback_ivar(void) {
    if (safari_auth_callback_ivar && safari_get_ivar) return 1;
    void *(*find)(void *, const char *) = lsk_sign_fn(snap_dlsym("class_getInstanceVariable"));
    safari_get_ivar = lsk_sign_fn(snap_dlsym("object_getIvar"));
    void *cls = g_syms.objc_getClass ? g_syms.objc_getClass("SFAuthenticationViewController") : NULL;
    if (!find || !safari_get_ivar || !cls) return 0;
    safari_auth_callback_ivar = find(cls, "_callback");
    return safari_auth_callback_ivar != NULL;
}

/* IOSWINE_AUTH_TRACE=1: booleans only; never URLs, query, codes or tokens. */
static int safari_auth_trace_enabled(void) {
    const char *v = snap_getenv("IOSWINE_AUTH_TRACE");
    return v && v[0] == '1' && v[1] == '\0';
}

/* 23G90 ASWebAuthenticationSession / SFAuthenticationSession presentation hook.
 * On stock iOS, -[SFAuthenticationSession _startRequestingFromWebAuthenticationSession:inWindow:dryRun:]
 * allocates SFAuthenticationViewController and queues decideCookieSharingForURL: to
 * com.apple.SafariViewService; only when the remote service replies does
 * -[SFAuthenticationViewController _presentViewController] run. Without SafariViewService,
 * the sheet would never even be presented. Trigger _presentViewController once orig
 * succeeds (dryRun == NO) so SFAuthenticationViewController enters the window hierarchy
 * and is handled by either the Android Auth Tab bridge (B.3) or the Close fallback (B.2). */
#if !defined(SNAPSHOT_HOST_TEST) || defined(SAFARI_AUTH_START_TEST)
typedef uint8_t (*safari_sf_start_fn)(void *, void *, uint8_t, void *, uint8_t);
static safari_sf_start_fn g_safari_orig_sf_start;
static void *safari_auth_vc_ivar;
static const char *(*safari_class_name)(void *);

/* Optional AppAuth (OID*) post-OAuth spin tracer under IOSWINE_AUTH_TRACE=1.
 * Strictly boolean-only: never logs URLs, tokens, headers, queries, or errors. */
typedef uint8_t (*oid_resume_err_fn)(void *, void *, void *, void **);
typedef uint8_t (*oid_should_handle_fn)(void *, void *, void *);
typedef void (*oid_did_finish_fn)(void *, void *, void *, void *);
typedef void (*oid_token_req_fn)(void *, void *, void *, void *, void *);
typedef void (*oid_auth_state_update_fn)(void *, void *, void *, void *);

static void *g_oid_orig_resume_err;
static void *g_oid_orig_should_handle;
static void *g_oid_orig_did_finish;
static void *g_oid_orig_token_req;
static void *g_oid_orig_auth_state_update;

static uint8_t oid_resume_err_hook(void *self, void *cmd, void *url, void **err) {
    oid_resume_err_fn orig = (oid_resume_err_fn)__atomic_load_n(&g_oid_orig_resume_err, __ATOMIC_ACQUIRE);
    uint8_t rc = orig(self, cmd, url, err);
    snap_log_str("[auth-trace] oid.resume_err");
    snap_log_str(url ? " has_url=1" : " has_url=0");
    snap_log_str(rc ? " rc=1" : " rc=0");
    snap_log_str((err && *err) ? " out_err=1\n" : " out_err=0\n");
    return rc;
}

static uint8_t oid_should_handle_hook(void *self, void *cmd, void *url) {
    oid_should_handle_fn orig = (oid_should_handle_fn)__atomic_load_n(&g_oid_orig_should_handle, __ATOMIC_ACQUIRE);
    uint8_t rc = orig(self, cmd, url);
    snap_log_str(rc ? "[auth-trace] oid.should_handle rc=1\n"
                    : "[auth-trace] oid.should_handle rc=0\n");
    return rc;
}

static void oid_did_finish_hook(void *self, void *cmd, void *resp, void *err) {
    oid_did_finish_fn orig = (oid_did_finish_fn)__atomic_load_n(&g_oid_orig_did_finish, __ATOMIC_ACQUIRE);
    snap_log_str("[auth-trace] oid.did_finish");
    snap_log_str(resp ? " has_resp=1" : " has_resp=0");
    snap_log_str(err ? " has_err=1\n" : " has_err=0\n");
    orig(self, cmd, resp, err);
}

static void oid_token_req_hook(void *cls, void *cmd, void *req, void *auth_resp, void *cb) {
    oid_token_req_fn orig = (oid_token_req_fn)__atomic_load_n(&g_oid_orig_token_req, __ATOMIC_ACQUIRE);
    snap_log_str("[auth-trace] oid.token_req");
    snap_log_str(req ? " has_req=1" : " has_req=0");
    snap_log_str(auth_resp ? " has_authresp=1\n" : " has_authresp=0\n");
    orig(cls, cmd, req, auth_resp, cb);
}

static void oid_auth_state_update_hook(void *self, void *cmd, void *resp, void *err) {
    oid_auth_state_update_fn orig = (oid_auth_state_update_fn)__atomic_load_n(&g_oid_orig_auth_state_update, __ATOMIC_ACQUIRE);
    snap_log_str("[auth-trace] oid.auth_state_update");
    snap_log_str(resp ? " has_resp=1" : " has_resp=0");
    snap_log_str(err ? " has_err=1\n" : " has_err=0\n");
    orig(self, cmd, resp, err);
}

static void safari_auth_swizzle_method(void *cls, void *(*lookup)(void *, void *),
                                       const char *sel_name, void **orig_slot,
                                       void *hook) {
    if (!cls || !lookup || !sel_name || !orig_slot || !hook) return;
    if (__atomic_load_n(orig_slot, __ATOMIC_ACQUIRE)) return;
    void *(*sel)(const char *) = snap_function("sel_registerName");
    void *(*get_imp)(void *) = snap_function("method_getImplementation");
    void *(*set_imp)(void *, void *) = snap_function("method_setImplementation");
    if (!sel || !get_imp || !set_imp) return;
    void *m = lookup(cls, sel(sel_name));
    if (!m) return;
    void *orig = lsk_sign_fn(get_imp(m));
    if (!orig) return;
    __atomic_store_n(orig_slot, orig, __ATOMIC_RELEASE);
    set_imp(m, lsk_sign_fn(hook));
}

static uint8_t safari_sf_start_hook(void *self, void *cmd, uint8_t from_as,
                                    void *window, uint8_t dry_run) {
    safari_sf_start_fn start = __atomic_load_n(&g_safari_orig_sf_start, __ATOMIC_ACQUIRE);
    uint8_t rc = start(self, cmd, from_as, window, dry_run);
    if (!rc || dry_run) return rc;
    /* This can precede the first snapshot; its g_syms table isn't ready yet. */
    void *(*get_ivar)(void *, void *) = snap_function("object_getIvar");
    void *(*sel)(const char *) = snap_function("sel_registerName");
    void *(*send)(void *, void *) = snap_function("objc_msgSend");
    if (!get_ivar || !sel || !send) return rc;
    void *vc = get_ivar(self, safari_auth_vc_ivar);
    if (vc && !send(vc, sel("_containedRemoteViewController")) &&
        !send(vc, sel("presentingViewController")) &&
        !((uint8_t (*)(void *, void *))send)(vc, sel("isBeingPresented"))) {
        ((void (*)(void *, void *))send)(vc, sel("_presentViewController"));
        snap_log_str("[safari-auth] requested presentation without SafariViewService\n");
    }
    return rc;
}

/* libobjc invokes this once for each class before +initialize, including
 * SafariServices loaded lazily inside ASWebAuthenticationSession's init.
 * Runtime queries are allowed here; do not send ObjC messages to the class. */
static void safari_auth_class_initializing(void *context, void *cls) {
    (void)context;
    const char *cls_name = safari_class_name(cls);
    if (!cls_name) return;
    if (!__atomic_load_n(&g_safari_orig_sf_start, __ATOMIC_ACQUIRE) &&
        snap_nav_name_eq(cls_name, "SFAuthenticationSession")) {
        void *(*sel)(const char *) = snap_function("sel_registerName");
        void *(*method)(void *, void *) = snap_function("class_getInstanceMethod");
        void *(*ivar)(void *, const char *) = snap_function("class_getInstanceVariable");
        void *(*get_imp)(void *) = snap_function("method_getImplementation");
        void *(*set_imp)(void *, void *) = snap_function("method_setImplementation");
        if (!sel || !method || !ivar || !get_imp || !set_imp) return;
        void *m = method(cls, sel("_startRequestingFromWebAuthenticationSession:inWindow:dryRun:"));
        safari_auth_vc_ivar = ivar(cls, "_authViewController");
        if (!m || !safari_auth_vc_ivar) return;
        safari_sf_start_fn original = (safari_sf_start_fn)get_imp(m);
        if (!original) return;
        __atomic_store_n(&g_safari_orig_sf_start, original, __ATOMIC_RELEASE);
        set_imp(m, lsk_sign_fn((void *)safari_sf_start_hook));
        snap_log_str("[safari-auth] hooked SFAuthenticationSession start\n");
        return;
    }
    if (!safari_auth_trace_enabled()) return;
    if (snap_nav_name_eq(cls_name, "OIDAuthorizationSession")) {
        void *(*inst)(void *, void *) = snap_function("class_getInstanceMethod");
        if (!inst) return;
        safari_auth_swizzle_method(cls, inst, "resumeExternalUserAgentFlowWithURL:error:",
                                   &g_oid_orig_resume_err, (void *)oid_resume_err_hook);
        safari_auth_swizzle_method(cls, inst, "shouldHandleURL:",
                                   &g_oid_orig_should_handle, (void *)oid_should_handle_hook);
        safari_auth_swizzle_method(cls, inst, "didFinishWithResponse:error:",
                                   &g_oid_orig_did_finish, (void *)oid_did_finish_hook);
    } else if (snap_nav_name_eq(cls_name, "OIDAuthorizationService")) {
        void *(*clsm)(void *, void *) = snap_function("class_getClassMethod");
        if (!clsm) return;
        safari_auth_swizzle_method(cls, clsm, "performTokenRequest:originalAuthorizationResponse:callback:",
                                   &g_oid_orig_token_req, (void *)oid_token_req_hook);
    } else if (snap_nav_name_eq(cls_name, "OIDAuthState")) {
        void *(*inst)(void *, void *) = snap_function("class_getInstanceMethod");
        if (!inst) return;
        safari_auth_swizzle_method(cls, inst, "updateWithTokenResponse:error:",
                                   &g_oid_orig_auth_state_update, (void *)oid_auth_state_update_hook);
    }
}

static void safari_auth_install_hooks(void) {
    void (*observe)(void (*)(void *, void *), void *) = snap_function("_objc_addWillInitializeClassFunc");
    safari_class_name = snap_function("class_getName");
    if (observe && safari_class_name) observe(safari_auth_class_initializing, NULL);
}
#endif

typedef struct {
    void *vc;
    void *view;
    uint64_t request_id;
    uint64_t presenter_epoch;
    int active;
    int is_auth;
    int sent;
    int dismissed;
    int presenter_lost;
    isws_auth_open_t auth_req;
} safari_bridge_session_t;

static safari_bridge_session_t g_safari_session;
static uint64_t g_safari_next_request_id;
static char g_safari_button_key;

static void safari_bridge_reset(void) {
    snap_memset(&g_safari_session, 0, sizeof(g_safari_session));
    g_safari_next_request_id = 0;
    safari_auth_callback_ivar = NULL;
}

/* Check vc (SFSafariViewController or SFAuthenticationViewController) is a
 * modal still showing its own visible launch placeholder view. */
static void *safari_visible_placeholder(void *vc) {
    if (!snap_get(vc, "presentingViewController") || snap_get(vc, "presentedViewController") ||
        msg_bool(vc, snap_sel("isBeingDismissed"))) return NULL;
    if (!safari_resolve_ivars()) return NULL;
    void *view = safari_get_ivar(vc, safari_placeholder_ivar);
    if (!view || !snap_nav_name_eq(g_syms.object_getClassName(view), "SFSafariLaunchPlaceholderView") ||
        !snap_get(view, "window") || msg_bool(view, g_syms.sel_isHidden) ||
        snap_get(view, "superview") != snap_get(vc, "viewIfLoaded")) return NULL;
    return view;
}

static int safari_read_nsstring_ascii(void *nsstr, char *out, size_t max_len, uint16_t *out_len) {
    if (!nsstr || !out || !out_len) return 0;
    void *sel_utf8 = snap_sel("UTF8String");
    if (!objc_responds(nsstr, sel_utf8)) return 0;
    const char *cstr = ((const char *(*)(void *, void *))g_syms.objc_msgSend)(nsstr, sel_utf8);
    if (!cstr) return 0;

    size_t len = 0;
    while (len <= max_len && cstr[len] != '\0') len++;
    if (len > max_len) return 0;

    /* Reject embedded NULs truncated by UTF8String or non-ASCII code units. */
    void *sel_len = snap_sel("length");
    if (objc_responds(nsstr, sel_len) && msg_u64(nsstr, sel_len) != (uint64_t)len)
        return 0;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)cstr[i];
        if (c < 0x20u || c > 0x7eu) return 0;
        out[i] = cstr[i];
    }
    out[len] = '\0';
    *out_len = (uint16_t)len;
    return 1;
}

/* 23G90 SafariServices: -[SFSafariViewController initialURL] (0x1d79c3c38)
 * returns the NSURL stored in _initialURL during initWithURL:configuration:.
 * Strictly accept ASCII RFC 3986 http:// and https:// URLs <= max_len bytes
 * (2048 for SFSafariViewController, 8192 for authentication sessions). */
static int safari_read_initial_url_max(void *vc, char *out, size_t out_cap,
                                       size_t max_len, uint16_t *out_len) {
    if (!vc || !out || out_cap <= max_len || !out_len) return 0;
    void *sel_url = snap_sel("initialURL");
    if (!objc_responds(vc, sel_url)) return 0;
    void *nsurl = msg_id(vc, sel_url);
    if (!nsurl) return 0;
    void *sel_abs = snap_sel("absoluteString");
    if (!objc_responds(nsurl, sel_abs)) return 0;
    void *abs_str = msg_id(nsurl, sel_abs);
    if (!abs_str) return 0;
    uint16_t len = 0;
    if (!safari_read_nsstring_ascii(abs_str, out, max_len, &len)) return 0;
    if (len == 0u || !isws_http_url_valid_ascii_max(out, len, max_len)) return 0;
    *out_len = len;
    return 1;
}

static int safari_read_initial_url(void *vc, char *out, size_t out_cap, uint16_t *out_len) {
    return safari_read_initial_url_max(vc, out, out_cap, ISWS_SAFARI_MAX_URL, out_len);
}

/* 23G90 SFAuthenticationViewController: read initialURL, _callback
 * (ASWebAuthenticationSessionCallback: callbackType 0 = customScheme, 1 =
 * https host+path), and ephemeral storageMode. Reject unsupported callback
 * types or disallowed custom schemes so the caller falls back to Close. */
static int safari_read_auth_open(void *vc, isws_auth_open_t *out) {
    if (!vc || !out) return 0;
    snap_memset(out, 0, sizeof(*out));
    if (!safari_read_initial_url_max(vc, out->url, sizeof(out->url), ISWS_AUTH_MAX_URL,
                                     &out->url_len)) return 0;
    if (!safari_resolve_auth_callback_ivar()) return 0;
    void *cb = safari_get_ivar(vc, safari_auth_callback_ivar);
    if (!cb) return 0;
    void *sel_type = snap_sel("callbackType");
    if (!objc_responds(cb, sel_type)) return 0;
    uint64_t cb_type = msg_u64(cb, sel_type);
    if (cb_type == ISWS_AUTH_CALLBACK_CUSTOM_SCHEME) {
        void *scheme_str = snap_get(cb, "customScheme");
        if (!safari_read_nsstring_ascii(scheme_str, out->callback_a,
                                        ISWS_AUTH_MAX_SCHEME, &out->callback_a_len))
            return 0;
        if (!isws_auth_scheme_valid_ascii(out->callback_a, out->callback_a_len))
            return 0;
        out->callback_type = ISWS_AUTH_CALLBACK_CUSTOM_SCHEME;
        out->callback_b_len = 0u;
        out->callback_b[0] = '\0';
    } else if (cb_type == ISWS_AUTH_CALLBACK_HTTPS) {
        void *host_str = snap_get(cb, "host");
        void *path_str = snap_get(cb, "path");
        if (!safari_read_nsstring_ascii(host_str, out->callback_a,
                                        ISWS_AUTH_MAX_HOST, &out->callback_a_len))
            return 0;
        if (!safari_read_nsstring_ascii(path_str, out->callback_b,
                                        ISWS_AUTH_MAX_PATH, &out->callback_b_len))
            return 0;
        /* 23G90 ASWebAuthenticationSessionCallback deletes trailing '/',
         * which can leave root "/" empty; restore canonical "/" for Auth Tab. */
        if (out->callback_b_len == 0u) {
            out->callback_b[0] = '/';
            out->callback_b[1] = '\0';
            out->callback_b_len = 1u;
        }
        if (!isws_auth_host_valid_ascii(out->callback_a, out->callback_a_len) ||
            !isws_auth_path_valid_ascii(out->callback_b, out->callback_b_len))
            return 0;
        out->callback_type = ISWS_AUTH_CALLBACK_HTTPS;
    } else {
        return 0;
    }

    /* 23G90's AS setter stores NO as mode 0 and YES as mode 1. Never
     * open a regular-profile tab when we can't read the requested mode. */
    void *cfg = snap_get(vc, "configuration");
    void *sel_mode = snap_sel("_storageModeForAuthenticationSession");
    if (!cfg || !objc_responds(cfg, sel_mode)) return 0;
    uint64_t mode = msg_u64(cfg, sel_mode);
    if (mode > 1) return 0;
    void *sel_eph = snap_sel("_isEphemeral");
    int ephemeral = mode == 1 || (objc_responds(cfg, sel_eph) && msg_bool(cfg, sel_eph));
    out->flags = ephemeral ? ISWS_AUTH_OPEN_FLAG_EPHEMERAL : 0u;
    return 1;
}

static void *safari_make_nsurl(const char *url) {
    void *nsstr_cls = g_syms.objc_getClass ? g_syms.objc_getClass("NSString") : NULL;
    void *nsurl_cls = g_syms.objc_getClass ? g_syms.objc_getClass("NSURL") : NULL;
    if (!nsstr_cls || !nsurl_cls || !url || !url[0]) return NULL;
    void *str = ((void *(*)(void *, void *, const char *))g_syms.objc_msgSend)(
        nsstr_cls, snap_sel("stringWithUTF8String:"), url);
    if (!str) return NULL;
    return ((void *(*)(void *, void *, void *))g_syms.objc_msgSend)(
        nsurl_cls, snap_sel("URLWithString:"), str);
}

static void safari_close_placeholder(void *vc, void *cmd, void *button) {
    (void)cmd;
    void *view = safari_visible_placeholder(vc);
    if (!view || snap_get(button, "superview") != view || !safari_has_no_remote(vc) ||
        !msg_bool(button, snap_sel("isEnabled"))) return;
    if (g_safari_session.active && g_safari_session.vc == vc &&
        g_safari_session.view == view) {
        if (g_safari_session.dismissed) return;
        g_safari_session.dismissed = 1;
    }
    msg_void_u8(button, snap_sel("setEnabled:"), 0);
    /* 23G90: this host-side Done entry does not consult the remote argument.
     * SafariServices dismisses and notifies its delegate (SFAuthenticationSession
     * maps safariViewControllerDidFinish: to canceledLogin code 1). */
    msg_void_id(vc, snap_sel("remoteViewControllerWillDismiss:"), NULL);
}

static void *safari_close_action(void *vc, void *view) {
    static void *action;
    /* A compatibility placeholder has a dismissal block and its own controls. */
    if (safari_get_ivar(view, safari_handler_ivar)) return NULL;
    if (!action && objc_responds(vc, snap_sel("remoteViewControllerWillDismiss:")))
        action = snap_add_button_action(g_syms.objc_getClass("SFSafariViewController"),
                                        "ioswine_closeUnavailableSafariView:", safari_close_placeholder);
    return action;
}

static void *safari_install_button(void *vc, void *view, const char *subtitle) {
    void *action = safari_close_action(vc, view);
    if (!action) return NULL;
    void *button = snap_placeholder_button(vc, action, "Close", subtitle);
    if (!button) return NULL;
    snap_attach_placeholder_button(view, button);
    snap_set_associated(view, &g_safari_button_key, button, 1 /* RETAIN_NONATOMIC */);
    return button;
}

/* Called when no SFSafariViewController/SFAuthenticationViewController
 * placeholder is active so any pending session is cleared and late
 * SAFARI_CLOSED / AUTH_DONE messages are discarded without touching ObjC. */
static void safari_bridge_drain_idle(void) {
    isws_safari_closed_t closed;
    isws_auth_done_t done;
    int was_active = g_safari_session.active;
    if (was_active) {
        snap_memset(&g_safari_session, 0, sizeof(g_safari_session));
    }
    if (present_session_gen() != 0 &&
        (was_active || present_peer_supports_safari() || present_peer_supports_auth())) {
        (void)present_pump();
    }
    while (present_poll_safari_closed(&closed)) {
        /* Discard late/stale notifications while idle. */
    }
    while (present_poll_auth_done(&done)) {
        /* Discard late/stale auth results while idle. */
    }
}

/* Swap an in-flight "Opened in browser" control for the offline fallback.
 * The session stays active, so nothing is resent for this presentation and
 * the local Close remains the only dismissal path. */
static void *safari_bridge_fallback(void *vc, void *view, void *button, const char *subtitle) {
    g_safari_session.sent = 0;
    if (button && snap_get(button, "superview") == view) {
        msg_void(button, snap_sel("removeFromSuperview"));
        snap_set_associated(view, &g_safari_button_key, NULL, 1 /* RETAIN_NONATOMIC */);
        button = safari_install_button(vc, view, subtitle);
    }
    return button;
}

static void safari_bridge_drain_replies(void *vc, void *view, void *button, int is_auth) {
    const char *fallback_sub = is_auth ? "Sign-in unavailable" : "In-app browser unavailable";
    uint64_t gen = present_session_gen();
    if (gen != 0) (void)present_pump();
    gen = present_session_gen();
    if (g_safari_session.active && g_safari_session.sent &&
        g_safari_session.is_auth == is_auth &&
        !g_safari_session.dismissed && !g_safari_session.presenter_lost &&
        g_safari_session.presenter_epoch != 0 &&
        gen != g_safari_session.presenter_epoch) {
        /* Presenter disconnected or a recreated Activity reconnected: the
         * browser ticket died with the old session and no reply will arrive
         * for it. Fall back to the in-guest Close. */
        g_safari_session.presenter_lost = 1;
        button = safari_bridge_fallback(vc, view, button, fallback_sub);
        snap_log_str(is_auth
            ? "[safari-auth] presenter session changed; local Close fallback active\n"
            : "[safari] presenter session changed; local Close fallback active\n");
    }

    if (!is_auth) {
        isws_safari_closed_t closed;
        while (present_poll_safari_closed(&closed)) {
            if (!g_safari_session.active || g_safari_session.is_auth ||
                !g_safari_session.sent || g_safari_session.dismissed ||
                g_safari_session.presenter_lost ||
                g_safari_session.vc != vc || g_safari_session.view != view ||
                g_safari_session.request_id == 0 ||
                closed.request_id != g_safari_session.request_id) {
                continue;
            }
            if (g_safari_session.presenter_epoch != 0 &&
                gen != g_safari_session.presenter_epoch) {
                g_safari_session.presenter_lost = 1;
                continue;
            }
            if (closed.status == ISWS_SAFARI_STATUS_CLOSED) {
                if (safari_visible_placeholder(vc) != view || !safari_has_no_remote(vc))
                    continue;
                g_safari_session.dismissed = 1;
                if (button && snap_get(button, "superview") == view &&
                    msg_bool(button, snap_sel("isEnabled"))) {
                    msg_void_u8(button, snap_sel("setEnabled:"), 0);
                }
                if (objc_responds(vc, snap_sel("remoteViewControllerWillDismiss:"))) {
                    msg_void_id(vc, snap_sel("remoteViewControllerWillDismiss:"), NULL);
                }
                snap_log_str("[safari] browser closed; dismissed SFSafariViewController\n");
            } else {
                /* No Android browser handled the intent, launch failed, or the
                 * presenter Activity was destroyed (ERROR): fall back cleanly to
                 * the local Close placeholder without auto-dismissing. */
                button = safari_bridge_fallback(vc, view, button, fallback_sub);
                snap_log_str("[safari] Android browser unavailable; local Close fallback active\n");
            }
        }
        return;
    }

    isws_auth_done_t done;
    while (present_poll_auth_done(&done)) {
        if (!g_safari_session.active || !g_safari_session.is_auth ||
            !g_safari_session.sent || g_safari_session.dismissed ||
            g_safari_session.presenter_lost ||
            g_safari_session.vc != vc || g_safari_session.view != view ||
            g_safari_session.request_id == 0 ||
            done.request_id != g_safari_session.request_id) {
            continue;
        }
        if (g_safari_session.presenter_epoch != 0 &&
            gen != g_safari_session.presenter_epoch) {
            g_safari_session.presenter_lost = 1;
            continue;
        }
        if (done.status == ISWS_AUTH_STATUS_OK) {
            if (safari_visible_placeholder(vc) != view || !safari_has_no_remote(vc))
                continue;
            if (!isws_auth_url_matches_callback(&g_safari_session.auth_req,
                                                done.url, done.url_len)) {
                button = safari_bridge_fallback(vc, view, button, fallback_sub);
                snap_log_str("[safari-auth] rejected mismatched callback URL; local Close fallback active\n");
                continue;
            }
            isws_auth_restore_callback_case(&g_safari_session.auth_req,
                                            done.url, done.url_len);
            void *sel_open = snap_sel("remoteViewController:hostApplicationOpenURL:");
            void *nsurl = objc_responds(vc, sel_open) ? safari_make_nsurl(done.url) : NULL;
            if (!nsurl) {
                button = safari_bridge_fallback(vc, view, button, fallback_sub);
                snap_log_str("[safari-auth] failed to construct callback NSURL; local Close fallback active\n");
                continue;
            }
            g_safari_session.dismissed = 1;
            if (button && snap_get(button, "superview") == view &&
                msg_bool(button, snap_sel("isEnabled"))) {
                msg_void_u8(button, snap_sel("setEnabled:"), 0);
            }
            /* 23G90 (0x1d793de84): -[SFAuthenticationViewController remoteViewController:
             * hostApplicationOpenURL:] ignores the remote argument and, only if its delegate
             * responds, forwards to -[SFAuthenticationSession safariViewController:
             * hostApplicationOpenURL:] (0x1d78f57dc), which dismisses the sheet and fires
             * completion(url, nil) synchronously on this (main) thread. */
            int trace = safari_auth_trace_enabled();
            int has_delegate = 0;
            if (trace) {
                void *d = snap_get(vc, "delegate");
                has_delegate = d && objc_responds(d,
                    snap_sel("safariViewController:hostApplicationOpenURL:"));
            }
            ((void (*)(void *, void *, void *, void *))g_syms.objc_msgSend)(
                vc, sel_open, NULL, nsurl);
            snap_log_str("[safari-auth] forwarded callback to SFAuthenticationViewController\n");
            if (trace) {
                int dismissing = msg_bool(vc, snap_sel("isBeingDismissed"));
                snap_log_str(has_delegate ? "[auth-trace] delegate_ready=1"
                                          : "[auth-trace] delegate_ready=0");
                snap_log_str(dismissing ? " vc_dismissing=1" : " vc_dismissing=0");
                snap_log_str(g_safari_session.auth_req.callback_type ==
                             ISWS_AUTH_CALLBACK_CUSTOM_SCHEME
                             ? " callback=scheme matched=1\n" : " callback=https matched=1\n");
            }
        } else if (done.status == ISWS_AUTH_STATUS_CANCELED) {
            if (safari_visible_placeholder(vc) != view || !safari_has_no_remote(vc))
                continue;
            g_safari_session.dismissed = 1;
            if (button && snap_get(button, "superview") == view &&
                msg_bool(button, snap_sel("isEnabled"))) {
                msg_void_u8(button, snap_sel("setEnabled:"), 0);
            }
            if (objc_responds(vc, snap_sel("remoteViewControllerWillDismiss:"))) {
                msg_void_id(vc, snap_sel("remoteViewControllerWillDismiss:"), NULL);
            }
            snap_log_str("[safari-auth] Auth Tab canceled; dismissed SFAuthenticationViewController\n");
        } else {
            /* No Auth Tab provider, ephemeral browsing unsupported, HTTPS DAL
             * verification failed, or Activity destroyed: stay on the local
             * Close / Sign-in unavailable fallback without auto-dismissing. */
            button = safari_bridge_fallback(vc, view, button, fallback_sub);
            snap_log_str("[safari-auth] Android Auth Tab unavailable; local Close fallback active\n");
        }
    }
}

static void safari_placeholder_update(void *vc, int is_auth) {
    const char *fallback_sub = is_auth ? "Sign-in unavailable" : "In-app browser unavailable";
    void *view = safari_visible_placeholder(vc);
    if (!view || !snap_associations_ready()) {
        /* While this VC is still on top, a detached or hidden placeholder
         * cannot dismiss safely. Leave its reply queued until it reattaches;
         * draining here would discard Back/callback and open a second tab. */
        if (g_safari_session.active && g_safari_session.vc == vc) return;
        safari_bridge_drain_idle();
        return;
    }
    void *button = snap_get_associated(view, &g_safari_button_key);
    if (!safari_has_no_remote(vc)) {
        if (button) {
            msg_void(button, snap_sel("removeFromSuperview"));
            snap_set_associated(view, &g_safari_button_key, NULL, 1 /* RETAIN_NONATOMIC */);
        }
        safari_bridge_drain_idle();
        return;
    }
    /* A compatibility placeholder has a dismissal block and its own controls. */
    if (safari_get_ivar(view, safari_handler_ivar)) {
        safari_bridge_drain_idle();
        return;
    }

    int can_bridge = is_auth ? present_peer_supports_auth() : present_peer_supports_safari();
    uint64_t gen = present_session_gen();

    if (g_safari_session.active &&
        (g_safari_session.vc != vc || g_safari_session.view != view ||
         g_safari_session.is_auth != is_auth ||
         (g_safari_session.dismissed && !button))) {
        snap_memset(&g_safari_session, 0, sizeof(g_safari_session));
    }

    if (can_bridge && !g_safari_session.active &&
        (!button || msg_bool(button, snap_sel("isEnabled"))) &&
        objc_responds(vc, snap_sel("remoteViewControllerWillDismiss:"))) {
        g_safari_session.vc = vc;
        g_safari_session.view = view;
        g_safari_session.presenter_epoch = gen;
        g_safari_session.active = 1;
        g_safari_session.is_auth = is_auth;
        if (!is_auth) {
            isws_safari_open_t req;
            snap_memset(&req, 0, sizeof(req));
            if (safari_read_initial_url(vc, req.url, sizeof(req.url), &req.url_len)) {
                g_safari_next_request_id++;
                if (g_safari_next_request_id == 0) g_safari_next_request_id = 1;
                req.request_id = g_safari_next_request_id;
                req.flags = 0u;
                if (present_send_safari_open(&req) == 0) {
                    g_safari_session.request_id = req.request_id;
                    g_safari_session.sent = 1;
                    snap_log_str("[safari] sent browser open request; local Close available\n");
                } else {
                    snap_log_str("[safari] failed to send browser open request; local Close available\n");
                }
            } else {
                snap_log_str("[safari] URL rejected for browser bridge; local Close available\n");
            }
        } else {
            isws_auth_open_t req;
            if (safari_read_auth_open(vc, &req)) {
                g_safari_next_request_id++;
                if (g_safari_next_request_id == 0) g_safari_next_request_id = 1;
                req.request_id = g_safari_next_request_id;
                if (present_send_auth_open(&req) == 0) {
                    g_safari_session.request_id = req.request_id;
                    g_safari_session.sent = 1;
                    g_safari_session.auth_req = req;
                    snap_log_str("[safari-auth] sent Auth Tab open request; local Close available\n");
                } else {
                    snap_log_str("[safari-auth] failed to send Auth Tab request; local Close available\n");
                }
            } else {
                snap_log_str("[safari-auth] URL or callback rejected for Auth Tab; local Close available\n");
            }
        }
    }

    if (!button) {
        const char *subtitle = (g_safari_session.active && g_safari_session.sent)
            ? "Opened in browser"
            : fallback_sub;
        button = safari_install_button(vc, view, subtitle);
        if (!button) return;
        if (!g_safari_session.active || !g_safari_session.sent) {
            snap_log_str(is_auth
                ? "[safari-auth] Sign-in unavailable; Close added to launch placeholder\n"
                : "[safari] In-app browser unavailable; Close added to launch placeholder\n");
        }
    }

    if (can_bridge || g_safari_session.active) {
        safari_bridge_drain_replies(vc, view, button, is_auth);
    }
}
