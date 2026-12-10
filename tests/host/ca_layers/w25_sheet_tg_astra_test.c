/* SPDX-License-Identifier: MIT
 * Wave 25 (092) host regression suite covering all real-world rendering,
 * 60-120fps modal sheet, Telegram crash/animation/navbar, and Astra 092 fixes:
 *   1. Live 2-corner continuous modal sheet (maskedCorners=0x3) -> inline GPU rounded rect (0 fallbacks), exact strict.
 *   2. Live filterless captureOnly CABackdropLayer (_UILumaTrackingBackdropView) -> no-op (0 declines).
 *   3. Background 1.00->0.92 scale animation: continuous-fill, continuous-clip, shadow, border, layer-mask -> 0 extra uploads.
 *   4. Telegram chat-open SIGTRAP fix: custom initWithLayer: subclass NEVER triggers presentationLayer.sublayers / initWithLayer:.
 *   5. Telegram CASpringAnimation:sublayerTransform + planar 2D scale+translate pivot math + Astra #17 pure XY translation.
 *   6. Telegram CAPortalLayer matchesPosition=YES + hidesSourceLayer rollback + CASDFLayer bounded extent.
 *   7. Astra quick wins: #4 CAMatchMoveAnimation, #7 lightenSourceOver leaf, #10 material/matrix 1/32 quantization,
 *      #15 disabled bgFilters/filters, #16 zero-coverage vibrant leaf, #18 group-opacity pixel-center disjoint,
 *      #34 ca_texture_find single-slot eviction preservation.
 */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    C_BASE = 0,
    C_WINDOW,
    C_SHAPE,
    C_BACKDROP,
    C_PORTAL,
    C_METAL,
    C_SDF,
    C_MEDIA_PLAYER, /* custom Swift CALayer overriding initWithLayer: */
    C_LABEL,
    C_UIVIEW,
    C_FILTER,
    C_STRING,
    C_NUMBER,
    C_VALUE,
    C_ARRAY,
    C_PROP_ANIM,
    C_GROUP_ANIM,
    C_MATCH_MOVE,
    C_IMAGE,
    C_COLOR,
    C_PATH,
    C_TRANSFORM,   /* CATransformLayer */
    C_LAYOUT_ONLY, /* Spotify Encore LayoutOnlyLayer : CATransformLayer */
    C_COUNT
};
static int cls_tags[C_COUNT];
static int imp_base_copy_init, imp_custom_copy_init;

typedef struct mock_path {
    int refs;
    int empty;
    int is_rect;
    int is_circle;
    ca_rect box;
    size_t elements;
} mock_path;

typedef struct obj {
    void *cls;
    const char *cname;
    const char *utf8;
    size_t tid;
    int refs;
    int is_presentation;
    int is_custom_copy_init;
    /* layer */
    ca_rect bounds, frame, crect, ccenter;
    ca_point anchor;
    ca_transform xform, sub_xform;
    ca_affine cxform;
    float opacity, shadow;
    double radius, scale, border, border_offset, z, shadow_radius, zoom;
    ca_size shadow_offset;
    size_t masked_corners;
    unsigned edge_aa;
    unsigned char hidden, clips, group, flipped, uses_radii, enabled, capture_only, needs_display;
    unsigned char portal_pos, portal_xform, portal_opacity, portal_hides, portal_backdrop;
    float portal_scale;
    struct obj *parent, *delegate, *bg, *contents, *mult, *swizzle, *composite;
    struct obj *filters, *bg_filters, *mask, *border_color, *shadow_color;
    struct obj *corner_curve, *gravity_str, *anims, *presentation, *portal_source;
    struct obj *subs;
    mock_path *shadow_path, *path;
    struct obj *fill_color, *stroke_color, *fill_rule;
    double line_width;
    /* label / delegate */
    struct obj *text_val;
    /* filter / anim / value / number */
    struct obj *filter_type, *radius_val, *amount_val, *values_val, *matrix_val, *aware_val, *color_val;
    struct obj *key_path, *group_anims;
    double num;
    ca_color_matrix mat;
    const char *objc_type;
    /* color */
    double rgba[4];
    /* image */
    size_t iw, ih;
    unsigned char is_mask;
    uint32_t alpha_info;
    uint8_t own_alpha; /* alpha painted by drawInContext: */
    /* array */
    struct obj *items[32];
    size_t count;
} obj;

static const ca_transform id_xform = {.cell = {[0] = 1, [5] = 1, [10] = 1, [15] = 1}};
static const ca_affine id_affine = {1, 0, 0, 1, 0, 0};

static obj s_circular = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "circular"};
static obj s_continuous = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "continuous"};
static obj s_resize = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "resize"};
static obj s_nonzero = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "non-zero"};
static obj s_blur = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "gaussianBlur"};
static obj s_sat = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "colorSaturate"};
static obj s_bright = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "colorBrightness"};
static obj s_cmat = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "colorMatrix"};
static obj s_vibrant = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "vibrantColorMatrix"};
static obj s_lighten = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "lightenSourceOver"};

static obj c_white = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {1, 1, 1, 1}};
static obj c_red = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {1, 0, 0, 1}};
static obj c_blue = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {0, 0, 1, 1}};
static obj c_gray = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {0.4, 0.4, 0.4, 1}};
static obj c_shadow = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {0, 0, 0, 0.5}};
static obj c_black = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {0, 0, 0, 1}};

static uint32_t g_next_tex = 1000, g_next_mat = 500, g_next_vib = 800;
static unsigned g_uploads, g_releases, g_mat_regs, g_vib_regs, g_render_calls;
static size_t g_max_render_w, g_max_render_h;
static void *g_last_rendered_layer;
static int g_trap_pres_subs, g_trap_custom_pres;

const char *lsk_getenv(const char *k) {
    if (equal(k, "FEATUREFLAGS_DISABLED"))
        return "SwiftUI/Solarium";
    return NULL;
}
int present_connected(void) { return 1; }
int present_init_timeout(uint32_t w, uint32_t h, int ms) { (void)w; (void)h; (void)ms; return 0; }
int present_pump(void) { return 0; }
int present_get_visibility(isws_visibility_t *v) { (void)v; return 0; }
uint64_t present_info_revision(void) { return 0; }
uint32_t present_stride(void) { return 1080 * 4; }
uint32_t present_height(void) { return 2400; }
int64_t present_now_ns(void) { return 1000000; }
void present_shutdown(void) {}

int ca_layer_connect(const char *s) { (void)s; return 1; }
void ca_layer_disconnect(void) {}
int ca_layer_configure_scanout(uint32_t w, uint32_t h) { (void)w; (void)h; return 1; }
int ca_layer_upload(uint32_t w, uint32_t h, const void *px, uint32_t *out) {
    (void)w; (void)h; (void)px;
    ++g_uploads;
    *out = ++g_next_tex;
    return 1;
}
int ca_layer_upload_batch(const ca_layer_upload_entry *e, size_t n, uint32_t *out) {
    (void)e;
    g_uploads += (unsigned)n;
    for (size_t i = 0; i < n; ++i)
        out[i] = ++g_next_tex;
    return 1;
}
int ca_layer_release(uint32_t id) { (void)id; ++g_releases; return 1; }
int ca_layer_release_many(const uint32_t *ids, size_t n) {
    (void)ids; g_releases += (unsigned)n; return 1;
}
int ca_layer_register_matrix(const float c[20], uint32_t *out) {
    (void)c; ++g_vib_regs; *out = ++g_next_vib; return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *m, uint32_t *out) {
    (void)m; ++g_mat_regs; *out = ++g_next_mat; return 1;
}
int ca_layer_presenter_busy(int64_t now_ns) { (void)now_ns; return 0; }
int ca_layer_submit(const void *p, size_t n, void *r, size_t rn) {
    (void)p; (void)n;
    if (r && rn == 4) *(uint32_t *)r = 0;
    return 1;
}

static obj make_layer(unsigned cid, const char *name, double x, double y, double w, double h) {
    return (obj){
        .cls = &cls_tags[cid],
        .cname = name,
        .bounds = {0, 0, w, h},
        .frame = {x, y, w, h},
        .anchor = {0.5, 0.5},
        .crect = {0, 0, 1, 1},
        .ccenter = {0, 0, 1, 1},
        .xform = id_xform,
        .sub_xform = id_xform,
        .cxform = id_affine,
        .opacity = 1.0f,
        .scale = 3.0,
        .group = 1,
        .enabled = 1,
        .masked_corners = 15u,
        .edge_aa = 15u,
        .portal_scale = 1.0f,
        .corner_curve = &s_circular,
        .gravity_str = &s_resize,
        .fill_rule = &s_nonzero,
    };
}

static void attach(obj *parent, obj *arr, obj *child) {
    child->parent = parent;
    arr->cls = &cls_tags[C_ARRAY];
    arr->items[arr->count++] = child;
    parent->subs = arr;
}

/* Minimal software bitmap context supporting drawInContext, renderInContext, paths, masks. */
typedef struct mock_ctx {
    uint8_t *buf;
    size_t w, h, bpr;
    int alpha_only;
    double fill_a, stroke_a;
    double sx, sy, tx, ty;
    mock_path *cur_path;
} mock_ctx;

