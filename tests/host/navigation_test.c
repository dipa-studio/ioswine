#define SNAPSHOT_HOST_TEST 1

/* navigation_test.c - ioswine 021 lane 05.
 *
 * Drives the snapshot pump through push / pop / menu cycles with a
 * mock UIKit that models the view-controller chain (UITabBarController
 * -> UINavigationController -> top view controller) and the 020 lane
 * 06 commit rule: a layer's content paints only once a
 * [CATransaction flush] has run AFTER the view was laid out. The
 * pump flushes before it lays out, so a view laid out by the window
 * pass is uncommitted at render time unless the navigation settle
 * (snapshot.c, 021 lane 05) lays the new top view controller's view
 * out and flushes a second time.
 *
 * Mock faithfulness notes (where the mock simplifies real UIKit):
 * - Window layoutIfNeeded lays out the whole VC chain under the
 *   window, as real UIKit does (layout cascades to descendants).
 *   The settle's VC-view layout call is therefore belt-and-braces
 *   for layout; the settle's SECOND FLUSH is the part that makes
 *   transition-tick content appear, and that is what the push
 *   assertions measure.
 * - The window's layer paints the current top VC view's content
 *   (bg always, content rect only once committed), standing in for
 *   the real layer tree, which the pump renders via renderInContext.
 * - SwiftUI graph updates are NOT modelled: a UIHostingController
 *   view whose AttributeGraph never ran has no layers at all, which
 *   no pump-side flush can fix (lane 02). This test covers the
 *   UIKit half only.
 *
 * RED check: the same test file built against the unpatched tree
 * fails the push assertions (no "[snapshot] nav top=" line, no
 * child content in the transition tick, no VC-view layout call),
 * because the unpatched pump has no settle pass.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "snapshot.h"

/* ------------------------------------------------------------------ */
/* Test environment / logging / clock state                           */
/* ------------------------------------------------------------------ */

static const char *g_env_snapshot;
static const char *g_env_trace_windows;
static const char *g_env_nav_recovery;
static uint64_t g_now_ns;
static char g_log_buf[16384];
static size_t g_log_len;
static int g_dlsym_calls;
static int g_checks;

#define CHECK(cond) do { g_checks++; assert(cond); } while (0)

static void reset_log(void) {
    g_log_len = 0;
    g_log_buf[0] = '\0';
}

static void test_log(const char *msg, size_t len) {
    if (g_log_len + len < sizeof(g_log_buf)) {
        memcpy(g_log_buf + g_log_len, msg, len);
        g_log_len += len;
        g_log_buf[g_log_len] = '\0';
    }
}

static const char *test_getenv(const char *name) {
    if (strcmp(name, "IOSWINE_SNAPSHOT") == 0) return g_env_snapshot;
    if (strcmp(name, "IOSWINE_SNAPSHOT_TRACE_WINDOWS") == 0) return g_env_trace_windows;
    if (strcmp(name, "IOSWINE_SNAPSHOT_NAV_RECOVERY") == 0) return g_env_nav_recovery;
    return NULL;
}

static uint64_t test_now_ns(void) {
    return g_now_ns;
}

static void *test_alloc_buf(size_t size) {
    return calloc(1, size);
}

static void test_free_buf(void *ptr, size_t size) {
    (void)size;
    free(ptr);
}

static int count_substr(const char *hay, const char *needle) {
    int n = 0;
    const char *p = hay;
    size_t nl = strlen(needle);
    if (nl == 0) return 0;
    while ((p = strstr(p, needle)) != NULL) { n++; p += nl; }
    return n;
}

/* ------------------------------------------------------------------ */
/* Mock Objective-C & CoreGraphics objects                            */
/* ------------------------------------------------------------------ */

typedef struct {
    double x, y;
} test_point_t;

typedef struct {
    double width, height;
} test_size_t;

typedef struct {
    test_point_t origin;
    test_size_t size;
} test_rect_t;

typedef struct { double a, b, c, d, tx, ty; } test_affine_t;

enum {
    KIND_NONE = 0,
    KIND_CLASS_UIAPP,
    KIND_CLASS_UISCREEN,
    KIND_CLASS_UIWINDOW,
    KIND_CLASS_CATXN,
    KIND_APP,
    KIND_SET,
    KIND_ARRAY,
    KIND_SCENE,
    KIND_WINDOW,
    KIND_SCREEN,
    KIND_LAYER,
    KIND_VC,
    KIND_VIEW,
};

typedef struct mock_obj {
    int kind;
    void *items[32];
    uint64_t count;
    uint8_t hidden;
    double alpha;
    test_rect_t bounds;
    test_rect_t frame;
    double level;
    struct mock_obj *screen;
    struct mock_obj *layer;
    double content_scale;
    double scale;
    struct mock_obj *scenes_set;
    struct mock_obj *legacy_windows;
    int tag;
    /* navigation (021 lane 05) */
    const char *vc_name;
    struct mock_obj *view;       /* VC -> its view; layer -> its view */
    struct mock_obj *lazy_view;  /* loaded only by -view, never by -viewIfLoaded */
    struct mock_obj *top;        /* nav VC -> top VC */
    struct mock_obj *presented;  /* VC -> presented VC */
    struct mock_obj *selected;   /* tab VC -> selected VC */
    struct mock_obj *tab_bar;
    struct mock_obj *root_vc;    /* window -> root VC */
    struct mock_obj *win;        /* view or window layer -> its window */
    struct mock_obj *superview;
    struct mock_obj *fill_child; /* a child normally sized by layout, in this fixture */
    int frame_sets, transformed;
    int invalidations, fit_calls, fits_proposal;
    struct mock_obj *children;   /* containment children or sublayers */
    struct mock_obj *visible;    /* embedded navigation stack */
    struct mock_obj *stack;
    struct mock_obj *transition;
    struct mock_obj *presentation;
    struct mock_obj *animation_keys;
    void *contents;
    int laid_out;
    int committed;
    int layout_calls;
    uint32_t content_px;
    uint32_t bg_px;
    test_rect_t content_rect;    /* point rect the view paints when committed */
    int is_window_layer;
    uint32_t menu_px;
    test_rect_t menu_rect;
} mock_obj_t;

typedef struct {
    void *data;
    uint32_t w, h, stride;
    uint32_t bitmap_info;
    double tx, ty;
    double sx, sy;
    int save_depth;
} mock_cg_ctx_t;

static mock_obj_t g_cls_uiapp = { .kind = KIND_CLASS_UIAPP };
static mock_obj_t g_cls_uiscreen = { .kind = KIND_CLASS_UISCREEN };
static mock_obj_t g_cls_uiwindow = { .kind = KIND_CLASS_UIWINDOW };
static mock_obj_t *g_internal_visible;
static int g_internal_queries;
static int g_presentation_reads;
static mock_obj_t g_cls_catxn = { .kind = KIND_CLASS_CATXN };
static mock_obj_t *g_shared_app = NULL;
static mock_obj_t *g_main_screen = NULL;
static mock_obj_t *g_pending_layout;

static int g_dispatch_main_q_dummy;
static int g_dispatch_after_calls;
static uint64_t g_last_dispatch_when;
static void (*g_last_dispatch_cb)(void *);
static void *g_last_dispatch_ctx;

static int g_render_order[32];
static int g_render_count;

/* Call-order log. Codes: 1 = [CATransaction flush], 2 = [window
 * layoutIfNeeded], 3 = -[CALayer renderInContext:], 4 = [top VC
 * view layoutIfNeeded] (the settle's direct call). The fix
 * requires 1, then 2, then 4, then 1, then 3 on a transition tick. */
static int g_call_seq[64];
static int g_call_seq_n;
static int g_flush_calls;
static int g_layout_calls;
static int g_vc_layout_calls;

static void seq_push(int code) {
    if (g_call_seq_n < 64) g_call_seq[g_call_seq_n++] = code;
}

static int g_present_calls;
static int g_present_rc = 0;
static uint32_t g_present_w, g_present_h, g_present_stride;
/* Full copy of the last presented buffer, so tests can scan it for
 * painted pixels. */
static uint32_t *g_present_copy;
static size_t g_present_copy_bytes;

static int g_pool_push_calls;
static int g_pool_pop_calls;

/* Views the mock CATransaction flush commits. */
static mock_obj_t *g_views[16];
static int g_views_n;

static void reg_view(mock_obj_t *v) {
    if (g_views_n < 16) g_views[g_views_n++] = v;
}

int ioswine_present_frame(const void *bgra, uint32_t w, uint32_t h, uint32_t stride) {
    g_present_calls++;
    g_present_w = w;
    g_present_h = h;
    g_present_stride = stride;
    if (bgra && w > 0 && h > 0) {
        size_t bytes = (size_t)stride * h;
        free(g_present_copy);
        g_present_copy = malloc(bytes ? bytes : 1);
        g_present_copy_bytes = bytes;
        if (g_present_copy) memcpy(g_present_copy, bgra, bytes);
    }
    return g_present_rc;
}

static uint64_t mock_dispatch_time(uint64_t when, int64_t delta) {
    return when + (uint64_t)delta;
}

static void mock_dispatch_after_f(uint64_t when, void *q, void *ctx, void (*cb)(void *)) {
    assert(q == &g_dispatch_main_q_dummy);
    g_dispatch_after_calls++;
    g_last_dispatch_when = when;
    g_last_dispatch_ctx = ctx;
    g_last_dispatch_cb = cb;
}

static void *mock_objc_getClass(const char *name) {
    if (strcmp(name, "UIApplication") == 0) return &g_cls_uiapp;
    if (strcmp(name, "UIWindow") == 0) return &g_cls_uiwindow;
    if (strcmp(name, "UIScreen") == 0) return &g_cls_uiscreen;
    if (strcmp(name, "CATransaction") == 0) return &g_cls_catxn;
    return NULL;
}

static void *mock_sel_registerName(const char *name) {
    return (void *)name;
}

static int sel_eq(void *sel, const char *name) {
    return sel && strcmp((const char *)sel, name) == 0;
}

/* Walk a VC chain the way snapshot.c's snap_nav_top_vc does:
 * presented, then selected, then top, capped at 8 steps. */
static mock_obj_t *mock_top_vc(mock_obj_t *vc) {
    int steps;
    for (steps = 0; steps < 8 && vc; steps++) {
        mock_obj_t *next = NULL;
        if (vc->presented) next = vc->presented;
        else if (vc->selected) next = vc->selected;
        else if (vc->top) next = vc->top;
        if (!next) break;
        vc = next;
    }
    return vc;
}

static void mock_layout_children(mock_obj_t *v) {
    if (g_pending_layout == v) g_pending_layout = NULL;
    while (v->fill_child) {
        v->fill_child->frame = v->bounds;
        v->fill_child->bounds.size = v->bounds.size;
        v = v->fill_child;
    }
}

static void mock_layout_chain(mock_obj_t *vc) {
    int steps;
    for (steps = 0; steps < 8 && vc; steps++) {
        if (vc->view) vc->view->laid_out = 1;
        {
            mock_obj_t *next = NULL;
            if (vc->presented) next = vc->presented;
            else if (vc->selected) next = vc->selected;
            else if (vc->top) next = vc->top;
            if (!next) break;
            vc = next;
        }
    }
}

