/* Exercise the production main-queue entry and the UIKit control action. Only
 * the ObjC runtime and UIKit's dismissal completion are modeled on the host. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#define SNAPSHOT_HOST_TEST 1
#include "../../../libsystem_kernel/src/snapshot.c"

struct object {
    const char *name;
    struct object *association, *superview, *target;
    void *tap_action;
    int enabled;
};
static struct object window, presenter, view, waiting, alert, config, anchor, extension;
static struct object picker = { .name = "CoordinatedDocumentPickerViewController" };
static struct object browser = { .name = "UIDocumentBrowserViewController" };
static struct object container = { .name = "DOCRemoteContainerViewController" };
static struct object factory, picker_class, strings, config_class, button_class;
static struct object presentations[3], buttons[4], *visible;
static int made, method_adds, constraints, mode, hidden, dismissing;
static int did_tap_cancel, cancelled, pending_dismissal, service_queries;
static const char *missing_selector, *fallback_setting;
static const char *title, *subtitle;
static void *action;
static void (*on_tap)(void *, void *, void *);

struct property { struct object *obj; const char *name; struct object *value; };
static struct property properties[] = {
    { &window, "rootViewController", &presenter }, { &presenter, "presentedViewController", &picker },
    { &picker, "presentingViewController", &presenter }, { &picker, "presentedViewController", NULL },
    { &picker, "presentationController", &presentations[0] }, { &picker, "viewIfLoaded", &view },
    { &view, "window", &window }, { &picker, "_childViewController", &browser },
    { &browser, "parentViewController", &picker }, { &browser, "remoteViewController", &container },
    { &container, "extension", NULL }, { &container, "remoteViewController", NULL },
    { &container, "waitingController", &waiting }, { &container, "containedViewController", &waiting },
    { &factory, "serviceExtension", NULL }, { &config_class, "filledButtonConfiguration", &config },
    { &presentations[0], "presentedViewController", &picker },
    { &presentations[1], "presentedViewController", &picker },
    { &presentations[2], "presentedViewController", &picker }, { &alert, "presentedViewController", NULL },
    { &presenter, "viewIfLoaded", NULL }, { &alert, "viewIfLoaded", NULL },
};

static struct property *property(void *obj, const char *name) {
    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++)
        if (properties[i].obj == obj && !strcmp(name, properties[i].name)) return &properties[i];
    return NULL;
}

static void *lookup_class(const char *name) {
    if (!strcmp(name, "UIDocumentPickerViewController")) return &picker_class;
    if (!strcmp(name, "DOCRemoteViewController")) return &factory;
    if (!strcmp(name, "UIButton")) return &button_class;
    if (!strcmp(name, "UIButtonConfiguration")) return &config_class;
    if (!strcmp(name, "NSString")) return &strings;
    if (!strcmp(name, "UIActivityViewController")) return NULL; /* 082 share bridge probe */
    assert(0 && "unexpected class lookup");
    return NULL;
}

static const char *class_name(void *obj) { return ((struct object *)obj)->name; }
static void *selector(const char *name) { return (void *)name; }
static _Bool add_method(void *cls, void *sel, void *imp, const char *types) {
    assert(cls == &picker_class && !strcmp(sel, "ioswine_cancelUnavailableFiles:") && !strcmp(types, "v@:@"));
    action = sel;
    on_tap = imp;
    method_adds++;
    return 1;
}
static void *get_associated(void *obj, const void *key) {
    assert(key == &files_button_key);
    return ((struct object *)obj)->association;
}
static void set_associated(void *obj, const void *key, void *button, uintptr_t policy) {
    assert(key == &files_button_key && policy == 1);
    ((struct object *)obj)->association = button;
}
static uint64_t mock_time(uint64_t when, int64_t delta) { return when + delta; }
static void mock_after(uint64_t when, void *queue, void *ctx, void (*tick)(void *)) {
    assert(when && queue == &window && !ctx && tick == snapshot_tick_cb);
}
static void *resolve(const char *name) {
    if (!strcmp(name, "_dispatch_main_q")) return &window;
    if (!strcmp(name, "dispatch_time")) return mock_time;
    if (!strcmp(name, "dispatch_after_f")) return mock_after;
    if (!strcmp(name, "objc_getAssociatedObject")) return get_associated;
    if (!strcmp(name, "objc_setAssociatedObject")) return set_associated;
    if (!strcmp(name, "class_addMethod")) return add_method;
    return NULL;
}

