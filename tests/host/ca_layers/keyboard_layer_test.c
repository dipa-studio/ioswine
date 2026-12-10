/* SPDX-License-Identifier: MIT
 * Host regression suite for iOS 26.6.2 keyboard GPU capture through
 * read_node / read_paint / read_contents / ca_scene_build / reset_session:
 *   1. UIFieldEditor empty CABackingStore (container & leaf) vs ordinary CALayer.
 *   2. UICABackdropLayer gaussianBlur + colorMatrix draw order, rounded corners,
 *      caching, and invalid combo rejections.
 *   3. _UIKBKeyViewLayer untinted CGImage mask (tinted + drawInContext) and
 *      MASK_BITMAPS = 96 pool budget + limit.
 *   4. _UIKBKeyViewLayer colorBurnBlendMode compositingFilter pass-through vs
 *      other operators and non-keyboard layers.
 *   5. UITextEffectsWindow / UIRemoteKeyboardWindow shadowOpacity > 0 vs normal
 *      app UIWindow shadow rejection. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    CLS_BASE_LAYER = 0,
    CLS_WINDOW_LAYER,
    CLS_BACKDROP,
    CLS_KB_KEY,
    CLS_CG_DRAWING,
    CLS_CUSTOM_LAYER,
    CLS_UIWINDOW,
    CLS_TEXT_EFFECTS_WIN,
    CLS_TEXT_EFFECTS_SUB,
    CLS_REMOTE_KB_WIN,
    CLS_FIELD_EDITOR,
    CLS_FIELD_EDITOR_SUB,
    CLS_UIVIEW,
    CLS_FILTER,
    CLS_STRING,
    CLS_NUMBER,
    CLS_ARRAY,
    CLS_VALUE,
    CLS_TINTED,
    CLS_IMAGE,
    CLS_STORE,
    CLS_COLOR,
    CLS_COUNT
};
static int classes[CLS_COUNT];

typedef struct obj {
    unsigned cls;
    unsigned refs;
    const char *class_name_str;
    const char *cstr;
    /* layer */
    struct obj *parent;
    struct obj *delegate;
    struct obj *contents;
    struct obj *bg;
    struct obj *mult;
    struct obj *swizzle;
    struct obj *composite;
    struct obj *filters;
    struct obj *bg_filters;
    struct obj *subs;
    struct obj *corner_curve;
    ca_rect frame, bounds;
    double radius, scale;
    float opacity, shadow;
    unsigned char clips, group, enabled, needs_display;
    struct obj *subs_on_display;
    uint8_t own_pixels[16];
    int has_own_pixels;
    /* image / store / tinted */
    struct obj *image;
    struct obj *tint;
    uint8_t mask_samples[4];
    int is_mask, reverse_decode;
    uint32_t alpha_info;
    /* color */
    double rgba[4];
    /* filter */
    struct obj *filter_type;
    struct obj *radius_val, *amount_val, *values_val, *matrix_val, *aware_val;
    /* number / value / array */
    double num;
    const char *objc_type;
    ca_color_matrix mat;
    struct obj *items[104];
    size_t count;
} obj;

static const ca_transform id_xform = {.cell = {[0] = 1, [5] = 1, [10] = 1, [15] = 1}};
static const ca_affine id_affine = {1, 0, 0, 1, 0, 0};

static obj s_circular = {.cls = CLS_STRING, .cstr = "circular"};
static obj s_resize = {.cls = CLS_STRING, .cstr = "resize"};
static obj s_center = {.cls = CLS_STRING, .cstr = "center"};
static obj s_aaaa = {.cls = CLS_STRING, .cstr = "AAAA"};
static obj s_blur = {.cls = CLS_STRING, .cstr = "gaussianBlur"};
static obj s_cmatrix = {.cls = CLS_STRING, .cstr = "colorMatrix"};
static obj s_sat = {.cls = CLS_STRING, .cstr = "colorSaturate"};
static obj s_luma = {.cls = CLS_STRING, .cstr = "luminanceCurveMap"};
static obj s_burn = {.cls = CLS_STRING, .cstr = "colorBurnBlendMode"};
static obj s_mult_blend = {.cls = CLS_STRING, .cstr = "multiplyBlendMode"};
static obj s_plusd = {.cls = CLS_STRING, .cstr = "plusD"};
static obj s_over = {.cls = CLS_STRING, .cstr = "sourceOver"};

static obj c_white = {.cls = CLS_COLOR, .rgba = {1, 1, 1, 1}};
static obj c_clear = {.cls = CLS_COLOR, .rgba = {0, 0, 0, 0}};
static obj c_tint = {.cls = CLS_COLOR, .rgba = {0.25, 0.5, 0.75, 0.5}};
static obj c_red = {.cls = CLS_COLOR, .rgba = {1, 0, 0, 1}};

static obj d_uiwindow = {.cls = CLS_UIWINDOW, .class_name_str = "UIWindow"};
static obj d_text_effects = {.cls = CLS_TEXT_EFFECTS_WIN, .class_name_str = "UITextEffectsWindow"};
static obj d_text_effects_sub = {.cls = CLS_TEXT_EFFECTS_SUB, .class_name_str = "_UICustomEffectsWindow"};
static obj d_remote_kb = {.cls = CLS_REMOTE_KB_WIN, .class_name_str = "UIRemoteKeyboardWindow"};
static obj d_field_editor = {.cls = CLS_FIELD_EDITOR, .class_name_str = "UIFieldEditor"};
static obj d_field_editor_sub = {.cls = CLS_FIELD_EDITOR_SUB, .class_name_str = "_UISearchFieldEditor"};
static obj d_uiview = {.cls = CLS_UIVIEW, .class_name_str = "UIView"};

static obj empty_store = {.cls = CLS_STORE, .class_name_str = "CABackingStore"};
static obj tinted_empty_store = {.cls = CLS_STORE, .class_name_str = "CABackingStore", .tint = &c_red};
static obj mask_img = {
    .cls = CLS_IMAGE, .mask_samples = {255, 128, 0, 64}, .is_mask = 1, .reverse_decode = 1, .alpha_info = 0};
static obj rgba_img = {.cls = CLS_IMAGE, .is_mask = 0, .alpha_info = 2};

