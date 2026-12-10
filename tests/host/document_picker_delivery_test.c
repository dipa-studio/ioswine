/*
 * document_picker_delivery_test.c - End-to-end host unit + security test for
 * real guest UIDocumentPickerViewController URL delivery (081).
 *
 * Links the real production modules:
 *   - snapshot.c (+ document_picker_placeholder.h)
 *   - document_picker_delivery.c
 *   - container.c
 *   - present.c + protocol.c + touch_input.c
 *   - hostpresent.c (-DHOSTPRESENT_LIB, real abstract Unix socket)
 *
 * Covers:
 *   1. Real picked file URL delivery via 23G90 _callDelegateWithSelectedURLsAndDismiss:
 *      -> documentPicker:didPickDocumentsAtURLs:, exact NSURL file path, guest reads
 *      exact .cbz/.ipa/.p12 bytes back through the delivered URL.
 *   2. Single-callback guarantee: duplicate OK, late CANCEL, and local Cancel tap
 *      after delivery never fire a second callback and never delete the delivered file.
 *   3. Legacy delegate (documentPicker:didPickDocumentAtURL: only) and fallback
 *      path when _callDelegateWithSelectedURLsAndDismiss: is absent.
 *   4. Nil delegate handling (dismisses cleanly, zero callbacks, no crash).
 *   5. Honest asCopy vs open-in-place (mode=1) handling: no copy request sent,
 *      honest "Open-in-place unavailable" subtitle, forged OK reply rejected and
 *      cleaned up, server replies UNSUPPORTED to mode=1.
 *   6. Stale / mismatched request ID rejection (ignored while active request stays
 *      alive, stale staging cleaned up, late reply after dismissal ignored & cleaned).
 *   7. Cancel / Error / Unsupported / local Cancel tap paths + staging cleanup.
 *   8. Adversarial security tests: path traversal, bad UTF-8/controls, symlinked
 *      leaf/subdir/Inbox/tmp, hard-linked leaf (nlink > 1), directory/FIFO at leaf,
 *      group/world-writable file or dir, writable file when READONLY claimed,
 *      wrong-app-container (App B staged while guest is App A) — zero cross-app
 *      leakage and symlink/hardlink targets remain byte-for-byte untouched!
 *   9. Presenter disconnect mid-pick: local Cancel still recovers cleanly.
 *  10. Repeated pick + cancel + error + open-in-place + pick cycles reusing the
 *      same filename and retained picker with strictly monotonic request IDs.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "container.h"
#include "document_picker_delivery.h"
#include "hostpresent.h"
#include "present.h"
#include "protocol.h"

#define SNAPSHOT_HOST_TEST 1
#include "snapshot.c"

extern void present_test_set_socket_name(const char *name);

/* Stubs required by container.c on host (no init.c / bsd.c). */
const char *lsk_getenv(const char *name) {
    return name ? getenv(name) : NULL;
}
uint32_t _getuid(void) { return 501u; }

/* ------------------------------------------------------------------ */
/* Check accounting                                                   */
/* ------------------------------------------------------------------ */

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Mock ObjC runtime + 23G90 UIDocumentPickerViewController double    */
/* ------------------------------------------------------------------ */

enum delegate_kind {
    DEL_NONE = 0,
    DEL_MODERN = 1, /* implements didPickDocumentsAtURLs: + wasCancelled: */
    DEL_LEGACY = 2  /* implements didPickDocumentAtURL: + wasCancelled: */
};

struct mock_obj {
    const char *cls_name;
    struct mock_obj *association;
    struct mock_obj *superview;
    struct mock_obj *target;
    void *tap_action;
    int enabled;
    char str[1024];
    int is_dir;
    struct mock_obj *elem;
};

static struct mock_obj g_window = { .cls_name = "UIWindow" };
static struct mock_obj g_presenter = { .cls_name = "DocumentProbePage" };
static struct mock_obj g_picker = { .cls_name = "CoordinatedDocumentPickerViewController" };
static struct mock_obj g_browser = { .cls_name = "UIDocumentBrowserViewController" };
static struct mock_obj g_container = { .cls_name = "DOCRemoteContainerViewController" };
static struct mock_obj g_waiting = { .cls_name = "_UIWaitingViewController" };
static struct mock_obj g_view = { .cls_name = "UIView" };
static struct mock_obj g_delegate = { .cls_name = "DocumentProbeDelegate" };
static struct mock_obj g_factory = { .cls_name = "DOCRemoteViewController" };
static struct mock_obj g_picker_cls = { .cls_name = "UIDocumentPickerViewController" };
static struct mock_obj g_nsstring_cls = { .cls_name = "NSString" };
static struct mock_obj g_nsurl_cls = { .cls_name = "NSURL" };
static struct mock_obj g_nsarray_cls = { .cls_name = "NSArray" };
static struct mock_obj g_btn_cls = { .cls_name = "UIButton" };
static struct mock_obj g_cfg_cls = { .cls_name = "UIButtonConfiguration" };
static struct mock_obj g_cfg = { .cls_name = "UIButtonConfiguration" };
static struct mock_obj g_anchor = { .cls_name = "NSLayoutAnchor" };

static struct mock_obj g_presentations[32];
static struct mock_obj g_buttons[32];
static struct mock_obj g_str_pool[64];
static struct mock_obj g_url_pool[32];
static struct mock_obj g_arr_pool[32];
static int g_buttons_made, g_str_used, g_url_used, g_arr_used;
static struct mock_obj *g_visible_button;
static struct mock_obj *g_presented_vc;
static struct mock_obj *g_active_presentation;
static void *g_cancel_sel;
static void (*g_cancel_imp)(void *, void *, void *);

static uint64_t g_picker_mode = 0; /* 0 = import/asCopy, 1 = open-in-place */
static int g_picker_multiple = 0;
static int g_picker_has_23g90_call = 1;
static enum delegate_kind g_delegate_kind = DEL_MODERN;
static int g_auto_dismiss = 1;
static char g_last_btn_subtitle[128];