static void *m_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t bpr, void *cs, uint32_t flags) {
    (void)bpc; (void)cs;
    mock_ctx *c = calloc(1, sizeof(*c));
    assert(c);
    c->buf = buf;
    c->w = w;
    c->h = h;
    c->bpr = bpr;
    c->alpha_only = (flags == 7u);
    c->sx = 1.0;
    c->sy = 1.0;
    return c;
}
static void m_ctx_release(void *p) { free(p); }
static void m_clear(void *p, ca_rect r) {
    (void)r;
    mock_ctx *c = p;
    memset(c->buf, 0, c->h * c->bpr);
}
static void m_save(void *p) { (void)p; }
static void m_restore(void *p) { (void)p; }
static void m_clip(void *p) { (void)p; }
static void m_clip_rect(void *p, ca_rect r) { (void)p; (void)r; }
static void m_set_alpha(void *p, double a) { ((mock_ctx *)p)->fill_a = a; }
static void m_translate(void *p, double x, double y) {
    mock_ctx *c = p;
    c->tx += x * c->sx;
    c->ty += y * c->sy;
}
static void m_scale(void *p, double x, double y) {
    mock_ctx *c = p;
    c->sx *= x;
    c->sy *= y;
}
static void m_concat(void *p, ca_affine t) {
    mock_ctx *c = p;
    c->tx += t.tx;
    c->ty += t.ty;
    c->sx = t.a;
    c->sy = t.d;
}
static void m_fill_color(void *p, double r, double g, double b, double a) {
    (void)r; (void)g; (void)b;
    ((mock_ctx *)p)->fill_a = a;
}
static void m_stroke_color(void *p, double r, double g, double b, double a) {
    (void)r; (void)g; (void)b;
    ((mock_ctx *)p)->stroke_a = a;
}
static void m_line_width(void *p, double w) { (void)p; (void)w; }
static void m_fill_rect(void *p, ca_rect r) {
    (void)r;
    mock_ctx *c = p;
    uint8_t a = (uint8_t)(c->fill_a * 255.0 + 0.5);
    if (c->alpha_only) {
        memset(c->buf, a, c->w * c->h);
    } else {
        for (size_t i = 0; i < c->w * c->h; ++i) {
            c->buf[4 * i + 0] = a;
            c->buf[4 * i + 1] = a;
            c->buf[4 * i + 2] = a;
            c->buf[4 * i + 3] = a;
        }
    }
}
static void m_clip_mask(void *p, ca_rect r, void *img) { (void)p; (void)r; (void)img; }
static void m_draw_image(void *p, ca_rect r, void *img) {
    (void)r; (void)img;
    mock_ctx *c = p;
    if (c->alpha_only) {
        memset(c->buf, 255, c->w * c->h);
    } else {
        memset(c->buf, 255, c->w * c->h * 4);
    }
}
static void m_add_path(void *p, void *path) { ((mock_ctx *)p)->cur_path = path; }
static void m_draw_path(void *p, int mode) {
    mock_ctx *c = p;
    uint8_t a = (uint8_t)((mode == 2 ? c->stroke_a : c->fill_a) * 255.0 + 0.5);
    if (!a) a = 255;
    if (c->alpha_only) {
        memset(c->buf, a, c->w * c->h);
    } else {
        for (size_t i = 0; i < c->w * c->h; ++i) {
            c->buf[4 * i + 0] = a;
            c->buf[4 * i + 1] = a;
            c->buf[4 * i + 2] = a;
            c->buf[4 * i + 3] = a;
        }
    }
}
static unsigned char m_path_empty(void *p) { return !p || ((mock_path *)p)->empty; }
static unsigned char m_path_rect(void *p, ca_rect *r) {
    mock_path *mp = p;
    if (!mp || !mp->is_rect)
        return 0;
    if (r) *r = mp->box;
    return 1;
}
static ca_rect m_path_bounds(void *p) { return ((mock_path *)p)->box; }
static size_t m_path_elements(void *p) { return ((mock_path *)p)->elements; }
static void *m_copy_path(void *p) {
    mock_path *mp = malloc(sizeof(*mp));
    assert(mp);
    *mp = *(mock_path *)p;
    mp->refs = 1;
    return mp;
}
static unsigned char m_paths_equal(void *a, void *b) {
    mock_path *pa = a, *pb = b;
    return pa->empty == pb->empty && pa->is_rect == pb->is_rect && pa->is_circle == pb->is_circle &&
           !memcmp(&pa->box, &pb->box, sizeof(pa->box)) && pa->elements == pb->elements;
}
static void *m_synth_path(ca_rect r, double rx, double ry, const void *t) {
    (void)rx; (void)ry; (void)t;
    mock_path *mp = calloc(1, sizeof(*mp));
    assert(mp);
    mp->refs = 1;
    mp->box = r;
    mp->elements = 8;
    return mp;
}

static const char *m_class_name(void *o) { return o ? ((obj *)o)->cname : "nil"; }
static size_t m_type_id(void *o) { return o ? ((obj *)o)->tid : 0; }
static void *m_retain(void *o) {
    if (!o) return NULL;
    ++((obj *)o)->refs;
    return o;
}

/* Track heap mock_paths cleanly so ASan sees 0 leaks. */
static mock_path *heap_paths[256];
static unsigned heap_path_count;
static void *m_track_path(mock_path *mp) {
    assert(heap_path_count < 256);
    heap_paths[heap_path_count++] = mp;
    return mp;
}
static void *m_copy_path_tracked(void *p) { return m_track_path(m_copy_path(p)); }
static void *m_synth_path_tracked(ca_rect r, double rx, double ry, const void *t) {
    return m_track_path(m_synth_path(r, rx, ry, t));
}
static void m_release_clean(void *o) {
    if (!o) return;
    for (unsigned i = 0; i < heap_path_count; ++i) {
        if (heap_paths[i] == o) {
            if (--heap_paths[i]->refs == 0) {
                free(heap_paths[i]);
                heap_paths[i] = heap_paths[--heap_path_count];
            }
            return;
        }
    }
    --((obj *)o)->refs;
}
static size_t m_cg_tid(void) { return 10; }
static size_t m_back_tid(void) { return 11; }
static size_t m_surf_tid(void) { return 12; }
static size_t m_casurf_tid(void) { return 13; }
static size_t m_color_tid(void) { return 90; }
static size_t m_iw(void *o) { return ((obj *)o)->iw; }
static size_t m_ih(void *o) { return ((obj *)o)->ih; }
static unsigned char m_is_mask(void *o) { return ((obj *)o)->is_mask; }
static uint32_t m_alpha_info(void *o) { return ((obj *)o)->alpha_info; }
static void *m_color_space(void *c) { (void)c; return ca.rgb; }
static size_t m_components(void *c) { (void)c; return 4; }
static const double *m_values(void *c) { return ((obj *)c)->rgba; }
static void *m_match_color(void *s, uint32_t i, void *c, void *o) { (void)s; (void)i; (void)o; return m_retain(c); }
static void *m_method_imp(void *cls, void *s) {
    if (s == sel.initWithLayer) {
        if (cls == &cls_tags[C_MEDIA_PLAYER])
            return &imp_custom_copy_init;
        return &imp_base_copy_init;
    }
    return NULL;
}

static uintptr_t m_msg(void *p, void *s, void *a) {
    if (!p) return 0;
    obj *o = p;
    if (s == sel.isKind) {
        if (o->cls == a) return 1;
        if (a == &cls_tags[C_BASE] &&
            (o->cls == &cls_tags[C_WINDOW] || o->cls == &cls_tags[C_SHAPE] ||
             o->cls == &cls_tags[C_BACKDROP] || o->cls == &cls_tags[C_PORTAL] ||
             o->cls == &cls_tags[C_METAL] || o->cls == &cls_tags[C_SDF] ||
             o->cls == &cls_tags[C_MEDIA_PLAYER] || o->cls == &cls_tags[C_TRANSFORM] ||
             o->cls == &cls_tags[C_LAYOUT_ONLY]))
            return 1;
        if (a == &cls_tags[C_TRANSFORM] && o->cls == &cls_tags[C_LAYOUT_ONLY])
            return 1;
        return 0;
    }
    if (s == sel.at) {
        size_t idx = (size_t)a;
        assert(idx < o->count);
        return (uintptr_t)o->items[idx];
    }
    if (s == sel.animForKey)
        return (uintptr_t)a;
    if (s == sel.value) {
        if (a == ca.radius_key) return (uintptr_t)o->radius_val;
        if (a == ca.amount_key) return (uintptr_t)o->amount_val;
        if (a == ca.values_key) return (uintptr_t)o->values_val;
        if (a == ca.matrix_key) return (uintptr_t)o->matrix_val;
        if (a == ca.aware_key) return (uintptr_t)o->aware_val;
        if (a == ca.color_key) return (uintptr_t)o->color_val;
        return 0;
    }
    if (s == sel.drawSelf) {
        mock_ctx *c = a;
        uint8_t al = o->own_alpha;
        for (size_t i = 0; i < c->w * c->h; ++i) {
            c->buf[4 * i + 0] = al;
            c->buf[4 * i + 1] = al;
            c->buf[4 * i + 2] = al;
            c->buf[4 * i + 3] = al;
        }
        return 0;
    }
    if (s == sel.render) {
        /* If rendering a presentation layer that has a custom initWithLayer: child,
         * real QuartzCore calls initWithLayer: and SIGTRAPs! Assert we NEVER do that! */
        if (g_trap_pres_subs && o->is_presentation)
            assert(0 && "TRAPPED: renderInContext: called on presentationLayer with custom initWithLayer: subtree!");
        mock_ctx *c = a;
        ++g_render_calls;
        g_last_rendered_layer = o;
        if (c->w > g_max_render_w) g_max_render_w = c->w;
        if (c->h > g_max_render_h) g_max_render_h = c->h;
        /* Paint center pixel opaque so crop succeeds cleanly. */
        size_t mid = (c->h / 2) * c->w + (c->w / 2);
        c->buf[4 * mid + 0] = 200;
        c->buf[4 * mid + 1] = 100;
        c->buf[4 * mid + 2] = 50;
        c->buf[4 * mid + 3] = 255;
        return 0;
    }
    assert(0 && "unexpected selector");
    return 0;
}

