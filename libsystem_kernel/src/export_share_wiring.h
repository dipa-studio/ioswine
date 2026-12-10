/* Included by snapshot.c after document_picker_placeholder.h, on UIKit's main
 * queue. Wires export_share_bridge (082) into the navigation pass:
 *   - UIDocumentPickerViewController export (mode 2), move (mode 3) and
 *     folder pick (mode 1, public.folder) whose Files service never attached;
 *   - UIActivityViewController and _UIDICActivityViewController whose remote
 *     ShareSheet scene never attached.
 */
#include "export_share_bridge.h"

/* present.c checks envelopes with protocol.h's bounds; keep them equal to the
 * codec limits. */
_Static_assert(ISWS_FILE_EXPORT_OPEN_MAX_SIZE == ESB_EXPORT_OPEN_MAX_SIZE, "FILE_EXPORT_OPEN bound");
_Static_assert(ISWS_SHARE_OPEN_MAX_SIZE == ESB_SHARE_OPEN_MAX_SIZE, "SHARE_OPEN bound");
_Static_assert(ISWS_FILE_EXPORT_RESULT_SIZE == ESB_EXPORT_RESULT_SIZE, "FILE_EXPORT_RESULT size");
_Static_assert(ISWS_SHARE_RESULT_SIZE == ESB_SHARE_RESULT_SIZE, "SHARE_RESULT size");

#ifdef SNAPSHOT_HOST_TEST
/* Standalone snapshot host tests link neither present.c nor
 * export_share_bridge.c: the bridge then always reports "not ours". */
