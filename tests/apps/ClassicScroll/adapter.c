/* Private guest-side ISWS replay. Built *instead of* touch.o only in scroll.mk.
 * Using the same delivery function, UIWindow and UITouch as ordinary guest
 * input avoids any Android input device, input manager, display or overlay. */
#include "path.h"
#define present_poll_event scroll_poll_event
#include "touch.c"
#undef present_poll_event
int present_poll_event(present_event_t *);
int cadisplay_link_install_hooks(void);

static const char *run, *scope;
static int seconds, active, interrupted, ended, unfocused, grant_dir = -1;
static char permit[64];
static long pid;
static void *window, *list, *bar, *item, *index_path, *contact, *timer;
static int kept, initial_switch;
static int64_t armed, started, last_sample, released;
static double last_y;
static void (*invalidate)(void *);
static int (*format)(char *, size_t, const char *, ...);

int scroll_poll_event(present_event_t *event) {
    int got = present_poll_event(event);
    if (got && event->kind == PRESENT_EV_FOCUS)
        __atomic_store_n(&unfocused, !event->u.focus.focused, __ATOMIC_RELEASE);
    if (got && __atomic_load_n(&active, __ATOMIC_ACQUIRE) &&
        (event->kind != PRESENT_EV_FOCUS || !event->u.focus.focused))
        __atomic_store_n(&interrupted, 1, __ATOMIC_RELEASE);
    return got;
}