/* Typed getters */
static ca_rect g_bounds(void *o, void *s) { (void)s; return ((obj *)o)->bounds; }
static ca_rect g_frame(void *o, void *s) { (void)s; return ((obj *)o)->frame; }
static ca_point g_anchor(void *o, void *s) { (void)s; return ((obj *)o)->anchor; }
static void *g_subs(void *o, void *s) {
    (void)s;
    obj *l = o;
    if (g_trap_pres_subs && l->is_presentation)
        assert(0 && "TRAPPED: [presentationLayer sublayers] invoked initWithLayer:!");
    return l->subs;
}
static double g_z(void *o, void *s) { (void)s; return ((obj *)o)->z; }
static unsigned char g_hidden(void *o, void *s) { (void)s; return ((obj *)o)->hidden; }
static float g_opacity(void *o, void *s) { (void)s; return ((obj *)o)->opacity; }
static unsigned char g_clips(void *o, void *s) { (void)s; return ((obj *)o)->clips; }
static unsigned char g_group(void *o, void *s) { (void)s; return ((obj *)o)->group; }
static ca_transform g_xform(void *o, void *s) { (void)s; return ((obj *)o)->xform; }
static ca_transform g_sub_xform(void *o, void *s) { (void)s; return ((obj *)o)->sub_xform; }
static unsigned char g_flipped(void *o, void *s) { (void)s; return ((obj *)o)->flipped; }
static double g_radius(void *o, void *s) { (void)s; return ((obj *)o)->radius; }
static size_t g_corners(void *o, void *s) { (void)s; return ((obj *)o)->masked_corners; }
static void *g_corner_curve(void *o, void *s) { (void)s; return ((obj *)o)->corner_curve; }
static unsigned char g_uses_radii(void *o, void *s) { (void)s; return ((obj *)o)->uses_radii; }
static ca_corner_radii g_corner_radii(void *o, void *s) { (void)o; (void)s; return (ca_corner_radii){0}; }
static void *g_nil(void *o, void *s) { (void)o; (void)s; return NULL; }
static void *g_mask(void *o, void *s) {
    (void)s;
    obj *l = o;
    if (g_trap_pres_subs && l->is_presentation)
        assert(0 && "TRAPPED: [presentationLayer mask] invoked initWithLayer:!");
    return l->mask;
}
static double g_border(void *o, void *s) { (void)s; return ((obj *)o)->border; }
static void *g_border_color(void *o, void *s) { (void)s; return ((obj *)o)->border_color; }
static double g_border_offset(void *o, void *s) { (void)s; return ((obj *)o)->border_offset; }
static unsigned g_edge_aa(void *o, void *s) { (void)s; return ((obj *)o)->edge_aa; }
static float g_shadow(void *o, void *s) { (void)s; return ((obj *)o)->shadow; }
static void *g_shadow_color(void *o, void *s) { (void)s; return ((obj *)o)->shadow_color; }
static double g_shadow_radius(void *o, void *s) { (void)s; return ((obj *)o)->shadow_radius; }
static ca_size g_shadow_offset(void *o, void *s) { (void)s; return ((obj *)o)->shadow_offset; }
static void *g_shadow_path(void *o, void *s) { (void)s; return ((obj *)o)->shadow_path; }
static void *g_bg(void *o, void *s) { (void)s; return ((obj *)o)->bg; }
static void *g_contents(void *o, void *s) { (void)s; return ((obj *)o)->contents; }
static ca_rect g_rect(void *o, void *s) { (void)s; return ((obj *)o)->crect; }
static ca_rect g_center(void *o, void *s) { (void)s; return ((obj *)o)->ccenter; }
static void *g_gravity(void *o, void *s) { (void)s; return ((obj *)o)->gravity_str; }
static double g_scale(void *o, void *s) { (void)s; return ((obj *)o)->scale; }
static ca_affine g_cxform(void *o, void *s) { (void)s; return ((obj *)o)->cxform; }
static void *g_swizzle(void *o, void *s) { (void)s; return ((obj *)o)->swizzle; }
static void *g_mult(void *o, void *s) { (void)s; return ((obj *)o)->mult; }
static void *g_anims(void *o, void *s) { (void)s; return ((obj *)o)->anims; }
static void *g_presentation(void *o, void *s) {
    (void)s;
    obj *l = o;
    if (g_trap_custom_pres && l->is_custom_copy_init)
        assert(0 && "TRAPPED: presentationLayer called on custom initWithLayer: subclass!");
    return l->presentation;
}
static void *g_group_anims(void *o, void *s) { (void)s; return ((obj *)o)->group_anims; }
static void *g_key_path(void *o, void *s) { (void)s; return ((obj *)o)->key_path; }
static void *g_filters(void *o, void *s) { (void)s; return ((obj *)o)->filters; }
static void *g_bg_filters(void *o, void *s) { (void)s; return ((obj *)o)->bg_filters; }
static void *g_composite(void *o, void *s) { (void)s; return ((obj *)o)->composite; }
static size_t g_count(void *o, void *s) { (void)s; return o ? ((obj *)o)->count : 0; }
static const char *g_utf8(void *o, void *s) { (void)s; return ((obj *)o)->utf8; }
static void *g_type(void *o, void *s) { (void)s; return ((obj *)o)->filter_type; }
static unsigned char g_enabled(void *o, void *s) { (void)s; return ((obj *)o)->enabled; }
static double g_number(void *o, void *s) { (void)s; return ((obj *)o)->num; }
static unsigned char g_needs_display(void *o, void *s) { (void)s; return ((obj *)o)->needs_display; }
static void g_display(void *o, void *s) { (void)o; (void)s; }
static void *g_parent(void *o, void *s) { (void)s; return ((obj *)o)->parent; }
static void *g_delegate(void *o, void *s) { (void)s; return ((obj *)o)->delegate; }
static void *g_text(void *o, void *s) { (void)s; return ((obj *)o)->text_val; }
static unsigned char g_capture_only(void *o, void *s) { (void)s; return ((obj *)o)->capture_only; }
static double g_zoom(void *o, void *s) { (void)s; return ((obj *)o)->zoom; }
static void *g_cls(void *o, void *s) { (void)s; return ((obj *)o)->cls; }
static unsigned char g_special(void *cls, void *s) {
    (void)s;
    return cls == &cls_tags[C_SDF] || cls == &cls_tags[C_PORTAL];
}
static void *g_path(void *o, void *s) { (void)s; return ((obj *)o)->path; }
static void *g_fill_color(void *o, void *s) { (void)s; return ((obj *)o)->fill_color; }
static void *g_stroke_color(void *o, void *s) { (void)s; return ((obj *)o)->stroke_color; }
static void *g_fill_rule(void *o, void *s) { (void)s; return ((obj *)o)->fill_rule; }
static double g_line_width(void *o, void *s) { (void)s; return ((obj *)o)->line_width; }
static const char *g_objc_type(void *o, void *s) { (void)s; return ((obj *)o)->objc_type; }
static ca_color_matrix g_matrix_value(void *o, void *s) { (void)s; return ((obj *)o)->mat; }
static void *g_portal_source(void *o, void *s) { (void)s; return ((obj *)o)->portal_source; }
static unsigned char g_portal_pos(void *o, void *s) { (void)s; return ((obj *)o)->portal_pos; }
static unsigned char g_portal_xform(void *o, void *s) { (void)s; return ((obj *)o)->portal_xform; }
static unsigned char g_portal_opacity(void *o, void *s) { (void)s; return ((obj *)o)->portal_opacity; }
static float g_portal_scale(void *o, void *s) { (void)s; return ((obj *)o)->portal_scale; }
static unsigned char g_portal_hides(void *o, void *s) { (void)s; return ((obj *)o)->portal_hides; }
static unsigned char g_portal_backdrop(void *o, void *s) { (void)s; return ((obj *)o)->portal_backdrop; }
static uint64_t g_zero_u64(void *o, void *s) { (void)o; (void)s; return 0; }
static unsigned g_zero_u32(void *o, void *s) { (void)o; (void)s; return 0; }
static unsigned char g_zero_u8(void *o, void *s) { (void)o; (void)s; return 0; }

static int rgb_tag, rkey_tag, akey_tag, vkey_tag, mkey_tag, awkey_tag, ckey_tag;
static int sel_isKind_tag, sel_at_tag, sel_animForKey_tag, sel_value_tag, sel_draw_tag, sel_render_tag, sel_init_tag;

