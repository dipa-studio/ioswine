/* Drive the production nav-settle entry and the registered control action.
 * Tests both the offline launch placeholder and the ISWS Safari Custom Tabs
 * bridge state machine (URL validation, single safariViewControllerDidFinish:,
 * stale ID rejection, unavailable fallback, disconnect recovery and reopen). */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "present.h"

#define SNAPSHOT_HOST_TEST 1
#define SNAP_PRESENT_WEAK_COMMON_DEFINED 1
#define SAFARI_BRIDGE_TEST_MOCKS 1

/* Controllable presenter transport mock for bridge tests. */
static int mock_safari_supported;
static uint64_t mock_session_gen;
static int mock_send_rc;
static int mock_open_calls;
static isws_safari_open_t mock_last_open;
static isws_safari_closed_t mock_closed_q[8];
static size_t mock_closed_head, mock_closed_len;

static void mock_push_closed(uint64_t req_id, uint32_t status) {
    assert(mock_closed_len < 8);
    size_t idx = (mock_closed_head + mock_closed_len) % 8;
    mock_closed_q[idx].request_id = req_id;
    mock_closed_q[idx].status = status;
    mock_closed_q[idx].reserved = 0;
    mock_closed_len++;
}

int present_peer_supports_safari(void) { return mock_safari_supported; }
uint64_t present_session_gen(void) { return mock_session_gen; }
int present_pump(void) { return 0; }
int present_send_safari_open(const isws_safari_open_t *req) {
    if (!mock_safari_supported) return -2;
    if (!req || req->request_id == 0 || !isws_safari_url_valid_ascii(req->url, req->url_len))
        return -1;
    mock_open_calls++;
    mock_last_open = *req;
    return mock_send_rc;
}
int present_poll_safari_closed(isws_safari_closed_t *out) {
    if (!out || mock_closed_len == 0) return 0;
    *out = mock_closed_q[mock_closed_head];
    mock_closed_head = (mock_closed_head + 1) % 8;
    mock_closed_len--;
    return 1;
}

#include "../../../libsystem_kernel/src/snapshot.c"

static char window, presenter, safari, root, placeholder, other, button, config, placeholder_ivar, handler_ivar;
static char nsurl_tok, nsstr_tok;
static const char *top_name = "SFSafariViewController";
static int presented = 1, attached = 1, hidden, connected, own_handler, nested;
static int added, enabled, finished, constraints, method_adds;
static void *child = &placeholder, *installed_action, *target;
static void *associated;
static void (*on_tap)(void *, void *, void *);
static const char *expected_subtitle = "In-app browser unavailable";
static const char *mock_url = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
static int mock_url_nil;
static uint64_t mock_url_reported_len; /* 0 = strlen(mock_url) */
static int initial_url_reads;

static void *lookup(const char *name) { return (void *)name; }
static const char *class_name(void *obj) {
    if (obj == &safari) return top_name;
    if (obj == &placeholder) return "SFSafariLaunchPlaceholderView";
    return "Other";
}

static void *find_ivar(void *cls, const char *name) {
    if (!strcmp(name, "_launchPlaceholderView")) {
        assert(!strcmp(cls, "SFSafariViewController"));
        return &placeholder_ivar;
    }
    assert(!strcmp(cls, "SFSafariLaunchPlaceholderView") && !strcmp(name, "_dismissalHandler"));
    return &handler_ivar;
}
static void *get_ivar(void *view, void *slot) {
    if (slot == &placeholder_ivar) { assert(view == &safari); return child; }
    assert(view == &placeholder && slot == &handler_ivar);
    return own_handler ? &other : NULL;
}
static _Bool add_method(void *cls, void *sel, void *imp, const char *types) {
    assert(!strcmp(cls, "SFSafariViewController") && !strcmp(types, "v@:@"));
    installed_action = sel;
    on_tap = imp;
    method_adds++;
    return 1;
}
static void *get_button(void *view, const void *key) {
    assert(view == &placeholder && key);
    return associated;
}
static void set_button(void *view, const void *key, void *value, uintptr_t policy) {
    assert(view == &placeholder && key && policy == 1);
    associated = value;
}
static void *resolve(const char *name) {
    if (!strcmp(name, "class_getInstanceVariable")) return find_ivar;
    if (!strcmp(name, "object_getIvar")) return get_ivar;
    if (!strcmp(name, "class_addMethod")) return add_method;
    if (!strcmp(name, "objc_getAssociatedObject")) return get_button;
    if (!strcmp(name, "objc_setAssociatedObject")) return set_button;
    assert(0 && "unexpected runtime symbol");
    return NULL;
}