static int mock_responds(void *obj, void *sel) {
    mock_obj_t *o = (mock_obj_t *)obj;
    if (!o) return 0;
    switch (o->kind) {
    case KIND_CLASS_UIAPP:
        return sel_eq(sel, "sharedApplication");
    case KIND_CLASS_UISCREEN:
        return sel_eq(sel, "mainScreen");
    case KIND_CLASS_UIWINDOW:
        return sel_eq(sel, "allWindowsIncludingInternalWindows:onlyVisibleWindows:");
    case KIND_CLASS_CATXN:
        return sel_eq(sel, "flush");
    case KIND_APP:
        return sel_eq(sel, "connectedScenes") || sel_eq(sel, "windows");
    case KIND_SET:
        return sel_eq(sel, "allObjects");
    case KIND_ARRAY:
        return sel_eq(sel, "count") || sel_eq(sel, "objectAtIndex:");
    case KIND_SCENE:
        return sel_eq(sel, "windows");
    case KIND_WINDOW:
        return sel_eq(sel, "isHidden") || sel_eq(sel, "alpha") ||
               sel_eq(sel, "bounds") || sel_eq(sel, "frame") ||
               sel_eq(sel, "windowLevel") || sel_eq(sel, "screen") ||
               sel_eq(sel, "contentScaleFactor") || sel_eq(sel, "layer") ||
               sel_eq(sel, "layoutIfNeeded") || sel_eq(sel, "rootViewController");
    case KIND_SCREEN:
        return sel_eq(sel, "scale");
    case KIND_LAYER:
        return sel_eq(sel, "renderInContext:") || sel_eq(sel, "sublayers") ||
               sel_eq(sel, "delegate") || sel_eq(sel, "frame") || sel_eq(sel, "bounds") ||
               sel_eq(sel, "isHidden") || sel_eq(sel, "opacity") || sel_eq(sel, "contents") ||
               sel_eq(sel, "animationKeys") || sel_eq(sel, "presentationLayer");
    case KIND_VC:
        return sel_eq(sel, "topViewController") ||
               sel_eq(sel, "presentedViewController") ||
               sel_eq(sel, "selectedViewController") || sel_eq(sel, "view") ||
               sel_eq(sel, "viewIfLoaded") || sel_eq(sel, "childViewControllers") ||
               sel_eq(sel, "transitionCoordinator") || (o->selected && sel_eq(sel, "selectedIndex")) ||
               (o->tab_bar && sel_eq(sel, "tabBar")) ||
               (o->stack && (sel_eq(sel, "viewControllers") || sel_eq(sel, "visibleViewController")));
    case KIND_VIEW:
        return sel_eq(sel, "layoutIfNeeded") || sel_eq(sel, "setNeedsLayout") || sel_eq(sel, "sizeThatFits:") ||
               sel_eq(sel, "layer") || sel_eq(sel, "window") ||
               sel_eq(sel, "subviews") || sel_eq(sel, "convertRect:toView:") || sel_eq(sel, "safeAreaInsets") ||
               sel_eq(sel, "frame") || sel_eq(sel, "bounds") || sel_eq(sel, "superview") ||
               sel_eq(sel, "isHidden") || sel_eq(sel, "alpha") || sel_eq(sel, "transform") || sel_eq(sel, "setFrame:");
    default:
        return 0;
    }
}

static const char *mock_object_getClassName(void *obj) {
    mock_obj_t *o = (mock_obj_t *)obj;
    if (!o) return "(nil)";
    if (o->kind == KIND_VC) return o->vc_name ? o->vc_name : "(unknown)";
    if (o->kind == KIND_WINDOW) return o->vc_name ? o->vc_name : "UIWindow";
    if (o->kind == KIND_LAYER) return "CALayer";
    if (o->kind == KIND_VIEW) return o->vc_name ? o->vc_name : "UIView";
    return "NSObject";
}

/* Paint one point rect into the mock bitmap context, mapping points
 * to pixels through the context CTM exactly as CoreGraphics would
 * (px = x*sx + tx, py = y*sy + ty). */
static void paint_rect_pt(mock_cg_ctx_t *ctx, double x0, double y0,
                          double x1, double y1, uint32_t pxv) {
    int ix0 = (int)(x0 * ctx->sx + ctx->tx);
    int iy0 = (int)(y0 * ctx->sy + ctx->ty);
    int ix1 = (int)(x1 * ctx->sx + ctx->tx);
    int iy1 = (int)(y1 * ctx->sy + ctx->ty);
    int xmin = ix0 < ix1 ? ix0 : ix1;
    int xmax = ix0 < ix1 ? ix1 : ix0;
    int ymin = iy0 < iy1 ? iy0 : iy1;
    int ymax = iy0 < iy1 ? iy1 : iy0;
    uint32_t *d;
    uint32_t row_px;
    int x, y;
    if (!ctx || !ctx->data) return;
    if (xmin < 0) xmin = 0;
    if (ymin < 0) ymin = 0;
    if (xmax > (int)ctx->w) xmax = (int)ctx->w;
    if (ymax > (int)ctx->h) ymax = (int)ctx->h;
    d = (uint32_t *)ctx->data;
    row_px = ctx->stride / 4;
    for (y = ymin; y < ymax; y++) {
        for (x = xmin; x < xmax; x++) {
            d[(size_t)y * row_px + (size_t)x] = pxv;
        }
    }
}

static void *mock_objc_msgSend_id(void *obj, void *sel, ...) {
    mock_obj_t *o = (mock_obj_t *)obj;
    if (!o) return NULL;
    if (sel_eq(sel, "respondsToSelector:")) {
        __builtin_va_list ap;
        __builtin_va_start(ap, sel);
        void *qsel = __builtin_va_arg(ap, void *);
        __builtin_va_end(ap);
        return (void *)(uintptr_t)mock_responds(obj, qsel);
    }
    if (o->kind == KIND_CLASS_UIAPP && sel_eq(sel, "sharedApplication")) {
        return g_shared_app;
    }
    if (o->kind == KIND_CLASS_UISCREEN && sel_eq(sel, "mainScreen")) {
        return g_main_screen;
    }
    if (o->kind == KIND_CLASS_UIWINDOW && sel_eq(sel, "allWindowsIncludingInternalWindows:onlyVisibleWindows:")) {
        g_internal_queries++;
        return g_internal_visible;
    }
    if (o->kind == KIND_CLASS_CATXN && sel_eq(sel, "flush")) {
        int i;
        g_flush_calls++;
        seq_push(1);
        for (i = 0; i < g_views_n; i++) {
            if (g_views[i]->laid_out) g_views[i]->committed = 1;
        }
        return NULL;
    }
    if (o->kind == KIND_APP) {
        if (sel_eq(sel, "connectedScenes")) return o->scenes_set;
        if (sel_eq(sel, "windows")) return o->legacy_windows;
    }
    if (o->kind == KIND_SET && sel_eq(sel, "allObjects")) {
        return o->items[0];
    }
    if (o->kind == KIND_ARRAY) {
        if (sel_eq(sel, "count")) return (void *)(uintptr_t)o->count;
        if (sel_eq(sel, "objectAtIndex:")) {
            __builtin_va_list ap;
            __builtin_va_start(ap, sel);
            uint64_t idx = __builtin_va_arg(ap, uint64_t);
            __builtin_va_end(ap);
            return idx < o->count ? o->items[idx] : NULL;
        }
    }
    if (o->kind == KIND_SCENE && sel_eq(sel, "windows")) {
        return o->items[0];
    }
    if (o->kind == KIND_WINDOW) {
        if (sel_eq(sel, "isHidden")) return (void *)(uintptr_t)o->hidden;
        if (sel_eq(sel, "screen")) return o->screen;
        if (sel_eq(sel, "layer")) return o->layer;
        if (sel_eq(sel, "rootViewController")) return o->root_vc;
        if (sel_eq(sel, "layoutIfNeeded")) {
            g_layout_calls++;
            seq_push(2);
            if (o->root_vc) mock_layout_chain(o->root_vc);
            if (g_pending_layout && g_pending_layout->win == o) mock_layout_children(g_pending_layout);
            return NULL;
        }
    }
    if (o->kind == KIND_VC) {
        if (sel_eq(sel, "childViewControllers")) return o->children;
        if (sel_eq(sel, "visibleViewController")) return o->visible;
        if (sel_eq(sel, "transitionCoordinator")) return o->transition;
        if (sel_eq(sel, "viewControllers")) return o->stack;
        if (sel_eq(sel, "topViewController")) return o->top;
        if (sel_eq(sel, "presentedViewController")) return o->presented;
        if (sel_eq(sel, "selectedViewController")) return o->selected;
        if (sel_eq(sel, "tabBar")) return o->tab_bar;
        if (sel_eq(sel, "selectedIndex")) return (void *)(uintptr_t)o->tag;
        if (sel_eq(sel, "view") && !o->view) o->view = o->lazy_view;
        if (sel_eq(sel, "view") || sel_eq(sel, "viewIfLoaded")) return o->view;
    }
    if (o->kind == KIND_VIEW) {
        if (sel_eq(sel, "setNeedsLayout")) { o->invalidations++; return NULL; }
        if (sel_eq(sel, "subviews")) return o->children;
        if (sel_eq(sel, "clipsToBounds") || sel_eq(sel, "isUserInteractionEnabled")) return (void *)1;
        if (sel_eq(sel, "superview")) return o->superview;
        if (sel_eq(sel, "isHidden")) return (void *)(uintptr_t)o->hidden;
        if (sel_eq(sel, "setFrame:")) {
            __builtin_va_list ap;
            __builtin_va_start(ap, sel);
            o->frame = __builtin_va_arg(ap, test_rect_t);
            __builtin_va_end(ap);
            o->frame_sets++;
            o->bounds.size = o->frame.size;
            g_pending_layout = o;
            return NULL;
        }
        if (sel_eq(sel, "window")) return o->win;
        if (sel_eq(sel, "layoutIfNeeded")) {
            mock_layout_children(o);
            o->laid_out = 1;
            o->layout_calls++;
            g_vc_layout_calls++;
            seq_push(4);
            return NULL;
        }
        if (sel_eq(sel, "layer")) return o->layer;
    }
    if (o->kind == KIND_LAYER) {
        if (sel_eq(sel, "delegate")) return o->view;
        if (sel_eq(sel, "sublayers")) return o->children;
        if (sel_eq(sel, "isHidden")) return (void *)(uintptr_t)o->hidden;
        if (sel_eq(sel, "contents")) return o->contents;
        if (sel_eq(sel, "animationKeys")) return o->animation_keys;
        if (sel_eq(sel, "presentationLayer")) { g_presentation_reads++; return o->presentation; }
    }
    if (o->kind == KIND_LAYER && sel_eq(sel, "renderInContext:")) {
        __builtin_va_list ap;
        __builtin_va_start(ap, sel);
        mock_cg_ctx_t *ctx = __builtin_va_arg(ap, mock_cg_ctx_t *);
        __builtin_va_end(ap);
        seq_push(3);
        if (g_render_count < 32) {
            g_render_order[g_render_count++] = o->tag;
        }
        if (!ctx || !ctx->data) return NULL;
        if (o->is_window_layer && o->win && o->win->root_vc) {
            /* Paint the current top VC view's content: bg always,
             * content rect only once the view is committed (the
             * 020 lane 06 rule). */
            mock_obj_t *top = mock_top_vc(o->win->root_vc);
            mock_obj_t *view = top ? top->view : NULL;
            if (view) {
                paint_rect_pt(ctx, 0.0, 0.0, 360.0, 800.0, view->bg_px);
                if (view->committed) {
                    paint_rect_pt(ctx, view->content_rect.origin.x,
                                  view->content_rect.origin.y,
                                  view->content_rect.origin.x + view->content_rect.size.width,
                                  view->content_rect.origin.y + view->content_rect.size.height,
                                  view->content_px);
                }
            }
        } else if (o->menu_px) {
            /* Plain menu-window layer: paints its menu rect. */
            paint_rect_pt(ctx, o->menu_rect.origin.x, o->menu_rect.origin.y,
                          o->menu_rect.origin.x + o->menu_rect.size.width,
                          o->menu_rect.origin.y + o->menu_rect.size.height,
                          o->menu_px);
        }
        return NULL;
    }
    return NULL;
}

