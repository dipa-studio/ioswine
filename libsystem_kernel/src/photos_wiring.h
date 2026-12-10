/* Included by snapshot.c after export_share_wiring.h, on UIKit's main queue.
 * Wires photos_bridge (082) into the guest: bind, READY/epoch tick, result
 * delivery, early ObjC adapters for PHPickerViewController /
 * UIImagePickerController / PhotoKit, the two UIKit save C entries, and the
 * once-per-presentation pick. */
#include "photos_bridge.h"

_Static_assert(ISWS_MEDIA_SAVE_MAX_SIZE == PHOTO_MAX_WIRE, "MEDIA_SAVE bound");
_Static_assert(ISWS_PHOTO_PICK_RESULT_MAX_SIZE == 16u + PHOTO_MAX_ITEMS * (6u + PHOTO_MAX_LEAF), "PHOTO_PICK_RESULT bound");

#ifdef SNAPSHOT_HOST_TEST
/* Standalone snapshot host tests link neither photos_bridge.c nor the
 * container; the photos runtime stays unbound there. */
static void photos_update(void *base_win) { (void)base_win; }
static void photos_reset(void) {}
#else
#include "container.h"

static int g_photos_bound;
static uint64_t g_photos_next_bind;
static uint64_t g_photos_next_install;
static unsigned g_photos_hooks;
static void *g_photos_picker;
static void *g_photos_presentation;

enum {
    PHOTOS_HOOK_SOURCE_AVAILABLE = 1u << 0,
    PHOTOS_HOOK_MEDIA_TYPES      = 1u << 1,
    PHOTOS_HOOK_LEGACY_SETUP     = 1u << 2,
    PHOTOS_HOOK_PICKER_SETUP     = 1u << 3,
    PHOTOS_HOOK_AUTHORIZATION    = 1u << 4,
    PHOTOS_HOOK_PERFORM_CHANGES  = 1u << 5,
    PHOTOS_HOOK_CREATE_IMAGE     = 1u << 6,
    PHOTOS_HOOK_CREATE_IMAGE_URL = 1u << 7,
    PHOTOS_HOOK_CREATE_VIDEO_URL = 1u << 8,
    PHOTOS_HOOK_SAVE_IMAGE       = 1u << 9,
    PHOTOS_HOOK_SAVE_VIDEO       = 1u << 10,
    PHOTOS_HOOK_AUTH_STATUS      = 1u << 11,
    PHOTOS_HOOK_AUTH_STATUS_LVL  = 1u << 12,
    PHOTOS_HOOK_LEGACY_AUTH      = 1u << 13,
    PHOTOS_HOOK_CHANGES_WAIT     = 1u << 14,
    PHOTOS_HOOK_CR_IMAGE         = 1u << 15,
    PHOTOS_HOOK_CR_IMAGE_URL     = 1u << 16,
    PHOTOS_HOOK_CR_VIDEO_URL     = 1u << 17,
    PHOTOS_HOOK_CR_EMPTY         = 1u << 18,
    PHOTOS_HOOK_ASSET_CHANGE     = 1u << 19,
    PHOTOS_HOOK_ASSET_DELETE     = 1u << 20,
    PHOTOS_HOOK_ALBUM_CREATE     = 1u << 21,
    PHOTOS_HOOK_ALBUM_CHANGE     = 1u << 22,
    PHOTOS_HOOK_ALBUM_CHANGE2    = 1u << 23,
    PHOTOS_HOOK_ALBUM_DELETE     = 1u << 24,
    PHOTOS_HOOK_FOLDER_CREATE    = 1u << 25,
    PHOTOS_HOOK_FOLDER_CHANGE    = 1u << 26,
    PHOTOS_HOOK_FOLDER_CHANGE2   = 1u << 27,
    PHOTOS_HOOK_FOLDER_DELETE    = 1u << 28,
    PHOTOS_HOOK_ALL              = (1u << 29) - 1u
};

static void photos_reset(void) {
    g_photos_picker = NULL;
    g_photos_presentation = NULL;
}

static int snap_photos_send(uint16_t type, const uint8_t *body, size_t len) {
    if (type == ISWS_MSG_PHOTO_PICK_OPEN) return present_send_photo_pick_open(body, len);
    if (type == ISWS_MSG_MEDIA_SAVE) return present_send_media_save(body, len);
    return -1;
}