static unsigned tex_uploads, tex_releases, mat_rpcs, own_draws;
static uint32_t next_tex = 100, next_mat = 500;
static uint8_t last_upload[16];
static float last_matrix[20];

static obj make_layer(unsigned cls, const char *name, double x, double y, double w, double h) {
    return (obj){
        .cls = cls,
        .class_name_str = name,
        .frame = {x, y, w, h},
        .bounds = {0, 0, w, h},
        .scale = 2.0,
        .opacity = 1.0f,
        .group = 1,
        .enabled = 1,
        .corner_curve = &s_circular,
    };
}

static void *t_retain(void *p) {
    assert(p);
    ++((obj *)p)->refs;
    return p;
}
static void t_release(void *p) {
    assert(p && ((obj *)p)->refs);
    --((obj *)p)->refs;
}
static const char *t_class_name(void *p) {
    obj *o = p;
    return o && o->class_name_str ? o->class_name_str : "MockObj";
}
static size_t t_type_id(void *p) { return ((obj *)p)->cls; }
static size_t t_cg_type(void) { return CLS_IMAGE; }
static size_t t_back_type(void) { return CLS_STORE; }
static size_t t_unused_type(void) { return 999u; }
static void *t_back_image(void *p) { return ((obj *)p)->image ? t_retain(((obj *)p)->image) : NULL; }
static void *t_back_tint(void *p) { return ((obj *)p)->tint ? t_retain(((obj *)p)->tint) : NULL; }
static size_t t_dim(void *p) {
    assert(((obj *)p)->cls == CLS_IMAGE);
    return 2;
}
static unsigned char t_is_mask(void *p) { return (unsigned char)((obj *)p)->is_mask; }
static uint32_t t_alpha_info(void *p) { return ((obj *)p)->alpha_info; }
static void *t_match_color(void *rgb, uint32_t intent, void *p, void *opts) {
    assert(rgb == ca.rgb && !intent && !opts && ((obj *)p)->cls == CLS_COLOR);
    return t_retain(p);
}
static size_t t_components(void *p) {
    assert(((obj *)p)->cls == CLS_COLOR);
    return 4;
}
static const double *t_values(void *p) { return ((obj *)p)->rgba; }

static struct {
    uint8_t *bytes;
    size_t w, h, channels;
    obj *clip;
    double rgba[4];
} cg;

static void *t_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    assert(!cg.bytes && buf && w && h && bpc == 8);
    assert((space == ca.rgb && flags == 0x2002 && row == w * 4) || (!space && flags == 7 && row == w));
    cg.bytes = buf;
    cg.w = w;
    cg.h = h;
    cg.channels = row / w;
    cg.clip = NULL;
    return &cg;
}
static void t_clear(void *c, ca_rect r) {
    (void)r;
    assert(c == &cg && cg.bytes);
    memset(cg.bytes, 0, cg.w * cg.h * cg.channels);
}
static void t_translate(void *c, double x, double y) {
    (void)x;
    (void)y;
    assert(c == &cg);
}
static void t_scale_ctm(void *c, double x, double y) {
    (void)x;
    (void)y;
    assert(c == &cg);
}
static void t_clip_mask(void *c, ca_rect box, void *img) {
    (void)box;
    assert(c == &cg && ((obj *)img)->cls == CLS_IMAGE && ((obj *)img)->is_mask);
    cg.clip = img;
}
static void t_fill_color(void *c, double r, double g, double b, double a) {
    assert(c == &cg);
    cg.rgba[0] = r;
    cg.rgba[1] = g;
    cg.rgba[2] = b;
    cg.rgba[3] = a;
}
static void t_fill(void *c, ca_rect box) {
    (void)box;
    assert(c == &cg && cg.clip && cg.w * cg.h == 4);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned s = cg.clip->mask_samples[i];
        unsigned cov = cg.clip->reverse_decode ? s : 255 - s;
        double a = cov * cg.rgba[3];
        if (!cov)
            continue;
        if (cg.channels == 1)
            cg.bytes[i] = (uint8_t)(a + .5);
        else {
            for (unsigned ch = 0; ch < 3; ++ch)
                cg.bytes[4 * i + ch] = (uint8_t)(a * cg.rgba[2 - ch] + .5);
            cg.bytes[4 * i + 3] = (uint8_t)(a + .5);
        }
    }
}
static void t_draw_image(void *c, ca_rect box, void *img) {
    (void)box;
    assert(c == &cg && !((obj *)img)->is_mask && cg.channels == 4);
    memset(cg.bytes, 0x80, cg.w * cg.h * 4);
}
static void t_ctx_release(void *c) {
    assert(c == &cg && cg.bytes);
    cg.bytes = NULL;
}

static uintptr_t t_msg(void *p, void *s, void *arg) {
    if (!p)
        return 0;
    obj *o = p;
    if (s == sel.isKind) {
        if (o->cls == CLS_FIELD_EDITOR_SUB && arg == &classes[CLS_FIELD_EDITOR])
            return 1;
        if (o->cls == CLS_TEXT_EFFECTS_SUB && arg == &classes[CLS_TEXT_EFFECTS_WIN])
            return 1;
        return arg == &classes[o->cls];
    }
    if (s == sel.at) {
        size_t idx = (size_t)arg;
        assert(o->cls == CLS_ARRAY && idx < o->count);
        return (uintptr_t)o->items[idx];
    }
    if (s == sel.value) {
        assert(o->cls == CLS_FILTER);
        if (arg == ca.radius_key)
            return (uintptr_t)o->radius_val;
        if (arg == ca.amount_key)
            return (uintptr_t)o->amount_val;
        if (arg == ca.values_key)
            return (uintptr_t)o->values_val;
        if (arg == ca.matrix_key)
            return (uintptr_t)o->matrix_val;
        if (arg == ca.aware_key)
            return (uintptr_t)o->aware_val;
        return 0;
    }
    if (s == sel.drawSelf) {
        assert(arg == &cg && cg.channels == 4);
        ++own_draws;
        if (o->has_own_pixels) {
            size_t n = cg.w * cg.h * 4;
            if (n > sizeof(o->own_pixels))
                n = sizeof(o->own_pixels);
            memcpy(cg.bytes, o->own_pixels, n);
        }
        return 0;
    }
    assert(0 && "unexpected selector");
    return 0;
}