static float mock_objc_msgSend_f32(void *obj, void *sel) {
    mock_obj_t *o = obj;
    assert(o && o->kind == KIND_LAYER && sel_eq(sel, "opacity"));
    return (float)o->alpha;
}

static double mock_objc_msgSend_f64(void *obj, void *sel) {
    mock_obj_t *o = (mock_obj_t *)obj;
    if (!o) return 0.0;
    if (o->kind == KIND_VIEW && sel_eq(sel, "alpha")) return o->alpha;
    if (o->kind == KIND_WINDOW) {
        if (sel_eq(sel, "alpha")) return o->alpha;
        if (sel_eq(sel, "windowLevel")) return o->level;
        if (sel_eq(sel, "contentScaleFactor")) return o->content_scale;
    }
    if (o->kind == KIND_SCREEN && sel_eq(sel, "scale")) {
        return o->scale;
    }
    return 0.0;
}

static test_rect_t mock_objc_msgSend_rect(void *obj, void *sel) {
    mock_obj_t *o = (mock_obj_t *)obj;
    test_rect_t z = { {0, 0}, {0, 0} };
    if (!o || (o->kind != KIND_WINDOW && o->kind != KIND_LAYER && o->kind != KIND_VIEW)) return z;
    if (sel_eq(sel, "bounds")) return o->bounds;
    if (sel_eq(sel, "frame")) return o->frame;
    return z;
}

static test_rect_t mock_convert_rect(mock_obj_t *view, void *sel, test_rect_t rect, mock_obj_t *win) {
    assert(sel_eq(sel, "convertRect:toView:") && win == view->win);
    for (; view && view != win; view = view->superview) {
        rect.origin.x += view->frame.origin.x - view->bounds.origin.x;
        rect.origin.y += view->frame.origin.y - view->bounds.origin.y;
    }
    return rect;
}

static test_size_t mock_size_that_fits(mock_obj_t *view, void *sel, test_size_t proposal) {
    assert(view->kind == KIND_VIEW && sel_eq(sel, "sizeThatFits:"));
    view->fit_calls++;
    return view->fits_proposal ? proposal : view->bounds.size;
}

typedef struct { double top, left, bottom, right; } test_insets_t;
static test_insets_t mock_safe_insets(void *obj, void *sel) {
    assert(obj && sel_eq(sel, "safeAreaInsets"));
    return (test_insets_t){20, 0, 34, 0};
}

static test_affine_t mock_objc_msgSend_affine(void *obj, void *sel) {
    mock_obj_t *o = obj;
    assert(o && o->kind == KIND_VIEW && sel_eq(sel, "transform"));
    return (test_affine_t){o->transformed ? 2 : 1, 0, 0, 1, 0, 0};
}

static void *mock_pool_push(void) {
    g_pool_push_calls++;
    return (void *)(uintptr_t)0x1234;
}

static void mock_pool_pop(void *p) {
    assert(p == (void *)(uintptr_t)0x1234);
    g_pool_pop_calls++;
}

static void *mock_cg_cs_create(void) {
    static int cs_dummy;
    return &cs_dummy;
}

static void mock_cg_cs_release(void *cs) { (void)cs; }

static void *mock_cg_ctx_create(void *data, size_t w, size_t h, size_t bpc,
                                size_t bpr, void *cs, uint32_t bitmapInfo) {
    (void)bpc;
    (void)cs;
    mock_cg_ctx_t *ctx = calloc(1, sizeof(*ctx));
    ctx->data = data;
    ctx->w = (uint32_t)w;
    ctx->h = (uint32_t)h;
    ctx->stride = (uint32_t)bpr;
    ctx->bitmap_info = bitmapInfo;
    return ctx;
}

static void mock_cg_ctx_release(void *c) { free(c); }

static void mock_cg_translate(void *c, double tx, double ty) {
    mock_cg_ctx_t *ctx = (mock_cg_ctx_t *)c;
    if (ctx->save_depth == 0) {
        ctx->tx = tx;
        ctx->ty = ty;
    }
}

static void mock_cg_scale(void *c, double sx, double sy) {
    mock_cg_ctx_t *ctx = (mock_cg_ctx_t *)c;
    ctx->sx = sx;
    ctx->sy = sy;
}

static void mock_cg_save(void *c) { ((mock_cg_ctx_t *)c)->save_depth++; }
static void mock_cg_restore(void *c) { ((mock_cg_ctx_t *)c)->save_depth--; }

static void *mock_cg_create_image(void *c) {
    (void)c;
    static int img_dummy;
    return &img_dummy;
}

static void mock_cg_image_release(void *i) { (void)i; }

static void *mock_dlsym(const char *name) {
    g_dlsym_calls++;
    if (strcmp(name, "_dispatch_main_q") == 0) return &g_dispatch_main_q_dummy;
    if (strcmp(name, "dispatch_after_f") == 0) return (void *)mock_dispatch_after_f;
    if (strcmp(name, "dispatch_time") == 0) return (void *)mock_dispatch_time;
    if (strcmp(name, "objc_getClass") == 0) return (void *)mock_objc_getClass;
    if (strcmp(name, "sel_registerName") == 0) return (void *)mock_sel_registerName;
    if (strcmp(name, "objc_msgSend") == 0) return (void *)mock_objc_msgSend_id;
    if (strcmp(name, "objc_msgSend_float") == 0) return (void *)mock_objc_msgSend_f32;
    if (strcmp(name, "objc_msgSend_affine") == 0) return (void *)mock_objc_msgSend_affine;
    if (strcmp(name, "objc_msgSend_fpret") == 0) return (void *)mock_objc_msgSend_f64;
    if (strcmp(name, "objc_msgSend_stret") == 0) return (void *)mock_objc_msgSend_rect;
    if (strcmp(name, "objc_msgSend_convertRect") == 0) return (void *)mock_convert_rect;
    if (strcmp(name, "objc_msgSend_sizeThatFits") == 0) return (void *)mock_size_that_fits;
    if (strcmp(name, "objc_msgSend_insets") == 0) return (void *)mock_safe_insets;
    if (strcmp(name, "objc_autoreleasePoolPush") == 0) return (void *)mock_pool_push;
    if (strcmp(name, "objc_autoreleasePoolPop") == 0) return (void *)mock_pool_pop;
    if (strcmp(name, "object_getClassName") == 0) return (void *)mock_object_getClassName;
    if (strcmp(name, "CGColorSpaceCreateDeviceRGB") == 0) return (void *)mock_cg_cs_create;
    if (strcmp(name, "CGColorSpaceRelease") == 0) return (void *)mock_cg_cs_release;
    if (strcmp(name, "CGBitmapContextCreate") == 0) return (void *)mock_cg_ctx_create;
    if (strcmp(name, "CGContextRelease") == 0) return (void *)mock_cg_ctx_release;
    if (strcmp(name, "CGContextTranslateCTM") == 0) return (void *)mock_cg_translate;
    if (strcmp(name, "CGContextScaleCTM") == 0) return (void *)mock_cg_scale;
    if (strcmp(name, "CGContextSaveGState") == 0) return (void *)mock_cg_save;
    if (strcmp(name, "CGContextRestoreGState") == 0) return (void *)mock_cg_restore;
    if (strcmp(name, "CGBitmapContextCreateImage") == 0) return (void *)mock_cg_create_image;
    if (strcmp(name, "CGImageRelease") == 0) return (void *)mock_cg_image_release;
    return NULL;
}

static const snapshot_test_ops_t g_ops = {
    .dlsym_default = mock_dlsym,
    .getenv_fn = test_getenv,
    .now_ns = test_now_ns,
    .log_fn = test_log,
    .alloc_buf = test_alloc_buf,
    .free_buf = test_free_buf,
};

static void reset_all(void) {
    snapshot_test_reset();
    snapshot_test_configure(&g_ops);
    g_env_snapshot = NULL;
    g_env_trace_windows = NULL;
    g_env_nav_recovery = NULL;
    g_internal_visible = NULL;
    g_internal_queries = 0;
    g_presentation_reads = 0;
    g_now_ns = 0;
    g_dlsym_calls = 0;
    g_dispatch_after_calls = 0;
    g_last_dispatch_when = 0;
    g_last_dispatch_cb = NULL;
    g_last_dispatch_ctx = NULL;
    g_shared_app = NULL;
    g_main_screen = NULL;
    g_pending_layout = NULL;
    g_render_count = 0;
    g_call_seq_n = 0;
    g_flush_calls = 0;
    g_layout_calls = 0;
    g_vc_layout_calls = 0;
    g_present_calls = 0;
    g_present_rc = 0;
    g_present_w = g_present_h = g_present_stride = 0;
    free(g_present_copy);
    g_present_copy = NULL;
    g_present_copy_bytes = 0;
    g_pool_push_calls = 0;
    g_pool_pop_calls = 0;
    g_views_n = 0;
    reset_log();
}

/* Count exact-color pixels in a buffer rect. Buffer rows are
 * bottom-origin (row 0 = canvas y 0). */
static uint32_t count_color_in_rect(uint32_t color, int x0, int y0,
                                    int x1, int y1) {
    uint32_t n = 0;
    uint32_t row_px;
    int x, y;
    if (!g_present_copy || g_present_w == 0 || g_present_h == 0) return 0;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)g_present_w) x1 = (int)g_present_w;
    if (y1 > (int)g_present_h) y1 = (int)g_present_h;
    row_px = g_present_stride / 4;
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            if (g_present_copy[(size_t)y * row_px + (size_t)x] == color) n++;
        }
    }
    return n;
}

/* Same, for a UIKit point rect at the given scale and canvas height. */
static uint32_t count_color_in_pt_rect(uint32_t color, double px0,
                                       double py0, double px1, double py1,
                                       double scale, uint32_t h) {
    int x0 = (int)(px0 * scale);
    int x1 = (int)(px1 * scale);
    int y0 = (int)((double)h - py1 * scale);
    int y1 = (int)((double)h - py0 * scale);
    return count_color_in_rect(color, x0, y0, x1, y1);
}