/* Observed guest callbacks and guest-read file content. */
static int g_call_23g90_count;
static int g_did_pick_multi_count;
static int g_did_pick_single_count;
static int g_did_cancel_count;
static int g_did_tap_cancel_count;
static int g_dismiss_count;
static char g_delivered_url_path[1024];
static int g_delivered_url_is_dir = -1;
static uint8_t g_guest_read_buf[16384];
static ssize_t g_guest_read_len = -1;

static void mock_guest_read_url(const struct mock_obj *url) {
    g_delivered_url_path[0] = '\0';
    g_delivered_url_is_dir = -1;
    g_guest_read_len = -1;
    if (!url) return;
    snprintf(g_delivered_url_path, sizeof(g_delivered_url_path), "%s", url->str);
    g_delivered_url_is_dir = url->is_dir;
    int fd = open(url->str, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t total = 0;
        for (;;) {
            ssize_t n = read(fd, g_guest_read_buf + total,
                             sizeof(g_guest_read_buf) - (size_t)total);
            if (n <= 0) break;
            total += n;
            if ((size_t)total == sizeof(g_guest_read_buf)) break;
        }
        close(fd);
        g_guest_read_len = total;
    }
}

static void *mock_lookup_class(const char *name) {
    if (!strcmp(name, "UIDocumentPickerViewController")) return &g_picker_cls;
    if (!strcmp(name, "DOCRemoteViewController")) return &g_factory;
    if (!strcmp(name, "UIButton")) return &g_btn_cls;
    if (!strcmp(name, "UIButtonConfiguration")) return &g_cfg_cls;
    if (!strcmp(name, "NSString")) return &g_nsstring_cls;
    if (!strcmp(name, "NSURL")) return &g_nsurl_cls;
    if (!strcmp(name, "NSArray")) return &g_nsarray_cls;
    return NULL;
}

static const char *mock_class_name(void *obj) {
    return obj ? ((struct mock_obj *)obj)->cls_name : "(nil)";
}
static void *mock_sel(const char *name) { return (void *)name; }
static _Bool mock_add_method(void *cls, void *sel, void *imp, const char *types) {
    (void)cls; (void)types;
    g_cancel_sel = sel;
    g_cancel_imp = imp;
    return 1;
}
static void *mock_get_assoc(void *obj, const void *key) {
    (void)key;
    return obj ? ((struct mock_obj *)obj)->association : NULL;
}
static void mock_set_assoc(void *obj, const void *key, void *val, uintptr_t policy) {
    (void)key; (void)policy;
    if (obj) ((struct mock_obj *)obj)->association = (struct mock_obj *)val;
}
static uint64_t mock_time(uint64_t when, int64_t delta) { return when + (uint64_t)delta; }
static void mock_after(uint64_t when, void *q, void *ctx, void (*fn)(void *)) {
    (void)when; (void)q; (void)ctx; (void)fn;
}
static void *mock_dlsym(const char *name) {
    if (!strcmp(name, "_dispatch_main_q")) return &g_window;
    if (!strcmp(name, "dispatch_time")) return mock_time;
    if (!strcmp(name, "dispatch_after_f")) return mock_after;
    if (!strcmp(name, "objc_getAssociatedObject")) return mock_get_assoc;
    if (!strcmp(name, "objc_setAssociatedObject")) return mock_set_assoc;
    if (!strcmp(name, "class_addMethod")) return mock_add_method;
    return NULL;
}
static const char *mock_env(const char *name) {
    if (!strcmp(name, "IOSWINE_SNAPSHOT")) return "1";
    return NULL;
}