/* Typed getters */
static void *g_nil(void *p, void *s) { (void)p; (void)s; return NULL; }
static unsigned char g_zero_u8(void *p, void *s) { (void)p; (void)s; return 0; }
static double g_zero_f64(void *p, void *s) { (void)p; (void)s; return 0.0; }
static size_t g_zero_sz(void *p, void *s) { (void)p; (void)s; return 0; }
static unsigned char g_hidden(void *p, void *s) { (void)p; assert(s == sel.hidden); return 0; }
static float g_opacity(void *p, void *s) { assert(s == sel.opacity); return ((obj *)p)->opacity; }
static float g_shadow(void *p, void *s) { assert(s == sel.shadow); return ((obj *)p)->shadow; }
static ca_rect g_frame(void *p, void *s) { assert(s == sel.frame); return ((obj *)p)->frame; }
static ca_rect g_bounds(void *p, void *s) { assert(s == sel.bounds); return ((obj *)p)->bounds; }
static ca_transform g_xform(void *p, void *s) { (void)p; (void)s; return id_xform; }
static ca_affine g_affine(void *p, void *s) { (void)p; (void)s; return id_affine; }
static double g_radius(void *p, void *s) { assert(s == sel.radius); return ((obj *)p)->radius; }
static size_t g_corners(void *p, void *s) { (void)p; assert(s == sel.corners); return 15u; }
static void *g_curve(void *p, void *s) { assert(s == sel.cornerCurve); return ((obj *)p)->corner_curve; }
static unsigned char g_clips(void *p, void *s) { assert(s == sel.clips); return ((obj *)p)->clips; }
static unsigned char g_group(void *p, void *s) { assert(s == sel.group); return ((obj *)p)->group; }
static void *g_cls(void *p, void *s) { assert(s == sel.cls); return &classes[((obj *)p)->cls]; }
static void *g_parent(void *p, void *s) { assert(s == sel.parent); return ((obj *)p)->parent; }
static void *g_delegate(void *p, void *s) { assert(s == sel.delegate); return ((obj *)p)->delegate; }
static void *g_subs(void *p, void *s) { assert(s == sel.subs); return ((obj *)p)->subs; }
static size_t g_count(void *p, void *s) { assert(s == sel.count); return p ? ((obj *)p)->count : 0; }
static void *g_bg(void *p, void *s) { assert(s == sel.bg); return ((obj *)p)->bg; }
static void *g_contents(void *p, void *s) { assert(s == sel.contents); return ((obj *)p)->contents; }
static void *g_mult(void *p, void *s) { assert(s == sel.mult); return ((obj *)p)->mult; }
static void *g_swizzle(void *p, void *s) { assert(s == sel.swizzle); return ((obj *)p)->swizzle; }
static void *g_composite(void *p, void *s) { assert(s == sel.composite); return ((obj *)p)->composite; }
static void *g_filters(void *p, void *s) { assert(s == sel.filters); return ((obj *)p)->filters; }
static void *g_bg_filters(void *p, void *s) { assert(s == sel.bgFilters); return ((obj *)p)->bg_filters; }
static unsigned char g_enabled(void *p, void *s) { assert(s == sel.enabled); return ((obj *)p)->enabled; }
static void *g_type(void *p, void *s) { assert(s == sel.type); return ((obj *)p)->filter_type; }
static void *g_utf8(void *p, void *s) { assert(s == sel.utf8 && ((obj *)p)->cls == CLS_STRING); return (void *)((obj *)p)->cstr; }
static double g_number(void *p, void *s) { assert(s == sel.number && ((obj *)p)->cls == CLS_NUMBER); return ((obj *)p)->num; }
static const char *g_objc_type(void *p, void *s) { assert(s == sel.objcType); return ((obj *)p)->objc_type; }
static ca_color_matrix g_matrix_value(void *p, void *s) { assert(s == sel.matrixValue); return ((obj *)p)->mat; }
static void *g_image(void *p, void *s) { assert(s == sel.image); return ((obj *)p)->image; }
static void *g_tint(void *p, void *s) { assert(s == sel.tint); return ((obj *)p)->tint; }
static double g_scale(void *p, void *s) { assert(s == sel.scale); return ((obj *)p)->scale; }
static ca_rect g_unit(void *p, void *s) { (void)p; (void)s; return (ca_rect){0, 0, 1, 1}; }
static void *g_gravity(void *p, void *s) {
    assert(s == sel.gravity);
    return ((obj *)p)->cls == CLS_KB_KEY ? &s_center : &s_resize;
}
static unsigned char g_dirty(void *p, void *s) { assert(s == sel.needsDisplay); return ((obj *)p)->needs_display; }
static void g_display(void *p, void *s) {
    assert(s == sel.display);
    obj *o = p;
    if (o->subs_on_display)
        o->subs = o->subs_on_display;
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *bytes, uint32_t *out) {
    assert(w && h && bytes);
    ++tex_uploads;
    size_t n = (size_t)w * h * 4;
    if (n <= sizeof(last_upload))
        memcpy(last_upload, bytes, n);
    *out = ++next_tex;
    return 1;
}
int ca_layer_release(uint32_t handle) {
    assert(handle >= 101 && handle <= next_tex);
    ++tex_releases;
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) {
    for (unsigned i = 0; i < 20; ++i)
        assert(__builtin_isfinite(coeff[i]));
    ++mat_rpcs;
    memcpy(last_matrix, coeff, sizeof(last_matrix));
    *out = ++next_mat;
    return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *out) {
    (void)mat;
    (void)out;
    assert(0 && "unexpected backdrop material registration");
    return 0;
}
void ca_layer_disconnect(void) {}

static const ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};

static const char *build_roots(void *const *roots, size_t nroots, uint32_t w, uint32_t h, double scale) {
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, nroots, w, h, scale);
}

static void attach(obj *parent, obj *arr, obj *child) {
    child->parent = parent;
    arr->cls = CLS_ARRAY;
    arr->items[arr->count++] = child;
    parent->subs = arr;
}