/* Like the other snapshot host tests this routes typed sends over the x86_64
 * integer calling convention. Do not use it as a Darwin ABI implementation. */
static uintptr_t send_message(void *obj, const char *sel, ...) {
    if (!obj) return 0;
    va_list args;
    va_start(args, sel);
    uintptr_t result = 0;
    if (!strcmp(sel, "respondsToSelector:")) result = 1;
    else if (!strcmp(sel, "rootViewController")) result = (uintptr_t)&presenter;
    else if (!strcmp(sel, "presentedViewController")) {
        if (obj == &presenter && presented) result = (uintptr_t)&safari;
        if (obj == &safari && nested) result = (uintptr_t)&other;
    } else if (!strcmp(sel, "presentingViewController")) result = presented ? (uintptr_t)&presenter : 0;
    else if (!strcmp(sel, "viewIfLoaded")) result = (uintptr_t)&root;
    else if (!strcmp(sel, "window")) result = attached ? (uintptr_t)&window : 0;
    else if (!strcmp(sel, "isHidden")) result = hidden;
    else if (!strcmp(sel, "_containedRemoteViewController")) result = connected ? (uintptr_t)&other : 0;
    else if (!strcmp(sel, "initialURL")) {
        assert(obj == &safari && mock_safari_supported);
        initial_url_reads++;
        result = mock_url_nil ? 0 : (uintptr_t)&nsurl_tok;
    } else if (!strcmp(sel, "absoluteString")) {
        assert(obj == &nsurl_tok);
        result = mock_url ? (uintptr_t)&nsstr_tok : 0;
    } else if (!strcmp(sel, "UTF8String")) {
        assert(obj == &nsstr_tok);
        result = (uintptr_t)mock_url;
    } else if (!strcmp(sel, "length")) {
        assert(obj == &nsstr_tok);
        result = mock_url_reported_len ? mock_url_reported_len : (uintptr_t)strlen(mock_url);
    } else if (!strcmp(sel, "superview")) {
        if (obj == &button) result = (uintptr_t)&placeholder;
        if (obj == &placeholder) result = (uintptr_t)&root;
    }
    else if (!strcmp(sel, "filledButtonConfiguration")) result = (uintptr_t)&config;
    else if (!strcmp(sel, "stringWithUTF8String:")) result = (uintptr_t)va_arg(args, char *);
    else if (!strcmp(sel, "setTitle:")) assert(!strcmp(va_arg(args, char *), "Close"));
    else if (!strcmp(sel, "setSubtitle:")) assert(!strcmp(va_arg(args, char *), expected_subtitle));
    else if (!strcmp(sel, "buttonWithConfiguration:primaryAction:")) {
        assert(va_arg(args, void *) == &config && !va_arg(args, void *));
        enabled = 1;
        result = (uintptr_t)&button;
    } else if (!strcmp(sel, "addTarget:action:forControlEvents:")) {
        target = va_arg(args, void *);
        assert(obj == &button && target == &safari && va_arg(args, void *) == installed_action);
        assert(va_arg(args, uint64_t) == (1u << 6));
    } else if (!strcmp(sel, "addSubview:")) {
        assert(obj == &placeholder && va_arg(args, void *) == &button);
        added++;
    } else if (!strcmp(sel, "removeFromSuperview")) { assert(obj == associated); added--; }
    else if (!strcmp(sel, "centerXAnchor") || !strcmp(sel, "centerYAnchor") ||
               !strcmp(sel, "constraintEqualToAnchor:")) result = (uintptr_t)&other;
    else if (!strcmp(sel, "setActive:")) constraints += va_arg(args, int);
    else if (!strcmp(sel, "isEnabled")) result = enabled;
    else if (!strcmp(sel, "setEnabled:")) enabled = va_arg(args, int);
    else if (!strcmp(sel, "remoteViewControllerWillDismiss:")) {
        assert(obj == &safari && !enabled && !va_arg(args, void *));
        finished++;  /* Do not auto-clear presented: exercise a second tap mid-dismissal. */
    } else assert(!strcmp(sel, "isBeingDismissed") ||
                  !strcmp(sel, "setTranslatesAutoresizingMaskIntoConstraints:"));
    va_end(args);
    return result;
}