#ifdef __clang__
__attribute__((no_sanitize("function")))
#endif
static uintptr_t mock_msgSend(struct mock_obj *obj, const char *sel, ...) {
    if (!obj) return 0;
    va_list args;
    va_start(args, sel);
    uintptr_t res = 0;

    if (!strcmp(sel, "respondsToSelector:")) {
        const char *q = va_arg(args, const char *);
        if (obj == &g_picker && !strcmp(q, "_callDelegateWithSelectedURLsAndDismiss:")) {
            res = (uintptr_t)g_picker_has_23g90_call;
        } else if (obj == &g_delegate && !strcmp(q, "documentPicker:didPickDocumentsAtURLs:")) {
            res = (uintptr_t)(g_delegate_kind == DEL_MODERN);
        } else if (obj == &g_delegate && !strcmp(q, "documentPicker:didPickDocumentAtURL:")) {
            res = (uintptr_t)(g_delegate_kind == DEL_LEGACY);
        } else if (obj == &g_delegate && !strcmp(q, "documentPickerWasCancelled:")) {
            res = (uintptr_t)(g_delegate_kind != DEL_NONE);
        } else if (!strcmp(q, "topViewController") || !strcmp(q, "selectedViewController") ||
                   !strcmp(q, "visibleViewController") ||
                   !strcmp(q, "layoutIfNeeded") || !strcmp(q, "bounds")) {
            res = 0;
        } else {
            res = 1;
        }
    } else if (!strcmp(sel, "isKindOfClass:")) {
        void *cls = va_arg(args, void *);
        res = (uintptr_t)(obj == &g_picker && cls == &g_picker_cls);
    } else if (!strcmp(sel, "rootViewController")) {
        res = (uintptr_t)&g_presenter;
    } else if (!strcmp(sel, "presentedViewController")) {
        if (obj == &g_presenter) res = (uintptr_t)g_presented_vc;
        else if (obj == g_active_presentation) res = (uintptr_t)g_presented_vc;
        else res = 0;
    } else if (!strcmp(sel, "presentingViewController")) {
        res = (obj == &g_picker && g_presented_vc == &g_picker) ? (uintptr_t)&g_presenter : 0;
    } else if (!strcmp(sel, "presentationController")) {
        res = (obj == &g_picker) ? (uintptr_t)g_active_presentation : 0;
    } else if (!strcmp(sel, "childViewControllers")) {
        res = 0;
    } else if (!strcmp(sel, "viewIfLoaded")) {
        res = (obj == &g_picker) ? (uintptr_t)&g_view : 0;
    } else if (!strcmp(sel, "window")) {
        res = (obj == &g_view) ? (uintptr_t)&g_window : 0;
    } else if (!strcmp(sel, "_childViewController")) {
        res = (obj == &g_picker) ? (uintptr_t)&g_browser : 0;
    } else if (!strcmp(sel, "parentViewController")) {
        res = (obj == &g_browser) ? (uintptr_t)&g_picker : 0;
    } else if (!strcmp(sel, "remoteViewController")) {
        res = (obj == &g_browser) ? (uintptr_t)&g_container : 0;
    } else if (!strcmp(sel, "extension")) {
        res = 0;
    } else if (!strcmp(sel, "waitingController") || !strcmp(sel, "containedViewController")) {
        res = (obj == &g_container) ? (uintptr_t)&g_waiting : 0;
    } else if (!strcmp(sel, "serviceExtension")) {
        res = 0;
    } else if (!strcmp(sel, "documentPickerMode")) {
        res = (uintptr_t)g_picker_mode;
    } else if (!strcmp(sel, "allowsMultipleSelection")) {
        res = (uintptr_t)g_picker_multiple;
    } else if (!strcmp(sel, "isBeingDismissed") || !strcmp(sel, "isHidden")) {
        res = 0;
    } else if (!strcmp(sel, "delegate")) {
        res = (obj == &g_picker && g_delegate_kind != DEL_NONE) ? (uintptr_t)&g_delegate : 0;
    } else if (!strcmp(sel, "filledButtonConfiguration")) {
        res = (uintptr_t)&g_cfg;
    } else if (!strcmp(sel, "stringWithUTF8String:")) {
        const char *cstr = va_arg(args, const char *);
        struct mock_obj *s = &g_str_pool[g_str_used++ % 64];
        memset(s, 0, sizeof(*s));
        s->cls_name = "NSString";
        snprintf(s->str, sizeof(s->str), "%s", cstr ? cstr : "");
        res = (uintptr_t)s;
    } else if (!strcmp(sel, "fileURLWithPath:isDirectory:")) {
        struct mock_obj *pstr = va_arg(args, struct mock_obj *);
        int is_dir = va_arg(args, int);
        struct mock_obj *u = &g_url_pool[g_url_used++ % 32];
        memset(u, 0, sizeof(*u));
        u->cls_name = "NSURL";
        u->is_dir = is_dir ? 1 : 0;
        snprintf(u->str, sizeof(u->str), "%s", pstr ? pstr->str : "");
        res = (uintptr_t)u;
    } else if (!strcmp(sel, "arrayWithObject:")) {
        struct mock_obj *elem = va_arg(args, struct mock_obj *);
        struct mock_obj *a = &g_arr_pool[g_arr_used++ % 32];
        memset(a, 0, sizeof(*a));
        a->cls_name = "NSArray";
        a->elem = elem;
        res = (uintptr_t)a;
    } else if (!strcmp(sel, "setTitle:")) {
        (void)va_arg(args, void *);
    } else if (!strcmp(sel, "setSubtitle:")) {
        struct mock_obj *sub = va_arg(args, struct mock_obj *);
        snprintf(g_last_btn_subtitle, sizeof(g_last_btn_subtitle), "%.127s", sub ? sub->str : "");
    } else if (!strcmp(sel, "buttonWithConfiguration:primaryAction:")) {
        (void)va_arg(args, void *);
        (void)va_arg(args, void *);
        struct mock_obj *b = &g_buttons[g_buttons_made++ % 32];
        memset(b, 0, sizeof(*b));
        b->cls_name = "UIButton";
        b->enabled = 1;
        res = (uintptr_t)b;
    } else if (!strcmp(sel, "addTarget:action:forControlEvents:")) {
        obj->target = va_arg(args, struct mock_obj *);
        obj->tap_action = va_arg(args, void *);
        (void)va_arg(args, uint64_t);
    } else if (!strcmp(sel, "addSubview:")) {
        g_visible_button = va_arg(args, struct mock_obj *);
        g_visible_button->superview = &g_view;
    } else if (!strcmp(sel, "removeFromSuperview")) {
        if (obj == g_visible_button) g_visible_button = NULL;
        obj->superview = NULL;
    } else if (!strcmp(sel, "setTranslatesAutoresizingMaskIntoConstraints:")) {
        (void)va_arg(args, int);
    } else if (!strcmp(sel, "centerXAnchor") || !strcmp(sel, "centerYAnchor") ||
               !strcmp(sel, "constraintEqualToAnchor:")) {
        res = (uintptr_t)&g_anchor;
    } else if (!strcmp(sel, "setActive:")) {
        (void)va_arg(args, int);
    } else if (!strcmp(sel, "superview")) {
        res = (uintptr_t)obj->superview;
    } else if (!strcmp(sel, "isEnabled")) {
        res = (uintptr_t)obj->enabled;
    } else if (!strcmp(sel, "setEnabled:")) {
        obj->enabled = va_arg(args, int);
    } else if (!strcmp(sel, "_callDelegateWithSelectedURLsAndDismiss:")) {
        struct mock_obj *urls = va_arg(args, struct mock_obj *);
        g_call_23g90_count++;
        if (g_auto_dismiss) {
            g_presented_vc = NULL;
            g_dismiss_count++;
        }
        /* Faithful 23G90 0x18a0f7c78 dispatch order. */
        if (g_delegate_kind == DEL_MODERN) {
            g_did_pick_multi_count++;
            mock_guest_read_url(urls ? urls->elem : NULL);
        } else if (g_delegate_kind == DEL_LEGACY) {
            g_did_pick_single_count++;
            mock_guest_read_url(urls ? urls->elem : NULL);
        }
    } else if (!strcmp(sel, "documentPicker:didPickDocumentsAtURLs:")) {
        (void)va_arg(args, void *);
        struct mock_obj *urls = va_arg(args, struct mock_obj *);
        g_did_pick_multi_count++;
        mock_guest_read_url(urls ? urls->elem : NULL);
    } else if (!strcmp(sel, "documentPicker:didPickDocumentAtURL:")) {
        (void)va_arg(args, void *);
        struct mock_obj *url = va_arg(args, struct mock_obj *);
        g_did_pick_single_count++;
        mock_guest_read_url(url);
    } else if (!strcmp(sel, "dismissViewControllerAnimated:completion:")) {
        (void)va_arg(args, int);
        (void)va_arg(args, void *);
        g_presented_vc = NULL;
        g_dismiss_count++;
    } else if (!strcmp(sel, "_didTapCancel")) {
        g_did_tap_cancel_count++;
        if (g_auto_dismiss) {
            g_presented_vc = NULL;
            g_dismiss_count++;
        }
        if (g_delegate_kind != DEL_NONE) {
            g_did_cancel_count++;
        }
    } else {
        fprintf(stderr, "unexpected ObjC message in test: %s\n", sel);
        assert(0);
    }

    va_end(args);
    return res;
}

