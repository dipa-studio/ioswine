/* Included by snapshot.c, on UIKit's main queue. 23G90: the browser stores the
 * DOCRemoteContainerViewController only AFTER initWithExtension:completion:
 * returned. That initializer retains its extension and sets the waiting child
 * before branching. With nil it reports code 4 to DocumentManager's no-op
 * _displayError: and never calls the completion. */
#include "document_picker_delivery.h"
#include "present.h"

#ifdef SNAPSHOT_HOST_TEST
/* Standalone snapshot host tests (snapshot_test, placeholder_test, navigation_test,
 * backdrop_test, safari_placeholder_test) compile snapshot.c without present.c or
 * document_picker_delivery.c. Weak fallbacks keep them linkable with legacy
 * placeholder-only behavior; document_picker_delivery_test links the real modules. */
__attribute__((weak)) int present_peer_supports_docpicker(void) { return 0; }
#ifndef SNAP_PRESENT_WEAK_COMMON_DEFINED
#define SNAP_PRESENT_WEAK_COMMON_DEFINED 1
__attribute__((weak)) uint64_t present_session_gen(void) { return 0; }
__attribute__((weak)) int present_pump(void) { return 0; }
#endif
__attribute__((weak)) int present_send_docpicker_req(const isws_docpicker_req_t *req) {
    (void)req;
    return -2;
}
__attribute__((weak)) int present_poll_docpicker_reply(isws_docpicker_reply_t *out) {
    (void)out;
    return 0;
}
__attribute__((weak)) void docpick_sync_presentation(void *picker, void *presentation,
                                                     uint64_t current_session_gen) {
    (void)picker; (void)presentation; (void)current_session_gen;
}
__attribute__((weak)) int docpick_begin_presentation(void *picker, void *presentation,
                                                     uint32_t mode, uint32_t req_flags,
                                                     uint64_t presenter_epoch,
                                                     isws_docpicker_req_t *out_req) {
    (void)picker; (void)presentation; (void)mode; (void)req_flags;
    (void)presenter_epoch; (void)out_req;
    return 0;
}
__attribute__((weak)) docpick_action_t docpick_handle_reply(const isws_docpicker_reply_t *reply,
                                                            void *active_picker,
                                                            void *active_presentation,
                                                            uint64_t current_session_gen,
                                                            char *out_path,
                                                            size_t out_cap) {
    (void)reply; (void)active_picker; (void)active_presentation;
    (void)current_session_gen; (void)out_path; (void)out_cap;
    return DOCPICK_ACTION_NONE;
}
__attribute__((weak)) int docpick_mark_local_cancel(void *picker, void *presentation) {
    (void)picker; (void)presentation;
    return 1;
}
__attribute__((weak)) void docpick_cleanup_request_dir(uint64_t request_id) {
    (void)request_id;
}
__attribute__((weak)) void docpick_set_object_hooks(docpick_retain_fn retain, docpick_release_fn release) {
    (void)retain; (void)release;
}
__attribute__((weak)) void docpick_reset(void) {}
#endif

/* The picker's Files service never attached: nil extension, waiting child and
 * a nil +[DOCRemoteViewController serviceExtension]. Holds for every
 * documentPickerMode (082: export/move/folder use the same browser path). */
static int files_service_unavailable(void *picker) {
    void *browser = snap_read_id(picker, snap_sel("_childViewController"));
    if (!browser || !g_syms.object_getClassName ||
        !snap_nav_name_eq(g_syms.object_getClassName(browser), "UIDocumentBrowserViewController") ||
        snap_get(browser, "parentViewController") != picker) return 0;
    void *container = snap_read_id(browser, snap_sel("remoteViewController"));
    if (!container || !snap_nav_name_eq(g_syms.object_getClassName(container), "DOCRemoteContainerViewController"))
        return 0;
    void *extension = snap_sel("extension"), *remote = snap_sel("remoteViewController");
    if (!objc_responds(container, extension) || msg_id(container, extension) ||
        !objc_responds(container, remote) || msg_id(container, remote)) return 0;
    void *waiting = snap_read_id(container, snap_sel("waitingController"));
    if (!waiting || waiting != snap_read_id(container, snap_sel("containedViewController"))) return 0;

    /* The factory has already asked +[DOCRemoteViewController serviceExtension]
     * before publishing this container. The dispatch_once result must also be
     * nil: an available extension can still have a waiting child while connecting. */
    void *factory = g_syms.objc_getClass("DOCRemoteViewController");
    void *service = snap_sel("serviceExtension");
    return objc_responds(factory, service) && !msg_id(factory, service);
}

static int files_missing_extension_mode(void *picker, uint32_t *mode_out) {
    void *mode = snap_sel("documentPickerMode");
    if (!objc_responds(picker, mode)) return 0;
    uint64_t m = msg_u64(picker, mode);
    if (m > 1) return 0; /* import/open only */
    if (mode_out) *mode_out = (uint32_t)m;
    return files_service_unavailable(picker);
}