/* 1. UIFieldEditor empty CABackingStore (container & leaf) vs ordinary CALayer. */
static void test_field_editor_empty_backing(void) {
    reset_session();
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.delegate = &d_uiwindow;
    win.bg = &c_white;
    obj win_subs = {0};

    obj fe = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 2, 2);
    fe.scale = 1.0;
    fe.delegate = &d_field_editor;
    fe.contents = &empty_store;
    obj fe_subs = {0};
    obj caret = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 1, 2);
    caret.bg = &c_red;
    attach(&win, &win_subs, &fe);
    attach(&fe, &fe_subs, &caret);

    void *roots[] = {&win};
    unsigned draws_before = own_draws, uploads_before = tex_uploads;

    /* Positive (container): UIFieldEditor with child sublayer skips empty backing store. */
    validate_only = 1;
    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.header.count == 2);
    assert(own_draws == draws_before && tex_uploads == uploads_before);
    validate_only = 0;

    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.header.count == 2);
    assert(scene.draws[0].kind == IW_SCENE_SOLID && scene.draws[1].kind == IW_SCENE_SOLID);
    assert(own_draws == draws_before && tex_uploads == uploads_before);

    /* Container with backgroundColor still paints its background + child. */
    fe.bg = &c_tint;
    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_SOLID && scene.draws[2].kind == IW_SCENE_SOLID);
    fe.bg = NULL;

    /* Subclass of UIFieldEditor is also accepted. */
    fe.delegate = &d_field_editor_sub;
    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.header.count == 2);
    fe.delegate = &d_field_editor;

    /* Negative: ordinary CALayer container with empty CABackingStore declines backing-image. */
    fe.delegate = &d_uiview;
    const char *err = build_roots(roots, 1, 200, 200, 2.0);
    assert(err && !strcmp(err, "backing-image") && scene.failed_layer == &fe);
    fe.delegate = NULL;
    err = build_roots(roots, 1, 200, 200, 2.0);
    assert(err && !strcmp(err, "backing-image") && scene.failed_layer == &fe);

    /* Negative: non-base CALayer subclass even with UIFieldEditor delegate declines. */
    fe.delegate = &d_field_editor;
    fe.cls = CLS_CUSTOM_LAYER;
    err = build_roots(roots, 1, 200, 200, 2.0);
    assert(err && !strcmp(err, "backing-image") && scene.failed_layer == &fe);
    fe.cls = CLS_BASE_LAYER;

    /* Negative: swizzled or tinted empty store on UIFieldEditor declines. */
    fe.swizzle = &s_aaaa;
    err = build_roots(roots, 1, 200, 200, 2.0);
    assert(err && !strcmp(err, "backing-image"));
    fe.swizzle = NULL;
    fe.contents = &tinted_empty_store;
    err = build_roots(roots, 1, 200, 200, 2.0);
    assert(err && !strcmp(err, "backing-image"));
    fe.contents = &empty_store;

    /* Positive (leaf): UIFieldEditor with 0 children uses text_bitmap (drawInContext). */
    fe.subs = NULL;
    fe.has_own_pixels = 1;
    memcpy(fe.own_pixels, (uint8_t[]){10, 20, 30, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 16);
    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture != 0);
    assert(own_draws == draws_before + 1 && tex_uploads == uploads_before + 1);
    uint32_t leaf_tex = scene.draws[1].texture;
    /* Second frame with identical bytes reuses cached text bitmap (0 new uploads). */
    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.draws[1].texture == leaf_tex);
    assert(tex_uploads == uploads_before + 1);

    /* Transparent draw on leaf UIFieldEditor succeeds without emitting a texture draw. */
    memset(fe.own_pixels, 0, sizeof(fe.own_pixels));
    assert(!build_roots(roots, 1, 200, 200, 2.0) && scene.header.count == 1);

    /* Negative: ordinary CALayer leaf with empty CABackingStore declines backing-image. */
    fe.delegate = &d_uiview;
    err = build_roots(roots, 1, 200, 200, 2.0);
    assert(err && !strcmp(err, "backing-image") && scene.failed_layer == &fe);

    reset_session();
    assert(!fe.refs && !c_white.refs && !c_red.refs && !c_tint.refs);
}