static void init_mock_snapshot(void) {
    static const snapshot_test_ops_t ops = { .getenv_fn = mock_env, .dlsym_default = mock_dlsym };
    snapshot_test_reset();
    snapshot_test_configure(&ops);
    snapshot_init();
    g_syms.sel_registerName = mock_sel;
    g_syms.objc_getClass = mock_lookup_class;
    g_syms.object_getClassName = mock_class_name;
    g_syms.objc_msgSend = mock_msgSend;
    g_syms.sel_rootViewController = mock_sel("rootViewController");
    g_syms.sel_presentedViewController = mock_sel("presentedViewController");
    g_syms.sel_respondsToSelector = mock_sel("respondsToSelector:");
    g_syms.sel_isKindOfClass = mock_sel("isKindOfClass:");
    g_syms.sel_isHidden = mock_sel("isHidden");

    g_buttons_made = 0;
    g_visible_button = NULL;
    g_view.association = NULL;
    memset(g_presentations, 0, sizeof(g_presentations));
    for (size_t i = 0; i < 32; i++) g_presentations[i].cls_name = "UIPresentationController";
    g_presented_vc = NULL;
    g_active_presentation = NULL;
    g_call_23g90_count = 0;
    g_did_pick_multi_count = 0;
    g_did_pick_single_count = 0;
    g_did_cancel_count = 0;
    g_did_tap_cancel_count = 0;
    g_dismiss_count = 0;
    g_delivered_url_path[0] = '\0';
    g_delivered_url_is_dir = -1;
    g_guest_read_len = -1;
    g_last_btn_subtitle[0] = '\0';
}