static int same(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static int feature(const char *s, const char *name) {
    while (s && *s) {
        const char *p = s, *q = name;
        while (*q && *p == *q) { ++p; ++q; }
        if (!*q && (!*p || *p == ':')) return 1;
        while (*s && *s != ':') ++s;
        if (*s) ++s;
    }
    return 0;
}

static int64_t boot_ns(void) {
    struct { int64_t sec, ns; } t;
    if (sys2(SYS_clock_gettime, 7 /* CLOCK_BOOTTIME */, &t) < 0) return 0;
    return t.sec * SCROLL_SECOND + t.ns;
}

static void receipt(const char *fields) {
    char buf[256];
    int n = format(buf, sizeof(buf), "IWSCROLL/%s/%s\n", run, fields);
    if (n > 0 && (size_t)n < sizeof(buf)) touch_log_write(buf, n);
}

static void *sel(const char *name) { return g_tsyms.sel_registerName(name); }
static void *object(void *v, const char *name) { return touch_get_object(v, sel(name)); }

static int kind(void *v, const char *name) {
    void *cls = g_tsyms.objc_getClass(name);
    return v && cls && ((uint8_t (*)(void *, void *, void *))g_tsyms.objc_msgSend)(v, sel("isKindOfClass:"), cls);
}

static const char *utf8(void *string) {
    return kind(string, "NSString") ? (const char *)object(string, "UTF8String") : NULL;
}

static int target_app(void) {
    void *bundle = object(g_tsyms.objc_getClass("NSBundle"), "mainBundle");
    if (!same(utf8(object(bundle, "bundleIdentifier")), "stream.yattee.app")) return 0;
    void *key = ((void *(*)(void *, void *, const char *))g_tsyms.objc_msgSend)(
        g_tsyms.objc_getClass("NSString"), sel("stringWithUTF8String:"), "CFBundleVersion");
    void *version = ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(
        bundle, sel("objectForInfoDictionaryKey:"), key);
    return same(utf8(version), "174");
}

typedef struct { double x, y, w, h; } ScrollRect;
typedef struct { double top, left, bottom, right; } ScrollInsets;
static ScrollRect bounds(void *v) {
    return ((ScrollRect (*)(void *, void *))g_tsyms.objc_msgSend)(v, sel("bounds"));
}

static touch_point_t point_property(void *v, const char *name) {
    return ((touch_point_t (*)(void *, void *))g_tsyms.objc_msgSend)(v, sel(name));
}

/* A DOWN on an accessory is not a list gesture. Require the actual content cell
 * AND its scrolling collection. Only inspect this foreground Yattee window. */
static void *cell_list(void *v, void **hit_cell) {
    void *cell = NULL;
    for (int i = 0; v && i < 24; ++i, v = object(v, "superview")) {
        if (kind(v, "UIControl")) return NULL;
        if (kind(v, "UICollectionViewCell")) cell = v;
        if (kind(v, "UICollectionView")) {
            if (hit_cell) *hit_cell = cell;
            return cell ? v : NULL;
        }
    }
    return NULL;
}

static void *with_object(void *v, const char *name, void *arg) {
    return ((void *(*)(void *, void *, void *))g_tsyms.objc_msgSend)(v, sel(name), arg);
}

static void *find_switch(void *v, int depth, int *budget) {
    if (!v || !depth || *budget <= 0) return NULL;
    --*budget;
    if (kind(v, "UISwitch")) return v;
    void *children = object(v, "subviews");
    unsigned long n = (unsigned long)object(children, "count");
    for (unsigned long i = 0; i < n && *budget > 0; ++i) {
        void *child = ((void *(*)(void *, void *, unsigned long))g_tsyms.objc_msgSend)(children, sel("objectAtIndex:"), i);
        void *control = find_switch(child, depth - 1, budget);
        if (control) return control;
    }
    return NULL;
}

static int current_switch(void) {
    int budget = 128;
    void *control = find_switch(with_object(list, "cellForItemAtIndexPath:", index_path), 16, &budget);
    return control ? ((uint8_t (*)(void *, void *))g_tsyms.objc_msgSend)(control, sel("isOn")) : -1;
}

static void *app_window(void) {
    return touch_find_window(object(g_tsyms.objc_getClass("UIApplication"), "sharedApplication"));
}

static int still_browsing(void) {
    if (app_window() != window || object(list, "window") != window || object(bar, "window") != window ||
        object(bar, "topItem") != item || !same(utf8(object(item, "title")), "Browsing")) return 0;
    return objc_responds(list, sel("indexPathsForSelectedItems")) &&
           !object(object(list, "indexPathsForSelectedItems"), "count");
}

static int identify(void) {
    if (!target_app() || !(window = app_window())) return 0;
    ScrollRect b = bounds(window);
    if (b.x != 0 || b.y != 0 || b.w != 360 || b.h != 800) return 0;
    void *hit = ((void *(*)(void *, void *, touch_point_t, void *))g_tsyms.objc_msgSend)(
        window, sel("hitTest:withEvent:"), (touch_point_t){SCROLL_X_PT, SCROLL_DOWN_PT}, NULL);
    void *cell = NULL;
    list = cell_list(hit, &cell);
    if (!list) return 0;
    ScrollInsets insets = ((ScrollInsets (*)(void *, void *))g_tsyms.objc_msgSend)(list, sel("adjustedContentInset"));
    double y = point_property(list, "contentOffset").y;
    double max_y = point_property(list, "contentSize").y + insets.bottom - bounds(list).h;
    if (!(y + insets.top > -2 && y + insets.top < 2 && max_y - y >= 210)) return 0;
    index_path = with_object(list, "indexPathForCell:", cell);
    if (!index_path || (initial_switch = current_switch()) < 0) return 0;
    void *v = list;
    for (int i = 0; v && i < 48; ++i, v = object(v, "nextResponder")) {
        void *nav = object(v, "navigationController");
        bar = object(nav, "navigationBar");
        item = object(bar, "topItem");
        if (item && same(utf8(object(object(bar, "backItem"), "title")), "Settings") && still_browsing()) {
            /* UIKit may tear down the entire sheet between two timer callbacks. */
            object(window, "retain"); object(list, "retain"); object(bar, "retain");
            object(item, "retain"); object(index_path, "retain");
            kept = 1;
            return 1;
        }
        if (v == window) break;
    }
    return 0;
}

static void deliver(uint32_t action, double y) {
    /* This is called on the guest's main run loop, just like touch_deliver_head.
     * Wire timestamps, unlike our recording window, are CLOCK_MONOTONIC. */
    touch_slot_t slot = {.action = action, .pointer_id = 0, .pointer_count = 1,
        .norm_x = SCROLL_X_PT / 360.0, .norm_y = y / 800.0, .timestamp_ns = present_now_ns()};
    touch_inject(&slot);
    last_y = y;
}

static void finish(const char *message) {
    if (ended) return;
    ended = 1;
    if (timer) invalidate(timer);
    /* CANCEL never becomes a click. Don't re-hit-test a new window. */
    if (contact && !released && g_direct_touches[0] == contact && app_window() == window)
        deliver(ISWS_TOUCH_CANCEL, last_y);
    if (contact) object(contact, "release");
    if (kept) {
        object(index_path, "release"); object(item, "release"); object(bar, "release");
        object(list, "release"); object(window, "release");
    }
    __atomic_store_n(&active, 0, __ATOMIC_RELEASE);
    if (grant_dir >= 0) sys1(SYS_close, grant_dir);
    grant_dir = -1;
    receipt(message);
}

static int private_dir(int parent, const char *name) {
    /* Linux arm64 struct stat prefix (bsd.c: linux_stat64). The syscall
     * fills 128 bytes. Check the opened object, not a path before openat. */
    struct { uint64_t dev, ino; uint32_t mode, nlink, uid, gid; uint64_t rest[12]; } st;
    int fd = (int)sys4(SYS_openat, parent, name, 040000 | 0100000 /* arm64 O_DIRECTORY | O_NOFOLLOW */, 0);
    if (fd >= 0 && (sys2(SYS_fstat, fd, &st) || st.uid != sys0(SYS_geteuid) || (st.mode & 07777) != 0700)) {
        sys1(SYS_close, fd);
        return -1;
    }
    return fd;
}

static int permitted(void) {
    int fd = private_dir(grant_dir, permit);
    if (fd >= 0) sys1(SYS_close, fd);
    return fd >= 0;
}

/* Main queue only, used by the instrumented CA transport. Do not inspect
 * uploads merely because the helper exists. Once the adapter has identified
 * the bundle/screen and received its own direct contact, check the actual
 * grant and focus at both boundaries of each receipt. */
const char *scroll_revision_grant(void) {
    if (!__atomic_load_n(&active, __ATOMIC_ACQUIRE) || !started || !contact || released || ended || grant_dir < 0 ||
        __atomic_load_n(&unfocused, __ATOMIC_ACQUIRE) || __atomic_load_n(&interrupted, __ATOMIC_ACQUIRE) ||
        !present_connected() || g_direct_touches[0] != contact || !permitted() || !still_browsing()) return NULL;
    int64_t now = boot_ns();
    return now >= started && now <= started + (seconds + 20) * SCROLL_SECOND ? run : NULL;
}

/* The private stage and bundle identity must be established before preparing
 * even an unlogged digest cache for resources uploaded before the gesture. */
const char *scroll_revision_session(const char *path) {
    if (!same(touch_getenv("IOSWINE_YATTEE_REVISIONS"), "1") ||
        !same(touch_getenv("IOSWINE_SNAPSHOT"), "0") || !same(touch_getenv("IOSWINE_CARENDER"), "0") ||
        !run || grant_dir < 0 || !format) return NULL;
    char expected[96];
    format(expected, sizeof(expected), "/data/local/tmp/ioswine/scroll-%s/iwm.sock", run);
    return same(path, expected) && ensure_inject_syms() == 0 && target_app() ? run : NULL;
}

void scroll_revision_receipt(uint32_t seq, uint64_t content) {
    char row[100];
    int n = format(row, sizeof(row), "IWSCENE/%s/%u/%llu\n", run, seq, (unsigned long long)content);
    if (n > 0 && (size_t)n < sizeof(row)) touch_log_write(row, n);
}

static void tick(void *unused_timer, void *unused) {
    (void)unused_timer; (void)unused;
    static int in_tick;
    if (ended || in_tick) return;
    in_tick = 1; /* sendEvent: can re-enter the main run loop */
    int64_t now = boot_ns();
    char row[144];
    if (now <= 0 || now > armed + (seconds + 25) * SCROLL_SECOND || !permitted() ||
        !present_connected() || __atomic_load_n(&unfocused, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&interrupted, __ATOMIC_ACQUIRE)) {
        finish("stop/expired-revoked-disconnected-or-other-input");
    } else if (!started) {
        for (int id = 0; id < (int)ISWS_MAX_POINTERS; ++id) {
            if (g_direct_touches[id] || g_fingers[id].active) { finish("stop/existing-contact"); goto done; }
        }
        if (!identify()) { finish("stop/not-idle-yattee-browsing-list"); goto done; }
        started = now;
        isws_info_t info = present_last_info();
        int32_t x0, y0, x1, y1;
        isws_dest_rect(&info, &x0, &y0, &x1, &y1);
        if (!info.client_w || !info.client_h || info.rotation || x1 <= x0 || y1 <= y0) {
            finish("stop/no-portrait-viewport"); goto done;
        }
        format(row, sizeof(row), "begin/%ld/%lld/%u/%u/%u/%u/%d/%d/%d/%d", pid, (long long)now,
               info.client_w, info.client_h, info.screen_w, info.screen_h, x0, y0, x1, y1);
        receipt(row);
        touch_set_window_size(360, 800);
        deliver(ISWS_TOUCH_DOWN, SCROLL_DOWN_PT);
        contact = object(g_direct_touches[0], "retain");
        if (!contact || cell_list(object(contact, "view"), NULL) != list) {
            finish("stop/dispatched-down-missed-list"); goto done;
        }
        receipt("hit/stream.yattee.app/174/Browsing/collection-cell");
    } else if (released) {
        if (!still_browsing() || g_direct_touches[0] || current_switch() != initial_switch)
            finish("stop/navigation-selection-or-switch-after-release");
        else if (now - released >= SCROLL_SECOND / 2) {
            format(row, sizeof(row), "end/%lld/no-selection/same-switch", (long long)now);
            finish(row);
        }
    } else {
        if (app_window() != window || g_direct_touches[0] != contact) { finish("stop/lost-window-or-contact"); goto done; }
        if (now - last_sample >= SCROLL_SECOND / 8) {
            if (!still_browsing()) { finish("stop/navigation-or-selection"); goto done; }
            touch_point_t actual = ((touch_point_t (*)(void *, void *, void *))g_tsyms.objc_msgSend)(
                g_direct_touches[0], sel("locationInView:"), window);
            if (!(actual.x > SCROLL_X_PT - 1 && actual.x < SCROLL_X_PT + 1 &&
                  actual.y > last_y - 1 && actual.y < last_y + 1)) { finish("stop/wrong-dispatched-point"); goto done; }
            double offset = point_property(list, "contentOffset").y;
            if (!(offset > -2000 && offset < 100000)) { finish("stop/invalid-offset"); goto done; }
            long state = (long)object(object(list, "panGestureRecognizer"), "state");
            if (now-started > SCROLL_SECOND && state != 1 && state != 2) { finish("stop/list-not-panning"); goto done; }
            format(row, sizeof(row), "sample/%lld/%ld/%ld/%ld", (long long)now,
                   (long)(actual.y * 1000), (long)(offset * 1000), state);
            receipt(row);
            last_sample = now;
        }
        if (now - started >= (seconds + 20) * SCROLL_SECOND) {
            deliver(ISWS_TOUCH_UP, last_y);
            released = now;
            format(row, sizeof(row), "up/%lld", (long long)now);
            receipt(row);
        } else deliver(ISWS_TOUCH_MOVE, scroll_finger_y(now - started));
    }
done:
    in_tick = 0;
}

static void install_timer(void *unused) {
    (void)unused;
    if (ensure_inject_syms() != 0) { finish("stop/missing-uikit"); return; }
    /* Reuse the normal common-mode timer setup (also needed with snapshot off). */
    if (!g_delivery.loop) touch_start_delivery(NULL);
    invalidate = lsk_sign_fn(touch_dlsym("CFRunLoopTimerInvalidate"));
    if (!g_delivery.loop || !invalidate) { finish("stop/missing-main-run-loop"); return; }
    timer = g_tsyms.CFRunLoopTimerCreate(NULL, g_tsyms.CFAbsoluteTimeGetCurrent(), 1.0 / 120, 0, 0, tick, NULL);
    if (!timer) { finish("stop/timer"); return; }
    __atomic_store_n(&active, 1, __ATOMIC_RELEASE);
    g_tsyms.CFRunLoopAddTimer(g_delivery.loop, timer, g_delivery.common_modes);
    g_tsyms.CFRelease(timer); /* the run loop owns it until invalidation */
}

static void *wait_for_grant(void *unused) {
    (void)unused;
    int64_t deadline = boot_ns() + 180 * SCROLL_SECOND;
    char row[96];
    format(row, sizeof(row), "ready/%ld/%s/%d", pid, scope, seconds);
    receipt(row);
    for (int attempt = 0; attempt < 1800; ++attempt) {
        int64_t now = boot_ns();
        if (!now || now >= deadline) break;
        if (permitted()) {
            /* Keep consumption independent of the shell and of PID reuse. */
            if (sys3(SYS_mkdirat, grant_dir, "consumed", 0700)) { finish("stop/stale-grant"); return NULL; }
            armed = now;
            g_tsyms.dispatch_async_f(g_tsyms.dispatch_main_q, NULL, install_timer);
            return NULL;
        }
        sleep_ms_raw(100);
    }
    finish("stop/no-grant");
    return NULL;
}

int classic_scroll_install(void) {
    int result = cadisplay_link_install_hooks();
    run = touch_getenv("IOSWINE_SCROLL_RUN");
    scope = touch_getenv("IOSWINE_SCROLL_SCOPE");
    if (!run || touch_strlen(run) != 16 || !same(run, touch_getenv("IOSWINE_TIMING_RUN"))) return result;
    for (int i = 0; i < 16; ++i)
        if (!(run[i] >= '0' && run[i] <= '9') && !(run[i] >= 'a' && run[i] <= 'f')) return result;
    const char *duration = touch_getenv("IOSWINE_SCROLL_SECONDS");
    seconds = same(duration, "60") ? 60 : same(duration, "600") ? 600 : 0;
    if (!seconds || !same(touch_getenv("IOSWINE_TOUCH"), "1") || !same(touch_getenv("IOSWINE_TOUCH_DIRECT"), "1") ||
        !same(touch_getenv("IOSWINE_LIQUID_GLASS"), "0") ||
        !feature(touch_getenv("FEATUREFLAGS_DISABLED"), "SwiftUI/Solarium") ||
        feature(touch_getenv("FEATUREFLAGS_ENABLED"), "SwiftUI/Solarium") ||
        same(touch_getenv("IOSWINE_TOUCH_TAP_HACK"), "1") || same(touch_getenv("IOSWINE_TOUCH_SELFTEST"), "1")) return result;
    if (ensure_dispatch_syms() != 0 || !(format = lsk_sign_fn(touch_dlsym("snprintf")))) return result;
    char stage[96], home[112], tmp[128], shared[144], sock[64];
    format(stage, sizeof(stage), "/data/local/tmp/ioswine/scroll-%s", run);
    format(home, sizeof(home), "%s/home", stage);
    format(tmp, sizeof(tmp), "%s/tmp/", home);
    format(shared, sizeof(shared), "%s/Library/SharedResources", home);
    format(sock, sizeof(sock), "ioswine-scroll-%s", run);
    if (!same(touch_getenv("HOME"), home) || !same(touch_getenv("CFFIXED_USER_HOME"), home) ||
        !same(touch_getenv("TMPDIR"), tmp) || !same(touch_getenv("IPHONE_SHARED_RESOURCES_DIRECTORY"), shared)) return result;
    if (same(scope, "physical")) {
        if (!same(touch_getenv("IOSWINE_SNAPSHOT"), "0") || !same(touch_getenv("IOSWINE_CARENDER"), "0")) return result;
    } else if (!same(scope, "private") || !same(touch_getenv("IOSWINE_SURFACE_SOCKET"), sock)) return result;
    grant_dir = private_dir(AT_FDCWD, stage);
    if (grant_dir < 0) return result;
    pid = sys0(SYS_getpid);
    format(permit, sizeof(permit), "allow-%s-%ld-%d", scope, pid, seconds);
    touch_init(); /* the normal touch reader, also when CPU snapshot is disabled */
    uint64_t thread;
    if (g_tsyms.pthread_create(&thread, NULL, wait_for_grant, NULL)) finish("stop/no-grant-thread");
    return result;
}