/* 2. UICABackdropLayer gaussianBlur + colorMatrix vs invalid combos. */
static void test_backdrop_blur_color_matrix(void) {
    reset_session();
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 300);
    win.delegate = &d_text_effects;
    win.bg = &c_white;
    obj win_subs = {0};

    obj bd = make_layer(CLS_BACKDROP, "UICABackdropLayer", 0, 150, 200, 150);
    attach(&win, &win_subs, &bd);

    obj n_rad = {.cls = CLS_NUMBER, .num = 10.0};
    obj n_sat = {.cls = CLS_NUMBER, .num = 1.5};
    obj n_luma_amt = {.cls = CLS_NUMBER, .num = 0.5};
    obj n_v = {.cls = CLS_NUMBER, .num = 0.8};
    obj luma_vals = {.cls = CLS_ARRAY, .count = 4, .items = {&n_v, &n_v, &n_v, &n_v}};
    obj mat_val = {.cls = CLS_VALUE,
                   .objc_type = "{CAColorMatrix=ffffffffffffffffffff}",
                   .mat = {.coeff = {[0] = 0.9f, [4] = 0.1f, [6] = 0.9f, [9] = 0.1f, [12] = 0.9f,
                                     [14] = 0.1f, [18] = 1.0f}}};

    obj f_blur = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &n_rad};
    obj f_cm = {.cls = CLS_FILTER, .filter_type = &s_cmatrix, .enabled = 1, .matrix_val = &mat_val};
    obj f_sat = {.cls = CLS_FILTER, .filter_type = &s_sat, .enabled = 1, .amount_val = &n_sat};
    obj f_luma = {.cls = CLS_FILTER, .filter_type = &s_luma, .enabled = 1,
                  .amount_val = &n_luma_amt, .values_val = &luma_vals};
    obj flist = {.cls = CLS_ARRAY, .count = 2, .items = {&f_blur, &f_cm}};
    bd.filters = &flist;

    void *roots[] = {&win};
    unsigned base_uploads = tex_uploads, base_mats = mat_rpcs;

    /* Preflight emits both BACKDROP then VIBRANT_MASK with 0 GPU RPCs. */
    validate_only = 1;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].sigma == 20.0f);
    assert(scene.draws[2].kind == IW_SCENE_VIBRANT_MASK && scene.draws[2].texture == 1 &&
           scene.draws[2].rgba[0] == 1.0f && scene.draws[2].rgba[1] == 1.0f);
    assert(tex_uploads == base_uploads && mat_rpcs == base_mats);
    validate_only = 0;

    /* Live frame emits BACKDROP first, VIBRANT_MASK second, with matching geometry & corners. */
    bd.radius = 8.0;
    bd.clips = 0;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 3);
    assert(scene.backdrops == 1 && scene.textures == 1);
    assert(scene.draws[0].kind == IW_SCENE_SOLID);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].sigma == 20.0f &&
           scene.draws[1].corner == 16.0f && !scene.draws[1].texture);
    assert(!memcmp(scene.draws[1].mask, (float[]){0, 300, 400, 300}, 16));
    assert(scene.draws[2].kind == IW_SCENE_VIBRANT_MASK && scene.draws[2].sigma == 0.0f &&
           scene.draws[2].corner == 16.0f && scene.draws[2].texture != 0);
    assert(!memcmp(scene.draws[2].mask, (float[]){0, 300, 400, 300}, 16));
    assert(!memcmp(scene.draws[2].dst, (float[]){0, 300, 400, 300}, 16));
    assert(!memcmp(scene.draws[2].uv, (float[]){0, 0, 1, 1}, 16));
    assert(scene.draws[2].rgba[0] == (float)next_mat && scene.draws[2].rgba[1] == 1.0f);
    assert(tex_uploads == base_uploads + 1 && mat_rpcs == base_mats + 1);
    assert(!memcmp(last_matrix, mat_val.mat.coeff, sizeof(last_matrix)));
    char line[256];
    size_t len = format_accepted(line, sizeof(line), 1, 0);
    line[len] = '\0';
    assert(strstr(line, " vibrant=1 backdrops=1 output=scanout\n") != NULL);

    /* Next frame reuses both vibrant_solid_tex and matrix handle (0 new RPCs). */
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 3);
    assert(tex_uploads == base_uploads + 1 && mat_rpcs == base_mats + 1);

    /* Clear backgroundColor (alpha == 0) is allowed. */
    bd.bg = &c_clear;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 3);
    bd.bg = NULL;

    /* Radius 0 gaussianBlur + colorMatrix skips blur draw and emits only VIBRANT_MASK. */
    n_rad.num = 0.0;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 2);
    assert(scene.backdrops == 0 && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    n_rad.num = 10.0;

    /* Disabled colorMatrix emits only IW_SCENE_BACKDROP. */
    f_cm.enabled = 0;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP);
    f_cm.enabled = 1;

    /* Negative controls: reset session so we also verify 0 op10/op21 RPCs on declines! */
    reset_session();
    base_uploads = tex_uploads;
    base_mats = mat_rpcs;
    bd.radius = 0.0;

    /* With contents -> filter-order-or-type. */
    bd.contents = &rgba_img;
    const char *err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type") && scene.failed_layer == &bd);
    bd.contents = NULL;

    /* With children -> filter-order-or-type. */
    obj bd_subs = {0}, child = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 10, 10);
    attach(&bd, &bd_subs, &child);
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type") && scene.failed_layer == &bd);
    bd.subs = NULL;

    /* With children installed during displayIfNeeded -> filter-order-or-type. */
    bd.needs_display = 1;
    bd.subs_on_display = &bd_subs;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type") && scene.failed_layer == &bd);
    bd.needs_display = 0;
    bd.subs_on_display = NULL;
    bd.subs = NULL;

    /* With non-zero backgroundColor alpha -> filter-order-or-type. */
    bd.bg = &c_tint;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type") && scene.failed_layer == &bd);
    bd.bg = NULL;

    /* UIVisualEffectView (DuckDuckGo) order [colorMatrix, gaussianBlur]: an
     * identity alpha row commutes with the blur, so it draws like the
     * blur-then-matrix pair. */
    flist.count = 2;
    flist.items[0] = &f_cm;
    flist.items[1] = &f_blur;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].sigma == 20.0f &&
           scene.draws[2].kind == IW_SCENE_VIBRANT_MASK && scene.draws[2].rgba[1] == 1.0f);
    assert(!memcmp(last_matrix, mat_val.mat.coeff, sizeof(last_matrix)));
    /* Its children, contents or own tint still decline. */
    bd.bg = &c_tint;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type") && scene.failed_layer == &bd);
    bd.bg = NULL;
    /* A non-identity alpha row does not commute with the blur. */
    mat_val.mat.coeff[18] = 0.5f;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type"));
    mat_val.mat.coeff[18] = 1.0f;
    mat_val.mat.coeff[15] = 0.25f;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type"));
    mat_val.mat.coeff[15] = 0.0f;
    /* Saturation or a material pre-stage after the leading matrix stays strict. */
    flist.count = 3;
    flist.items[2] = &f_sat;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type"));
    flist.items[1] = &f_luma;
    flist.items[2] = &f_blur;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type"));
    /* Two color matrices stay strict. */
    flist.items[1] = &f_blur;
    flist.items[2] = &f_cm;
    err = build_roots(roots, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "filter-order-or-type"));

    /* Standalone [colorMatrix] without gaussianBlur is M applied to the backdrop. */
    flist.count = 1;
    flist.items[0] = &f_cm;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 2);
    assert(scene.backdrops == 0 && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);

    /* [gaussianBlur(disabled), colorMatrix(enabled)] is the same standalone matrix. */
    f_blur.enabled = 0;
    flist.count = 2;
    flist.items[0] = &f_blur;
    flist.items[1] = &f_cm;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 2);
    assert(scene.backdrops == 0 && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    f_blur.enabled = 1;
    reset_session();
    base_uploads = tex_uploads;
    base_mats = mat_rpcs;

    /* 3-stage dark keyboard. The wire receives Gaussian then M*S; no extra
     * UNORM clamp and no second saturation in the Gaussian draw. */
    flist.count = 3;
    flist.items[0] = &f_blur;
    flist.items[1] = &f_sat;
    flist.items[2] = &f_cm;
    assert(!build_roots(roots, 1, 400, 600, 2.0));
    assert(scene.header.count == 3 && scene.draws[1].kind == IW_SCENE_BACKDROP &&
           scene.draws[2].kind == IW_SCENE_VIBRANT_MASK);
    assert(fabs(last_matrix[0] - .9 * (.2126 + 1.5 * .7873)) < 1e-6);
    assert(fabs(last_matrix[1] - .9 * (-.5 * .7152)) < 1e-6);
    assert(last_matrix[4] == mat_val.mat.coeff[4] && last_matrix[18] == 1.0f);
    /* Backdrop stages precede both its tint and the keyboard's native children. */
    bd.bg = &c_tint;
    child.bg = &c_red;
    bd.subs = &bd_subs;
    assert(!build_roots(roots, 1, 400, 600, 2.0) && scene.header.count == 5);
    assert(scene.draws[2].kind == IW_SCENE_VIBRANT_MASK && scene.draws[3].kind == IW_SCENE_SOLID &&
           scene.draws[4].kind == IW_SCENE_SOLID);
    bd.bg = bd.subs = NULL;
    float input[4] = {.7f, .1f, .45f, .8f};
    for (unsigned i = 0; i < 20; ++i)
        mat_val.mat.coeff[i] = (int)(i % 7) * .21f - .6f;
    /* Compare on a mixed RGBA input, including the alpha row and biases. */
    for (int s = 0; s <= 4; ++s) {
        n_sat.num = s;
        assert(!build_roots(roots, 1, 400, 600, 2.0));
        double luma = .2126 * input[0] + .7152 * input[1] + .0722 * input[2];
        double sat[4] = {input[0], input[1], input[2], input[3]};
        if (s != 1) {
            for (unsigned c = 0; c < 3; ++c)
                sat[c] = (1.0 - s) * luma + s * input[c];
            sat[0] -= s * .0001 * input[0];
        }
        for (unsigned row = 0; row < 4; ++row) {
            double expected = mat_val.mat.coeff[row * 5 + 4], actual = last_matrix[row * 5 + 4];
            for (unsigned c = 0; c < 4; ++c) {
                expected += mat_val.mat.coeff[row * 5 + c] * sat[c];
                actual += last_matrix[row * 5 + c] * input[c];
            }
            assert(fabs(expected - actual) < 1e-6);
        }
    }
    base_uploads = tex_uploads;
    base_mats = mat_rpcs;
    flist.items[1] = &f_cm;
    flist.items[2] = &f_sat;
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "filter-order-or-type"));
    flist.items[2] = &f_cm;
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "filter-order-or-type"));
    flist.items[0] = &f_luma;
    flist.items[1] = &f_blur;
    flist.items[2] = &f_cm;
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "filter-order-or-type"));

    /* Non-backdrop layer with [gaussianBlur, colorMatrix]. */
    flist.count = 2;
    flist.items[0] = &f_blur;
    flist.items[1] = &f_cm;
    bd.cls = CLS_BASE_LAYER;
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "filter-order-or-type"));
    bd.cls = CLS_BACKDROP;

    /* Invalid / nonfinite matrix -> vibrant-input-matrix. */
    f_cm.matrix_val = NULL;
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "vibrant-input-matrix"));
    f_cm.matrix_val = &mat_val;
    mat_val.mat.coeff[3] = NAN;
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "vibrant-input-matrix"));
    mat_val.mat.coeff[3] = 0.0f;

    /* Physical sigma > 128 declines blur-scale BEFORE any op10 upload or op21 registration! */
    n_rad.num = 70.0; /* 70 * 2 = 140 > 128 */
    assert(!strcmp(build_roots(roots, 1, 400, 600, 2.0), "blur-scale"));
    assert(tex_uploads == base_uploads && mat_rpcs == base_mats);

    reset_session();
    assert(!c_white.refs && !c_clear.refs && !c_tint.refs && !rgba_img.refs);
}