/* ---- main-queue marshalling for adapters called off the main thread ---- */

enum { PHOTOS_CALL_IMAGE, PHOTOS_CALL_VIDEO, PHOTOS_CALL_AUTH, PHOTOS_CALL_CHANGES };
typedef struct {
    int op;
    long level;
    void *a, *b, *c, *d;
} photos_call_t;

static int photos_on_main(void) {
    return sys0(SYS_gettid) == sys0(SYS_getpid);
}

static void photos_release(void *obj) {
    if (obj) msg_void(obj, snap_sel("release"));
}

static void photos_run_call(void *ctx) {
    photos_call_t *c = ctx;
    void (*release_mem)(void *) = (void (*)(void *))snap_function("free");
    switch (c->op) {
    case PHOTOS_CALL_IMAGE: photos_write_image(c->a, c->b, c->c, c->d); break;
    case PHOTOS_CALL_VIDEO: photos_save_video(c->a, c->b, c->c, c->d); break;
    case PHOTOS_CALL_AUTH: photos_request_authorization(c->level, c->a); break;
    default: photos_perform_changes(c->a, c->b); break;
    }
    photos_release(c->a);
    photos_release(c->b);
    if (release_mem) release_mem(c);
}

/* Returns 1 when the call was queued to the main queue (objects retained,
 * blocks copied), 0 when the caller must run it inline. */
static int photos_marshal(const photos_call_t *call) {
    void *(*alloc_mem)(size_t) = (void *(*)(size_t))snap_function("malloc");
    void (*async)(void *, void *, void (*)(void *)) =
        (void (*)(void *, void *, void (*)(void *)))snap_function("dispatch_async_f");
    if (photos_on_main() || !alloc_mem || !async || ensure_dispatch_syms() != 0) return 0;
    photos_call_t *c = alloc_mem(sizeof(*c));
    if (!c) return 0;
    *c = *call;
    int blocks = c->op == PHOTOS_CALL_AUTH || c->op == PHOTOS_CALL_CHANGES;
    if (c->a) c->a = msg_id(c->a, snap_sel(blocks ? "copy" : "retain"));
    if (c->b) c->b = msg_id(c->b, snap_sel(blocks ? "copy" : "retain"));
    async(g_syms.dispatch_main_q, c, photos_run_call);
    return 1;
}

/* ---- adapters ---- */

typedef uint8_t (*photos_available_fn)(void *, void *, long);
typedef void *(*photos_media_types_fn)(void *, void *, long);
typedef void (*photos_setup_fn)(void *, void *, void *);
static photos_available_fn g_photos_orig_available;
static photos_media_types_fn g_photos_orig_media_types;
static photos_setup_fn g_photos_orig_legacy_setup;
static photos_setup_fn g_photos_orig_picker_setup;

/* Gallery sources are served by the Android Photo Picker; the camera keeps
 * UIKit's own answer. */
static uint8_t photos_available_hook(void *cls, void *cmd, long source) {
    if (photos_gallery_source(source)) return 1;
    return g_photos_orig_available ? g_photos_orig_available(cls, cmd, source) : 0;
}

static void *photos_media_types_hook(void *cls, void *cmd, long source) {
    void *types = g_photos_orig_media_types ? g_photos_orig_media_types(cls, cmd, source) : NULL;
    if (!photos_gallery_source(source) || (types && msg_u64(types, g_syms.sel_count) != 0)) return types;
    void *(*string)(void *, void *, const char *) = (void *(*)(void *, void *, const char *))g_syms.objc_msgSend;
    void *strings = g_syms.objc_getClass("NSString"), *utf8 = snap_sel("stringWithUTF8String:");
    void *items[2] = { string(strings, utf8, "public.image"), string(strings, utf8, "public.movie") };
    if (!items[0] || !items[1]) return types;
    return ((void *(*)(void *, void *, void **, uint64_t))g_syms.objc_msgSend)(
        g_syms.objc_getClass("NSArray"), snap_sel("arrayWithObjects:count:"), items, 2);
}

static void photos_legacy_setup_hook(void *self, void *cmd, void *completion) {
    if (photos_suppress_remote_setup(self, completion)) return;
    if (g_photos_orig_legacy_setup) g_photos_orig_legacy_setup(self, cmd, completion);
}