static void init_runtime(void) {
    ca_layer_capture_shutdown();
    memset(&ca, 0, sizeof(ca));
    memset(&sel, 0, sizeof(sel));
    ca.msg = (void *)m_msg;
    ca.class_name = m_class_name;
    ca.type_id = m_type_id;
    ca.retain = m_retain;
    ca.release = m_release_clean;
    ca.cg_type = m_cg_tid;
    ca.back_type = m_back_tid;
    ca.surface_type = m_surf_tid;
    ca.ca_surface_type = m_casurf_tid;
    ca.cg_color_type = m_color_tid;
    ca.iw = m_iw;
    ca.ih = m_ih;
    ca.is_mask = m_is_mask;
    ca.alpha_info = m_alpha_info;
    ca.color_space = m_color_space;
    ca.components = m_components;
    ca.values = m_values;
    ca.match_color = m_match_color;
    ca.method_imp = m_method_imp;
    ca.bitmap = m_bitmap;
    ca.ctx_release = m_ctx_release;
    ca.clear = m_clear;
    ca.save_gstate = m_save;
    ca.restore_gstate = m_restore;
    ca.clip = m_clip;
    ca.clip_rect = m_clip_rect;
    ca.set_alpha = m_set_alpha;
    ca.translate = m_translate;
    ca.scale_ctm = m_scale;
    ca.concat_ctm = m_concat;
    ca.fill_color = m_fill_color;
    ca.stroke_color = m_stroke_color;
    ca.line_width = m_line_width;
    ca.fill = m_fill_rect;
    ca.clip_mask = m_clip_mask;
    ca.draw_image = m_draw_image;
    ca.add_path = m_add_path;
    ca.draw_path = m_draw_path;
    ca.path_empty = m_path_empty;
    ca.path_rect = m_path_rect;
    ca.path_bounds = m_path_bounds;
    ca.path_elements = m_path_elements;
    ca.copy_path = m_copy_path_tracked;
    ca.continuous_path = m_synth_path_tracked;
    ca.rounded_path = m_synth_path_tracked;
    cache.paths_equal = m_paths_equal;
    ca.rgb = &rgb_tag;
    ca.radius_key = &rkey_tag;
    ca.amount_key = &akey_tag;
    ca.values_key = &vkey_tag;
    ca.matrix_key = &mkey_tag;
    ca.aware_key = &awkey_tag;
    ca.color_key = &ckey_tag;
    ca.base_layer = &cls_tags[C_BASE];
    ca.window_layer = &cls_tags[C_WINDOW];
    ca.shape_layer = &cls_tags[C_SHAPE];
    ca.backdrop = &cls_tags[C_BACKDROP];
    ca.portal_layer = &cls_tags[C_PORTAL];
    ca.metal = &cls_tags[C_METAL];
    ca.label = &cls_tags[C_LABEL];
    ca.filter_class = &cls_tags[C_FILTER];
    ca.string_class = &cls_tags[C_STRING];
    ca.number_class = &cls_tags[C_NUMBER];
    ca.value_class = &cls_tags[C_VALUE];
    ca.array_class = &cls_tags[C_ARRAY];
    ca.property_animation = &cls_tags[C_PROP_ANIM];
    ca.animation_group = &cls_tags[C_GROUP_ANIM];
    ca.match_move_animation = &cls_tags[C_MATCH_MOVE];
    ca.cg_tid = 10;
    ca.back_tid = 11;
    ca.surface_tid = 12;
    ca.ca_surface_tid = 13;
    ca.cg_color_tid = 90;
    ca.ready = 1;

    sel.bounds = (void *)g_bounds;
    sel.frame = (void *)g_frame;
    sel.anchorPoint = (void *)g_anchor;
    sel.subs = (void *)g_subs;
    sel.z = (void *)g_z;
    sel.hidden = (void *)g_hidden;
    sel.opacity = (void *)g_opacity;
    sel.clips = (void *)g_clips;
    sel.group = (void *)g_group;
    sel.transform = (void *)g_xform;
    sel.subTransform = (void *)g_sub_xform;
    sel.flipped = (void *)g_flipped;
    sel.radius = (void *)g_radius;
    sel.corners = (void *)g_corners;
    sel.cornerCurve = (void *)g_corner_curve;
    sel.usesCornerRadii = (void *)g_uses_radii;
    sel.cornerRadii = (void *)g_corner_radii;
    sel.cornerContents = (void *)g_nil;
    sel.mask = (void *)g_mask;
    sel.border = (void *)g_border;
    sel.borderColor = (void *)g_border_color;
    sel.borderOffset = (void *)g_border_offset;
    sel.edgeAA = (void *)g_edge_aa;
    sel.shadow = (void *)g_shadow;
    sel.shadowColor = (void *)g_shadow_color;
    sel.shadowRadius = (void *)g_shadow_radius;
    sel.shadowOffset = (void *)g_shadow_offset;
    sel.shadowPath = (void *)g_shadow_path;
    sel.bg = (void *)g_bg;
    sel.contents = (void *)g_contents;
    sel.rect = (void *)g_rect;
    sel.center = (void *)g_center;
    sel.gravity = (void *)g_gravity;
    sel.scale = (void *)g_scale;
    sel.contentsTransform = (void *)g_cxform;
    sel.swizzle = (void *)g_swizzle;
    sel.contentsScaling = (void *)g_nil;
    sel.literalContentsCenter = (void *)g_zero_u8;
    sel.mult = (void *)g_mult;
    sel.animations = (void *)g_anims;
    sel.animForKey = &sel_animForKey_tag;
    sel.presentation = (void *)g_presentation;
    sel.groupAnims = (void *)g_group_anims;
    sel.keyPath = (void *)g_key_path;
    sel.filters = (void *)g_filters;
    sel.bgFilters = (void *)g_bg_filters;
    sel.composite = (void *)g_composite;
    sel.count = (void *)g_count;
    sel.at = &sel_at_tag;
    sel.isKind = &sel_isKind_tag;
    sel.utf8 = (void *)g_utf8;
    sel.type = (void *)g_type;
    sel.name = (void *)g_nil;
    sel.enabled = (void *)g_enabled;
    sel.value = &sel_value_tag;
    sel.number = (void *)g_number;
    sel.needsDisplay = (void *)g_needs_display;
    sel.display = (void *)g_display;
    sel.drawSelf = &sel_draw_tag;
    sel.render = &sel_render_tag;
    sel.initWithLayer = &sel_init_tag;
    sel.parent = (void *)g_parent;
    sel.delegate = (void *)g_delegate;
    sel.text = (void *)g_text;
    sel.richText = (void *)g_nil;
    sel.captureOnly = (void *)g_capture_only;
    sel.zoom = (void *)g_zoom;
    sel.cls = (void *)g_cls;
    sel.special = (void *)g_special;
    sel.path = (void *)g_path;
    sel.fillColor = (void *)g_fill_color;
    sel.strokeColor = (void *)g_stroke_color;
    sel.fillRule = (void *)g_fill_rule;
    sel.lineWidth = (void *)g_line_width;
    sel.objcType = (void *)g_objc_type;
    sel.matrixValue = (void *)g_matrix_value;
    sel.portalSource = (void *)g_portal_source;
    sel.portalPosition = (void *)g_portal_pos;
    sel.portalTransform = (void *)g_portal_xform;
    sel.portalOpacity = (void *)g_portal_opacity;
    sel.portalScale = (void *)g_portal_scale;
    sel.portalOverrides = (void *)g_nil;
    sel.portalHidesSource = (void *)g_portal_hides;
    sel.portalBackdropGroups = (void *)g_portal_backdrop;
    sel.portalId = (void *)g_zero_u64;
    sel.portalContext = (void *)g_zero_u32;

    ca.base_init_with_layer = ca.method_imp(ca.base_layer, sel.initWithLayer);
    connected = 1;
    validate_only = 0;
    g_uploads = g_releases = g_mat_regs = g_vib_regs = g_render_calls = 0;
    g_max_render_w = g_max_render_h = 0;
    g_last_rendered_layer = NULL;
    g_trap_pres_subs = g_trap_custom_pres = 0;
}

static const ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};

static const char *build_exact(obj *root, uint32_t w, uint32_t h, double scale) {
    void *roots[] = {root};
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, 1, w, h, scale);
}

static const char *build_live(obj *root, uint32_t w, uint32_t h, double scale) {
    void *roots[] = {root};
    ++cache.epoch;
    return build_capture_scene(&reader, roots, 1, w, h, scale);
}

/* 1. Part A #1: UISheetPresentationController 2-corner continuous modal sheet. */
static void test_modal_sheet_2corner_continuous(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};
    obj sheet = make_layer(C_BASE, "CALayer", 0, 50, 360, 750);
    sheet.bg = &c_red;
    sheet.clips = 1;
    sheet.radius = 12.0;
    sheet.corner_curve = &s_continuous;
    sheet.masked_corners = 0x3u; /* TL | TR (top-2-corners) */
    sheet.uses_radii = 0;
    obj ssubs = {0};
    obj content = make_layer(C_BASE, "CALayer", 10, 10, 340, 700);
    content.bg = &c_blue;
    attach(&sheet, &ssubs, &content);
    attach(&win, &wsubs, &sheet);

    /* Exact mode stays strict -> declines corner-shape. */
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "corner-shape"));

    /* Live mode takes native GPU inline rounded-rect path: 0 fallbacks, 0 uploads, 0 pathClips! */
    assert(!build_live(&win, 1080, 2400, 3.0));
    assert(scene.fallbacks == 0 && scene.path_clips == 0 && g_uploads == 0 && g_render_calls == 0);
    assert(scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_SOLID && fabsf(scene.draws[1].corner - 36.0f) < 1e-4f);
    /* Extended mask keeps top at y=150 and extends bottom past 2400 by r+1 = 37 px. */
    assert(fabsf(scene.draws[1].mask[1] - 150.0f) < 1e-4f && scene.draws[1].mask[3] > 2280.0f);
    assert(scene.draws[2].kind == IW_SCENE_SOLID && fabsf(scene.draws[2].corner - 36.0f) < 1e-4f);

    /* Other representable 2-corner masks (0xC, 0x5, 0xA) also take native path. */
    const unsigned masks[3] = {0xCu, 0x5u, 0xAu};
    for (unsigned i = 0; i < 3; ++i) {
        sheet.masked_corners = masks[i];
        assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0 && g_uploads == 0);
    }

    /* Non-representable 3-corner mask (0x7) still declines in exact mode. */
    sheet.masked_corners = 0x7u;
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "corner-shape"));
    ca_layer_capture_shutdown();
    puts("w25 1: UISheetPresentationController 2-corner continuous native GPU path (0 fallbacks) passed");
}