static const char *env(const char *name) {
    if (!strcmp(name, "IOSWINE_SNAPSHOT")) return "1";
    if (!strcmp(name, "IOSWINE_FILES_PLACEHOLDER")) return fallback_setting;
    return NULL;
}

/* Snapshot's typed sends share the x86_64 integer calling convention here. */
#ifdef __clang__
__attribute__((no_sanitize("function")))
#endif
static uintptr_t send_message(struct object *obj, const char *sel, ...) {
    if (!obj) return 0;
    va_list args;
    va_start(args, sel);
    uintptr_t result = 0;
    struct property *prop = property(obj, sel);
    if (!strcmp(sel, "respondsToSelector:")) {
        const char *query = va_arg(args, char *);
        /* Only UINavigationController answers -visibleViewController. */
        result = strcmp(query, "visibleViewController") != 0 &&
                 (!missing_selector || strcmp(missing_selector, query) != 0);
    } else if (prop) {
        assert(!missing_selector || strcmp(missing_selector, sel));
        if (obj == &factory) service_queries++;
        result = (uintptr_t)prop->value;
    } else if (!strcmp(sel, "isKindOfClass:")) {
        assert(va_arg(args, void *) == &picker_class);
        result = obj == &picker;
    } else if (!strcmp(sel, "documentPickerMode")) { assert(obj == &picker); result = mode; }
    else if (!strcmp(sel, "isBeingDismissed")) result = dismissing;
    else if (!strcmp(sel, "isHidden")) result = hidden;
    else if (!strcmp(sel, "stringWithUTF8String:")) result = (uintptr_t)va_arg(args, char *);
    else if (!strcmp(sel, "setTitle:")) { assert(obj == &config); title = va_arg(args, char *); }
    else if (!strcmp(sel, "setSubtitle:")) { assert(obj == &config); subtitle = va_arg(args, char *); }
    else if (!strcmp(sel, "buttonWithConfiguration:primaryAction:")) {
        assert(obj == &button_class && va_arg(args, void *) == &config && !va_arg(args, void *));
        assert(title && !strcmp(title, "Cancel") && subtitle && !strcmp(subtitle, "Files unavailable"));
        title = subtitle = NULL;
        assert(made < (int)(sizeof(buttons) / sizeof(buttons[0])));
        buttons[made].enabled = 1;
        result = (uintptr_t)&buttons[made++];
    } else if (!strcmp(sel, "addTarget:action:forControlEvents:")) {
        obj->target = va_arg(args, void *);
        obj->tap_action = va_arg(args, void *);
        assert(obj == &buttons[made - 1] && obj->target == &picker && obj->tap_action == action);
        assert(va_arg(args, uint64_t) == (1u << 6));
    } else if (!strcmp(sel, "addSubview:")) {
        assert(obj == &view && !visible);
        visible = va_arg(args, struct object *);
        visible->superview = &view;
    } else if (!strcmp(sel, "removeFromSuperview")) {
        assert(obj == visible && obj->superview == &view);
        visible = obj->superview = NULL;
    } else if (!strcmp(sel, "setTranslatesAutoresizingMaskIntoConstraints:")) assert(va_arg(args, int) == 0);
    else if (!strcmp(sel, "centerXAnchor") || !strcmp(sel, "centerYAnchor") || !strcmp(sel, "constraintEqualToAnchor:"))
        result = (uintptr_t)&anchor;
    else if (!strcmp(sel, "setActive:")) { assert(obj == &anchor && va_arg(args, int)); constraints++; }
    else if (!strcmp(sel, "superview")) result = (uintptr_t)obj->superview;
    else if (!strcmp(sel, "isEnabled")) result = obj->enabled;
    else if (!strcmp(sel, "setEnabled:")) obj->enabled = va_arg(args, int);
    else if (!strcmp(sel, "childViewControllers")) result = 0;
    else if (!strcmp(sel, "_didTapCancel")) {
        assert(obj == &picker && visible && !visible->enabled && !pending_dismissal);
        pending_dismissal = 1;
        did_tap_cancel++;
    } else {
        /* A direct delegate call, selection, mode change, second dismissal or
         * attempt to load/start a service is not part of the local action. */
        fprintf(stderr, "unexpected message: %s\n", sel);
        assert(0);
    }
    va_end(args);
    return result;
}