#ifndef SNAP_PRESENT_WEAK_COMMON_DEFINED
#define SNAP_PRESENT_WEAK_COMMON_DEFINED 1
__attribute__((weak)) uint64_t present_session_gen(void) { return 0; }
__attribute__((weak)) int present_pump(void) { return 0; }
#endif
#ifndef SNAP_PRESENT_WEAK_BRIDGE_DEFINED
#define SNAP_PRESENT_WEAK_BRIDGE_DEFINED 1
__attribute__((weak)) uint32_t present_peer_ready_flags(void) { return 0; }
__attribute__((weak)) int present_send_file_export_open(const uint8_t *b, size_t n) { (void)b; (void)n; return -2; }
__attribute__((weak)) int present_send_share_open(const uint8_t *b, size_t n) { (void)b; (void)n; return -2; }
__attribute__((weak)) int present_send_photo_pick_open(const uint8_t *b, size_t n) { (void)b; (void)n; return -2; }
__attribute__((weak)) int present_send_media_save(const uint8_t *b, size_t n) { (void)b; (void)n; return -2; }
__attribute__((weak)) int present_poll_file_export_result(present_bridge_result_t *o) { (void)o; return 0; }
__attribute__((weak)) int present_poll_share_result(present_bridge_result_t *o) { (void)o; return 0; }
__attribute__((weak)) int present_poll_photo_pick_result(present_bridge_result_t *o) { (void)o; return 0; }
__attribute__((weak)) int present_poll_media_save_result(present_bridge_result_t *o) { (void)o; return 0; }
#endif
__attribute__((weak)) esb_picker_kind_t esb_classify_picker(uint64_t mode, uint64_t type_count,
                                                            const char *first_type) {
    (void)mode; (void)type_count; (void)first_type;
    return ESB_PICKER_UNKNOWN;
}
__attribute__((weak)) size_t esb_encode_export_open(uint8_t *out, size_t cap, const esb_export_open_t *m) {
    (void)out; (void)cap; (void)m;
    return 0;
}
__attribute__((weak)) int esb_decode_export_result(const uint8_t *buf, size_t len, esb_export_result_t *m) {
    (void)buf; (void)len; (void)m;
    return -1;
}
__attribute__((weak)) size_t esb_encode_share_open(uint8_t *out, size_t cap, const esb_share_open_t *m) {
    (void)out; (void)cap; (void)m;
    return 0;
}
__attribute__((weak)) int esb_decode_share_result(const uint8_t *buf, size_t len, esb_share_result_t *m) {
    (void)buf; (void)len; (void)m;
    return -1;
}
__attribute__((weak)) int esb_export_tracked(void *p, void *q) { (void)p; (void)q; return 0; }
__attribute__((weak)) esb_action_t esb_export_begin(void *picker, void *presentation, esb_picker_kind_t kind,
                                                    const char *const *paths, size_t path_count,
                                                    uint32_t ready_flags, uint64_t session_gen,
                                                    esb_export_open_t *out_req) {
    (void)picker; (void)presentation; (void)kind; (void)paths; (void)path_count;
    (void)ready_flags; (void)session_gen; (void)out_req;
    return ESB_ACTION_NONE;
}
__attribute__((weak)) esb_action_t esb_export_send_failed(void *p, void *q) { (void)p; (void)q; return ESB_ACTION_NONE; }
__attribute__((weak)) esb_action_t esb_export_sync(void *p, void *q, int still, uint64_t gen) {
    (void)p; (void)q; (void)still; (void)gen;
    return ESB_ACTION_NONE;
}
__attribute__((weak)) esb_action_t esb_export_handle_result(const esb_export_result_t *r, void *p, void *q,
                                                            uint64_t gen) {
    (void)r; (void)p; (void)q; (void)gen;
    return ESB_ACTION_NONE;
}
__attribute__((weak)) int esb_share_tracked(void *p, void *q) { (void)p; (void)q; return 0; }
__attribute__((weak)) esb_action_t esb_share_begin(void *vc, void *presentation, const esb_share_input_t *inputs,
                                                   size_t input_count, uint32_t ready_flags,
                                                   uint64_t session_gen, esb_share_open_t *out_req) {
    (void)vc; (void)presentation; (void)inputs; (void)input_count;
    (void)ready_flags; (void)session_gen; (void)out_req;
    return ESB_ACTION_NONE;
}
__attribute__((weak)) esb_action_t esb_share_send_failed(void *p, void *q) { (void)p; (void)q; return ESB_ACTION_NONE; }
__attribute__((weak)) esb_action_t esb_share_sync(void *p, void *q, int still, uint64_t gen) {
    (void)p; (void)q; (void)still; (void)gen;
    return ESB_ACTION_NONE;
}
__attribute__((weak)) esb_action_t esb_share_handle_result(const esb_share_result_t *r, void *p, void *q,
                                                           uint64_t gen) {
    (void)r; (void)p; (void)q; (void)gen;
    return ESB_ACTION_NONE;
}
__attribute__((weak)) void esb_get_export_session(esb_session_t *out) { if (out) snap_memset(out, 0, sizeof(*out)); }
__attribute__((weak)) void esb_get_share_session(esb_session_t *out) { if (out) snap_memset(out, 0, sizeof(*out)); }
__attribute__((weak)) esb_reason_t esb_last_reason(void) { return ESB_REASON_NONE; }
__attribute__((weak)) const char *esb_reason_text(esb_reason_t r) { (void)r; return ""; }
__attribute__((weak)) void esb_reset(void) {}
#endif

/* A share sheet gets this many ticks for a real remote scene to attach
 * before the bridge takes over. */
#define ESB_SHARE_GRACE_TICKS 20u
/* Share items read from activityItems (the bridge cancels above ESB_MAX_ITEMS). */
#define ESB_SHARE_MAX_INPUTS  (ESB_MAX_ITEMS + 1u)

static const char *esb_utf8(void *str) {
    return str && objc_responds(str, snap_sel("UTF8String")) ? (const char *)msg_id(str, snap_sel("UTF8String")) : NULL;
}

static void esb_log(const char *what, esb_reason_t reason) {
    snap_log_str(what);
    if (reason != ESB_REASON_NONE) {
        snap_log_str(" reason=");
        snap_log_str(esb_reason_text(reason));
    }
    snap_log_str("\n");
}