/* 2. Part A #2: _UILumaTrackingBackdropView captureOnly=1 filterless no-op. */
static void test_capture_only_backdrop_noop(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};
    obj luma = make_layer(C_BACKDROP, "CABackdropLayer", 0, 750, 360, 50);
    luma.capture_only = 1;
    obj sibling = make_layer(C_BASE, "CALayer", 10, 10, 40, 40);
    sibling.bg = &c_red;
    attach(&win, &wsubs, &luma);
    attach(&win, &wsubs, &sibling);

    /* Exact mode declines backdrop-capture-only. */
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "backdrop-capture-only"));

    /* Live mode filterless captureOnly=1 is a clean no-op: 0 backdrop draws, sibling preserved! */
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.backdrops == 0 && scene.header.count == 2);

    /* Disabled filter on captureOnly=1 backdrop is ALSO a clean no-op in live mode. */
    obj n_rad = {.cls = &cls_tags[C_NUMBER], .num = 10.0};
    obj f_off = {.cls = &cls_tags[C_FILTER], .filter_type = &s_blur, .enabled = 0, .radius_val = &n_rad};
    obj flist = {.cls = &cls_tags[C_ARRAY], .items = {&f_off}, .count = 1};
    luma.filters = &flist;
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.backdrops == 0 && scene.header.count == 2);

    /* Negative: enabled filter on captureOnly=1 still declines backdrop-capture-only. */
    f_off.enabled = 1;
    assert(equal(build_live(&win, 1080, 2400, 3.0), "backdrop-capture-only"));
    f_off.enabled = 0;

    /* Negative: visible background color on captureOnly=1 still declines backdrop-capture-only. */
    luma.bg = &c_blue;
    assert(equal(build_live(&win, 1080, 2400, 3.0), "backdrop-capture-only"));
    ca_layer_capture_shutdown();
    puts("w25 2: _UILumaTrackingBackdropView captureOnly=1 no-op + negatives passed");
}

/* 3. Part A #3: 1.00 -> 0.92 background-card scale animation -> 0 extra uploads! */
static void test_scale_animation_zero_cache_thrash(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Background card container animated from scale 1.00 -> 0.92 during sheet presentation. */
    obj card = make_layer(C_BASE, "CALayer", 0, 0, 360, 800);
    obj csubs = {0};

    /* (a) continuous-fill leaf */
    obj cfill = make_layer(C_BASE, "CALayer", 20, 20, 120, 60);
    cfill.bg = &c_red;
    cfill.radius = 16.0;
    cfill.corner_curve = &s_continuous;

    /* (b) continuous-clip small group (retained as coverage texture since area < 262144 px^2) */
    obj cclip = make_layer(C_BASE, "CALayer", 20, 100, 100, 80);
    cclip.clips = 1;
    cclip.radius = 14.0;
    cclip.corner_curve = &s_continuous;
    obj cclip_subs = {0};
    obj cclip_kid = make_layer(C_BASE, "CALayer", 0, 0, 100, 80);
    cclip_kid.bg = &c_blue;
    attach(&cclip, &cclip_subs, &cclip_kid);

    /* (c) shadowed card */
    obj shcard = make_layer(C_BASE, "CALayer", 20, 200, 120, 80);
    shcard.bg = &c_white;
    shcard.shadow = 0.4f;
    shcard.shadow_color = &c_shadow;
    shcard.shadow_radius = 6.0;

    /* (d) bordered card */
    obj bcard = make_layer(C_BASE, "CALayer", 20, 320, 140, 50);
    bcard.bg = &c_white;
    bcard.border = 2.0;
    bcard.border_color = &c_gray;
    bcard.radius = 10.0;

    /* (e) masked card (Telegram 1080x225 / SpeedTest 1074x234 style CAShapeLayer mask) */
    obj mcard = make_layer(C_BASE, "CALayer", 0, 420, 360, 75);
    mcard.bg = &c_blue;
    mock_path mp = {.is_circle = 1, .box = {0, 0, 360, 75}, .elements = 12};
    obj smask = make_layer(C_SHAPE, "CAShapeLayer", 0, 0, 360, 75);
    smask.fill_color = &c_black;
    smask.path = &mp;
    mcard.mask = &smask;

    attach(&card, &csubs, &cfill);
    attach(&card, &csubs, &cclip);
    attach(&card, &csubs, &shcard);
    attach(&card, &csubs, &bcard);
    attach(&card, &csubs, &mcard);
    attach(&win, &wsubs, &card);

    /* Warm frame at scale 1.00: uploads 5 textures (cfill, cclip mask, shadow, border, layer-mask). */
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0);
    unsigned warm_uploads = g_uploads;
    assert(warm_uploads == 5);

    /* Animate card scale 1.00 -> 0.92 + fractional scroll offsets: MUST produce 0 extra uploads! */
    const double scales[4] = {0.98, 0.96, 0.94, 0.92};
    const double offsets[4] = {0.33, 0.67, 1.25, 2.5};
    for (unsigned i = 0; i < 4; ++i) {
        card.xform = id_xform;
        card.xform.cell[0] = scales[i];
        card.xform.cell[5] = scales[i];
        card.frame.x = offsets[i];
        card.frame.y = offsets[i];
        card.frame.w = 360.0 * scales[i];
        card.frame.h = 800.0 * scales[i];
        assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0);
        assert(g_uploads == warm_uploads);
    }

    /* Scroll the masked card partially off top of viewport: still 0 extra uploads! */
    card.xform = id_xform;
    card.frame = (ca_rect){0, -450.25, 360, 800};
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0 && g_uploads == warm_uploads);

    /* Live non-uniform border scaling hits cache (0 extra uploads, 0 declines); exact declines border-scale. */
    wsubs.count = 0;
    obj nucard = make_layer(C_BASE, "CALayer", 20, 20, 140, 50);
    nucard.bg = &c_white;
    nucard.border = 2.0;
    nucard.border_color = &c_gray;
    nucard.radius = 0.0;
    attach(&win, &wsubs, &nucard);
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0);
    unsigned nu_uploads = g_uploads;
    nucard.xform.cell[0] = 1.5;
    nucard.xform.cell[5] = 0.8;
    nucard.frame.w = 210.0;
    nucard.frame.h = 40.0;
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "border-scale"));
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0 && g_uploads == nu_uploads);

    ca_layer_capture_shutdown();
    puts("w25 3: 1.00->0.92 scale animation (continuous-fill/clip, shadow, border, layer-mask) = 0 extra uploads passed");
}

/* 4. Part B #4: Telegram chat-open SIGTRAP fix (MediaPlayerNodeLayer.init(layer:)). */
static void test_telegram_custom_init_with_layer_no_trap(void) {
    init_runtime();
    g_trap_pres_subs = 1;
    g_trap_custom_pres = 1;

    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Container rotated by 45 deg (forces raster_subtree) with a presentation layer AND
     * a custom Swift MediaPlayerNodeLayer descendant whose init(layer:) would SIGTRAP! */
    obj container = make_layer(C_BASE, "CALayer", 20, 20, 200, 200);
    container.xform.cell[0] = 0.0;
    container.xform.cell[1] = 1.0;
    container.xform.cell[4] = -1.0;
    container.xform.cell[5] = 0.0;
    obj cpose = container;
    cpose.is_presentation = 1;
    container.presentation = &cpose;

    obj kp_op = {.cls = &cls_tags[C_STRING], .utf8 = "opacity"};
    obj anim_op = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CABasicAnimation", .key_path = &kp_op};
    obj anim_arr = {.cls = &cls_tags[C_ARRAY], .items = {&anim_op}, .count = 1};
    container.anims = &anim_arr;

    obj media = make_layer(C_MEDIA_PLAYER, "UniversalMediaPlayer.MediaPlayerNodeLayer", 10, 10, 180, 180);
    media.is_custom_copy_init = 1;
    media.bg = &c_blue;
    obj csubs = {0};
    attach(&container, &csubs, &media);
    attach(&win, &wsubs, &container);

    /* Must NEVER call cpose.sublayers or renderInContext on cpose; falls back cleanly to model container! */
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 1);
    assert(g_render_calls == 1 && g_last_rendered_layer == &container);

    /* Even if MediaPlayerNodeLayer ITSELF has an active animation, read_node never calls presentationLayer on it! */
    wsubs.count = 0;
    media.anims = &anim_arr;
    attach(&win, &wsubs, &media);
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0 && scene.header.count == 2);

    /* Conversely, a safe standard CALayer subtree WITHOUT custom initWithLayer: STILL renders its pose! */
    g_trap_pres_subs = 0;
    wsubs.count = 0;
    obj safe_child = make_layer(C_BASE, "CALayer", 10, 10, 180, 180);
    safe_child.bg = &c_red;
    csubs.count = 0;
    attach(&container, &csubs, &safe_child);
    attach(&win, &wsubs, &container);
    g_render_calls = 0;
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 1);
    assert(g_render_calls == 1 && g_last_rendered_layer == &cpose);

    ca_layer_capture_shutdown();
    puts("w25 4: Telegram MediaPlayerNodeLayer custom initWithLayer: (0 traps, model fallback) passed");
}