static void start(const char *setting) {
    static const snapshot_test_ops_t ops = { .getenv_fn = env, .dlsym_default = resolve };
    snapshot_test_reset();
    snapshot_test_configure(&ops);
    fallback_setting = setting;
    snapshot_init(); /* Reads the actual environment switch and arms the mock queue. */
    g_syms.sel_registerName = selector;
    g_syms.objc_getClass = lookup_class;
    g_syms.object_getClassName = class_name;
    g_syms.objc_msgSend = send_message;
    g_syms.sel_rootViewController = selector("rootViewController");
    g_syms.sel_presentedViewController = selector("presentedViewController");
    g_syms.sel_respondsToSelector = selector("respondsToSelector:");
    g_syms.sel_isKindOfClass = selector("isKindOfClass:");
    g_syms.sel_isHidden = selector("isHidden");
}

static void check_exclusion(void *obj, const char *name, struct object *value) {
    struct property *prop = property(obj, name);
    struct object *original = prop->value;
    prop->value = value;
    snap_nav_settle(&window);
    assert(!made && !visible && !method_adds);
    prop->value = original;
}

static void tap(struct object *button) {
    assert(button && button->target == &picker && button->tap_action == action && on_tap);
    on_tap(button->target, button->tap_action, button);
}

static void check_cancel(unsigned presentation, int has_delegate, int expected_cancels) {
    struct object *stale = visible;
    property(&presenter, "presentedViewController")->value = &picker;
    property(&picker, "presentationController")->value = &presentations[presentation];
    snap_nav_settle(&window);
    snap_nav_settle(&window);
    assert(visible && visible->enabled && visible != stale && method_adds == 1);
    assert(visible == view.association && visible == presentations[presentation].association);
    assert(constraints == 2 * made);
    if (stale) tap(stale);
    on_tap(&picker, action, &alert);
    assert(!pending_dismissal);
    tap(visible);
    tap(visible); /* A second event before UIKit completes. */
    snap_nav_settle(&window);
    assert(pending_dismissal && did_tap_cancel == (int)presentation + 1 && !visible->enabled);

    /* 23G90's default _didTapCancel dismisses, then its completion calls the
     * optional delegate. The fixture measures actual delegate delivery. */
    pending_dismissal = 0;
    property(&presenter, "presentedViewController")->value = NULL;
    if (has_delegate) cancelled++;
    snap_nav_settle(&window);
    assert(g_nav_top_vc == &presenter && cancelled == expected_cancels);
    tap(visible);
    assert(!pending_dismissal);
}

int main(void) {
    start("0");
    snap_nav_settle(&window);
    assert(!made && !service_queries);
    start(NULL);
    check_exclusion(&presenter, "presentedViewController", &alert);
    check_exclusion(&picker, "presentedViewController", &alert);
    check_exclusion(&view, "window", NULL);
    check_exclusion(&view, "window", &alert);
    check_exclusion(&presentations[0], "presentedViewController", &alert);
    check_exclusion(&picker, "_childViewController", &alert);
    check_exclusion(&browser, "parentViewController", &alert);
    check_exclusion(&browser, "remoteViewController", NULL);
    check_exclusion(&browser, "remoteViewController", &alert);
    check_exclusion(&container, "containedViewController", &alert);
    check_exclusion(&container, "waitingController", NULL);
    check_exclusion(&container, "extension", &extension);
    check_exclusion(&container, "remoteViewController", &alert);
    assert(!service_queries); /* No speculative extension lookup during setup. */
    check_exclusion(&factory, "serviceExtension", &extension);
    missing_selector = "extension"; snap_nav_settle(&window);
    missing_selector = "serviceExtension"; snap_nav_settle(&window);
    missing_selector = "_didTapCancel"; snap_nav_settle(&window); missing_selector = NULL;
    mode = 2; snap_nav_settle(&window); mode = 0;
    hidden = 1; snap_nav_settle(&window); hidden = 0;
    dismissing = 1; snap_nav_settle(&window); dismissing = 0;
    assert(!made && !method_adds);

    snap_nav_settle(&window);
    assert(visible && visible->enabled && made == 1);
    property(&picker, "presentedViewController")->value = &alert;
    tap(visible);
    property(&picker, "presentedViewController")->value = NULL;
    dismissing = 1; tap(visible); dismissing = 0;
    assert(!pending_dismissal);
    property(&factory, "serviceExtension")->value = &extension;
    tap(visible); /* Service changed after drawing, before tap. */
    snap_nav_settle(&window);
    assert(!visible && !view.association && !presentations[0].association && !did_tap_cancel);
    property(&factory, "serviceExtension")->value = NULL;

    check_cancel(0, 1, 1);
    mode = 1; check_cancel(1, 1, 2); /* Open in place, same picker and view. */
    mode = 0; check_cancel(2, 0, 2);
    puts("Files placeholder: scope/off, service handoff, single UIKit cancel, nil delegate and reopen passed");
}