#define PARENT_PX 0xFF0000FFu
#define CHILD_PX  0xFF00FF00u
#define MENU_PX   0xFFFF0000u
#define BG_PX     0xFFDDDDDDu

static void test_tree_samples(mock_obj_t *app, mock_obj_t *win, mock_obj_t *outer) {
    reset_all();
    mock_obj_t stack = { .kind = KIND_ARRAY, .count = 1 };
    mock_obj_t list_layer = { .kind = KIND_LAYER, .alpha = 1 };
    mock_obj_t list_view = { .kind = KIND_VIEW, .layer = &list_layer, .win = win, .vc_name = "SettingsList" };
    mock_obj_t list = { .kind = KIND_VC, .view = &list_view, .vc_name = "ListVC" };
    mock_obj_t nav = { .kind = KIND_VC, .stack = &stack, .top = &list, .visible = &list, .vc_name = "InnerNav" };
    mock_obj_t children = { .kind = KIND_ARRAY, .count = 1, .items = { &nav } };
    mock_obj_t keys = { .kind = KIND_ARRAY, .count = 2 };
    mock_obj_t p = { .kind = KIND_LAYER, .alpha = 0.25f, .frame = {{300,0},{360,800}} };
    mock_obj_t wide = { .kind = KIND_ARRAY, .count = 30 };
    mock_obj_t dest_layer = { .kind = KIND_LAYER, .children = &wide, .presentation = &p,
                              .animation_keys = &keys, .alpha = 1, .frame = {{-0.5,0},{360,800}} };
    mock_obj_t dest_view = { .kind = KIND_VIEW, .layer = &dest_layer, .win = win, .vc_name = "Destination" };
    mock_obj_t dest = { .kind = KIND_VC, .view = &dest_view, .vc_name = "DetailVC" };
    mock_obj_t leaf = { .kind = KIND_LAYER, .contents = &leaf, .hidden = 1, .alpha = 0 };
    mock_obj_t coordinator = { .kind = KIND_NONE };
    for (unsigned i = 0; i < wide.count; i++) wide.items[i] = &leaf;
    list_layer.view = &list_view;
    dest_layer.view = &dest_view;
    outer->presented = NULL;
    outer->children = &children;
    g_shared_app = app;
    g_env_snapshot = "1";
    g_env_trace_windows = "tree:2,4,5";
    snapshot_init();
    snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "[snapshot] tree-") && !g_presentation_reads);
    snapshot_test_tick();
    CHECK(strstr(g_log_buf, "tree-nav frame=2") && strstr(g_log_buf, " nav=InnerNav@"));
    CHECK(strstr(g_log_buf, " stack=1 top=ListVC@") && strstr(g_log_buf, " visible=ListVC@"));
    CHECK(strstr(g_log_buf, " scope=top node=0") && strstr(g_log_buf, " delegate=SettingsList@"));
    int reads = g_presentation_reads;
    reset_log();
    nav.top = &dest;
    nav.transition = &coordinator;
    stack.count = 2;
    snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "[snapshot] tree-") && reads == g_presentation_reads);
    snapshot_test_tick();
    CHECK(strstr(g_log_buf, "tree-nav frame=4") && strstr(g_log_buf, " stack=2 top=DetailVC@"));
    CHECK(strstr(g_log_buf, " visible=ListVC@") && strstr(g_log_buf, " transition=NSObject@"));
    CHECK(strstr(g_log_buf, " topView=Destination@") && strstr(g_log_buf, " topWindow=UIWindow@"));
    CHECK(strstr(g_log_buf, " kids=30 frame10=-5,0,3600,8000 bounds10=0,0,0,0 hidden/opacity1000=0/1000"));
    CHECK(strstr(g_log_buf, " contents=0 animations=2 pFrame10=3000,0,3600,8000 pHidden/opacity1000=0/250"));
    CHECK(strstr(g_log_buf, " hidden/opacity1000=1/0 contents=1 animations=0 presentation=nil"));
    CHECK(count_substr(g_log_buf, " scope=top ") == 24 && strstr(g_log_buf, " capped=1\n"));
    CHECK(strstr(g_log_buf, " parent=0 index=29 "));
    dest.view = NULL;
    reset_log();
    snapshot_test_tick();
    CHECK(strstr(g_log_buf, " topView=nil topWindow=nil") && !strstr(g_log_buf, " scope=top "));
    CHECK(!g_internal_queries && g_present_calls == 5 && g_vc_layout_calls == 2);
    outer->children = NULL;

    const char *invalid[] = {"tree:1,", "tree:0", "tree:1,4294967296", "tree:1,2,3,4,5"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        reset_all();
        g_shared_app = app;
        g_env_snapshot = "1";
        g_env_trace_windows = invalid[i];
        snapshot_init();
        snapshot_test_tick();
        CHECK(strstr(g_log_buf, "invalid tree frames") && !g_presentation_reads);
    }
}

static void test_sheet_samples(mock_obj_t *app, mock_obj_t *win, mock_obj_t *outer) {
    reset_all();
    mock_obj_t host = {.kind = KIND_VIEW, .win = win, .superview = win, .alpha = 1,
                       .bounds = {{0,0},{360,760}}, .frame = {{0,40},{360,760}}};
    mock_obj_t field = {.kind = KIND_VIEW, .win = win, .superview = &host, .vc_name = "UITextField",
                        .bounds = {{10,5},{240,44}}, .frame = {{36,90},{240,44}}, .alpha = 0.75};
    mock_obj_t children = {.kind = KIND_ARRAY, .count = 1, .items = {&field}};
    mock_obj_t modal = {.kind = KIND_VC, .view = &host, .vc_name = "SheetVC"};
    outer->presented = NULL;
    g_shared_app = app;
    g_env_snapshot = "1";
    g_env_trace_windows = "sheet";
    snapshot_init();
    snapshot_test_tick();
    outer->presented = &modal;
    snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "tree-nav") && !g_internal_queries);
    snapshot_test_tick();
    CHECK(strstr(g_log_buf, "tree-nav frame=3") && strstr(g_log_buf, " safeTLBR10=200,0,340,0"));
    CHECK(strstr(g_log_buf, "sheet-view frame=3 node=0 parent=-1") && strstr(g_log_buf, " kids=0 bounds10=0,0,3600,7600"));
    CHECK(strstr(g_log_buf, "frame=3 source=render slot=0 win=UIWindow@") && g_internal_queries == 1);
    host.children = &children;
    reset_log();
    for (int i = 4; i <= 21; i++) snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "sheet-view"));
    snapshot_test_tick();
    CHECK(strstr(g_log_buf, "sheet-view frame=22 node=1 parent=0 index=0 view=UITextField@"));
    CHECK(strstr(g_log_buf, " bounds10=100,50,2400,440 inWindow10=360,1300,2400,440 hidden=0 alpha1000=750 clips=1 interaction=1"));
    CHECK(!host.frame_sets && !field.frame_sets && host.layout_calls == 2 && !field.layout_calls);
    outer->presented = NULL;
    snapshot_test_tick();
    outer->presented = &modal;
    snapshot_test_tick();
    outer->presented = NULL; /* A dismissed sheet must not dump an unrelated view. */
    reset_log();
    snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "tree-nav") && g_internal_queries == 2);
}

static void test_modal_settle_uses_attached_view(mock_obj_t *app, mock_obj_t *win, mock_obj_t *outer) {
    reset_all();
    mock_obj_t other_win = {.kind = KIND_WINDOW};
    mock_obj_t host = {.kind = KIND_VIEW, .bounds = {{0,0},{360,0}}};
    mock_obj_t modal = {.kind = KIND_VC, .vc_name = "SheetVC", .lazy_view = &host};
    g_shared_app = app;
    g_env_snapshot = "1";
    outer->presented = NULL;
    snapshot_init();
    snapshot_test_tick();
    int before = g_flush_calls;

    outer->presented = &modal; /* Controller relationship precedes load/attachment. */
    snapshot_test_tick();
    CHECK(!modal.view && !host.layout_calls);
    modal.view = &host; /* UIKit loaded it, still detached. */
    snapshot_test_tick();
    host.win = &other_win;
    snapshot_test_tick();
    host.win = win; /* Attached before the presentation container supplies its height. */
    snapshot_test_tick();
    snapshot_test_tick();
    CHECK(!host.layout_calls && g_flush_calls == before + 5 && g_present_calls == 6);
    CHECK(count_substr(g_log_buf, "reason=not-loaded") == 1 && count_substr(g_log_buf, "reason=detached") == 1 &&
          count_substr(g_log_buf, "reason=other-window") == 1 && count_substr(g_log_buf, "reason=empty-bounds") == 1);

    host.bounds.size.height = 780;
    snapshot_test_tick();
    CHECK(host.layout_calls == 1 && g_flush_calls == before + 7);
    snapshot_test_tick();
    snapshot_test_tick();
    CHECK(host.layout_calls == 2 && g_flush_calls == before + 10);

    /* Dismiss a second, still-unloaded presentation. It must never gain a view. */
    mock_obj_t replacement = {.kind = KIND_VC, .lazy_view = &host};
    outer->presented = &replacement;
    snapshot_test_tick();
    outer->presented = NULL;
    snapshot_test_tick();
    CHECK(!replacement.view && host.layout_calls == 2);
}