/* 3 & 4. _UIKBKeyViewLayer untinted mask + MASK_BITMAPS=96 + colorBurnBlendMode pass-through. */
static void test_kb_key_mask_and_compositing(void) {
    reset_session();
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 200);
    win.delegate = &d_text_effects;
    win.bg = &c_white;
    obj win_subs = {0};

    obj key = make_layer(CLS_KB_KEY, "_UIKBKeyViewLayer", 10, 20, 1, 1);
    key.contents = &mask_img;
    key.mult = &c_tint;
    obj f_burn = {.cls = CLS_FILTER, .filter_type = &s_burn, .enabled = 1};
    obj f_mult = {.cls = CLS_FILTER, .filter_type = &s_mult_blend, .enabled = 1};
    obj f_plusd = {.cls = CLS_FILTER, .filter_type = &s_plusd, .enabled = 1};
    obj f_over = {.cls = CLS_FILTER, .filter_type = &s_over, .enabled = 1};
    key.composite = &f_burn;
    attach(&win, &win_subs, &key);

    void *roots[] = {&win};
    unsigned base_uploads = tex_uploads;

    /* Positive: _UIKBKeyViewLayer with untinted mask + contentsMultiplyColor + CAFilter(colorBurnBlendMode). */
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture != 0);
    assert(tex_uploads == base_uploads + 1);
    assert(!memcmp(last_upload, (uint8_t[]){96, 64, 32, 128, 48, 32, 16, 64, 0, 0, 0, 0, 24, 16, 8, 32}, 16));

    /* Positive: NSString("colorBurnBlendMode") compositingFilter is also accepted on _UIKBKeyViewLayer. */
    key.composite = &s_burn;
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 2);

    /* Positive: sourceOver or disabled non-burn filter still accepted. */
    key.composite = &f_over;
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 2);
    f_mult.enabled = 0;
    key.composite = &f_mult;
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 2);
    f_mult.enabled = 1;

    /* Negative: _UIKBKeyViewLayer with OTHER compositing filters declines compositing-filter! */
    key.composite = &f_mult;
    const char *err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &key);
    key.composite = &f_plusd;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &key);
    key.composite = &s_mult_blend;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &key);
    key.composite = &d_uiview; /* non-filter / non-string object */
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &key);
    key.composite = &f_burn;

    /* Negative: backgroundFilters on _UIKBKeyViewLayer still declines compositing-filter. */
    obj bgf_arr = {.cls = CLS_ARRAY, .count = 1, .items = {&f_burn}};
    key.bg_filters = &bgf_arr;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &key);
    key.bg_filters = NULL;

    /* Negative: non-keyboard layer with colorBurnBlendMode declines compositing-filter! */
    obj plain = make_layer(CLS_BASE_LAYER, "CALayer", 20, 20, 10, 10);
    plain.bg = &c_red;
    plain.composite = &f_burn;
    win_subs.count = 0;
    attach(&win, &win_subs, &plain);
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &plain);
    plain.composite = &s_burn;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &plain);
    plain.cls = CLS_CG_DRAWING;
    plain.class_name_str = cg_drawing_layer;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "compositing-filter") && scene.failed_layer == &plain);

    /* Negative: ordinary CALayer with untinted CGImage mask declines untinted-image-mask. */
    plain.cls = CLS_BASE_LAYER;
    plain.class_name_str = "CALayer";
    plain.composite = NULL;
    plain.bg = NULL;
    plain.contents = &mask_img;
    plain.mult = &c_tint;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "untinted-image-mask") && scene.failed_layer == &plain);
    plain.mult = NULL;
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "untinted-image-mask") && scene.failed_layer == &plain);

    /* Positive: _UIKBKeyViewLayer untinted mask without multiply uses drawInContext + bitmaps[] cache,
     * and scales across >60 keys (MASK_BITMAPS = 96), rejecting the 97th distinct mask. */
    reset_session();
    static obj kb_keys[MASK_BITMAPS + 1];
    static const uint8_t key_px[16] = {7, 8, 9, 255, 60, 31, 17, 128, 0, 0, 0, 0, 3, 7, 19, 64};
    win_subs.count = 0;
    for (unsigned i = 0; i < MASK_BITMAPS + 1; ++i) {
        kb_keys[i] = make_layer(CLS_KB_KEY, "_UIKBKeyViewLayer", (double)(i % 10) * 2.0,
                                (double)(i / 10) * 2.0, 1.0, 1.0);
        kb_keys[i].contents = &mask_img;
        kb_keys[i].composite = &f_burn;
        kb_keys[i].has_own_pixels = 1;
        memcpy(kb_keys[i].own_pixels, key_px, sizeof(key_px));
        kb_keys[i].own_pixels[0] = (uint8_t)(i + 1);
    }
    /* First test 60 keys (full keyboard > old limit) + cache hit + mutation detection. */
    for (unsigned i = 0; i < 60; ++i)
        attach(&win, &win_subs, &kb_keys[i]);
    base_uploads = tex_uploads;
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 61);
    assert(tex_uploads == base_uploads + 60);
    uint32_t k0_tex = scene.draws[1].texture;
    /* Frame 2: identical pixels -> 0 new uploads! */
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 61);
    assert(tex_uploads == base_uploads + 60 && scene.draws[1].texture == k0_tex);
    /* Mutate key 0 (e.g. Shift / highlight): exact byte diff releases old handle and uploads new one. */
    unsigned rel_before = tex_releases;
    kb_keys[0].own_pixels[1] ^= 0x55;
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == 61);
    assert(tex_uploads == base_uploads + 61 && tex_releases == rel_before + 1 &&
           scene.draws[1].texture != k0_tex);

    /* Fill all 96 MASK_BITMAPS slots -> succeeds; 97th distinct key -> drawing-mask-limit. */
    for (unsigned i = 60; i < MASK_BITMAPS; ++i)
        attach(&win, &win_subs, &kb_keys[i]);
    assert(!build_roots(roots, 1, 400, 400, 2.0) && scene.header.count == MASK_BITMAPS + 1);
    attach(&win, &win_subs, &kb_keys[MASK_BITMAPS]);
    err = build_roots(roots, 1, 400, 400, 2.0);
    assert(err && !strcmp(err, "drawing-mask-limit") && scene.failed_layer == &kb_keys[MASK_BITMAPS]);

    reset_session();
    for (unsigned i = 0; i < MASK_BITMAPS + 1; ++i)
        assert(!kb_keys[i].refs);
    assert(!mask_img.refs && !c_white.refs && !c_tint.refs && !c_red.refs);
}