static int files_missing_extension(void *picker) {
    return files_missing_extension_mode(picker, NULL);
}

static char files_button_key;

static void *files_presentation(void *picker) {
    if (!snap_get(picker, "presentingViewController") || snap_get(picker, "presentedViewController") ||
        msg_bool(picker, snap_sel("isBeingDismissed"))) return NULL;
    void *presentation = snap_get(picker, "presentationController");
    return snap_get(presentation, "presentedViewController") == picker ? presentation : NULL;
}

static int files_deliver_staged_url(void *picker, const char *staged_path) {
    void *strings = g_syms.objc_getClass("NSString");
    void *nsurl_cls = g_syms.objc_getClass("NSURL");
    void *nsarray_cls = g_syms.objc_getClass("NSArray");
    if (!strings || !nsurl_cls || !nsarray_cls) return 0;

    void *path_str = ((void *(*)(void *, void *, const char *))g_syms.objc_msgSend)(
        strings, snap_sel("stringWithUTF8String:"), staged_path);
    if (!path_str) return 0;

    void *url = ((void *(*)(void *, void *, void *, uint8_t))g_syms.objc_msgSend)(
        nsurl_cls, snap_sel("fileURLWithPath:isDirectory:"), path_str, 0);
    if (!url) return 0;

    void *urls = ((void *(*)(void *, void *, void *))g_syms.objc_msgSend)(
        nsarray_cls, snap_sel("arrayWithObject:"), url);
    if (!urls) return 0;

    /* 23G90 UIKitCore: _callDelegateWithSelectedURLsAndDismiss: checks
     * _automaticallyDismissesAfterCompletion, dismisses via presentingViewController,
     * and invokes documentPicker:didPickDocumentsAtURLs: (falling back to
     * documentPicker:didPickDocumentAtURL:, or no-op when delegate == nil). */
    void *call_sel = snap_sel("_callDelegateWithSelectedURLsAndDismiss:");
    if (objc_responds(picker, call_sel)) {
        msg_void_id(picker, call_sel, urls);
        return 1;
    }

    /* Fallback when a custom picker / host double does not implement UIKit's
     * private _callDelegateWithSelectedURLsAndDismiss:. */
    void *presenting = snap_get(picker, "presentingViewController");
    void *delegate = snap_read_id(picker, snap_sel("delegate"));
    if (delegate) {
        void *sel_multi = snap_sel("documentPicker:didPickDocumentsAtURLs:");
        void *sel_single = snap_sel("documentPicker:didPickDocumentAtURL:");
        if (objc_responds(delegate, sel_multi)) {
            ((void (*)(void *, void *, void *, void *))g_syms.objc_msgSend)(
                delegate, sel_multi, picker, urls);
        } else if (objc_responds(delegate, sel_single)) {
            ((void (*)(void *, void *, void *, void *))g_syms.objc_msgSend)(
                delegate, sel_single, picker, url);
        }
    }
    if (presenting) {
        void *dismiss_sel = snap_sel("dismissViewControllerAnimated:completion:");
        if (objc_responds(presenting, dismiss_sel)) {
            ((void (*)(void *, void *, uint8_t, void *))g_syms.objc_msgSend)(
                presenting, dismiss_sel, 1, NULL);
        }
    }
    return 1;
}

static void files_drain_replies(void *picker, void *presentation, void *button) {
    isws_docpicker_reply_t reply;
    uint64_t gen = present_session_gen();
    if (gen != 0 && (picker != NULL || present_peer_supports_docpicker())) {
        (void)present_pump();
        gen = present_session_gen();
    }
    while (present_poll_docpicker_reply(&reply)) {
        char staged_path[1024];
        docpick_action_t act = docpick_handle_reply(&reply, picker, presentation, gen,
                                                    staged_path, sizeof(staged_path));
        if (act == DOCPICK_ACTION_DELIVER_URL) {
            if (button) msg_void_u8(button, snap_sel("setEnabled:"), 0);
            if (files_deliver_staged_url(picker, staged_path)) {
                snap_log_str("[files] delivered staged Inbox URL to UIDocumentPickerViewController\n");
            } else {
                docpick_cleanup_request_dir(reply.request_id);
                if (objc_responds(picker, snap_sel("_didTapCancel"))) {
                    msg_void(picker, snap_sel("_didTapCancel"));
                }
                snap_log_str("[files] URL construction failed; cleaned up and cancelled\n");
            }
        } else if (act == DOCPICK_ACTION_CANCEL) {
            if (button) msg_void_u8(button, snap_sel("setEnabled:"), 0);
            if (objc_responds(picker, snap_sel("_didTapCancel"))) {
                msg_void(picker, snap_sel("_didTapCancel"));
            }
            snap_log_str("[files] document picker reply cancelled/rejected; dismissed via _didTapCancel\n");
        }
    }
}