static void test_nav_recovery(mock_obj_t *app, mock_obj_t *win, mock_obj_t *outer) {
    /* The host's bounds origin is intentionally different from its frame. */
    test_rect_t bounds = {{12,-6},{360,800}}, full = {{0,0},{360,800}};
    test_rect_t zero = {{0,0},{0,0}};
    mock_obj_t layer = { .kind = KIND_LAYER }, animation = { .kind = KIND_ARRAY, .count = 1 };
    mock_obj_t host = { .kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = win,
                        .frame = {{7,23},{360,800}}, .bounds = bounds };
    mock_obj_t bridge = { .kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = &host };
    mock_obj_t adornment = { .kind = KIND_VIEW, .layer = &layer, .win = win, .superview = &host };
    mock_obj_t nav_view = { .kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = &bridge };
    mock_obj_t list = { .kind = KIND_VC, .view = &nav_view };
    mock_obj_t dest = { .kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = &nav_view };
    mock_obj_t detail = { .kind = KIND_VC, .view = &dest };
    mock_obj_t stack = { .kind = KIND_ARRAY, .items = {&list, &detail} };
    mock_obj_t nav = { .kind = KIND_VC, .vc_name = "SwiftUI.UIKitNavigationController", .view = &nav_view, .stack = &stack };
    mock_obj_t children = { .kind = KIND_ARRAY, .count = 1, .items = {&nav} };
    mock_obj_t *old_view = outer->view;
    outer->view = &host;
    outer->children = &children;
    outer->presented = NULL;
    host.children = &(mock_obj_t){ .kind = KIND_ARRAY, .count = 2, .items = {&adornment, &bridge} };
    bridge.fill_child = &nav_view;
    nav_view.fill_child = &dest;

    for (int enabled = 0; enabled <= 1; enabled++) {
        reset_all();
        g_env_nav_recovery = enabled ? "1" : NULL;
        g_env_snapshot = "1";
        g_shared_app = app;
        snapshot_init();

        /* A partial-width representable must never establish a fill contract. */
        stack.count = 1;
        nav.top = nav.visible = &list;
        bridge.frame = bounds;
        bridge.frame.size.width /= 2;
        bridge.bounds = nav_view.frame = nav_view.bounds = full;
        snapshot_test_tick();
        stack.count = 2;
        nav.top = nav.visible = &detail;
        bridge.bounds = nav_view.bounds = dest.bounds = zero;
        snapshot_test_tick(); snapshot_test_tick();
        CHECK(!bridge.frame_sets);

        stack.count = 1;
        nav.top = nav.visible = &list;
        bridge.frame = bounds;
        bridge.bounds = nav_view.frame = nav_view.bounds = full;
        snapshot_test_tick();
        stack.count = 2;
        nav.top = nav.visible = &detail;
        bridge.frame = bridge.bounds = nav_view.bounds = dest.bounds = zero;
        nav.transition = &animation;
        snapshot_test_tick(); snapshot_test_tick();
        nav.transition = NULL;
        nav.visible = &list;
        snapshot_test_tick(); snapshot_test_tick();
        nav.visible = &detail;
        nav_view.hidden = 1;
        snapshot_test_tick(); snapshot_test_tick();
        nav_view.hidden = 0;
        layer.animation_keys = &animation;
        snapshot_test_tick(); snapshot_test_tick();
        layer.animation_keys = NULL;
        bridge.transformed = 1;
        snapshot_test_tick(); snapshot_test_tick();
        bridge.transformed = 0;
        dest.win = NULL;
        snapshot_test_tick(); snapshot_test_tick();
        dest.win = win;
        snapshot_test_tick();
        CHECK(!bridge.frame_sets);
        snapshot_test_tick();
        CHECK(bridge.frame_sets == enabled);
        if (enabled) {
            CHECK(!memcmp(&bridge.frame, &bounds, sizeof(bounds)));
            CHECK(nav_view.bounds.size.width == 360 && dest.bounds.size.height == 800);
            CHECK(strstr(g_log_buf, "[snapshot] nav-geometry frame=") != NULL);
        }
        CHECK(!adornment.frame_sets && !adornment.bounds.size.width && !dest.frame_sets && !nav_view.frame_sets);
        /* No repeated writes if the layout owner declines the recovered size. */
        bridge.bounds = nav_view.bounds = dest.bounds = zero;
        snapshot_test_tick(); snapshot_test_tick();
        CHECK(bridge.frame_sets == enabled);
    }
    outer->view = old_view;
    outer->children = NULL;
}

static void test_collapsed_sheet(mock_obj_t *app, mock_obj_t *win, mock_obj_t *outer) {
    /* Same geometry as the failing tree, with nonzero bounds origin to catch
     * accidental use of window coordinates. Only UIKit lays out descendants. */
    test_rect_t bounds = {{4, -6}, {360, 780}}, centered = {{184, 384}, {0, 0}};
    enum { REPAIR, DISABLED, HEALTHY, FIXED_CONTENT, REPLACED, OWNER_LAYOUT };
    for (int scenario = REPAIR; scenario <= OWNER_LAYOUT; scenario++) {
        reset_all();
        mock_obj_t layer = {.kind = KIND_LAYER}, animator = {.kind = KIND_ARRAY, .count = 1};
        mock_obj_t host_layer = {.kind = KIND_LAYER, .children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&layer}}};
        mock_obj_t host = {.kind = KIND_VIEW, .win = win, .superview = win, .layer = &host_layer, .alpha = 1,
                           .bounds = bounds, .frame = {{0, 20}, {360, 780}}, .fits_proposal = scenario != FIXED_CONTENT};
        mock_obj_t bridge = {.kind = KIND_VIEW, .win = win, .superview = &host, .layer = &layer, .alpha = 1, .frame = centered};
        mock_obj_t nav_view = {.kind = KIND_VIEW, .win = win, .superview = &bridge, .layer = &layer, .alpha = 1};
        mock_obj_t dest = {.kind = KIND_VIEW, .win = win, .superview = &nav_view, .layer = &layer, .alpha = 1};
        mock_obj_t top = {.kind = KIND_VC, .view = &dest, .vc_name = "_TtGC7SwiftUI32NavigationStackHostingControllerVS_7AnyView_"};
        mock_obj_t stack = {.kind = KIND_ARRAY, .count = 1, .items = {&top}};
        mock_obj_t nav = {.kind = KIND_VC, .view = &nav_view, .visible = &top, .top = &top, .stack = &stack,
                          .vc_name = "SwiftUI.UIKitNavigationController"};
        mock_obj_t sheet = {.kind = KIND_VC, .view = &host, .vc_name = "_TtGC7SwiftUI29PresentationHostingControllerVS_7AnyView_"};
        sheet.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&nav}};
        host.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&bridge}};
        bridge.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&nav_view}};
        bridge.fill_child = &nav_view;
        nav_view.fill_child = &dest;
        if (scenario == HEALTHY) bridge.frame = bridge.bounds = bounds;
        outer->presented = NULL;
        g_shared_app = app;
        g_env_snapshot = "1";
        g_env_nav_recovery = scenario == DISABLED ? NULL : "sheet";
        snapshot_init();
        snapshot_test_tick();
        outer->presented = &sheet;

        /* A nil inner coordinator alone doesn't make an outer sheet settled. */
        sheet.transition = &animator;
        for (int i = 0; i < 6; i++) snapshot_test_tick();
        sheet.transition = NULL;
        if (scenario == REPAIR) {
            nav.transition = &animator;
            snapshot_test_tick(); snapshot_test_tick();
            nav.transition = NULL;
            nav.visible = NULL;
            snapshot_test_tick(); snapshot_test_tick();
            nav.visible = &top;
            host.children->count = 2; /* Not the sheet's sole content. */
            snapshot_test_tick(); snapshot_test_tick();
            host.children->count = 1;
            host_layer.contents = &host_layer; /* The host itself is drawing content. */
            snapshot_test_tick(); snapshot_test_tick();
            host_layer.contents = NULL;
            dest.win = NULL;
            snapshot_test_tick(); snapshot_test_tick();
            dest.win = win;
            bridge.frame.origin.y--; /* Deliberately positioned zero-sized view. */
            snapshot_test_tick(); snapshot_test_tick();
            bridge.frame = centered;
            layer.animation_keys = &animator;
            snapshot_test_tick(); snapshot_test_tick();
            layer.animation_keys = NULL;
        }
        CHECK(!host.invalidations && !host.fit_calls && !bridge.frame_sets);
        snapshot_test_tick(); snapshot_test_tick();
        if (scenario == OWNER_LAYOUT) {
            CHECK(host.invalidations == 1 && !host.fit_calls);
            bridge.frame = bridge.bounds = nav_view.bounds = dest.bounds = bounds;
        }
        snapshot_test_tick(); snapshot_test_tick();
        if (scenario == REPLACED) {
            CHECK(host.fit_calls == 2 && !bridge.frame_sets);
            outer->presented = NULL; /* Measured sheet dismissed before application. */
        }
        for (int i = 0; i < 3; i++) snapshot_test_tick();
        CHECK(bridge.frame_sets == (scenario == REPAIR));
        int expected_fits = 0;
        if (scenario == FIXED_CONTENT) expected_fits = 1;
        if (scenario == REPAIR || scenario == REPLACED) expected_fits = 2;
        CHECK(host.fit_calls == expected_fits);
        CHECK(!host.frame_sets && !nav_view.frame_sets && !dest.frame_sets);
        if (scenario == REPAIR) {
            CHECK(!memcmp(&bridge.frame, &bounds, sizeof(bounds)) && dest.bounds.size.height == 780);
            CHECK(strstr(g_log_buf, "proposal10=0,0,3590,7790 fit10=0,0,3590,7790"));
            CHECK(strstr(g_log_buf, "bridgeFrame10=40,-60,3600,7800"));
            bridge.frame = centered;
            bridge.bounds = nav_view.bounds = dest.bounds = (test_rect_t){0};
            for (int i = 0; i < 6; i++) snapshot_test_tick();
            CHECK(host.invalidations == 1 && host.fit_calls == 2 && bridge.frame_sets == 1);
        }
        outer->presented = NULL;
    }
}

static void test_dismiss_samples(mock_obj_t *app, mock_obj_t *win) {
    reset_all();
    mock_obj_t *old_root = win->root_vc;
    mock_obj_t host = {.kind = KIND_VIEW, .win = win, .bounds = {{0,0},{360,800}}};
    mock_obj_t first = {.kind = KIND_VC, .vc_name = "FirstNav", .stack = &(mock_obj_t){.kind = KIND_ARRAY}};
    mock_obj_t visible = {.kind = KIND_VC, .vc_name = "ListVC", .view = &host};
    mock_obj_t second = {.kind = KIND_VC, .vc_name = "SecondNav", .stack = first.stack, .visible = &visible, .top = &visible};
    mock_obj_t tabs = {.kind = KIND_VC, .selected = &second, .tag = 1, .vc_name = "EmbeddedTabs"};
    tabs.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 2, .items = {&first, &second}};
    mock_obj_t root = {.kind = KIND_VC, .vc_name = "HostVC", .view = &host};
    root.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&tabs}};
    mock_obj_t sheet = {.kind = KIND_VC, .vc_name = "SheetVC", .view = &host};
    win->root_vc = &root;
    g_shared_app = app;
    g_env_snapshot = "1";
    g_env_trace_windows = "dismiss";
    snapshot_init();
    for (int i = 0; i < 10; i++) snapshot_test_tick();
    CHECK(strstr(g_log_buf, "tree-nav frame=10") && strstr(g_log_buf, " nav=SecondNav@") &&
          strstr(g_log_buf, " selected=SecondNav@") && strstr(g_log_buf, " selectedIndex=1"));
    reset_log();
    root.presented = &sheet;
    for (int i = 0; i < 24; i++) snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "tree-nav") && !strstr(g_log_buf, "root-view") && !g_internal_queries);
    root.presented = NULL;
    for (int i = 0; i < 20; i++) snapshot_test_tick();
    CHECK(!strstr(g_log_buf, "tree-nav"));
    tabs.selected = &first;
    tabs.tag = 0;
    snapshot_test_tick();
    CHECK(strstr(g_log_buf, "tree-nav frame=55") && strstr(g_log_buf, " selected=FirstNav@") &&
          strstr(g_log_buf, " nav=FirstNav@") && strstr(g_log_buf, " selectedIndex=0"));
    CHECK(strstr(g_log_buf, "root-view frame=55") && !host.frame_sets && !host.invalidations);
    win->root_vc = old_root;
}