/* 5. UITextEffectsWindow / UIRemoteKeyboardWindow shadowOpacity > 0 vs normal UIWindow. */
static void test_keyboard_window_shadow(void) {
    reset_session();
    obj app_win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 300);
    app_win.delegate = &d_uiwindow;
    app_win.bg = &c_white;
    obj app_subs = {0};
    obj app_card = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 50, 50);
    app_card.delegate = &d_uiview;
    app_card.bg = &c_tint;
    attach(&app_win, &app_subs, &app_card);

    obj kb_win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 300);
    kb_win.delegate = &d_text_effects;
    obj kb_subs = {0}, kb_host_subs = {0};
    obj kb_host = make_layer(CLS_BASE_LAYER, "CALayer", 0, 150, 200, 150);
    kb_host.delegate = &d_uiview;
    obj popup = make_layer(CLS_BASE_LAYER, "CALayer", 30, 10, 30, 45);
    popup.delegate = &d_uiview;
    popup.bg = &c_white;
    popup.shadow = 0.35f; /* key-down popup shadow inside UITextEffectsWindow */
    attach(&kb_win, &kb_subs, &kb_host);
    attach(&kb_host, &kb_host_subs, &popup);

    void *both_roots[] = {&app_win, &kb_win};

    /* Positive: keycap popup shadow inside UITextEffectsWindow is ignored (no decline!). */
    assert(!build_roots(both_roots, 2, 400, 600, 2.0) && scene.header.count == 3);

    /* Positive: subclass of UITextEffectsWindow is also allowed. */
    kb_win.delegate = &d_text_effects_sub;
    assert(!build_roots(both_roots, 2, 400, 600, 2.0) && scene.header.count == 3);

    /* Positive: UIRemoteKeyboardWindow is also allowed. */
    kb_win.delegate = &d_remote_kb;
    assert(!build_roots(both_roots, 2, 400, 600, 2.0) && scene.header.count == 3);
    kb_win.delegate = &d_text_effects;

    /* Negative: normal app UIWindow with shadowOpacity > 0 MUST still decline "shadow",
     * even in the same multi-window frame while UITextEffectsWindow is visible! */
    app_card.shadow = 0.25f;
    const char *err = build_roots(both_roots, 2, 400, 600, 2.0);
    assert(err && !strcmp(err, "shadow") && !scene.header.count && scene.failed_layer == &app_card);
    app_card.shadow = 0.0f;

    /* Negative: detached layer (no keyboard window ancestor) with shadowOpacity > 0 declines "shadow". */
    obj detached = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 40, 40);
    detached.delegate = &d_uiview;
    detached.bg = &c_red;
    detached.shadow = 0.5f;
    void *one_root[] = {&detached};
    err = build_roots(one_root, 1, 400, 600, 2.0);
    assert(err && !strcmp(err, "shadow") && scene.failed_layer == &detached);

    /* Negative: when keyboard window classes are unresolved (NULL), shadow declines conservatively. */
    void *saved_tew = ca.text_effects_window, *saved_rkw = ca.remote_kb_window;
    ca.text_effects_window = ca.remote_kb_window = NULL;
    err = build_roots(both_roots, 2, 400, 600, 2.0);
    assert(err && !strcmp(err, "shadow") && scene.failed_layer == &popup);
    ca.text_effects_window = saved_tew;
    ca.remote_kb_window = saved_rkw;

    reset_session();
    assert(!c_white.refs && !c_tint.refs && !c_red.refs);
}