/* Called on ticks when no UIDocumentPickerViewController is active so any
 * previously pending session is cleared and late replies are discarded and
 * cleaned up without sending any ObjC messages. */
static void files_delivery_drain_idle(void) {
    docpick_sync_presentation(NULL, NULL, present_session_gen());
    files_drain_replies(NULL, NULL, NULL);
}

static void files_cancel(void *picker, void *cmd, void *button) {
    (void)cmd;
    void *view = snap_get(picker, "viewIfLoaded"), *presentation = files_presentation(picker);
    if (!button || !view || !presentation || snap_get_associated(presentation, &files_button_key) != button ||
        snap_get(button, "superview") != view || msg_bool(view, g_syms.sel_isHidden) ||
        !msg_bool(button, snap_sel("isEnabled")) || snap_nav_top_vc(snap_get(view, "window"), NULL) != picker ||
        !files_missing_extension(picker)) return;
    if (!docpick_mark_local_cancel(picker, presentation)) return;
    msg_void_u8(button, snap_sel("setEnabled:"), 0);
    /* UIKit owns both automatic dismissal and optional delegate delivery. */
    msg_void(picker, snap_sel("_didTapCancel"));
}

static void files_placeholder_update(void *picker, void *window) {
    static void *action;
    void *view = snap_get(picker, "viewIfLoaded");
    if (!view || snap_get(view, "window") != window || msg_bool(view, g_syms.sel_isHidden)) {
        files_delivery_drain_idle();
        return;
    }
    void *presentation = files_presentation(picker);
    if (!presentation || !snap_associations_ready()) {
        files_delivery_drain_idle();
        return;
    }

    /* A retained picker can present its same view again. Keep the tap latch on
     * THIS presentation; remove any older button the view may still own. */
    void *button = snap_get_associated(presentation, &files_button_key);
    void *installed = snap_get_associated(view, &files_button_key);
    uint32_t picker_mode = 0;
    int unavailable = files_missing_extension_mode(picker, &picker_mode);
    if (installed && (!unavailable || installed != button)) {
        msg_void(installed, snap_sel("removeFromSuperview"));
        snap_set_associated(view, &files_button_key, NULL, 1);
    }
    if (!unavailable) {
        if (button) snap_set_associated(presentation, &files_button_key, NULL, 1);
        files_delivery_drain_idle();
        return;
    }

    static int docpick_hooks_bound;
    if (!docpick_hooks_bound) {
        docpick_hooks_bound = 1;
        docpick_retain_fn ret_fn = (docpick_retain_fn)snap_function("objc_retain");
        docpick_release_fn rel_fn = (docpick_release_fn)snap_function("objc_release");
        if (ret_fn && rel_fn) docpick_set_object_hooks(ret_fn, rel_fn);
    }
    uint64_t gen = present_session_gen();
    docpick_sync_presentation(picker, presentation, gen);

    int can_bridge = present_peer_supports_docpicker();
    const char *subtitle = "Files unavailable";
    if (can_bridge) {
        uint32_t req_flags = 0u;
        if (picker_mode == ISWS_DOCPICKER_MODE_IMPORT) {
            void *multi_sel = snap_sel("allowsMultipleSelection");
            if (objc_responds(picker, multi_sel) && msg_bool(picker, multi_sel)) {
                req_flags |= ISWS_DOCPICKER_REQ_FLAG_MULTIPLE;
            }
        }
        isws_docpicker_req_t req;
        int began = docpick_begin_presentation(picker, presentation, picker_mode,
                                               req_flags, gen, &req);
        if (began == 1) {
            if (present_send_docpicker_req(&req) == 0) {
                subtitle = "Waiting for Android picker";
                snap_log_str("[files] sent Android document picker request\n");
            } else {
                snap_log_str("[files] failed to send Android document picker request; local Cancel available\n");
            }
        } else if (began == -1) {
            subtitle = "Open-in-place unavailable";
            snap_log_str("[files] open-in-place unsupported by copy-only SAF; local Cancel added\n");
        } else {
            subtitle = (picker_mode == ISWS_DOCPICKER_MODE_OPEN)
                ? "Open-in-place unavailable"
                : "Waiting for Android picker";
        }
    }

    if (!(button && button == installed)) {
        if (!button) {
            if (!objc_responds(picker, snap_sel("_didTapCancel"))) return;
            if (!action) action = snap_add_button_action(g_syms.objc_getClass("UIDocumentPickerViewController"),
                                                         "ioswine_cancelUnavailableFiles:", files_cancel);
            if (!action) return;
            button = snap_placeholder_button(picker, action, "Cancel", subtitle);
            if (!button) return;
            snap_set_associated(presentation, &files_button_key, button, 1 /* RETAIN_NONATOMIC */);
        }
        snap_attach_placeholder_button(view, button);
        snap_set_associated(view, &files_button_key, button, 1);
        snap_log_str("[files] Files container has nil extension and waiting child; local Cancel added\n");
    }

    files_drain_replies(picker, presentation, button);
}