static void photos_picker_setup_hook(void *self, void *cmd, void *completion) {
    if (photos_suppress_remote_setup(self, completion)) return;
    if (g_photos_orig_picker_setup) g_photos_orig_picker_setup(self, cmd, completion);
}

static void photos_authorization_hook(void *self, void *cmd, long level, void *handler) {
    photos_call_t call = { .op = PHOTOS_CALL_AUTH, .level = level, .a = handler };
    (void)self; (void)cmd;
    if (!photos_marshal(&call)) photos_request_authorization(level, handler);
}

/* +authorizationStatus(ForAccessLevel:) would otherwise ask the missing
 * com.apple.tccd; answer with the value the request handler reports. */
long photos_authorization_status(long access_level);
static long photos_auth_status_hook(void *cls, void *cmd) {
    (void)cls; (void)cmd;
    return photos_authorization_status(2);
}

static long photos_auth_status_level_hook(void *cls, void *cmd, long level) {
    (void)cls; (void)cmd;
    return photos_authorization_status(level);
}

static void photos_legacy_auth_hook(void *self, void *cmd, void *handler) {
    photos_authorization_hook(self, cmd, 2, handler);
}

/* -performChangesAndWait:error: is meant for a background thread: run the
 * transaction on the main queue (where the bridge state lives) and wait. */
typedef struct {
    void *changes, **error;
    int ok;
} photos_wait_t;

static void photos_run_wait(void *ctx) {
    photos_wait_t *w = ctx;
    w->ok = photos_perform_changes_and_wait(w->changes, w->error);
}

static uint8_t photos_changes_wait_hook(void *self, void *cmd, void *changes, void **error) {
    photos_wait_t w = { .changes = changes, .error = error };
    void (*sync)(void *, void *, void (*)(void *)) =
        (void (*)(void *, void *, void (*)(void *)))snap_function("dispatch_sync_f");
    (void)self; (void)cmd;
    if (photos_on_main() || !sync || ensure_dispatch_syms() != 0) photos_run_wait(&w);
    else sync(g_syms.dispatch_main_q, &w, photos_run_wait);
    return (uint8_t)w.ok;
}

static void photos_changes_hook(void *self, void *cmd, void *changes, void *completion) {
    photos_call_t call = { .op = PHOTOS_CALL_CHANGES, .a = changes, .b = completion };
    (void)self; (void)cmd;
    if (!photos_marshal(&call)) photos_perform_changes(changes, completion);
}

/* Same ABI as PhotoLibrary's PLSaveImageToCameraRoll / PLSaveVideoToCameraRoll. */
static void photos_save_image_entry(void *image, void *target, void *selector, void *context) {
    photos_call_t call = { .op = PHOTOS_CALL_IMAGE, .a = image, .b = target, .c = selector, .d = context };
    if (!photos_marshal(&call)) photos_write_image(image, target, selector, context);
}

static void photos_save_video_entry(void *path, void *target, void *selector, void *context) {
    photos_call_t call = { .op = PHOTOS_CALL_VIDEO, .a = path, .b = target, .c = selector, .d = context };
    if (!photos_marshal(&call)) photos_save_video(path, target, selector, context);
}

/* ---- installation ---- */

static void *photos_set_method(const char *cls_name, int class_method, const char *sel_name, void *imp,
                               int *ok) {
    void *(*get_instance)(void *, void *) = (void *(*)(void *, void *))snap_function("class_getInstanceMethod");
    void *(*get_class)(void *, void *) = (void *(*)(void *, void *))snap_function("class_getClassMethod");
    void *(*set_imp)(void *, void *) = (void *(*)(void *, void *))snap_function("method_setImplementation");
    void *cls = g_syms.objc_getClass(cls_name);
    *ok = 0;
    if (!cls || !imp || !get_instance || !get_class || !set_imp) return NULL;
    void *m = class_method ? get_class(cls, snap_sel(sel_name)) : get_instance(cls, snap_sel(sel_name));
    if (!m) return NULL;
    *ok = 1;
    return set_imp(m, imp);
}

static void photos_hook(unsigned bit, const char *cls_name, int class_method, const char *sel_name,
                        void *imp, void **orig) {
    int ok;
    if (g_photos_hooks & bit) return;
    void *old = photos_set_method(cls_name, class_method, sel_name, imp, &ok);
    if (!ok) return;
    if (orig) *orig = old;
    g_photos_hooks |= bit;
    snap_log_str("[photos] hooked ");
    snap_log_str(cls_name);
    snap_log_str(class_method ? " +" : " -");
    snap_log_str(sel_name);
    snap_log_str("\n");
}