int main(void) {
    ca.msg = t_msg;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_type;
    ca.back_type = t_back_type;
    ca.surface_type = ca.ca_surface_type = t_unused_type;
    ca.back_image = t_back_image;
    ca.back_tint = t_back_tint;
    ca.iw = ca.ih = t_dim;
    ca.is_mask = t_is_mask;
    ca.alpha_info = t_alpha_info;
    ca.rgb = &classes[CLS_COLOR];
    ca.match_color = t_match_color;
    ca.components = t_components;
    ca.values = t_values;
    ca.bitmap = t_bitmap;
    ca.clear = t_clear;
    ca.translate = t_translate;
    ca.scale_ctm = t_scale_ctm;
    ca.clip_mask = t_clip_mask;
    ca.fill_color = t_fill_color;
    ca.fill = t_fill;
    ca.draw_image = t_draw_image;
    ca.ctx_release = t_ctx_release;

    ca.base_layer = &classes[CLS_BASE_LAYER];
    ca.window_layer = &classes[CLS_WINDOW_LAYER];
    ca.backdrop = &classes[CLS_BACKDROP];
    ca.field_editor = &classes[CLS_FIELD_EDITOR];
    ca.text_effects_window = &classes[CLS_TEXT_EFFECTS_WIN];
    ca.remote_kb_window = &classes[CLS_REMOTE_KB_WIN];
    ca.tinted = &classes[CLS_TINTED];
    ca.filter_class = &classes[CLS_FILTER];
    ca.string_class = &classes[CLS_STRING];
    ca.number_class = &classes[CLS_NUMBER];
    ca.array_class = &classes[CLS_ARRAY];
    ca.value_class = &classes[CLS_VALUE];
    ca.radius_key = (void *)"inputRadius";
    ca.amount_key = (void *)"inputAmount";
    ca.values_key = (void *)"inputValues";
    ca.matrix_key = (void *)"inputColorMatrix";
    ca.aware_key = (void *)"inputBackdropAware";

    sel.bounds = g_bounds;
    sel.frame = g_frame;
    sel.subs = g_subs;
    sel.z = g_zero_f64;
    sel.hidden = g_hidden;
    sel.opacity = g_opacity;
    sel.clips = g_clips;
    sel.group = g_group;
    sel.transform = sel.subTransform = g_xform;
    sel.flipped = g_zero_u8;
    sel.radius = g_radius;
    sel.corners = g_corners;
    sel.cornerCurve = g_curve;
    sel.usesCornerRadii = g_zero_u8;
    sel.cornerContents = sel.mask = sel.borderColor = sel.animations = g_nil;
    sel.border = g_zero_f64;
    sel.shadow = g_shadow;
    sel.bg = g_bg;
    sel.contents = g_contents;
    sel.rect = sel.center = g_unit;
    sel.gravity = g_gravity;
    sel.scale = g_scale;
    sel.contentsTransform = g_affine;
    sel.swizzle = g_swizzle;
    sel.contentsScaling = g_nil;
    sel.literalContentsCenter = g_zero_u8;
    sel.display = g_display;
    sel.needsDisplay = g_dirty;
    sel.mult = g_mult;
    sel.filters = g_filters;
    sel.bgFilters = g_bg_filters;
    sel.composite = g_composite;
    sel.count = g_count;
    sel.utf8 = g_utf8;
    sel.type = g_type;
    sel.enabled = g_enabled;
    sel.number = g_number;
    sel.objcType = g_objc_type;
    sel.matrixValue = g_matrix_value;
    sel.parent = g_parent;
    sel.captureOnly = g_zero_u8;
    sel.zoom = g_zero_f64;
    sel.cls = g_cls;
    sel.special = g_zero_u8;
    sel.image = g_image;
    sel.tint = g_tint;
    sel.delegate = g_delegate;
    sel.text = sel.richText = g_nil;
    sel.isKind = &sel.isKind;
    sel.at = &sel.at;
    sel.value = &sel.value;
    sel.drawSelf = &sel.drawSelf;
    (void)g_zero_sz;

    logged_label = logged_multiply = logged_blur = logged_vibrant = logged_text_draw = 1;

    test_field_editor_empty_backing();
    test_backdrop_blur_color_matrix();
    test_kb_key_mask_and_compositing();
    test_keyboard_window_shadow();

    if (pixel_buf)
        sys_munmap(pixel_buf, pixel_capacity);
    puts("keyboard layers: UIFieldEditor empty store, UICABackdropLayer blur+colorMatrix, "
         "_UIKBKeyViewLayer mask/96-limit/colorBurn, and keyboard-window shadow passed");
}