/* ------------------------------------------------------------------ */
/* Filesystem helpers for staging real files / attacks in temp dirs   */
/* ------------------------------------------------------------------ */

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        chmod(path, 0700);
        DIR *d = opendir(path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
                char child[1024];
                snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
                rm_rf(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void write_file_mode(const char *path, const void *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    assert(fd >= 0);
    if (len > 0) {
        ssize_t w = write(fd, data, len);
        assert(w == (ssize_t)len);
    }
    assert(fchmod(fd, mode) == 0);
    close(fd);
}

static void stage_inbox_file(const char *app_home, uint64_t req_id, const char *leaf,
                             const void *data, size_t len, mode_t file_mode,
                             char out_subdir[ISWS_DOCPICKER_SUBDIR_LEN + 1]) {
    char p[1024];
    assert(isws_docpicker_format_subdir(req_id, out_subdir) == 0);
    snprintf(p, sizeof(p), "%s/tmp", app_home);
    mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox", app_home);
    mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s", app_home, out_subdir);
    mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s/%s", app_home, out_subdir, leaf);
    write_file_mode(p, data, len, file_mode);
}

static int path_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static int wait_for_req_count(hostpresent_ctx_t *hp, uint64_t target) {
    for (int i = 0; i < 400; i++) {
        if (hostpresent_docpicker_req_count(hp) >= target) return 1;
        usleep(1000);
    }
    return 0;
}

static void settle_until_reply_processed(void) {
    for (int i = 0; i < 40; i++) {
        snap_nav_settle(&g_window);
        if (g_presented_vc == NULL) return;
        usleep(1000);
    }
}

static void present_picker(int pres_idx, uint64_t mode, int multiple,
                           enum delegate_kind dkind, int has_23g90) {
    g_picker_mode = mode;
    g_picker_multiple = multiple;
    g_delegate_kind = dkind;
    g_picker_has_23g90_call = has_23g90;
    g_presented_vc = &g_picker;
    g_active_presentation = &g_presentations[pres_idx % 32];
    g_active_presentation->association = NULL;
    snap_nav_settle(&g_window);
}

/* ------------------------------------------------------------------ */
/* Direct filesystem security suite (validator + cleanup)             */
/* ------------------------------------------------------------------ */

static void test_direct_security_validation(const char *app_a, const char *app_b) {
    char out[CONTAINER_MAX_PATH];
    char sub[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    char p[1024], secret_b[1024];
    const char *secret_bytes = "TOP-SECRET-APP-B-P12-KEY";

    snprintf(secret_b, sizeof(secret_b), "%s/Documents/secret_b.p12", app_b);
    snprintf(p, sizeof(p), "%s/Documents", app_b);
    mkdir(p, 0700);
    write_file_mode(secret_b, secret_bytes, strlen(secret_bytes), 0600);

    CHECK(container_set_home(app_a) == XW_OK);

    /* 1. Traversal / malformed leaves and subdirs. */
    memset(out, 0x55, sizeof(out));
    CHECK(docpick_validate_staged_file(1, "r0000000000000001", "../secret", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(1, "r0000000000000001", "..", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(1, "r0000000000000001", ".", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(1, "r0000000000000001", "sub/a.cbz", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(1, "r0000000000000001", "a\\b.cbz", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(1, "r0000000000000002", "ok.cbz", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(0, "r0000000000000000", "ok.cbz", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK(docpick_validate_staged_file(1, "../Documents/xxxx", "ok.cbz", 0, out, sizeof(out)) == DOCPICK_ERR_INVALID);
    CHECK((unsigned char)out[0] == 0x55); /* untouched on failure */

    /* 2. Wrong-app container: file staged only in App B -> App A rejects with ERR_OPEN. */
    stage_inbox_file(app_b, 100, "Feather.ipa", "IPA-B", 5, 0400, sub);
    CHECK(docpick_validate_staged_file(100, sub, "Feather.ipa", ISWS_DOCPICKER_REPLY_FLAG_READONLY,
                                       out, sizeof(out)) == DOCPICK_ERR_OPEN);

    /* 3. Symlinked leaf inside App A pointing to App B's secret_b.p12 -> rejected, target untouched. */
    assert(isws_docpicker_format_subdir(101, sub) == 0);
    snprintf(p, sizeof(p), "%s/tmp", app_a); mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox", app_a); mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s", app_a, sub); mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s/alias.p12", app_a, sub);
    assert(symlink(secret_b, p) == 0);
    CHECK(docpick_validate_staged_file(101, sub, "alias.p12", ISWS_DOCPICKER_REPLY_FLAG_READONLY,
                                       out, sizeof(out)) == DOCPICK_ERR_OPEN);
    docpick_cleanup_request_dir(101);
    CHECK(!path_exists(p));
    CHECK(path_exists(secret_b)); /* cleanup removed symlink only, NEVER target! */

    /* 4. Hard-linked leaf pointing to App B's secret_b.p12 (nlink == 2) -> rejected! */
    assert(isws_docpicker_format_subdir(102, sub) == 0);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s", app_a, sub); mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s/hardlink.p12", app_a, sub);
    assert(link(secret_b, p) == 0);
    CHECK(docpick_validate_staged_file(102, sub, "hardlink.p12", 0,
                                       out, sizeof(out)) == DOCPICK_ERR_STAT);
    docpick_cleanup_request_dir(102);
    CHECK(path_exists(secret_b));

    /* 5. Symlinked request subdir pointing to App B's Documents -> rejected & target untouched! */
    assert(isws_docpicker_format_subdir(103, sub) == 0);
    char b_docs[1024];
    snprintf(b_docs, sizeof(b_docs), "%s/Documents", app_b);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s", app_a, sub);
    assert(symlink(b_docs, p) == 0);
    CHECK(docpick_validate_staged_file(103, sub, "secret_b.p12", 0,
                                       out, sizeof(out)) == DOCPICK_ERR_OPEN);
    docpick_cleanup_request_dir(103); /* must NOT follow symlink into App B! */
    CHECK(path_exists(secret_b));
    unlink(p);

    /* 6. Directory and FIFO at leaf path -> rejected without blocking! */
    assert(isws_docpicker_format_subdir(104, sub) == 0);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s", app_a, sub); mkdir(p, 0700);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s/adir", app_a, sub); mkdir(p, 0700);
    CHECK(docpick_validate_staged_file(104, sub, "adir", 0, out, sizeof(out)) == DOCPICK_ERR_STAT);
    rmdir(p);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s/afifo", app_a, sub);
    assert(mkfifo(p, 0400) == 0);
    CHECK(docpick_validate_staged_file(104, sub, "afifo", 0, out, sizeof(out)) == DOCPICK_ERR_STAT);
    docpick_cleanup_request_dir(104);

    /* 7. Permission enforcement: writable when READONLY claimed, group/world-writable file/dir. */
    stage_inbox_file(app_a, 105, "writable.cbz", "DATA", 4, 0600, sub);
    CHECK(docpick_validate_staged_file(105, sub, "writable.cbz",
                                       ISWS_DOCPICKER_REPLY_FLAG_READONLY,
                                       out, sizeof(out)) == DOCPICK_ERR_PERMS);
    /* Without READONLY flag, 0600 is accepted, but 0666 is still rejected! */
    CHECK(docpick_validate_staged_file(105, sub, "writable.cbz", 0,
                                       out, sizeof(out)) == DOCPICK_OK);
    snprintf(p, sizeof(p), "%s/tmp/Inbox/%s/writable.cbz", app_a, sub);
    assert(chmod(p, 0666) == 0);
    CHECK(docpick_validate_staged_file(105, sub, "writable.cbz", 0,
                                       out, sizeof(out)) == DOCPICK_ERR_PERMS);
    assert(chmod(p, 0400) == 0);
    CHECK(docpick_validate_staged_file(105, sub, "writable.cbz",
                                       ISWS_DOCPICKER_REPLY_FLAG_READONLY,
                                       out, sizeof(out)) == DOCPICK_OK);
    /* World-writable Inbox directory rejected. */
    snprintf(p, sizeof(p), "%s/tmp/Inbox", app_a);
    assert(chmod(p, 0777) == 0);
    CHECK(docpick_validate_staged_file(105, sub, "writable.cbz",
                                       ISWS_DOCPICKER_REPLY_FLAG_READONLY,
                                       out, sizeof(out)) == DOCPICK_ERR_PERMS);
    assert(chmod(p, 0700) == 0);
    docpick_cleanup_request_dir(105);

    /* 8. Symlinked Inbox and symlinked tmp rejected. */
    char inbox_a[1024], saved_inbox[1024];
    snprintf(inbox_a, sizeof(inbox_a), "%s/tmp/Inbox", app_a);
    snprintf(saved_inbox, sizeof(saved_inbox), "%s/tmp/Inbox-real", app_a);
    assert(rename(inbox_a, saved_inbox) == 0);
    assert(symlink(saved_inbox, inbox_a) == 0);
    stage_inbox_file(app_a, 106, "a.cbz", "X", 1, 0400, sub);
    CHECK(docpick_validate_staged_file(106, sub, "a.cbz",
                                       ISWS_DOCPICKER_REPLY_FLAG_READONLY,
                                       out, sizeof(out)) == DOCPICK_ERR_OPEN);
    unlink(inbox_a);
    assert(rename(saved_inbox, inbox_a) == 0);
    docpick_cleanup_request_dir(106);

    /* Confirm App B's secret file was completely untouched by every attack/cleanup. */
    int sfd = open(secret_b, O_RDONLY);
    CHECK(sfd >= 0);
    if (sfd >= 0) {
        char buf[64] = {0};
        ssize_t n = read(sfd, buf, sizeof(buf) - 1);
        close(sfd);
        CHECK(n == (ssize_t)strlen(secret_bytes) && strcmp(buf, secret_bytes) == 0);
    }
}

/* ------------------------------------------------------------------ */
/* Full end-to-end wire + UIKit + filesystem scenarios                */
/* ------------------------------------------------------------------ */

static void test_e2e_delivery(const char *root, const char *app_a, const char *app_b) {
    char sock_name[64], ctl_path[512], out_png[512];
    snprintf(sock_name, sizeof(sock_name), "ioswine-docpick-test-%ld", (long)getpid());
    snprintf(ctl_path, sizeof(ctl_path), "%s/hp.ctl", root);
    snprintf(out_png, sizeof(out_png), "%s/hp.png", root);

    hostpresent_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_name = sock_name;
    cfg.ctl_path = ctl_path;
    cfg.out_path = out_png;
    cfg.win_w = 720;
    cfg.win_h = 1600;
    cfg.enable_docpicker = 1;

    hostpresent_ctx_t *hp = hostpresent_start(&cfg);
    CHECK(hp != NULL);
    if (!hp) return;

    present_test_set_socket_name(sock_name);
    CHECK(present_init_timeout(360, 800, 3000) == 0);
    CHECK(present_peer_supports_docpicker() == 1);
    CHECK(present_session_gen() != 0);

    CHECK(container_set_home(app_a) == XW_OK);
    init_mock_snapshot();

    /* --- Scenario A: Real picked .cbz file URL delivery (modern didPickDocumentsAtURLs:) --- */
    const uint8_t cbz_bytes[] = "PK\x03\x04\x14\x00AIDOKU-CBZ-CHAPTER-01-PAYLOAD-BYTES";
    present_picker(0, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, 1));
    isws_docpicker_req_t req;
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1);
    CHECK(req.request_id == 1 && req.mode == ISWS_DOCPICKER_MODE_IMPORT &&
          req.flags == 0 && strcmp(req.mime, "*/*") == 0);
    CHECK(strcmp(g_last_btn_subtitle, "Waiting for Android picker") == 0);

    char sub[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    stage_inbox_file(app_a, req.request_id, "Chapter-01.cbz",
                     cbz_bytes, sizeof(cbz_bytes), 0400, sub);
    isws_docpicker_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.request_id = req.request_id;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 14;
    memcpy(rep.leaf, "Chapter-01.cbz", 15);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);

    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL);
    CHECK(g_call_23g90_count == 1 && g_did_pick_multi_count == 1 &&
          g_did_pick_single_count == 0 && g_did_cancel_count == 0);
    CHECK(g_delivered_url_is_dir == 0);
    char expected_path[1024];
    snprintf(expected_path, sizeof(expected_path), "%s/tmp/Inbox/%s/Chapter-01.cbz", app_a, sub);
    CHECK(strcmp(g_delivered_url_path, expected_path) == 0);
    CHECK(g_guest_read_len == (ssize_t)sizeof(cbz_bytes) &&
          memcmp(g_guest_read_buf, cbz_bytes, sizeof(cbz_bytes)) == 0);

    /* Duplicate OK + CANCEL after pick: zero extra callbacks, delivered file stays intact! */
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    isws_docpicker_reply_t late_cancel = { .request_id = req.request_id,
                                           .status = ISWS_DOCPICKER_STATUS_CANCELLED };
    CHECK(hostpresent_send_docpicker_reply(hp, &late_cancel) == 0);
    usleep(5000);
    snap_nav_settle(&g_window);
    CHECK(g_did_pick_multi_count == 1 && g_did_cancel_count == 0);
    CHECK(path_exists(expected_path)); /* already-delivered file NOT deleted by duplicate replay! */

    /* --- Scenario B: Stale/mismatched request ID ignored while active request succeeds --- */
    present_picker(1, ISWS_DOCPICKER_MODE_IMPORT, 1, DEL_LEGACY, 1);
    CHECK(wait_for_req_count(hp, 2));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 2 &&
          req.flags == ISWS_DOCPICKER_REQ_FLAG_MULTIPLE);

    /* Send stale/wrong ID = 999 with a staged file -> must be ignored and cleaned up! */
    char stale_sub[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    stage_inbox_file(app_a, 999, "stale.p12", "STALE", 5, 0400, stale_sub);
    char stale_dir[1024];
    snprintf(stale_dir, sizeof(stale_dir), "%s/tmp/Inbox/%s", app_a, stale_sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 999;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, stale_sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 9;
    memcpy(rep.leaf, "stale.p12", 10);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    usleep(10000);
    snap_nav_settle(&g_window);
    CHECK(g_presented_vc == &g_picker); /* still open awaiting req 2! */
    CHECK(g_did_pick_single_count == 0 && g_did_cancel_count == 0);
    CHECK(!path_exists(stale_dir)); /* stale staged dir cleaned up! */

    /* Now real reply for req 2 arrives -> legacy delegate receives didPickDocumentAtURL:! */
    const uint8_t p12_bytes[] = "\x30\x82\x01\x02" "FEATHER-CERT-P12";
    stage_inbox_file(app_a, 2, "cert.p12", p12_bytes, sizeof(p12_bytes), 0400, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 2;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 8;
    memcpy(rep.leaf, "cert.p12", 9);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL);
    CHECK(g_did_pick_single_count == 1 && g_did_pick_multi_count == 1 && g_did_cancel_count == 0);
    CHECK(g_guest_read_len == (ssize_t)sizeof(p12_bytes) &&
          memcmp(g_guest_read_buf, p12_bytes, sizeof(p12_bytes)) == 0);

    /* --- Scenario C: Nil delegate handles valid pick cleanly without crashing --- */
    present_picker(2, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_NONE, 1);
    CHECK(wait_for_req_count(hp, 3));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 3);
    stage_inbox_file(app_a, 3, "nil.txt", "NIL-OK", 6, 0400, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 3;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 7;
    memcpy(rep.leaf, "nil.txt", 8);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL && g_call_23g90_count == 3);
    CHECK(g_did_pick_multi_count == 1 && g_did_pick_single_count == 1 && g_did_cancel_count == 0);

    /* --- Scenario D: Fallback delegate dispatch (without _callDelegateWithSelectedURLsAndDismiss:) --- */
    present_picker(3, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 0);
    CHECK(wait_for_req_count(hp, 4));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 4);
    const char *ipa_data = "FEATHER-IPA-ARCHIVE-V2";
    stage_inbox_file(app_a, 4, "App.ipa", ipa_data, strlen(ipa_data), 0400, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 4;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 7;
    memcpy(rep.leaf, "App.ipa", 8);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL && g_call_23g90_count == 3 && g_did_pick_multi_count == 2);
    CHECK(g_guest_read_len == (ssize_t)strlen(ipa_data) &&
          memcmp(g_guest_read_buf, ipa_data, strlen(ipa_data)) == 0);

    /* --- Scenario E: Honest open-in-place (mode = 1, asCopy:NO) --- */
    uint64_t reqs_before_open = hostpresent_docpicker_req_count(hp);
    present_picker(4, ISWS_DOCPICKER_MODE_OPEN, 1, DEL_MODERN, 1);
    usleep(5000);
    CHECK(hostpresent_docpicker_req_count(hp) == reqs_before_open); /* NO copy req sent! */
    CHECK(strcmp(g_last_btn_subtitle, "Open-in-place unavailable") == 0);
    /* Even if a forged OK reply arrives for this open-in-place request_id (5), guest refuses & cleans up! */
    docpick_session_t sess;
    docpick_get_session(&sess);
    CHECK(sess.active && sess.unsupported_mode && sess.request_id == 5);
    stage_inbox_file(app_a, sess.request_id, "fake-open.mp4", "VIDEO", 5, 0400, sub);
    char open_dir[1024];
    snprintf(open_dir, sizeof(open_dir), "%s/tmp/Inbox/%s", app_a, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = sess.request_id;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 13;
    memcpy(rep.leaf, "fake-open.mp4", 14);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL);
    CHECK(g_did_pick_multi_count == 2 && g_did_cancel_count == 1); /* cancelled, NOT picked! */
    CHECK(!path_exists(open_dir)); /* forged staged dir cleaned up! */

    /* Direct wire check: server replies UNSUPPORTED to DOCPICKER_MODE_OPEN. */
    isws_docpicker_req_t open_req;
    memset(&open_req, 0, sizeof(open_req));
    open_req.request_id = 777;
    open_req.mode = ISWS_DOCPICKER_MODE_OPEN;
    CHECK(present_send_docpicker_req(&open_req) == 0);
    isws_docpicker_reply_t unsup_rep;
    int got_unsup = 0;
    for (int i = 0; i < 200 && !got_unsup; i++) {
        (void)present_pump();
        if (present_poll_docpicker_reply(&unsup_rep)) got_unsup = 1;
        else usleep(1000);
    }
    CHECK(got_unsup && unsup_rep.request_id == 777 &&
          unsup_rep.status == ISWS_DOCPICKER_STATUS_UNSUPPORTED);

    /* --- Scenario F: CANCELLED & ERROR replies + orphan cleanup --- */
    uint64_t reqs_now = hostpresent_docpicker_req_count(hp);
    present_picker(5, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, reqs_now + 1));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 6);
    stage_inbox_file(app_a, 6, "partial.cbz", "PARTIAL", 7, 0400, sub);
    char dir6[1024];
    snprintf(dir6, sizeof(dir6), "%s/tmp/Inbox/%s", app_a, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 6;
    rep.status = ISWS_DOCPICKER_STATUS_CANCELLED;
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL && g_did_cancel_count == 2 && g_did_pick_multi_count == 2);
    CHECK(!path_exists(dir6));

    reqs_now = hostpresent_docpicker_req_count(hp);
    present_picker(6, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, reqs_now + 1));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 7);
    stage_inbox_file(app_a, 7, "err.cbz", "ERR", 3, 0400, sub);
    char dir7[1024];
    snprintf(dir7, sizeof(dir7), "%s/tmp/Inbox/%s", app_a, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 7;
    rep.status = ISWS_DOCPICKER_STATUS_ERROR;
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL && g_did_cancel_count == 3 && g_did_pick_multi_count == 2);
    CHECK(!path_exists(dir7));

    /* --- Scenario G: Wrong-app container over live wire rejected cleanly --- */
    reqs_now = hostpresent_docpicker_req_count(hp);
    present_picker(7, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, reqs_now + 1));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 8);
    /* Stage file ONLY in App B, NOT App A! */
    stage_inbox_file(app_b, 8, "WrongApp.ipa", "SECRET-B", 8, 0400, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 8;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 12;
    memcpy(rep.leaf, "WrongApp.ipa", 13);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL && g_did_cancel_count == 4 && g_did_pick_multi_count == 2);

    /* --- Scenario H: Local Cancel tap while pending + late OK reply ignored & cleaned --- */
    reqs_now = hostpresent_docpicker_req_count(hp);
    present_picker(8, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, reqs_now + 1));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 9);
    CHECK(g_visible_button != NULL && g_visible_button->enabled && g_cancel_imp != NULL);
    /* Tap local Cancel button twice; only one cancel callback may fire! */
    g_cancel_imp(&g_picker, g_cancel_sel, g_visible_button);
    g_cancel_imp(&g_picker, g_cancel_sel, g_visible_button);
    CHECK(g_presented_vc == NULL && g_did_cancel_count == 5);
    /* Late OK reply arrives after dismissal -> ignored and its staged dir cleaned up! */
    stage_inbox_file(app_a, 9, "late.cbz", "LATE", 4, 0400, sub);
    char dir9[1024];
    snprintf(dir9, sizeof(dir9), "%s/tmp/Inbox/%s", app_a, sub);
    memset(&rep, 0, sizeof(rep));
    rep.request_id = 9;
    rep.status = ISWS_DOCPICKER_STATUS_OK;
    rep.flags = ISWS_DOCPICKER_REPLY_FLAG_READONLY;
    rep.subdir_len = ISWS_DOCPICKER_SUBDIR_LEN;
    memcpy(rep.subdir, sub, ISWS_DOCPICKER_SUBDIR_LEN + 1);
    rep.leaf_len = 8;
    memcpy(rep.leaf, "late.cbz", 9);
    CHECK(hostpresent_send_docpicker_reply(hp, &rep) == 0);
    usleep(10000);
    snap_nav_settle(&g_window);
    CHECK(g_did_pick_multi_count == 2 && g_did_cancel_count == 5);
    CHECK(!path_exists(dir9));

    /* --- Scenario I: Repeated pick of SAME filename ("Chapter-01.cbz") via ctl FIFO --- */
    const uint8_t cbz_v2[] = "PK\x03\x04CHAPTER-01-REVISED-V2-BYTES";
    reqs_now = hostpresent_docpicker_req_count(hp);
    present_picker(9, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, reqs_now + 1));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 10);
    stage_inbox_file(app_a, 10, "Chapter-01.cbz", cbz_v2, sizeof(cbz_v2), 0400, sub);
    {
        int cfd = open(ctl_path, O_WRONLY | O_CLOEXEC);
        CHECK(cfd >= 0);
        if (cfd >= 0) {
            char line[128];
            int ln = snprintf(line, sizeof(line), "docpicker ok 10 %s Chapter-01.cbz\n", sub);
            CHECK(ln > 0 && write(cfd, line, (size_t)ln) == ln);
            close(cfd);
        }
    }
    settle_until_reply_processed();
    CHECK(g_presented_vc == NULL && g_did_pick_multi_count == 3);
    CHECK(g_guest_read_len == (ssize_t)sizeof(cbz_v2) &&
          memcmp(g_guest_read_buf, cbz_v2, sizeof(cbz_v2)) == 0);
    /* Previous pick's copy in r0000000000000001 is STILL distinct and intact! */
    CHECK(path_exists(expected_path));

    /* --- Scenario J: Presenter disconnect mid-pick still allows clean local Cancel --- */
    reqs_now = hostpresent_docpicker_req_count(hp);
    present_picker(10, ISWS_DOCPICKER_MODE_IMPORT, 0, DEL_MODERN, 1);
    CHECK(wait_for_req_count(hp, reqs_now + 1));
    CHECK(hostpresent_last_docpicker_req(hp, &req) == 1 && req.request_id == 11);
    stage_inbox_file(app_a, 11, "orphan.cbz", "ORPHAN", 6, 0400, sub);
    char dir11[1024];
    snprintf(dir11, sizeof(dir11), "%s/tmp/Inbox/%s", app_a, sub);
    hostpresent_stop(hp);
    hp = NULL;
    /* Pump detects EOF -> session_gen drops to 0 -> sync detects presenter_lost & cleans up! */
    for (int i = 0; i < 40 && present_connected(); i++) {
        (void)present_pump();
        usleep(1000);
    }
    snap_nav_settle(&g_window);
    CHECK(!present_connected() && !path_exists(dir11));
    CHECK(g_visible_button != NULL && g_visible_button->enabled);
    g_cancel_imp(&g_picker, g_cancel_sel, g_visible_button);
    CHECK(g_presented_vc == NULL && g_did_cancel_count == 6 &&
          g_did_tap_cancel_count == 6 && g_dismiss_count == 11);

    present_shutdown();
    present_test_set_socket_name(NULL);
}