static void esb_dismiss_presented(void *vc) {
    void *presenting = snap_read_id(vc, snap_sel("presentingViewController"));
    void *dismiss = snap_sel("dismissViewControllerAnimated:completion:");
    if (presenting && objc_responds(presenting, dismiss)) {
        ((void (*)(void *, void *, uint8_t, void *))g_syms.objc_msgSend)(presenting, dismiss, 0, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Export / move / folder pickers                                      */
/* ------------------------------------------------------------------ */

/* documentTypes has no public getter. Read the _documentTypes ivar
 * (class-dump of 23G90 UIKitCore) through the runtime instead of KVC, which
 * would raise for a missing key. */
static void *esb_document_types(void *picker) {
    static void *(*ivar_named)(void *, const char *);
    static void *(*ivar_value)(void *, void *);
    if (!ivar_named) ivar_named = (void *(*)(void *, const char *))lsk_sign_fn(snap_dlsym("class_getInstanceVariable"));
    if (!ivar_value) ivar_value = (void *(*)(void *, void *))lsk_sign_fn(snap_dlsym("object_getIvar"));
    void *cls = g_syms.objc_getClass ? g_syms.objc_getClass("UIDocumentPickerViewController") : NULL;
    void *ivar = cls && ivar_named ? ivar_named(cls, "_documentTypes") : NULL;
    return ivar && ivar_value ? ivar_value(picker, ivar) : NULL;
}

/* Mirrors -[UIDocumentPickerViewController _commonInitWithDocumentTypes:]. */
static esb_picker_kind_t esb_picker_kind(void *picker) {
    void *mode_sel = snap_sel("documentPickerMode");
    if (!objc_responds(picker, mode_sel)) return ESB_PICKER_UNKNOWN;
    uint64_t mode = msg_u64(picker, mode_sel);
    if (mode < ESB_UIKIT_MODE_OPEN) return ESB_PICKER_IMPORT;
    uint64_t count = 0;
    const char *first = NULL;
    if (mode == ESB_UIKIT_MODE_OPEN) {
        void *types = esb_document_types(picker);
        if (types && objc_responds(types, g_syms.sel_count)) count = msg_u64(types, g_syms.sel_count);
        if (count == 1) first = esb_utf8(snap_read_id(types, snap_sel("firstObject")));
    }
    return esb_classify_picker(mode, count, first);
}

static void esb_export_perform(void *picker, void *presentation, esb_action_t act, const esb_export_open_t *req);

static void esb_export_send(void *picker, void *presentation, const esb_export_open_t *req) {
    static uint8_t body[ESB_EXPORT_OPEN_MAX_SIZE];
    size_t n = esb_encode_export_open(body, sizeof(body), req);
    if (n != 0 && present_send_file_export_open(body, n) == 0) {
        snap_log_str("[files] sent Android export request\n");
        return;
    }
    esb_export_perform(picker, presentation, esb_export_send_failed(picker, presentation), NULL);
}

static void esb_export_perform(void *picker, void *presentation, esb_action_t act, const esb_export_open_t *req) {
    switch (act) {
    case ESB_ACTION_SEND:
        if (req) esb_export_send(picker, presentation, req);
        break;
    case ESB_ACTION_DELIVER: {
        void *call = snap_sel("_callDelegateWithSelectedURLsAndDismiss:");
        void *urls = snap_read_id(picker, snap_sel("uploadURLs"));
        if (urls && objc_responds(picker, call)) {
            msg_void_id(picker, call, urls);
            esb_log("[files] export delivered by Android", ESB_REASON_NONE);
            break;
        }
        esb_log("[files] export delivered but picker cannot report it; cancelling", ESB_REASON_NONE);
    }
        /* fall through */
    case ESB_ACTION_CANCEL:
        if (objc_responds(picker, snap_sel("_didTapCancel"))) msg_void(picker, snap_sel("_didTapCancel"));
        else esb_dismiss_presented(picker);
        esb_log("[files] export picker cancelled", esb_last_reason());
        break;
    case ESB_ACTION_FORCE_DISMISS:
        esb_dismiss_presented(picker);
        snap_log_str("[files] export picker still presented after callback; dismissed\n");
        break;
    default:
        break;
    }
}

static void esb_export_drain(void *picker, void *presentation) {
    present_bridge_result_t raw;
    uint64_t gen = present_session_gen();
    if (gen != 0 && picker) {
        (void)present_pump();
        gen = present_session_gen();
    }
    while (present_poll_file_export_result(&raw)) {
        esb_export_result_t r;
        if (raw.session_gen != gen || esb_decode_export_result(raw.body, raw.len, &r) != 0) continue;
        esb_export_perform(picker, presentation, esb_export_handle_result(&r, picker, presentation, gen), NULL);
    }
}

/* No export picker on top: end the session and drop late results. */
static void esb_export_drain_idle(void) {
    (void)esb_export_sync(NULL, NULL, 0, present_session_gen());
    esb_export_drain(NULL, NULL);
}

/* Returns 1 when picker is an export/move/folder picker (this bridge owns it),
 * 0 when files_placeholder_update should handle it. */
static int esb_export_update(void *picker, void *window) {
    esb_picker_kind_t kind = esb_picker_kind(picker);
    if (kind != ESB_PICKER_EXPORT && kind != ESB_PICKER_MOVE && kind != ESB_PICKER_FOLDER) {
        esb_export_drain_idle();
        return 0;
    }
    uint64_t gen = present_session_gen();
    esb_session_t s;
    esb_get_export_session(&s);
    void *view = snap_get(picker, "viewIfLoaded");
    void *presentation = files_presentation(picker);
    int visible = view && snap_get(view, "window") == window && !msg_bool(view, g_syms.sel_isHidden);

    /* The same retained picker can be presented again: a new presentation
     * starts a new session. */
    if (s.active && s.vc == picker && (!presentation || presentation == s.presentation)) {
        esb_export_perform(picker, s.presentation,
                           esb_export_sync(picker, s.presentation, presentation == s.presentation, gen), NULL);
        esb_export_drain(picker, s.presentation);
        return 1;
    }
    if (!visible || !presentation || !files_service_unavailable(picker)) {
        esb_export_drain_idle();
        return 1;
    }

    static esb_export_open_t req;
    const char *paths[ESB_MAX_ITEMS + 1];
    size_t n = 0;
    if (kind != ESB_PICKER_FOLDER) {
        void *urls = snap_read_id(picker, snap_sel("uploadURLs"));
        uint64_t count = urls && objc_responds(urls, g_syms.sel_count) ? msg_u64(urls, g_syms.sel_count) : 0;
        if (count > ESB_MAX_ITEMS) count = ESB_MAX_ITEMS + 1; /* the bridge refuses the request */
        for (uint64_t i = 0; i < count; i++) {
            void *url = msg_id_u64(urls, g_syms.sel_objectAtIndex, i);
            const char *path = esb_utf8(snap_read_id(url, snap_sel("path")));
            paths[n++] = path ? path : "";
        }
    }
    esb_action_t act = esb_export_begin(picker, presentation, kind, paths, n, present_peer_ready_flags(), gen, &req);
    snap_log_str(kind == ESB_PICKER_FOLDER ? "[files] folder picker without Files service\n"
                                           : "[files] export picker without Files service\n");
    esb_export_perform(picker, presentation, act, &req);
    esb_export_drain(picker, presentation);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Share sheets                                                        */
/* ------------------------------------------------------------------ */

static void *g_esb_avc_cls;
static uint64_t g_esb_avc_lookup_frame;
static void *g_esb_share_seen_vc;
static void *g_esb_share_seen_presentation;
static uint64_t g_esb_share_seen_frame;

static void esb_share_report(void *vc, uint8_t success) {
    void *sel = snap_sel("mainPresenter:didCompleteActivity:withSuccess:returnedItems:error:");
    if (objc_responds(vc, sel)) {
        ((void (*)(void *, void *, void *, void *, uint8_t, void *, void *))g_syms.objc_msgSend)(
            vc, sel, NULL, NULL, success, NULL, NULL);
    }
}

static void esb_share_cancel(void *vc) {
    if (objc_responds(vc, snap_sel("_cancel"))) msg_void(vc, snap_sel("_cancel"));
    else esb_dismiss_presented(vc);
}

static void esb_share_perform(void *vc, void *presentation, esb_action_t act, const esb_share_open_t *req) {
    switch (act) {
    case ESB_ACTION_SEND: {
        static uint8_t body[ESB_SHARE_OPEN_MAX_SIZE];
        size_t n = req ? esb_encode_share_open(body, sizeof(body), req) : 0;
        if (n != 0 && present_send_share_open(body, n) == 0) {
            snap_log_str("[share] sent Android share request\n");
            break;
        }
        esb_share_perform(vc, presentation, esb_share_send_failed(vc, presentation), NULL);
        break;
    }
    case ESB_ACTION_COMPLETE:
        /* 23G90 ShareSheet: reports (nil, YES, nil, nil) once and clears the
         * handlers; the report from _cancel then finds no handler. */
        esb_share_report(vc, 1);
        esb_share_cancel(vc);
        esb_log("[share] completed by Android", ESB_REASON_NONE);
        break;
    case ESB_ACTION_CANCEL:
        esb_share_cancel(vc);
        esb_log("[share] share sheet cancelled", esb_last_reason());
        break;
    case ESB_ACTION_FORCE_DISMISS:
        esb_share_report(vc, 0);
        esb_dismiss_presented(vc);
        snap_log_str("[share] share sheet still presented after callback; dismissed\n");
        break;
    default:
        break;
    }
}

static void esb_share_drain(void *vc, void *presentation) {
    present_bridge_result_t raw;
    uint64_t gen = present_session_gen();
    if (gen != 0 && vc) {
        (void)present_pump();
        gen = present_session_gen();
    }
    while (present_poll_share_result(&raw)) {
        esb_share_result_t r;
        if (raw.session_gen != gen || esb_decode_share_result(raw.body, raw.len, &r) != 0) continue;
        esb_share_perform(vc, presentation, esb_share_handle_result(&r, vc, presentation, gen), NULL);
    }
}

static void esb_share_drain_idle(void) {
    g_esb_share_seen_vc = NULL;
    g_esb_share_seen_presentation = NULL;
    (void)esb_share_sync(NULL, NULL, 0, present_session_gen());
    esb_share_drain(NULL, NULL);
}

/* Classify one activity item (or what an item source returns for it). */
static void esb_share_classify(void *vc, void *item, esb_share_input_t *in, int ask_source) {
    in->type = ESB_IN_OTHER;
    in->s = NULL;
    in->len = 0;
    if (!item) return;
    void *str_cls = g_syms.objc_getClass("NSString"), *attr_cls = g_syms.objc_getClass("NSAttributedString");
    void *url_cls = g_syms.objc_getClass("NSURL");
    if (snap_is_kind_of(item, attr_cls)) item = snap_read_id(item, snap_sel("string"));
    if (snap_is_kind_of(item, str_cls)) {
        const char *s = esb_utf8(item);
        void *bytes_sel = snap_sel("lengthOfBytesUsingEncoding:");
        if (!s || !objc_responds(item, bytes_sel)) return;
        in->type = ESB_IN_TEXT;
        in->s = s;
        in->len = snap_strlen(s);
        /* An embedded NUL would silently shorten the text: refuse it. */
        uint64_t bytes = ((uint64_t (*)(void *, void *, uint64_t))g_syms.objc_msgSend)(item, bytes_sel, 4 /* UTF-8 */);
        if ((uint64_t)in->len != bytes) in->s = NULL;
        return;
    }
    if (snap_is_kind_of(item, url_cls)) {
        const char *s = esb_utf8(snap_read_id(item, snap_sel("absoluteString")));
        in->type = ESB_IN_URL;
        in->s = s;
        in->len = s ? snap_strlen(s) : 0;
        return;
    }
    void *source_sel = snap_sel("activityViewController:itemForActivityType:");
    if (ask_source && objc_responds(item, source_sel)) {
        void *value = ((void *(*)(void *, void *, void *, void *))g_syms.objc_msgSend)(item, source_sel, vc, NULL);
        esb_share_classify(vc, value, in, 0);
    }
}

static size_t esb_share_inputs(void *vc, esb_share_input_t *inputs) {
    size_t n = 0;
    void *dic = snap_sel("documentInteractionActivityDelegate");
    if (objc_responds(vc, dic)) {
        void *url = snap_read_id(msg_id(vc, dic), snap_sel("URL"));
        if (url) esb_share_classify(vc, url, &inputs[n++], 0);
        return n;
    }
    void *items = snap_read_id(vc, snap_sel("activityItems"));
    uint64_t count = items && objc_responds(items, g_syms.sel_count) ? msg_u64(items, g_syms.sel_count) : 0;
    for (uint64_t i = 0; i < count && n < ESB_SHARE_MAX_INPUTS; i++) {
        esb_share_classify(vc, msg_id_u64(items, g_syms.sel_objectAtIndex, i), &inputs[n], 1);
        if (inputs[n].type != ESB_IN_OTHER) n++;
    }
    return n;
}

/* Returns 1 when vc is a share sheet (this bridge owns it), else 0. */
static int esb_share_update(void *vc, void *window) {
    if (!g_esb_avc_cls && g_syms.objc_getClass &&
        (g_esb_avc_lookup_frame == 0 || g_frame_no - g_esb_avc_lookup_frame >= 60)) {
        g_esb_avc_lookup_frame = g_frame_no ? g_frame_no : 1;
        g_esb_avc_cls = g_syms.objc_getClass("UIActivityViewController");
    }
    if (!vc || !snap_is_kind_of(vc, g_esb_avc_cls)) {
        esb_share_drain_idle();
        return 0;
    }
    uint64_t gen = present_session_gen();
    esb_session_t s;
    esb_get_share_session(&s);
    void *presentation = files_presentation(vc);
    if (s.active && s.vc == vc && (!presentation || presentation == s.presentation)) {
        esb_share_perform(vc, s.presentation,
                          esb_share_sync(vc, s.presentation, presentation == s.presentation, gen), NULL);
        esb_share_drain(vc, s.presentation);
        return 1;
    }
    void *view = snap_get(vc, "viewIfLoaded");
    void *remote = snap_sel("_remoteSheet");
    if (!presentation || !view || snap_get(view, "window") != window ||
        (objc_responds(vc, remote) && msg_id(vc, remote))) {
        esb_share_drain_idle();
        return 1;
    }
    if (vc != g_esb_share_seen_vc || presentation != g_esb_share_seen_presentation) {
        g_esb_share_seen_vc = vc;
        g_esb_share_seen_presentation = presentation;
        g_esb_share_seen_frame = g_frame_no;
    }
    if (g_frame_no - g_esb_share_seen_frame < ESB_SHARE_GRACE_TICKS) return 1;

    static esb_share_open_t req;
    esb_share_input_t inputs[ESB_SHARE_MAX_INPUTS];
    size_t n = esb_share_inputs(vc, inputs);
    snap_log_str("[share] share sheet without remote scene\n");
    esb_share_perform(vc, presentation,
                      esb_share_begin(vc, presentation, inputs, n, present_peer_ready_flags(), gen, &req), &req);
    esb_share_drain(vc, presentation);
    return 1;
}