/* 5. Part B #5: Telegram CASpringAnimation:sublayerTransform + planar 2D scale+translate pivot math. */
static void test_telegram_sublayer_transform_and_pivot(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 390, 844);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Telegram _ASDisplayLayer with CASpringAnimation:sublayerTransform and planar
     * m11=m22=0.911, m42=-32.4, containing both content AND a CABackdropLayer child! */
    obj chat = make_layer(C_BASE, "_ASDisplayLayer", 0, 0, 390, 844);
    chat.anchor = (ca_point){0.5, 0.5};
    obj chat_pose = chat;
    chat_pose.sub_xform = id_xform;
    chat_pose.sub_xform.cell[0] = 0.911;
    chat_pose.sub_xform.cell[5] = 0.911;
    chat_pose.sub_xform.cell[13] = -32.4;
    chat.presentation = &chat_pose;

    obj kp_sub = {.cls = &cls_tags[C_STRING], .utf8 = "sublayerTransform"};
    obj spring = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CASpringAnimation", .key_path = &kp_sub};
    obj anims = {.cls = &cls_tags[C_ARRAY], .items = {&spring}, .count = 1};
    chat.anims = &anims;

    obj body = make_layer(C_BASE, "CALayer", 0, 0, 390, 844);
    body.bg = &c_blue;
    obj n_rad = {.cls = &cls_tags[C_NUMBER], .num = 10.0};
    obj f_blur = {.cls = &cls_tags[C_FILTER], .filter_type = &s_blur, .enabled = 1, .radius_val = &n_rad};
    obj bd_flts = {.cls = &cls_tags[C_ARRAY], .items = {&f_blur}, .count = 1};
    obj glass = make_layer(C_BACKDROP, "CABackdropLayer", 0, 0, 390, 80);
    glass.filters = &bd_flts;
    obj csubs = {0};
    attach(&chat, &csubs, &body);
    attach(&chat, &csubs, &glass);
    attach(&win, &wsubs, &chat);

    /* Renders 100% natively with 0 fallbacks and backdrop preserved! */
    assert(!build_live(&win, 1170, 2532, 3.0) && scene.fallbacks == 0 && scene.backdrops == 1);
    /* Verify exact pivot math: P=(195,422), x=(1-0.911)*195*3, y=(-32.4+(1-0.911)*422)*3. */
    float want_x = (float)((1.0 - 0.911) * 195.0 * 3.0);
    float want_y = (float)((-32.4 + (1.0 - 0.911) * 422.0) * 3.0);
    float want_w = (float)(390.0 * 0.911 * 3.0);
    float want_h = (float)(844.0 * 0.911 * 3.0);
    assert(scene.draws[1].kind == IW_SCENE_SOLID);
    assert(fabsf(scene.draws[1].dst[0] - want_x) < 0.02f &&
           fabsf(scene.draws[1].dst[1] - want_y) < 0.02f &&
           fabsf(scene.draws[1].dst[2] - want_w) < 0.02f &&
           fabsf(scene.draws[1].dst[3] - want_h) < 0.02f);

    /* Non-default anchorPoint (0.25, 0.75) + non-zero bounds.origin (10, 20): exact pivot! */
    chat.bounds = (ca_rect){10, 20, 200, 100};
    chat.frame = (ca_rect){0, 0, 200, 100};
    chat.anchor = (ca_point){0.25, 0.75};
    chat.anims = NULL;
    chat.presentation = NULL;
    chat.sub_xform = id_xform;
    chat.sub_xform.cell[0] = 0.5;
    chat.sub_xform.cell[5] = 0.5;
    chat.sub_xform.cell[12] = 4.0;
    chat.sub_xform.cell[13] = -6.0;
    body.frame = (ca_rect){10, 20, 200, 100}; /* fills chat's scrolled bounds */
    csubs.count = 1;
    assert(!build_exact(&win, 400, 400, 2.0) && scene.header.count == 2);
    /* P = (10 + 50, 20 + 75) = (60, 95). space.x = -20, space.y = -40.
     * body top-left q=(10,20) -> q' = (0.5*(10-60)+60+4, 0.5*(20-95)+95-6) = (39, 51.5).
     * Target dst = (space.x + 39*2, space.y + 51.5*2) = (58, 63), size = (200, 100). */
    assert(fabsf(scene.draws[1].dst[0] - 58.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[1] - 63.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[2] - 200.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[3] - 100.0f) < 0.01f);

    /* Astra #17: pure XY translation sublayerTransform accepts nonzero child zPosition! */
    chat.bounds = (ca_rect){0, 0, 200, 100};
    chat.sub_xform = id_xform;
    chat.sub_xform.cell[12] = 15.0;
    chat.sub_xform.cell[13] = -5.0;
    body.frame = (ca_rect){10, 20, 50, 40};
    body.z = 5.0;
    assert(!build_exact(&win, 400, 400, 2.0) && scene.header.count == 2);
    assert(fabsf(scene.draws[1].dst[0] - 50.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[1] - 30.0f) < 0.01f);

    /* Astra #17: layer-alpha shadow over container with pure XY sublayerTransform succeeds! */
    chat.shadow = 0.5f;
    chat.shadow_color = &c_shadow;
    chat.shadow_radius = 2.0;
    assert(!build_exact(&win, 400, 400, 2.0) && scene.header.count == 3);
    chat.shadow = 0.0f;

    /* Negative: rotated sublayerTransform still declines sublayer-transform in exact mode. */
    chat.sub_xform.cell[1] = 0.5;
    assert(equal(build_exact(&win, 400, 400, 2.0), "sublayer-transform"));

    ca_layer_capture_shutdown();
    puts("w25 5: Telegram CASpringAnimation:sublayerTransform + pivot math + Astra #17 pure XY passed");
}

static void test_half_turn_with_backdrop(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 300, 500);
    obj history = make_layer(C_BASE, "_ASDisplayLayer", 30, 50, 200, 300);
    obj glass = make_layer(C_BACKDROP, "CABackdropLayer", 10, 20, 180, 40);
    obj root_children = {0}, history_children = {0};
    history.xform.cell[0] = history.xform.cell[5] = -1;
    history.xform.cell[1] = 1.2246467991473532e-16;
    history.xform.cell[4] = -history.xform.cell[1];
    attach(&win, &root_children, &history);
    attach(&history, &history_children, &glass);
    connected = CA_LAYER_CONNECTED;
    assert(equal(build_live(&win, 300, 500, 1), "layer-transform"));
    connected |= CA_LAYER_TURNED_UV;
    assert(!build_live(&win, 300, 500, 1) && scene.fallbacks == 0);
    history.xform.cell[11] = -1.0 / 500;
    assert(equal(build_live(&win, 300, 500, 1), "layer-transform"));
    ca_layer_capture_shutdown();
}

/* 6. Part B #6: CAPortalLayer matchesPosition=YES + hidesSourceLayer rollback + CASDFLayer bounded extent. */
static void test_telegram_portal_navbar_and_casdf(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 393, 852);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Deep Telegram hierarchy:
     * win -> tabBarContainer(0, 769) -> navBarSource(16, 8, 361, 56) (screen y = 777)
     * win -> overlay(0, 100) -> portal(0, 0, 393, 752) with matchesPosition=1, hidesSourceLayer=1. */
    obj tab_cont = make_layer(C_BASE, "CALayer", 0, 769, 393, 83);
    obj tab_subs = {0};
    obj nav_src = make_layer(C_BASE, "CALayer", 16, 8, 361, 56);
    nav_src.bg = &c_red;
    attach(&tab_cont, &tab_subs, &nav_src);

    obj overlay = make_layer(C_BASE, "CALayer", 0, 100, 393, 752);
    obj ov_subs = {0};
    obj portal = make_layer(C_PORTAL, "CAPortalLayer", 0, 0, 393, 752);
    portal.portal_source = &nav_src;
    portal.portal_pos = 1;
    portal.portal_hides = 1;
    attach(&overlay, &ov_subs, &portal);

    attach(&win, &wsubs, &overlay);
    attach(&win, &wsubs, &tab_cont);

    assert(!build_live(&win, 1179, 2556, 3.0) && scene.fallbacks == 0);
    /* Exactly 2 draws: win bg + portaled nav_src at real screen position (16*3, 777*3) = (48, 2331)! */
    assert(scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_SOLID);
    assert(fabsf(scene.draws[1].dst[0] - 48.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[1] - 2331.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[2] - 1083.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[3] - 168.0f) < 0.01f);

    /* matchesPosition=0 restores portal-origin placement at overlay (0, 100*3) = (0, 300). */
    portal.portal_pos = 0;
    assert(!build_live(&win, 1179, 2556, 3.0) && scene.header.count == 2);
    assert(fabsf(scene.draws[1].dst[0] - 0.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[1] - 300.0f) < 0.01f);
    portal.portal_pos = 1;

    /* Astra #11: hidesSourceLayer rollback when portal mirroring FAILS!
     * Put a CAMetalLayer inside a source whose portal fails (cannot mirror or rasterize):
     * hidden_source_count must be restored to 0 so source isn't falsely registered as hidden. */
    obj bad_src = make_layer(C_BASE, "CALayer", 10, 10, 50, 50);
    obj bad_metal = make_layer(C_METAL, "CAMetalLayer", 0, 0, 50, 50);
    obj bad_subs = {0};
    attach(&bad_src, &bad_subs, &bad_metal);
    portal.portal_source = &bad_src;
    wsubs.count = 0;
    attach(&win, &wsubs, &overlay);
    assert(!build_live(&win, 1179, 2556, 3.0));
    assert(scene.hidden_source_count == 0);

    /* Astra #2: unclipped CASDFLayer Liquid Lens pill uses tight frame + 32 pt margin,
     * NOT 1080x2400 full-screen bitmap -> 12 pills fit well inside 64 MiB subtree-budget! */
    wsubs.count = 0;
    obj pills[12];
    g_max_render_w = g_max_render_h = g_render_calls = 0;
    for (unsigned i = 0; i < 12; ++i) {
        pills[i] = make_layer(C_SDF, "CASDFLayer", 20.0, 20.0 + (double)i * 60.0, 120.0, 44.0);
        attach(&win, &wsubs, &pills[i]);
    }
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 12);
    /* Each 120x44 pill + 32pt pad on each side @3x = (120+64)*3 x (44+64)*3 = 552x324 (clamped to viewport). */
    assert(g_max_render_w <= 560 && g_max_render_h <= 330);

    ca_layer_capture_shutdown();
    puts("w25 6: Telegram CAPortalLayer matchesPosition=YES, hidesSourceLayer rollback & CASDFLayer bounded extent passed");
}