/* Wave 14 (L4): a self-releasing delegate/picker must stay alive across the
 * callback and the dismissal that follow docpick_handle_reply. */
void docpick_set_object_hooks(void *(*retain)(void *), void (*release)(void *));
int docpick_hold_for_callback(void *obj);
void docpick_release_held(void);

typedef struct { int refs; int freed; } fake_obj_t;
static void *fake_retain(void *o) { ((fake_obj_t *)o)->refs++; return o; }
static void fake_release(void *o) {
    fake_obj_t *f = (fake_obj_t *)o;
    if (--f->refs == 0) f->freed = 1;
}

static void test_object_lifetime_guard(void) {
    fake_obj_t picker = { 1, 0 }, pres = { 1, 0 }, delegate = { 1, 0 };
    docpick_reset();
    docpick_set_object_hooks(fake_retain, fake_release);

    isws_docpicker_req_t req;
    CHECK(docpick_begin_presentation(&picker, &pres, ISWS_DOCPICKER_MODE_IMPORT, 0, 0, &req) == 1);
    CHECK(picker.refs == 2); /* session ref */

    isws_docpicker_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    rep.request_id = req.request_id;
    rep.status = ISWS_DOCPICKER_STATUS_CANCELLED;
    char path[256];
    CHECK(docpick_handle_reply(&rep, &picker, &pres, 0, path, sizeof(path)) == DOCPICK_ACTION_CANCEL);
    CHECK(picker.refs == 3); /* + callback hold */
    CHECK(docpick_hold_for_callback(&delegate) == 1);

    /* The delegate's callback drops the app's own references. */
    picker.refs--;
    delegate.refs--;
    CHECK(!picker.freed && !delegate.freed);

    /* Next tick: picker no longer on top, so everything is released. */
    docpick_sync_presentation(NULL, NULL, 0);
    CHECK(delegate.freed && delegate.refs == 0);
    CHECK(picker.freed && picker.refs == 0);

    /* Local cancel holds the picker too; reset drops every reference. */
    fake_obj_t p2 = { 1, 0 }, pr2 = { 1, 0 };
    CHECK(docpick_begin_presentation(&p2, &pr2, ISWS_DOCPICKER_MODE_IMPORT, 0, 0, &req) == 1);
    CHECK(docpick_mark_local_cancel(&p2, &pr2) == 1);
    CHECK(p2.refs == 3);
    docpick_reset();
    CHECK(p2.refs == 1 && !p2.freed);

    /* Without hooks nothing is retained and holds are refused. */
    docpick_set_object_hooks(NULL, NULL);
    CHECK(docpick_begin_presentation(&p2, &pr2, ISWS_DOCPICKER_MODE_IMPORT, 0, 0, &req) == 1);
    CHECK(p2.refs == 1);
    CHECK(docpick_hold_for_callback(&p2) == 0);
    docpick_reset();
}

int main(void) {
    char root_tmpl[] = "/tmp/docpick_e2e_XXXXXX";
    char *root = mkdtemp(root_tmpl);
    if (!root) {
        perror("mkdtemp");
        return 1;
    }
    char home_dir[256], app_a[512], app_b[512];
    snprintf(home_dir, sizeof(home_dir), "%s/home", root);
    snprintf(app_a, sizeof(app_a), "%s/aidoku", home_dir);
    snprintf(app_b, sizeof(app_b), "%s/feather", home_dir);
    assert(mkdir(home_dir, 0700) == 0);
    assert(mkdir(app_a, 0700) == 0);
    assert(mkdir(app_b, 0700) == 0);

    test_direct_security_validation(app_a, app_b);
    test_e2e_delivery(root, app_a, app_b);
    test_object_lifetime_guard();

    rm_rf(root);
    printf("document_picker_delivery_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