static void test_sources_return(mock_obj_t *app, mock_obj_t *win) {
    /* kYlpCIuM: the bridge's good frame fills its 800 pt selected host;
     * the collapsed point is at y=376 (not 400), above a 49 pt tab bar. */
    test_rect_t full = {{0,0},{360,800}}, collapsed = {{180,376},{0,0}}, zero = {0};
    mock_obj_t *old_root = win->root_vc;
    enum { RESTORE, LATE_COLLAPSE, DISABLED, PARTIAL, TAB_SWITCH, TAB_REORDER, OTHER_TOP, NEW_BOUNDS, MOVED_BAR, OWNER_SIZED,
           WRONG_MODAL, NO_MODAL, NEVER_ATTACHED, TRANSITION_TIMEOUT, INTERRUPTED };
    for (int scenario = RESTORE; scenario <= INTERRUPTED; scenario++) {
        reset_all();
        mock_obj_t layer = {.kind = KIND_LAYER};
        mock_obj_t host_layer = {.kind = KIND_LAYER, .children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&layer}}};
        mock_obj_t host = {.kind = KIND_VIEW, .layer = &host_layer, .alpha = 1, .win = win, .superview = win, .bounds = full};
        mock_obj_t bridge = {.kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = &host, .frame = full, .bounds = full};
        mock_obj_t nav_view = {.kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = &bridge, .frame = full, .bounds = full};
        mock_obj_t dest = {.kind = KIND_VIEW, .layer = &layer, .alpha = 1, .win = win, .superview = &nav_view, .bounds = full};
        host.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&bridge}};
        bridge.children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&nav_view}};
        bridge.fill_child = &nav_view;
        nav_view.fill_child = &dest;
        mock_obj_t top = {.kind = KIND_VC, .view = &dest, .vc_name = "_TtGC7SwiftUI32NavigationStackHostingControllerVS_7AnyView_"};
        mock_obj_t stack = {.kind = KIND_ARRAY, .count = 1, .items = {&top}};
        mock_obj_t nav = {.kind = KIND_VC, .view = &nav_view, .stack = &stack, .top = &top, .visible = &top,
                          .vc_name = "SwiftUI.UIKitNavigationController"};
        mock_obj_t selected = {.kind = KIND_VC, .view = &host, .vc_name = "SwiftUI.TabHostingController",
                               .children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&nav}}};
        mock_obj_t other_tab = selected, other_top = top; /* Same live views; different controller identity. */
        mock_obj_t bar = {.kind = KIND_VIEW, .win = win, .alpha = 1, .frame = {{0,751},{360,49}}};
        mock_obj_t tabs = {.kind = KIND_VC, .view = &host, .selected = &selected, .tab_bar = &bar,
                           .vc_name = "SwiftUI.UIKitTabBarController"};
        mock_obj_t root = {.kind = KIND_VC, .view = &host, .children = &(mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&tabs}}};
        mock_obj_t sheet_host = {.kind = KIND_VIEW, .win = win, .bounds = {{0,0},{360,780}}};
        mock_obj_t modal = {.kind = KIND_VC, .view = &sheet_host, .vc_name = "_TtGC7SwiftUI29PresentationHostingControllerVS_7AnyView_"};
        if (scenario == NEVER_ATTACHED) sheet_host.win = NULL;
        win->root_vc = &root;
        g_shared_app = app;
        g_env_snapshot = "1";
        g_env_nav_recovery = scenario == DISABLED ? NULL : "sheet";
        snapshot_init();
        snapshot_test_tick(); /* A past good frame alone isn't a contract. */
        if (scenario == PARTIAL) bridge.frame.size.height = 480;
        snapshot_test_tick();
        if (scenario == WRONG_MODAL) modal.vc_name = "OtherController";
        if (scenario != NO_MODAL) root.presented = &modal;
        snapshot_test_tick();
        bridge.frame = collapsed;
        bridge.bounds = nav_view.frame = nav_view.bounds = dest.bounds = zero;
        snapshot_test_tick(); snapshot_test_tick();
        CHECK(!host.invalidations && !bridge.frame_sets); /* Never repair a covered or unpresented tab. */
        if (scenario == OTHER_TOP) nav.top = nav.visible = stack.items[0] = &other_top;
        if (scenario == NEW_BOUNDS) host.bounds.size.width = 320;
        if (scenario == MOVED_BAR) bar.frame.origin.y = 760;
        if (scenario == TAB_SWITCH) tabs.selected = &other_tab;
        if (scenario == TAB_REORDER) tabs.tag = 2;
        if (scenario == RESTORE || scenario == TRANSITION_TIMEOUT) tabs.transition = &modal;
        root.presented = NULL;
        if (scenario == LATE_COLLAPSE) {
            bridge.frame = bridge.bounds = nav_view.frame = nav_view.bounds = dest.bounds = full;
            for (int i = 0; i < 19; i++) snapshot_test_tick();
            CHECK(!host.invalidations && !bridge.frame_sets);
            bridge.frame = collapsed;
            bridge.bounds = nav_view.frame = nav_view.bounds = dest.bounds = zero;
        }
        if (tabs.transition) {
            int delay = scenario == TRANSITION_TIMEOUT ? 34 : 3;
            for (int i = 0; i < delay; i++) snapshot_test_tick();
            CHECK(!host.invalidations && !bridge.frame_sets);
            tabs.transition = NULL;
        }
        snapshot_test_tick();
        if (scenario == OWNER_SIZED) {
            CHECK(host.invalidations == 1 && !bridge.frame_sets);
            bridge.frame = bridge.bounds = nav_view.frame = nav_view.bounds = dest.bounds = full;
        }
        if (scenario == INTERRUPTED) {
            CHECK(host.invalidations == 1);
            nav.transition = &modal;
            snapshot_test_tick();
            nav.transition = NULL;
        }
        snapshot_test_tick(); snapshot_test_tick();
        int repaired = scenario == RESTORE || scenario == LATE_COLLAPSE;
        CHECK(bridge.frame_sets == repaired);
        CHECK(!host.frame_sets && !nav_view.frame_sets && !dest.frame_sets && !bar.frame_sets && !host.fit_calls);
        if (repaired) {
            CHECK(!memcmp(&bridge.frame, &full, sizeof(full)) && dest.bounds.size.height == 800);
            CHECK(strstr(g_log_buf, "fullFrame=2 retryLayoutFrame10=1800,3760,0,0"));
            CHECK(strstr(g_log_buf, "restore10=0,0,3600,8000"));
            CHECK(strstr(g_log_buf, "bridgeFrame10=0,0,3600,8000 navBounds10=0,0,3600,8000 topBounds10=0,0,3600,8000"));
            bridge.frame = collapsed;
            bridge.bounds = nav_view.frame = nav_view.bounds = dest.bounds = zero;
            snapshot_test_tick(); snapshot_test_tick();
            CHECK(bridge.frame_sets == 1 && host.invalidations == 1);
        }
        if (scenario == PARTIAL) CHECK(strstr(g_log_buf, "tab-return baselineFrame=0\n"));
        win->root_vc = old_root;
    }
}

typedef struct {
    mock_obj_t layer, host_layer, host, bridge, nav_view, dest, top, stack, nav, vc;
    mock_obj_t host_kids, bridge_kids, vc_kids;
} mock_tab_slot_t;

static void init_mock_tab(mock_tab_slot_t *t, mock_obj_t *win, test_rect_t full) {
    memset(t, 0, sizeof(*t));
    t->layer = (mock_obj_t){.kind = KIND_LAYER};
    t->host_layer = (mock_obj_t){.kind = KIND_LAYER, .children = &(t->vc_kids)};
    t->host_kids = (mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&t->bridge}};
    t->bridge_kids = (mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&t->nav_view}};
    t->vc_kids = (mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&t->layer}};
    t->host = (mock_obj_t){.kind = KIND_VIEW, .layer = &t->host_layer, .alpha = 1, .win = win, .superview = win,
                           .bounds = full, .children = &t->host_kids};
    t->bridge = (mock_obj_t){.kind = KIND_VIEW, .layer = &t->layer, .alpha = 1, .win = win, .superview = &t->host,
                             .frame = full, .bounds = full, .children = &t->bridge_kids, .fill_child = &t->nav_view};
    t->nav_view = (mock_obj_t){.kind = KIND_VIEW, .layer = &t->layer, .alpha = 1, .win = win, .superview = &t->bridge,
                               .frame = full, .bounds = full, .fill_child = &t->dest};
    t->dest = (mock_obj_t){.kind = KIND_VIEW, .layer = &t->layer, .alpha = 1, .win = win, .superview = &t->nav_view,
                           .bounds = full};
    t->top = (mock_obj_t){.kind = KIND_VC, .view = &t->dest,
                          .vc_name = "_TtGC7SwiftUI32NavigationStackHostingControllerVS_7AnyView_"};
    t->stack = (mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&t->top}};
    t->nav = (mock_obj_t){.kind = KIND_VC, .view = &t->nav_view, .stack = &t->stack, .top = &t->top, .visible = &t->top,
                          .vc_name = "SwiftUI.UIKitNavigationController"};
    t->vc = (mock_obj_t){.kind = KIND_VC, .view = &t->host, .vc_name = "SwiftUI.TabHostingController"};
}

static void attach_mock_tab_nav(mock_tab_slot_t *t, mock_obj_t *nav_arr) {
    *nav_arr = (mock_obj_t){.kind = KIND_ARRAY, .count = 1, .items = {&t->nav}};
    t->vc.children = nav_arr;
}

static void collapse_mock_tab(mock_tab_slot_t *t, test_rect_t collapsed) {
    test_rect_t zero = {0};
    t->bridge.frame = collapsed;
    t->bridge.bounds = t->nav_view.frame = t->nav_view.bounds = t->dest.bounds = zero;
}