static uint64_t photos_strip(void *p) {
    uint64_t v = (uint64_t)p;
#if defined(__aarch64__)
    __asm__ volatile("xpaci %0" : "+r"(v));
#endif
    return v;
}

/* 23G90 UIKitCore: UIImageWriteToSavedPhotosAlbum and
 * UISaveVideoAtPathToSavedPhotosAlbum cache the soft-linked PhotoLibrary
 * entry in a static pointer and call it with blraaz once it is non-NULL:
 *   adrp xN, page ; ldr x8, [xN, #off] ; ... str x0, [xN, #off] ; ... blraaz x8
 * Decode that pattern from the live code (no hard-coded address) and return
 * the slot, or NULL when the function does not have exactly this shape. */
static void **photos_softlink_slot(const char *fn) {
    uint64_t pc = photos_strip(snap_dlsym(fn));
    if (!pc) return NULL;
    const uint32_t *code = (const uint32_t *)pc;
    for (unsigned i = 0; i < 24; i++) {
        uint32_t adrp = code[i], ldr = code[i + 1];
        if ((adrp & 0x9f000000u) != 0x90000000u) continue;
        uint32_t rn = adrp & 31u;
        if ((ldr & 0xffc0001fu) != 0xf9400008u || ((ldr >> 5) & 31u) != rn) return NULL;
        uint64_t imm21 = ((uint64_t)((adrp >> 5) & 0x7ffffu) << 2) | ((adrp >> 29) & 3u);
        int64_t page_delta = ((int64_t)(imm21 << 43)) >> 31; /* sign-extend, << 12 */
        uint64_t page = ((pc + 4u * i) & ~0xfffULL) + (uint64_t)page_delta;
        uint32_t imm12 = (ldr >> 10) & 0xfffu;
        uint32_t store = 0xf9000000u | (imm12 << 10) | (rn << 5); /* str x0, [xN, #off] */
        int stores = 0, calls = 0;
        for (unsigned j = i + 2; j < i + 26; j++) {
            if (code[j] == store) stores = 1;
            if (code[j] == 0xd63f091fu) calls = 1; /* blraaz x8 */
        }
        return stores && calls ? (void **)(page + imm12 * 8u) : NULL;
    }
    return NULL;
}

/* Store through the kernel so an unexpectedly read-only slot gives EFAULT
 * instead of a fault in the guest. */
static int photos_store_pointer(void **slot, void *value) {
    int fds[2];
    long ok;
    if (sys2(SYS_pipe2, (long)fds, 02000000 /* O_CLOEXEC */) != 0) return 0;
    ok = sys3(SYS_write, fds[1], (long)&value, sizeof(value)) == (long)sizeof(value) &&
         sys3(SYS_read, fds[0], (long)slot, sizeof(value)) == (long)sizeof(value);
    sys1(SYS_close, fds[0]);
    sys1(SYS_close, fds[1]);
    return (int)ok;
}

static void photos_hook_softlink(unsigned bit, const char *fn, void *entry) {
    if (g_photos_hooks & bit) return;
    void **slot = photos_softlink_slot(fn);
    if (!slot || !photos_store_pointer(slot, entry)) return;
    g_photos_hooks |= bit;
    snap_log_str("[photos] routed ");
    snap_log_str(fn);
    snap_log_str(" to the photos bridge\n");
}