static void reset_presentation(void) {
    presented = 0;
    snap_nav_settle(&window);
    associated = NULL;
    added = 0;
    enabled = 0;
    presented = 1;
    mock_closed_head = 0;
    mock_closed_len = 0;
}

int main(void) {
    snapshot_test_ops_t ops = { .dlsym_default = resolve };
    g_test_ops = &ops;
    g_syms.objc_msgSend = send_message;
    g_syms.sel_registerName = g_syms.objc_getClass = lookup;
    g_syms.object_getClassName = class_name;
    g_syms.sel_rootViewController = lookup("rootViewController");
    g_syms.sel_presentedViewController = lookup("presentedViewController");
    g_syms.sel_respondsToSelector = lookup("respondsToSelector:");
    g_syms.sel_isHidden = lookup("isHidden");

    /* 1. Offline mode (presenter does NOT advertise ISWS_READY_FLAG_SAFARI):
     *    100% legacy behavior preserved; initialURL is never queried. */
    mock_safari_supported = 0;
    mock_session_gen = 0;
    expected_subtitle = "In-app browser unavailable";

    top_name = "UIViewController"; snap_nav_settle(&window); assert(!added);
    top_name = "SFSafariViewController";
    nested = 1; snap_nav_settle(&window); assert(!added); nested = 0;
    child = &other; snap_nav_settle(&window); assert(!added); child = &placeholder;
    attached = 0; snap_nav_settle(&window); assert(!added); attached = 1;
    hidden = 1; snap_nav_settle(&window); assert(!added); hidden = 0;
    connected = 1; snap_nav_settle(&window); assert(!added); connected = 0;
    own_handler = 1; snap_nav_settle(&window); assert(!added && !method_adds); own_handler = 0;

    snap_nav_settle(&window);
    snap_nav_settle(&window);
    assert(added == 1 && method_adds == 1 && constraints == 2 && !finished);
    assert(initial_url_reads == 0 && mock_open_calls == 0);
    connected = 1; on_tap(target, installed_action, &button); assert(!finished);
    snap_nav_settle(&window); assert(!added && !associated);
    connected = 0; snap_nav_settle(&window); assert(added == 1 && associated == &button);
    on_tap(target, installed_action, &other); assert(!finished);
    on_tap(target, installed_action, &button);
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);

    presented = 0; snap_nav_settle(&window);
    associated = NULL; added = 0; presented = 1; snap_nav_settle(&window);
    assert(added == 1 && method_adds == 1 && enabled && finished == 1);
    assert(initial_url_reads == 0 && mock_open_calls == 0);

    /* 1b. SFAuthenticationViewController in offline mode gets the "Sign-in unavailable" Close button. */
    reset_presentation();
    finished = 0;
    top_name = "SFAuthenticationViewController";
    expected_subtitle = "Sign-in unavailable";
    snap_nav_settle(&window);
    assert(added == 1 && enabled && !finished && initial_url_reads == 0 && mock_open_calls == 0);
    on_tap(target, installed_action, &button);
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);
    top_name = "SFSafariViewController";

    /* 2. Bridged mode (presenter advertises ISWS_READY_FLAG_SAFARI):
     *    valid https:// URL sends SAFARI_OPEN once, shows "Opened in browser",
     *    ignores stale IDs, auto-dismisses exactly once on matching CLOSED. */
    mock_safari_supported = 1;
    mock_session_gen = 10;
    mock_send_rc = 0;
    finished = 0;
    reset_presentation();

    /* Compatibility placeholder / connected remote never send SAFARI_OPEN. */
    own_handler = 1; snap_nav_settle(&window); assert(mock_open_calls == 0 && !added); own_handler = 0;
    connected = 1; snap_nav_settle(&window); assert(mock_open_calls == 0 && !added); connected = 0;

    expected_subtitle = "Opened in browser";
    mock_url = "https://aidoku.app/help/guides/getting-started/#installing-a-source";
    snap_nav_settle(&window);
    snap_nav_settle(&window);
    assert(mock_open_calls == 1 && added == 1 && enabled && finished == 0);
    uint64_t req1 = mock_last_open.request_id;
    assert(req1 == 1 && !strcmp(mock_last_open.url, mock_url));

    /* Stale / mismatched request IDs are ignored. */
    mock_push_closed(req1 + 99, ISWS_SAFARI_STATUS_CLOSED);
    mock_push_closed(999, ISWS_SAFARI_STATUS_UNAVAILABLE);
    snap_nav_settle(&window);
    assert(finished == 0 && enabled && added == 1);

    /* A tab may return during a window/rotation change. Don't lose the reply
     * while its placeholder is detached, or request a second tab on reattach. */
    attached = 0;
    mock_push_closed(req1, ISWS_SAFARI_STATUS_CLOSED);
    mock_push_closed(req1, ISWS_SAFARI_STATUS_CLOSED); /* duplicate */
    snap_nav_settle(&window);
    assert(finished == 0 && enabled && mock_open_calls == 1);
    attached = 1;
    snap_nav_settle(&window);
    assert(finished == 1 && !enabled && mock_open_calls == 1);
    /* Manual tap mid-dismissal and another late CLOSED must not fire a second finish. */
    on_tap(target, installed_action, &button);
    mock_push_closed(req1, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 1);

    /* 3. Manual local Close tap while Custom Tab is in flight, followed by late CLOSED. */
    reset_presentation();
    finished = 0;
    expected_subtitle = "Opened in browser";
    snap_nav_settle(&window);
    assert(mock_open_calls == 2 && mock_last_open.request_id == 2 && enabled && !finished);
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);
    mock_push_closed(2, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 1);

    /* 4. No Android browser handles the intent (ISWS_SAFARI_STATUS_UNAVAILABLE):
     *    falls back cleanly to "In-app browser unavailable" Close button without auto-dismissing. */
    reset_presentation();
    finished = 0;
    expected_subtitle = "Opened in browser";
    snap_nav_settle(&window);
    assert(mock_open_calls == 3 && mock_last_open.request_id == 3 && added == 1 && !finished);
    expected_subtitle = "In-app browser unavailable";
    mock_push_closed(3, ISWS_SAFARI_STATUS_UNAVAILABLE);
    snap_nav_settle(&window);
    assert(finished == 0 && added == 1 && enabled);
    /* Stale CLOSED after UNAVAILABLE fallback must be ignored; manual Close dismisses once. */
    mock_push_closed(3, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 0 && enabled);
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);

    /* 5. Disallowed URL schemes / whitespace / embedded NUL / oversize / nil URL:
     *    NEVER sent to presenter; fall back cleanly to local Close button. */
    const char *bad_urls[] = {
        "file:///etc/passwd",
        "content://provider/doc/1",
        "javascript:alert(1)",
        "intent://scan/#Intent;scheme=zxing;end",
        "data:text/html,<h1>x</h1>",
        "https://example.com/with space",
        "https://example.com/\r\n",
    };
    expected_subtitle = "In-app browser unavailable";
    int calls_before = mock_open_calls;
    for (size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
        reset_presentation();
        finished = 0;
        mock_url = bad_urls[i];
        snap_nav_settle(&window);
        assert(mock_open_calls == calls_before && added == 1 && enabled && !finished);
    }
    /* Embedded NUL mismatch (NSString.length > strlen(UTF8String)). */
    reset_presentation();
    mock_url = "https://example.com/";
    mock_url_reported_len = 25;
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before && added == 1);
    mock_url_reported_len = 0;
    /* Oversize URL (> 2048 bytes). */
    char oversize[ISWS_SAFARI_MAX_URL + 16];
    memcpy(oversize, "https://example.com/", 20);
    memset(oversize + 20, 'x', ISWS_SAFARI_MAX_URL - 20 + 1);
    oversize[ISWS_SAFARI_MAX_URL + 1] = '\0';
    reset_presentation();
    mock_url = oversize;
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before && added == 1);
    /* Nil initialURL. */
    reset_presentation();
    mock_url_nil = 1;
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before && added == 1);
    mock_url_nil = 0;

    /* 6. Presenter disconnect/reconnect mid-open invalidates stale session reply;
     *    local Close recovers cleanly. */
    reset_presentation();
    finished = 0;
    mock_url = "http://example.com/ok";
    expected_subtitle = "Opened in browser";
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before + 1 && enabled && !finished);
    uint64_t req_disc = mock_last_open.request_id;
    expected_subtitle = "In-app browser unavailable"; /* swapped on session change */
    mock_session_gen = 11; /* presenter reconnected */
    mock_push_closed(req_disc, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 0 && enabled && added == 1); /* stale epoch reply ignored */
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before + 1); /* never resent for this presentation */
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);

    /* 6b. Presenter disconnect (gen 0) with the Custom Tab open: fallback at
     *     once, nothing resent while offline, late CLOSED after reconnect ignored. */
    reset_presentation();
    finished = 0;
    expected_subtitle = "Opened in browser";
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before + 2 && enabled && !finished);
    uint64_t req_gone = mock_last_open.request_id;
    expected_subtitle = "In-app browser unavailable";
    mock_session_gen = 0;
    mock_safari_supported = 0;
    snap_nav_settle(&window);
    assert(finished == 0 && enabled && added == 1);
    mock_safari_supported = 1;
    mock_session_gen = 12;
    mock_push_closed(req_gone, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 0 && enabled && mock_open_calls == calls_before + 2);
    on_tap(target, installed_action, &button);
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);

    /* 6c. Activity destroyed while the tab is open (presenter answers ERROR):
     *     fallback without auto-dismiss, then a single manual finish. */
    reset_presentation();
    finished = 0;
    expected_subtitle = "Opened in browser";
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before + 3 && !finished);
    expected_subtitle = "In-app browser unavailable";
    mock_push_closed(mock_last_open.request_id, ISWS_SAFARI_STATUS_ERROR);
    mock_push_closed(mock_last_open.request_id, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 0 && enabled && added == 1);
    on_tap(target, installed_action, &button);
    assert(finished == 1 && !enabled);

    /* 7. Reopen after idle drain gets a fresh monotonic request_id and auto-dismisses. */
    reset_presentation();
    finished = 0;
    expected_subtitle = "Opened in browser";
    snap_nav_settle(&window);
    assert(mock_open_calls == calls_before + 4 && mock_last_open.request_id == req_disc + 3);
    mock_push_closed(mock_last_open.request_id, ISWS_SAFARI_STATUS_CLOSED);
    snap_nav_settle(&window);
    assert(finished == 1 && !enabled);

    /* 8. RFC 3986 hardening (082): malformed pct-encoding and gen-delims in the
     *    path are never sent. */
    const char *bad_082[] = {
        "https://example.com/%zz", "https://example.com/%4", "https://example.com/#a#b",
        "https://example.com/[x]", "https://user:pw@example.com/a]b",
    };
    expected_subtitle = "In-app browser unavailable";
    calls_before = mock_open_calls;
    for (size_t i = 0; i < sizeof(bad_082) / sizeof(bad_082[0]); i++) {
        reset_presentation();
        finished = 0;
        mock_url = bad_082[i];
        snap_nav_settle(&window);
        assert(mock_open_calls == calls_before && added == 1 && enabled && !finished);
    }

    puts("Safari placeholder + Custom Tabs bridge: offline, URL validation, single finish, stale ID, unavailable/error fallback, disconnect, reconnect and reopen passed");
    return 0;
}
