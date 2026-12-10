#pragma once
/* ShareSheet without its remote scene (included by snapshot.c).
 *
 * ioswine runs no ShareSheet UI service: the launch fails (fakerb), so
 * SHSheetPresenter's mainViewController stays the base
 * SHSheetSceneViewController instead of SHSheetRemoteSceneViewController.
 * -[UIActivityViewController _updateSheetPresentationController:] then asks
 * -[SHSheetPresenter isSLMEnabled], which forwards to the main view
 * controller, and the base class does not implement it: every
 * UIActivityViewController presentation raised an unrecognized-selector
 * exception and killed the app. Add the remote class's answer (NO) to the
 * base class so the empty sheet presents and export_share_wiring can hand
 * the items to Android. */
#if defined(__aarch64__) && !defined(SNAPSHOT_HOST_TEST)
static const char *(*g_shc_class_name)(void *cls);

static uint8_t shc_is_slm_enabled(void *self, void *cmd) {
    (void)self;
    (void)cmd;
    return 0;
}

static void shc_class_initializing(void *context, void *cls) {
    (void)context;
    const char *name = g_shc_class_name ? g_shc_class_name(cls) : NULL;
    if (!name || !snap_nav_name_eq(name, "SHSheetSceneViewController"))
        return;
    void *(*sel)(const char *) = snap_function("sel_registerName");
    uint8_t (*add)(void *, void *, void *, const char *) = snap_function("class_addMethod");
    if (!sel || !add)
        return;
    /* class_addMethod leaves an existing implementation alone. */
    if (add(cls, sel("isSLMEnabled"), lsk_sign_fn((void *)shc_is_slm_enabled), "B16@0:8"))
        snap_log_str("[sharesheet] added -[SHSheetSceneViewController isSLMEnabled]\n");
}

static void sharesheet_compat_install(void) {
    void (*observe)(void (*)(void *, void *), void *) = snap_function("_objc_addWillInitializeClassFunc");
    g_shc_class_name = snap_function("class_getName");
    if (observe && g_shc_class_name)
        observe(shc_class_initializing, NULL);
}
#endif