static void photos_install_hooks(void) {
    photos_hook(PHOTOS_HOOK_SOURCE_AVAILABLE, "UIImagePickerController", 1, "isSourceTypeAvailable:",
                (void *)photos_available_hook, (void **)&g_photos_orig_available);
    photos_hook(PHOTOS_HOOK_MEDIA_TYPES, "UIImagePickerController", 1, "availableMediaTypesForSourceType:",
                (void *)photos_media_types_hook, (void **)&g_photos_orig_media_types);
    photos_hook(PHOTOS_HOOK_LEGACY_SETUP, "UIImagePickerController", 0,
                "_setupControllersForCurrentSourceTypeWithCompletion:",
                (void *)photos_legacy_setup_hook, (void **)&g_photos_orig_legacy_setup);
    photos_hook(PHOTOS_HOOK_PICKER_SETUP, "PHPickerViewController", 0, "_setup:",
                (void *)photos_picker_setup_hook, (void **)&g_photos_orig_picker_setup);
    photos_hook(PHOTOS_HOOK_AUTHORIZATION, "PHPhotoLibrary", 1, "requestAuthorizationForAccessLevel:handler:",
                (void *)photos_authorization_hook, NULL);
    photos_hook(PHOTOS_HOOK_AUTH_STATUS, "PHPhotoLibrary", 1, "authorizationStatus",
                (void *)photos_auth_status_hook, NULL);
    photos_hook(PHOTOS_HOOK_AUTH_STATUS_LVL, "PHPhotoLibrary", 1, "authorizationStatusForAccessLevel:",
                (void *)photos_auth_status_level_hook, NULL);
    photos_hook(PHOTOS_HOOK_LEGACY_AUTH, "PHPhotoLibrary", 1, "requestAuthorization:",
                (void *)photos_legacy_auth_hook, NULL);
    photos_hook(PHOTOS_HOOK_PERFORM_CHANGES, "PHPhotoLibrary", 0, "performChanges:completionHandler:",
                (void *)photos_changes_hook, NULL);
    photos_hook(PHOTOS_HOOK_CREATE_IMAGE, "PHAssetChangeRequest", 1, "creationRequestForAssetFromImage:",
                (void *)photos_save_hook("PHAssetChangeRequest", 1, "creationRequestForAssetFromImage:"), NULL);
    photos_hook(PHOTOS_HOOK_CREATE_IMAGE_URL, "PHAssetChangeRequest", 1, "creationRequestForAssetFromImageAtFileURL:",
                (void *)photos_save_hook("PHAssetChangeRequest", 1, "creationRequestForAssetFromImageAtFileURL:"),
                NULL);
    photos_hook(PHOTOS_HOOK_CREATE_VIDEO_URL, "PHAssetChangeRequest", 1, "creationRequestForAssetFromVideoAtFileURL:",
                (void *)photos_save_hook("PHAssetChangeRequest", 1, "creationRequestForAssetFromVideoAtFileURL:"),
                NULL);
    photos_hook(PHOTOS_HOOK_CHANGES_WAIT, "PHPhotoLibrary", 0, "performChangesAndWait:error:",
                (void *)photos_changes_wait_hook, NULL);
    /* PHAssetCreationRequest overrides the factories and owns the resource
     * API; PHAsset(Collection)ChangeRequest albums, edits and deletes get an
     * inert request inside a change block (photos_bridge.c). */
    static const struct { unsigned bit; const char *cls, *sel; } more[] = {
        { PHOTOS_HOOK_CR_IMAGE, "PHAssetCreationRequest", "creationRequestForAssetFromImage:" },
        { PHOTOS_HOOK_CR_IMAGE_URL, "PHAssetCreationRequest", "creationRequestForAssetFromImageAtFileURL:" },
        { PHOTOS_HOOK_CR_VIDEO_URL, "PHAssetCreationRequest", "creationRequestForAssetFromVideoAtFileURL:" },
        { PHOTOS_HOOK_CR_EMPTY, "PHAssetCreationRequest", "creationRequestForAsset" },
        { PHOTOS_HOOK_ASSET_CHANGE, "PHAssetChangeRequest", "changeRequestForAsset:" },
        { PHOTOS_HOOK_ASSET_DELETE, "PHAssetChangeRequest", "deleteAssets:" },
        { PHOTOS_HOOK_ALBUM_CREATE, "PHAssetCollectionChangeRequest", "creationRequestForAssetCollectionWithTitle:" },
        { PHOTOS_HOOK_ALBUM_CHANGE, "PHAssetCollectionChangeRequest", "changeRequestForAssetCollection:" },
        { PHOTOS_HOOK_ALBUM_CHANGE2, "PHAssetCollectionChangeRequest", "changeRequestForAssetCollection:assets:" },
        { PHOTOS_HOOK_ALBUM_DELETE, "PHAssetCollectionChangeRequest", "deleteAssetCollections:" },
        { PHOTOS_HOOK_FOLDER_CREATE, "PHCollectionListChangeRequest", "creationRequestForCollectionListWithTitle:" },
        { PHOTOS_HOOK_FOLDER_CHANGE, "PHCollectionListChangeRequest", "changeRequestForCollectionList:" },
        { PHOTOS_HOOK_FOLDER_CHANGE2, "PHCollectionListChangeRequest", "changeRequestForCollectionList:childCollections:" },
        { PHOTOS_HOOK_FOLDER_DELETE, "PHCollectionListChangeRequest", "deleteCollectionLists:" },
    };
    for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++)
        photos_hook(more[i].bit, more[i].cls, 1, more[i].sel,
                    (void *)photos_save_hook(more[i].cls, 1, more[i].sel), NULL);
    photos_hook_softlink(PHOTOS_HOOK_SAVE_IMAGE, "UIImageWriteToSavedPhotosAlbum", (void *)photos_save_image_entry);
    photos_hook_softlink(PHOTOS_HOOK_SAVE_VIDEO, "UISaveVideoAtPathToSavedPhotosAlbum",
                         (void *)photos_save_video_entry);
}