static void test_tab_switch_return(mock_obj_t *app, mock_obj_t *win) {
    /* Feather repeat tab switch (Sources -> Library -> Sources -> Library -> Sources):
     * returning to a previously full-sized tab collapses its sole navigation bridge
     * without any modal sheet. Recovery must work with IOSWINE_SNAPSHOT_NAV_RECOVERY
     * unset (e.g. GPU scanout runs) and even when g_frame_no is frozen by static
     * scene deduplication, while still honoring explicit =0 opt-out and invariants. */
    test_rect_t full = {{0,0},{360,800}}, collapsed = {{180,376},{0,0}};
    mock_obj_t *old_root = win->root_vc;
    double old_scale = win->screen ? win->screen->scale : 2.0;

    enum {
        ROUND_TRIP_DEFAULT, ROUND_TRIP_SHEET, OPT_OUT_ZERO, VIA_NON_STACK_TAB,
        FROZEN_FRAME_NO, LATE_COLLAPSE, PARTIAL, TAB_REORDER, OTHER_TOP,
        NEW_BOUNDS, MOVED_BAR, OWNER_SIZED, OWNER_DECLINED, TRANSITION_TIMEOUT,
        INTERRUPTED, NEVER_SEEN
    };
    for (int scenario = ROUND_TRIP_DEFAULT; scenario <= NEVER_SEEN; scenario++) {
        reset_all();
        mock_tab_slot_t tab0, tab1, unseen;
        mock_obj_t nav0_arr, nav1_arr, unseen_nav_arr;
        init_mock_tab(&tab0, win, full);
        init_mock_tab(&tab1, win, full);
        init_mock_tab(&unseen, win, full);
        attach_mock_tab_nav(&tab0, &nav0_arr);
        attach_mock_tab_nav(&tab1, &nav1_arr);
        attach_mock_tab_nav(&unseen, &unseen_nav_arr);
        mock_obj_t other_top = tab0.top;
        mock_obj_t settings_view = {.kind = KIND_VIEW, .win = win, .alpha = 1, .bounds = full};
        mock_obj_t settings_vc = {.kind = KIND_VC, .view = &settings_view, .vc_name = "PlainSettingsVC"};
        mock_obj_t bar = {.kind = KIND_VIEW, .win = win, .alpha = 1, .frame = {{0,751},{360,49}}};
        mock_obj_t tabs = {.kind = KIND_VC, .view = &tab0.host, .selected = &tab0.vc, .tag = 0, .tab_bar = &bar,
                           .vc_name = "SwiftUI.UIKitTabBarController"};
        mock_obj_t root_kids = {.kind = KIND_ARRAY, .count = 1, .items = {&tabs}};
        mock_obj_t root = {.kind = KIND_VC, .view = &tab0.host, .children = &root_kids, .vc_name = "RootHostVC"};
        mock_obj_t animator = {.kind = KIND_ARRAY, .count = 1};
        win->root_vc = &root;
        g_shared_app = app;
        g_env_snapshot = "1";
        if (scenario == ROUND_TRIP_SHEET) g_env_nav_recovery = "sheet";
        else if (scenario == OPT_OUT_ZERO) g_env_nav_recovery = "0";
        else g_env_nav_recovery = NULL;
        snapshot_init();

        /* Visit Tab 0 (Sources) while healthy. */
        snapshot_test_tick();
        if (scenario == PARTIAL) tab0.bridge.frame.size.height = 480;
        snapshot_test_tick();

        /* Switch away to Tab 1 (Library) or plain Settings tab. */
        if (scenario == VIA_NON_STACK_TAB) {
            tabs.selected = &settings_vc;
            tabs.tag = 2;
            snapshot_test_tick();
        } else {
            tabs.selected = &tab1.vc;
            tabs.tag = 1;
            snapshot_test_tick();
            snapshot_test_tick();
        }
        CHECK(!tab0.host.invalidations && !tab0.bridge.frame_sets && !tab1.bridge.frame_sets);

        /* Switch back to Tab 0 (or an unseen tab). */
        if (scenario == NEVER_SEEN) {
            collapse_mock_tab(&unseen, collapsed);
            tabs.selected = &unseen.vc;
            tabs.tag = 2;
            snapshot_test_tick(); snapshot_test_tick(); snapshot_test_tick();
            CHECK(!unseen.host.invalidations && !unseen.bridge.frame_sets);
            win->root_vc = old_root;
            continue;
        }
        tabs.selected = &tab0.vc;
        tabs.tag = scenario == TAB_REORDER ? 2 : 0;
        if (scenario == OTHER_TOP) tab0.nav.top = tab0.nav.visible = tab0.stack.items[0] = &other_top;
        if (scenario == NEW_BOUNDS) tab0.host.bounds.size.width = 320;
        if (scenario == MOVED_BAR) bar.frame.origin.y = 760;
        if (scenario != LATE_COLLAPSE) collapse_mock_tab(&tab0, collapsed);
        if (scenario == ROUND_TRIP_DEFAULT || scenario == TRANSITION_TIMEOUT) tabs.transition = &animator;

        if (scenario == LATE_COLLAPSE) {
            for (int i = 0; i < 19; i++) snapshot_test_tick();
            CHECK(!tab0.host.invalidations && !tab0.bridge.frame_sets);
            collapse_mock_tab(&tab0, collapsed);
        }
        if (tabs.transition) {
            int delay = scenario == TRANSITION_TIMEOUT ? 34 : 3;
            for (int i = 0; i < delay; i++) snapshot_test_tick();
            CHECK(!tab0.host.invalidations && !tab0.bridge.frame_sets);
            tabs.transition = NULL;
        }
        uint64_t frame_before = snapshot_frame_no();
        if (scenario == FROZEN_FRAME_NO && win->screen) win->screen->scale = 100.0;

        /* Tick 1 of settled return: setNeedsLayout retry. */
        snapshot_test_tick();
        if (scenario == OWNER_SIZED) {
            CHECK(tab0.host.invalidations == 1 && !tab0.bridge.frame_sets);
            tab0.bridge.frame = tab0.bridge.bounds = tab0.nav_view.frame = tab0.nav_view.bounds = tab0.dest.bounds = full;
        }
        if (scenario == INTERRUPTED) {
            CHECK(tab0.host.invalidations == 1);
            tab0.nav.transition = &animator;
            snapshot_test_tick();
            tab0.nav.transition = NULL;
        }
        /* Tick 2: setFrame: restore (if still collapsed). */
        snapshot_test_tick();
        if (scenario == OWNER_DECLINED) {
            /* Simulate layout owner re-collapsing bridge before verification tick. */
            CHECK(tab0.bridge.frame_sets == 1);
            g_pending_layout = NULL;
            collapse_mock_tab(&tab0, collapsed);
        }
        /* Tick 3: TAB_VERIFY observation. */
        snapshot_test_tick();
        if (scenario == FROZEN_FRAME_NO) {
            CHECK(snapshot_frame_no() == frame_before);
            if (win->screen) win->screen->scale = old_scale;
        }

        int repaired = scenario == ROUND_TRIP_DEFAULT || scenario == ROUND_TRIP_SHEET ||
                       scenario == VIA_NON_STACK_TAB || scenario == FROZEN_FRAME_NO ||
                       scenario == LATE_COLLAPSE;
        if (scenario == OWNER_DECLINED) {
            CHECK(tab0.bridge.frame_sets == 1);
            /* History entry was dropped on declined verify: switching away and back must not retry. */
            tabs.selected = &tab1.vc; tabs.tag = 1; snapshot_test_tick();
            tabs.selected = &tab0.vc; tabs.tag = 0; collapse_mock_tab(&tab0, collapsed);
            snapshot_test_tick(); snapshot_test_tick(); snapshot_test_tick();
            CHECK(tab0.bridge.frame_sets == 1 && tab0.host.invalidations == 1);
            win->root_vc = old_root;
            continue;
        }
        CHECK(tab0.bridge.frame_sets == repaired);
        CHECK(!tab0.host.frame_sets && !tab0.nav_view.frame_sets && !tab0.dest.frame_sets && !bar.frame_sets);
        if (repaired) {
            CHECK(!memcmp(&tab0.bridge.frame, &full, sizeof(full)) && tab0.dest.bounds.size.height == 800);
            CHECK(strstr(g_log_buf, "retryLayoutFrame10=1800,3760,0,0") != NULL);
            CHECK(strstr(g_log_buf, "restore10=0,0,3600,8000") != NULL);
            CHECK(strstr(g_log_buf, "bridgeFrame10=0,0,3600,8000 navBounds10=0,0,3600,8000 topBounds10=0,0,3600,8000") != NULL);
        }
        if (scenario == ROUND_TRIP_DEFAULT || scenario == ROUND_TRIP_SHEET) {
            /* Return to Tab 1 (Library) collapsed -> restored; then back to Tab 0 (Sources)
             * collapsed again -> restored a second time. */
            tabs.selected = &tab1.vc;
            tabs.tag = 1;
            collapse_mock_tab(&tab1, collapsed);
            snapshot_test_tick(); snapshot_test_tick(); snapshot_test_tick();
            CHECK(tab1.bridge.frame_sets == 1 && !memcmp(&tab1.bridge.frame, &full, sizeof(full)) &&
                  tab1.dest.bounds.size.height == 800);

            tabs.selected = &tab0.vc;
            tabs.tag = 0;
            collapse_mock_tab(&tab0, collapsed);
            snapshot_test_tick(); snapshot_test_tick(); snapshot_test_tick();
            CHECK(tab0.bridge.frame_sets == 2 && !memcmp(&tab0.bridge.frame, &full, sizeof(full)) &&
                  tab0.dest.bounds.size.height == 800);

            /* Collapse without switching tabs must NOT trigger repeated writes. */
            collapse_mock_tab(&tab0, collapsed);
            snapshot_test_tick(); snapshot_test_tick(); snapshot_test_tick();
            CHECK(tab0.bridge.frame_sets == 2 && tab0.host.invalidations == 2);
        }
        if (win->screen) win->screen->scale = old_scale;
        win->root_vc = old_root;
    }
}