/* 7. Part C: Astra quick wins (#4, #7, #10, #15, #16, #18, #34). */
static void test_astra_quick_wins(void) {
    init_runtime();
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};

    /* #4: CAMatchMoveAnimation -> live mode samples geometry & opacity natively, exact declines. */
    obj platter = make_layer(C_BASE, "CALayer", 10, 10, 100, 80);
    platter.bg = &c_red;
    obj ppose = platter;
    ppose.frame = (ca_rect){40, 50, 100, 80};
    ppose.opacity = 0.75f;
    platter.presentation = &ppose;
    obj mm = {.cls = &cls_tags[C_MATCH_MOVE], .cname = "CAMatchMoveAnimation"};
    obj mm_arr = {.cls = &cls_tags[C_ARRAY], .items = {&mm}, .count = 1};
    platter.anims = &mm_arr;
    attach(&win, &wsubs, &platter);
    assert(equal(build_exact(&win, 720, 1600, 2.0), "presentation-animation"));
    assert(!build_live(&win, 720, 1600, 2.0) && scene.fallbacks == 0 && scene.header.count == 2);
    assert(fabsf(scene.draws[1].dst[0] - 80.0f) < 0.01f &&
           fabsf(scene.draws[1].dst[1] - 100.0f) < 0.01f &&
           fabsf(scene.draws[1].opacity - 0.75f) < 1e-4f);

    /* #7: lightenSourceOver decorative leaf -> omitted cleanly in live mode, declined in exact / with kids. */
    wsubs.count = 0;
    obj deco = make_layer(C_BASE, "CALayer", 10, 10, 78, 44);
    deco.bg = &c_red;
    deco.composite = &s_lighten;
    obj sib = make_layer(C_BASE, "CALayer", 100, 10, 40, 40);
    sib.bg = &c_blue;
    attach(&win, &wsubs, &deco);
    attach(&win, &wsubs, &sib);
    assert(equal(build_exact(&win, 720, 1600, 2.0), "compositing-filter"));
    assert(!build_live(&win, 720, 1600, 2.0) && scene.header.count == 2 && scene.draws[1].rgba[2] == 1.0f);
    obj deco_kid = make_layer(C_BASE, "CALayer", 0, 0, 10, 10);
    obj dsubs = {0};
    attach(&deco, &dsubs, &deco_kid);
    assert(equal(build_live(&win, 720, 1600, 2.0), "compositing-filter"));

    /* #10: 64-entry material/matrix quantization in live mode (100 distinct animated steps stay <= 17 entries!). */
    wsubs.count = 0;
    obj bd = make_layer(C_BACKDROP, "CABackdropLayer", 0, 0, 360, 60);
    obj n_br = {.cls = &cls_tags[C_NUMBER], .num = 0.01};
    obj f_br = {.cls = &cls_tags[C_FILTER], .filter_type = &s_bright, .enabled = 1, .amount_val = &n_br};
    obj bd_flts = {.cls = &cls_tags[C_ARRAY], .items = {&f_br}, .count = 1};
    bd.filters = &bd_flts;
    attach(&win, &wsubs, &bd);
    for (unsigned i = 1; i <= 100; ++i) {
        n_br.num = 0.005 * (double)i; /* 0.005 .. 0.500 -> 100 unique floats, quantizes to <= 17 1/32 steps */
        assert(!build_live(&win, 1080, 2400, 3.0));
    }
    assert(material_count <= 17 && g_mat_regs <= 17);

    /* #10b: folded colorSaturate + colorMatrix quantization in live mode (100 steps stay <= 33 entries!). */
    obj n_rad = {.cls = &cls_tags[C_NUMBER], .num = 8.0};
    obj n_sat = {.cls = &cls_tags[C_NUMBER], .num = 1.0};
    obj f_blur = {.cls = &cls_tags[C_FILTER], .filter_type = &s_blur, .enabled = 1, .radius_val = &n_rad};
    obj f_sat = {.cls = &cls_tags[C_FILTER], .filter_type = &s_sat, .enabled = 1, .amount_val = &n_sat};
    obj v_mat = {.cls = &cls_tags[C_VALUE], .objc_type = "{CAColorMatrix=ffffffffffffffffffff}",
                 .mat = {{1,0,0,0,0, 0,1,0,0,0, 0,0,1,0,0, 0,0,0,1,0}}};
    obj f_cmat = {.cls = &cls_tags[C_FILTER], .filter_type = &s_cmat, .enabled = 1, .matrix_val = &v_mat};
    obj fold_flts = {.cls = &cls_tags[C_ARRAY], .items = {&f_blur, &f_sat, &f_cmat}, .count = 3};
    bd.filters = &fold_flts;
    for (unsigned i = 1; i <= 100; ++i) {
        n_sat.num = 0.5 + 0.01 * (double)i; /* 0.51 .. 1.50 -> 100 unique floats, <= 33 1/32 steps */
        assert(!build_live(&win, 1080, 2400, 3.0));
    }
    assert(matrix_count <= 33 && g_vib_regs <= 33);

    /* #15: disabled bgFilters + disabled filters for backdrop-zoom & filter-limit. */
    wsubs.count = 0;
    obj f_off = {.cls = &cls_tags[C_FILTER], .filter_type = &s_blur, .enabled = 0, .radius_val = &n_rad};
    obj off_bgf = {.cls = &cls_tags[C_ARRAY], .items = {&f_off}, .count = 1};
    obj bgf_leaf = make_layer(C_BASE, "CALayer", 10, 10, 40, 40);
    bgf_leaf.bg = &c_red;
    bgf_leaf.bg_filters = &off_bgf;
    attach(&win, &wsubs, &bgf_leaf);
    assert(!build_exact(&win, 720, 1600, 2.0) && scene.header.count == 2);
    /* Backdrop with zoom=2.0 and all-disabled filters skips backdrop-zoom; 18 disabled + 1 enabled skips filter-limit. */
    wsubs.count = 0;
    obj zoom_bd = make_layer(C_BACKDROP, "CABackdropLayer", 0, 0, 100, 40);
    zoom_bd.zoom = 2.0;
    zoom_bd.filters = &off_bgf;
    attach(&win, &wsubs, &zoom_bd);
    assert(!build_exact(&win, 720, 1600, 2.0) && scene.backdrops == 0);
    obj many_flts = {.cls = &cls_tags[C_ARRAY], .count = 19};
    for (unsigned i = 0; i < 18; ++i) many_flts.items[i] = &f_off;
    many_flts.items[18] = &f_blur;
    zoom_bd.zoom = 1.0;
    zoom_bd.filters = &many_flts;
    assert(!build_exact(&win, 720, 1600, 2.0) && scene.backdrops == 1);

    /* #16: zero-coverage backdrop-aware vibrant leaf -> 0 draws, 0 declines in live mode;
     * unresolved UILabel with text still declines vibrant-coverage. */
    wsubs.count = 0;
    obj n_aware = {.cls = &cls_tags[C_NUMBER], .num = 1.0};
    obj f_vib = {.cls = &cls_tags[C_FILTER], .filter_type = &s_vibrant, .enabled = 1,
                 .aware_val = &n_aware, .matrix_val = &v_mat};
    obj vib_flts = {.cls = &cls_tags[C_ARRAY], .items = {&f_vib, &f_off}, .count = 2};
    obj vleaf = make_layer(C_BASE, "CALayer", 10, 10, 40, 20);
    vleaf.filters = &vib_flts;
    attach(&win, &wsubs, &vleaf);
    /* Live mode accepts [vibrantColorMatrix:on, disabled:off] AND zero-coverage clear leaf -> 0 vibrant draws! */
    assert(!build_live(&win, 720, 1600, 2.0) && scene.header.count == 1);
    /* Exact mode still declines vibrant-coverage on contents==nil. */
    vib_flts.count = 1;
    assert(equal(build_exact(&win, 720, 1600, 2.0), "vibrant-coverage"));
    /* Proven zero-coverage contents (shifted outside bounds by contentsTransform) -> 0 vibrant draws! */
    obj alpha_img = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 4, .ih = 4, .alpha_info = 2};
    obj shifted = make_layer(C_BASE, "CALayer", 10, 10, 20, 20);
    shifted.contents = &alpha_img;
    shifted.cxform = (ca_affine){1, 0, 0, 1, 100.0, 0.0}; /* shifted completely outside [0..20] bounds */
    shifted.clips = 1; /* unclipped contents would overflow the bounds and stay visible */
    shifted.filters = &vib_flts;
    wsubs.count = 0;
    attach(&win, &wsubs, &shifted);
    assert(!build_live(&win, 720, 1600, 2.0) && scene.header.count == 1);
    /* Proven zero-coverage CAShapeLayer vibrant leaf (empty path) -> 0 vibrant draws! */
    mock_path empty_p = {.empty = 1};
    obj vshape = make_layer(C_SHAPE, "CAShapeLayer", 10, 10, 20, 20);
    vshape.path = &empty_p;
    vshape.fill_color = &c_black;
    vshape.filters = &vib_flts;
    wsubs.count = 0;
    attach(&win, &wsubs, &vshape);
    assert(!build_live(&win, 720, 1600, 2.0) && scene.header.count == 1);
    /* Negative: unresolved UILabel with text and nil contents still declines vibrant-coverage. */
    obj lbl_del = {.cls = &cls_tags[C_LABEL], .cname = "UILabel", .text_val = &s_resize};
    vleaf.delegate = &lbl_del;
    wsubs.count = 0;
    attach(&win, &wsubs, &vleaf);
    assert(equal(build_live(&win, 720, 1600, 2.0), "vibrant-coverage"));

    /* #18: group-opacity half-open pixel-center disjoint at fractional boundary x=10.25 px. */
    wsubs.count = 0;
    obj grp = make_layer(C_BASE, "CALayer", 0, 0, 100, 40);
    grp.opacity = 0.5f;
    grp.group = 1;
    obj gsubs = {0};
    obj left = make_layer(C_BASE, "CALayer", 0, 0, 10.25, 20);
    left.bg = &c_red;
    obj right = make_layer(C_BASE, "CALayer", 10.25, 0, 10.25, 20);
    right.bg = &c_blue;
    attach(&grp, &gsubs, &left);
    attach(&grp, &gsubs, &right);
    attach(&win, &wsubs, &grp);
    /* At scale=1.0: [0, 10.25) -> ceil(-0.5..9.75)=[0,10); [10.25, 20.5) -> [10,20) => DISJOINT! */
    assert(!build_exact(&win, 200, 200, 1.0) && scene.header.count == 3);
    /* Straddling pixel center 10.5: [0, 10.75) -> [0,11) overlaps [10.25, 20.5) -> [10,20) => DECLINES
     * without a unit coverage texture, else a GPU clip group over [0,20)x[0,20). */
    left.frame.w = 10.75;
    uint32_t (*unit)(void) = scene.unit_texture;
    scene.unit_texture = NULL;
    assert(equal(build_exact(&win, 200, 200, 1.0), "group-opacity"));
    scene.unit_texture = unit_texture;
    assert(!build_exact(&win, 200, 200, 1.0) && scene.header.count == 5);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[1].opacity == 0.5f &&
           !memcmp(scene.draws[1].dst, (float[]){0, 0, 20, 20}, 16) && scene.draws[4].kind == IW_SCENE_END_CLIP);
    scene.unit_texture = unit;

    /* #34: ca_texture_find re-probe after single eviction never wipes all unseen entries! */
    reset_session();
    connected = 1;
    cache.epoch = 10;
    /* Populate 512 entries: 212 unseen (epoch 9) + 300 current-epoch (epoch 10) = full 512-slot table! */
    for (unsigned i = 0; i < CA_TEXTURE_LIMIT; ++i) {
        ca_texture_key k = {.seed = i + 1, .width = 1, .height = 1, .multiply = {1, 1, 1, 1}};
        ca_texture_entry *e = ca_texture_find(&cache, &k);
        assert(e && !e->handle);
        e->key = k;
        e->handle = 2000u + i;
        e->seen = i < 212u ? 9u : 10u;
        ++resident_textures;
    }
    assert(resident_textures == 512u);
    g_releases = 0;
    uint32_t new_tex = 0;
    ca_texture_key fresh = {.continuous_radius = 4.0, .path_box = {0, 0, 10, 10}, .path_scale = 1.0,
                            .tint = {1, 1, 1, 1}, .multiply = {1, 1, 1, 1}};
    assert(!texture(fresh, 0, 10, 10, &new_tex) && new_tex);
    /* Must evict ONLY enough to drop handles below CA_LRU_MAX_TEXTURES (512 -> 383 = 129 evictions),
     * preserving the remaining 83 unseen entries instead of wiping all 212! */
    assert(g_releases == 512u - (CA_LRU_MAX_TEXTURES - 1u));
    assert(resident_textures == CA_LRU_MAX_TEXTURES);

    ca_layer_capture_shutdown();
    puts("w25 7: Astra #4/#7/#10/#15/#16/#18/#34 quick wins passed");
}