/* ---- per tick ---- */

/* The last controller reached through presentedViewController on the walk
 * snap_nav_top_vc does (UIImagePickerController is itself a navigation
 * controller, so the plain top would be its child). */
static void *photos_presented_vc(void *base_win) {
    void *vc = snap_read_id(base_win, g_syms.sel_rootViewController), *presented = NULL;
    for (int steps = 0; steps < 8 && vc; steps++) {
        void *next = snap_read_id(vc, g_syms.sel_presentedViewController);
        if (next) presented = next;
        if (!next) next = snap_read_id(vc, g_syms.sel_selectedViewController);
        if (!next) next = snap_read_id(vc, g_syms.sel_topViewController);
        vc = next;
    }
    return presented;
}

static int photos_is_picker(void *vc) {
    return snap_is_kind_of(vc, g_syms.objc_getClass("PHPickerViewController")) ||
           snap_is_kind_of(vc, g_syms.objc_getClass("UIImagePickerController"));
}

/* A SwiftUI represented picker is a child of the presented host. */
static void *photos_find_picker(void *presented) {
    if (!presented) return NULL;
    if (photos_is_picker(presented)) return presented;
    void *children = snap_read_id(presented, snap_sel("childViewControllers"));
    uint64_t count = children ? msg_u64(children, g_syms.sel_count) : 0;
    for (uint64_t i = 0; i < count && i < 8; i++) {
        void *child = msg_id_u64(children, g_syms.sel_objectAtIndex, i);
        if (photos_is_picker(child)) return child;
    }
    return NULL;
}

static void photos_runtime_tick(void) {
    if (!g_photos_bound) {
        const char *home;
        if (g_frame_no < g_photos_next_bind) return;
        g_photos_next_bind = g_frame_no + 120;
        home = container_home();
        if (!home || !photos_bind(snap_function, snap_dlsym, snap_photos_send, home)) return;
        g_photos_bound = 1;
        snap_log_str("[photos] bridge bound\n");
    }
    if (g_photos_hooks != PHOTOS_HOOK_ALL && g_frame_no >= g_photos_next_install) {
        g_photos_next_install = g_frame_no + 120;
        photos_install_hooks();
    }
    photos_tick(present_session_gen(), present_peer_ready_flags(), snap_now_ns() / 1000000u);
    present_bridge_result_t r;
    while (present_poll_photo_pick_result(&r))
        photos_receive(r.session_gen, ISWS_MSG_PHOTO_PICK_RESULT, r.body, r.len);
    while (present_poll_media_save_result(&r))
        photos_receive(r.session_gen, ISWS_MSG_MEDIA_SAVE_RESULT, r.body, r.len);
}

static void photos_update(void *base_win) {
    photos_runtime_tick();
    if (!g_photos_bound) return;
    void *presented = photos_presented_vc(base_win);
    void *picker = photos_find_picker(presented);
    if (!picker) {
        if (g_photos_picker) photos_picker_dismissed(g_photos_picker);
        photos_reset();
        return;
    }
    /* Wait for a settled presentation; a dismissal in progress is neither a
     * new presentation nor gone yet. */
    void *presentation = files_presentation(presented);
    if (!presentation || (picker == g_photos_picker && presentation == g_photos_presentation)) return;
    if (g_photos_picker) photos_picker_dismissed(g_photos_picker);
    g_photos_picker = picker;
    g_photos_presentation = presentation;
    snap_log_str(photos_pick(picker) ? "[photos] gallery picker handed to the photos bridge\n"
                                     : "[photos] picker left to UIKit (camera or unsupported)\n");
}
#endif