int main(void) {
    /* Shared scene: tab bar -> nav controller -> Library (parent) /
     * Settings (child). Main window 360x800 pt @ 2.0 -> 720x1600. */
    mock_obj_t scr = { .kind = KIND_SCREEN, .scale = 2.0 };
    mock_obj_t l_parent = { .kind = KIND_LAYER, .tag = 11 };
    mock_obj_t l_child = { .kind = KIND_LAYER, .tag = 12 };
    mock_obj_t v_parent = {
        .kind = KIND_VIEW, .layer = &l_parent, .bg_px = BG_PX,
        .content_px = PARENT_PX,
        .content_rect = { {19.0, 53.0}, {181.0, 32.0} },
    };
    mock_obj_t v_child = {
        .kind = KIND_VIEW, .layer = &l_child, .bg_px = BG_PX,
        .content_px = CHILD_PX,
        .content_rect = { {19.0, 53.0}, {201.0, 32.0} },
    };
    mock_obj_t vc_parent = { .kind = KIND_VC, .vc_name = "LibraryVC", .view = &v_parent };
    mock_obj_t vc_child = { .kind = KIND_VC, .vc_name = "SettingsVC", .view = &v_child };
    mock_obj_t vc_nav = { .kind = KIND_VC, .vc_name = "NavVC", .top = &vc_parent };
    mock_obj_t vc_tab = { .kind = KIND_VC, .vc_name = "TabBarVC", .selected = &vc_nav };
    mock_obj_t l_main = { .kind = KIND_LAYER, .tag = 10, .is_window_layer = 1 };
    mock_obj_t w_main = {
        .kind = KIND_WINDOW, .hidden = 0, .alpha = 1.0,
        .bounds = { {0, 0}, {360, 800} }, .frame = { {0, 0}, {360, 800} },
        .level = 0.0, .screen = &scr, .layer = &l_main, .root_vc = &vc_tab,
    };
    mock_obj_t wins = { .kind = KIND_ARRAY, .count = 1, .items = { &w_main } };
    mock_obj_t scene = { .kind = KIND_SCENE, .items = { &wins } };
    mock_obj_t scenes_arr = { .kind = KIND_ARRAY, .count = 1, .items = { &scene } };
    mock_obj_t scenes_set = { .kind = KIND_SET, .items = { &scenes_arr } };
    mock_obj_t app = { .kind = KIND_APP, .scenes_set = &scenes_set,
                       .legacy_windows = NULL };
    uint32_t n_parent, n_child;
    int vc_layout_before;
    int i;

    l_main.win = &w_main;
    l_parent.view = &v_parent;
    l_child.view = &v_child;

    /* 1. Push: the transition tick itself carries the new content. */
    reset_all();
    g_env_snapshot = "1";
    reg_view(&v_parent);
    reg_view(&v_child);
    g_shared_app = &app;
    g_present_rc = 0;

    /* Tick 1: first sight of the top VC logs it and settles it. */
    snapshot_init();
    snapshot_test_tick();
    CHECK(g_present_calls == 1);
    CHECK(g_present_w == 720 && g_present_h == 1600);
    CHECK(strstr(g_log_buf, "[snapshot] frame 1 720x1600 windows=1 rc=0") != NULL);
    CHECK(strstr(g_log_buf, "[snapshot] nav top=LibraryVC prev=(none)") != NULL);
    CHECK(g_vc_layout_calls >= 1);
    CHECK(g_flush_calls >= 2);
    n_parent = count_color_in_pt_rect(PARENT_PX, 19.0, 53.0, 200.0, 85.0, 2.0, 1600);
    CHECK(n_parent > 1000);
    /* Commit order on a transition tick: flush, window layout,
     * VC-view layout, settle flush, render. */
    CHECK(g_call_seq_n == 5);
    CHECK(g_call_seq[0] == 1 && g_call_seq[1] == 2 && g_call_seq[2] == 4 &&
          g_call_seq[3] == 1 && g_call_seq[4] == 3);

    /* Push the Settings child; the transition tick must already
     * show its content (no one-tick white flash). */
    reset_log();
    g_call_seq_n = 0;
    vc_nav.top = &vc_child;
    snapshot_test_tick();
    CHECK(g_present_calls == 2);
    CHECK(strstr(g_log_buf, "[snapshot] nav top=SettingsVC prev=LibraryVC") != NULL);
    CHECK(g_vc_layout_calls >= 2);
    n_child = count_color_in_pt_rect(CHILD_PX, 19.0, 53.0, 220.0, 85.0, 2.0, 1600);
    n_parent = count_color_in_pt_rect(PARENT_PX, 19.0, 53.0, 200.0, 85.0, 2.0, 1600);
    CHECK(n_child > 1000);
    CHECK(n_parent == 0);
    CHECK(g_call_seq_n == 5);
    CHECK(g_call_seq[0] == 1 && g_call_seq[1] == 2 && g_call_seq[2] == 4 &&
          g_call_seq[3] == 1 && g_call_seq[4] == 3);

    /* Tick 3: no top change, but the armed settle tick still lays
     * the top view out and flushes once more. */
    vc_layout_before = g_vc_layout_calls;
    snapshot_test_tick();
    CHECK(g_present_calls == 3);
    CHECK(g_vc_layout_calls > vc_layout_before);
    n_child = count_color_in_pt_rect(CHILD_PX, 19.0, 53.0, 220.0, 85.0, 2.0, 1600);
    CHECK(n_child > 1000);

    /* 2. Pop: the parent returns, the child layers are gone. */
    reset_log();
    vc_nav.top = &vc_parent;
    snapshot_test_tick();
    CHECK(g_present_calls == 4);
    CHECK(strstr(g_log_buf, "[snapshot] nav top=LibraryVC prev=SettingsVC") != NULL);
    n_parent = count_color_in_pt_rect(PARENT_PX, 19.0, 53.0, 200.0, 85.0, 2.0, 1600);
    n_child = count_color_in_pt_rect(CHILD_PX, 19.0, 53.0, 220.0, 85.0, 2.0, 1600);
    CHECK(n_parent > 1000);
    CHECK(n_child == 0);

    /* 3. Ten push/pop cycles: no stuck state, frames keep coming,
     * content follows the top every time. */
    reset_log();
    for (i = 0; i < 10; i++) {
        vc_nav.top = (i % 2 == 0) ? &vc_child : &vc_parent;
        snapshot_test_tick();
        CHECK(g_present_calls == 5 + i);
        n_child = count_color_in_pt_rect(CHILD_PX, 19.0, 53.0, 220.0, 85.0, 2.0, 1600);
        n_parent = count_color_in_pt_rect(PARENT_PX, 19.0, 53.0, 200.0, 85.0, 2.0, 1600);
        if (i % 2 == 0) {
            CHECK(n_child > 1000);
            CHECK(n_parent == 0);
        } else {
            CHECK(n_parent > 1000);
            CHECK(n_child == 0);
        }
    }
    CHECK(count_substr(g_log_buf, "[snapshot] nav top=") == 10);
    CHECK(count_substr(g_log_buf, "[snapshot] window ") == 0 && g_internal_queries == 0);

    /* 4. Menu present/dismiss: the menu renders once (dedup across
     * scene.windows and app.windows), then is gone; a hidden or
     * zero-alpha menu window is skipped by the pump. */
    reset_all();
    g_env_snapshot = "1";
    g_env_trace_windows = "1";
    reg_view(&v_parent);
    reg_view(&v_child);
    {
        mock_obj_t l_menu = { .kind = KIND_LAYER, .tag = 20,
                              .menu_px = MENU_PX,
                              .menu_rect = { {100.0, 300.0}, {200.0, 200.0} } };
        mock_obj_t w_menu = {
            .kind = KIND_WINDOW, .hidden = 0, .alpha = 1.0,
            .bounds = { {0, 0}, {360, 800} }, .frame = { {0, 0}, {360, 800} },
            .level = 2000.0, .screen = &scr, .layer = &l_menu, .vc_name = "OverlayWindow",
        };
        mock_obj_t wins2 = { .kind = KIND_ARRAY, .count = 2,
                             .items = { &w_main, &w_menu } };
        mock_obj_t legacy2 = { .kind = KIND_ARRAY, .count = 1,
                               .items = { &w_menu } }; /* dup: dedup check */
        mock_obj_t visible = { .kind = KIND_ARRAY, .count = 2, .items = { &w_main, &w_menu } };
        mock_obj_t scene2 = { .kind = KIND_SCENE, .items = { &wins2 } };
        mock_obj_t scenes_arr2 = { .kind = KIND_ARRAY, .count = 1, .items = { &scene2 } };
        mock_obj_t scenes_set2 = { .kind = KIND_SET, .items = { &scenes_arr2 } };
        mock_obj_t app2 = { .kind = KIND_APP, .scenes_set = &scenes_set2,
                            .legacy_windows = &legacy2 };
        uint32_t n_menu;
        int menu_renders;
        int r;
        g_shared_app = &app2;
        g_internal_visible = &visible;
        v_parent.win = &w_main;
        g_present_rc = 0;
        vc_nav.top = &vc_parent;
        v_parent.laid_out = 0;
        v_parent.committed = 0;

        /* Present: menu renders exactly once, on top of the parent. */
        snapshot_init();
        snapshot_test_tick();
        CHECK(g_present_calls == 1);
        CHECK(strstr(g_log_buf, "[snapshot] frame 1 720x1600 windows=2 rc=0") != NULL);
        CHECK(strstr(g_log_buf, "source=render slot=0 win=UIWindow@") != NULL);
        CHECK(strstr(g_log_buf, "source=render slot=1 win=OverlayWindow@") != NULL);
        CHECK(strstr(g_log_buf, " layer=CALayer@") != NULL && strstr(g_log_buf, " ownerSlot=0\n") != NULL);
        CHECK(strstr(g_log_buf, "source=internal-visible") == NULL && g_internal_queries == 1);
        CHECK(strstr(g_log_buf, "inventory frame=1 internalVisible=2 omitted=0\n") != NULL);
        n_menu = count_color_in_pt_rect(MENU_PX, 100.0, 300.0, 300.0, 500.0, 2.0, 1600);
        CHECK(n_menu > 10000);
        menu_renders = 0;
        for (r = 0; r < g_render_count; r++) {
            if (g_render_order[r] == 20) menu_renders++;
        }
        CHECK(menu_renders == 1);
        n_parent = count_color_in_pt_rect(PARENT_PX, 19.0, 53.0, 200.0, 85.0, 2.0, 1600);
        CHECK(n_parent > 1000);

        /* Dismiss: the window leaves both arrays, the menu is gone. */
        reset_log();
        wins2.count = 1;
        legacy2.count = 0;
        visible.count = 1;
        snapshot_test_tick();
        CHECK(g_present_calls == 2);
        CHECK(strstr(g_log_buf, "[snapshot] frame 2 720x1600 windows=1 rc=0") != NULL);
        n_menu = count_color_in_pt_rect(MENU_PX, 100.0, 300.0, 300.0, 500.0, 2.0, 1600);
        CHECK(n_menu == 0);

        /* Hidden menu left in the array is skipped by the pump. */
        reset_log();
        w_menu.hidden = 1;
        wins2.count = 2;
        snapshot_test_tick();
        CHECK(g_present_calls == 3);
        CHECK(strstr(g_log_buf, "[snapshot] frame 3 720x1600 windows=1 rc=0") != NULL);
        n_menu = count_color_in_pt_rect(MENU_PX, 100.0, 300.0, 300.0, 500.0, 2.0, 1600);
        CHECK(n_menu == 0);

        /* Zero-alpha menu is skipped the same way. */
        reset_log();
        w_menu.hidden = 0;
        w_menu.alpha = 0.0;
        snapshot_test_tick();
        CHECK(g_present_calls == 4);
        CHECK(strstr(g_log_buf, "[snapshot] frame 4 720x1600 windows=1 rc=0") != NULL);
        n_menu = count_color_in_pt_rect(MENU_PX, 100.0, 300.0, 300.0, 500.0, 2.0, 1600);
        CHECK(n_menu == 0);

        /* The presented view is attached to an internal overlay missing from
         * both public lists. The trace identifies it without rendering it. */
        mock_obj_t v_popup = { .kind = KIND_VIEW, .win = &w_menu, .layer = &l_menu };
        mock_obj_t vc_popup = { .kind = KIND_VC, .vc_name = "PopupVC", .view = &v_popup };
        vc_parent.presented = &vc_popup;
        w_menu.alpha = 1.0;
        wins2.count = 1;
        visible.count = 2;
        reset_log();
        g_render_count = 0;
        snapshot_test_tick();
        CHECK(strstr(g_log_buf, "frame=5 source=internal-visible slot=omitted win=OverlayWindow@") != NULL);
        CHECK(strstr(g_log_buf, "inventory frame=5 internalVisible=2 omitted=1\n") != NULL);
        CHECK(strstr(g_log_buf, " top=PopupVC@") != NULL && strstr(g_log_buf, " ownerSlot=omitted\n") != NULL);
        CHECK(g_render_count == 1 && g_render_order[0] == l_main.tag);

        legacy2.count = 1;
        reset_log();
        snapshot_test_tick();
        CHECK(strstr(g_log_buf, "frame=6 source=render slot=1 win=OverlayWindow@") != NULL);
        CHECK(strstr(g_log_buf, " ownerSlot=1\n") != NULL && strstr(g_log_buf, "slot=omitted") == NULL);

        v_popup.win = NULL;
        g_internal_visible = NULL;
        reset_log();
        snapshot_test_tick();
        CHECK(strstr(g_log_buf, " ownerSlot=detached\n") != NULL);
        CHECK(strstr(g_log_buf, "inventory frame=7 internalVisible=unavailable\n") != NULL);
        CHECK(g_presentation_reads == 0);
    }

    test_tree_samples(&app, &w_main, &vc_parent);
    test_sheet_samples(&app, &w_main, &vc_parent);
    test_modal_settle_uses_attached_view(&app, &w_main, &vc_parent);
    test_nav_recovery(&app, &w_main, &vc_parent);
    test_collapsed_sheet(&app, &w_main, &vc_parent);
    test_dismiss_samples(&app, &w_main);
    test_sources_return(&app, &w_main);
    test_tab_switch_return(&app, &w_main);
    snapshot_test_reset();
    printf("navigation_test: %d checks, 0 failures\n", g_checks);
    return 0;
}