/* 8. Spotify 9.2.6 Encore LayoutOnlyView: its LayoutOnlyLayer is a
 * CATransformLayer subclass. A flat 3-D context is a non-painting container. */
static void test_flat_transform_layer_container(void) {
    init_runtime();
    ca.transform_layer = &cls_tags[C_TRANSFORM];
    obj win = make_layer(C_WINDOW, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};
    obj tl = make_layer(C_LAYOUT_ONLY,
                        "_TtC14Encore_CoreKitP33_17E8F304B8A2751EB46B338CF6C649F315LayoutOnlyLayer",
                        20, 100, 200, 300);
    tl.bg = &c_red;        /* never rendered by a CATransformLayer */
    tl.clips = 1;          /* ignored by a CATransformLayer */
    tl.opacity = 0.5f;     /* applied to each sublayer individually */
    obj tsubs = {0};
    obj a = make_layer(C_BASE, "CALayer", 0, 0, 100, 50);
    a.bg = &c_blue;
    obj b = make_layer(C_BASE, "CALayer", 150, 60, 100, 50); /* past tl bounds: not clipped */
    b.bg = &c_gray;
    attach(&tl, &tsubs, &a);
    attach(&tl, &tsubs, &b);
    attach(&win, &wsubs, &tl);

    const char *(*builds[2])(obj *, uint32_t, uint32_t, double) = {build_exact, build_live};
    for (unsigned m = 0; m < 2; ++m) {
        assert(!builds[m](&win, 1080, 2400, 3.0));
        assert(scene.fallbacks == 0 && g_render_calls == 0);
        assert(scene.header.count == 3);
        assert(scene.draws[1].kind == IW_SCENE_SOLID && scene.draws[1].rgba[2] == 1.0f);
        assert(!memcmp(scene.draws[1].dst, (float[]){60, 300, 300, 150}, 16));
        assert(scene.draws[1].opacity == 0.5f);
        assert(scene.draws[2].kind == IW_SCENE_SOLID && fabsf(scene.draws[2].rgba[0] - 0.4f) < 1e-6f);
        assert(!memcmp(scene.draws[2].dst, (float[]){510, 480, 300, 150}, 16));
        assert(scene.draws[2].opacity == 0.5f);
    }
    /* Inside a flat context zPosition only orders siblings. */
    b.z = -1.0;
    assert(!build_exact(&win, 1080, 2400, 3.0) && scene.header.count == 3);
    assert(fabsf(scene.draws[1].rgba[0] - 0.4f) < 1e-6f && scene.draws[2].rgba[2] == 1.0f);
    b.z = 0.0;

    /* A nested flat CATransformLayer stays in tree order. */
    obj inner = make_layer(C_TRANSFORM, "CATransformLayer", 0, 200, 50, 50);
    obj isubs = {0};
    obj c = make_layer(C_BASE, "CALayer", 0, 0, 10, 10);
    c.bg = &c_black;
    attach(&inner, &isubs, &c);
    attach(&tl, &tsubs, &inner);
    assert(!build_live(&win, 1080, 2400, 3.0) && scene.fallbacks == 0 && scene.header.count == 4);
    assert(!memcmp(scene.draws[3].dst, (float[]){60, 900, 30, 30}, 16));
    /* ...but a depth inside merged contexts reorders across levels: decline. */
    c.z = 5.0;
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "special-layer"));
    c.z = 0.0;
    tsubs.count = 2;

    /* True 3-D: a perspective (m34) Y-rotated child keeps declining. */
    a.xform.cell[0] = 0.8;
    a.xform.cell[2] = -0.6;
    a.xform.cell[8] = 0.6;
    a.xform.cell[10] = 0.8;
    a.xform.cell[11] = -1.0 / 500.0;
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "special-layer"));
    assert(equal(build_live(&win, 1080, 2400, 3.0), "special-layer"));
    /* m34 alone is still a perspective context: decline. */
    a.xform = id_xform;
    a.xform.cell[11] = -1.0 / 500.0;
    assert(equal(build_exact(&win, 1080, 2400, 3.0), "special-layer"));
    a.xform = id_xform;
    assert(!build_exact(&win, 1080, 2400, 3.0) && scene.header.count == 3);
    ca_layer_capture_shutdown();
    puts("w25 8: flat CATransformLayer (Encore LayoutOnlyLayer) container walked; 3-D still declines passed");
}

int main(void) {
    test_modal_sheet_2corner_continuous();
    test_capture_only_backdrop_noop();
    test_scale_animation_zero_cache_thrash();
    test_telegram_custom_init_with_layer_no_trap();
    test_telegram_sublayer_transform_and_pivot();
    test_half_turn_with_backdrop();
    test_telegram_portal_navbar_and_casdf();
    test_astra_quick_wins();
    test_flat_transform_layer_container();
    assert(heap_path_count == 0);
    puts("w25 sheet-60fps + telegram crash/anim/navbar + astra 092: ALL 8 suites passed");
    return 0;
}
