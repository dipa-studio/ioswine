/* SPDX-License-Identifier: MIT
 * Host regression for CALayer contentsCenter (nine-slice) decomposition into
 * standard IW_SCENE_TEXTURE draws: 9-slice, 3-slice H/V, UISwitch geometry,
 * scales 1/2/3/4, contentsRect subrects, zero-span literalContentsCenter,
 * tight bounds clamping, rounded layer clip + group opacity, swizzle/multiply,
 * draw-limit overflow, invalid center/scaling/transform, drawing_mask and
 * vibrant-leaf exclusions. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    CLS_LAYER = 0,
    CLS_IMAGE,
    CLS_COLOR,
    CLS_STRING,
    CLS_FILTER,
    CLS_NUMBER,
    CLS_VALUE,
    CLS_ARRAY,
    CLS_OWNER,
    CLS_COUNT
};
static int classes[CLS_COUNT];

typedef struct obj {
    unsigned cls, refs;
    const char *class_name_str;
    const char *cstr;
    size_t w, h;
    int is_mask;
    uint32_t alpha_info;
    double rgba[4];
    struct obj *parent;
    /* filter */
    const char *filter_type;
    unsigned char enabled;
    struct obj *aware_val, *matrix_val;
    double num;
    const char *objc_type;
    ca_color_matrix mat;
    struct obj *items[2];
    size_t count;
} obj;

static obj root_layer = {.cls = CLS_LAYER, .class_name_str = "UIWindowLayer"};
static obj slice_layer = {.cls = CLS_LAYER, .class_name_str = "CALayer", .parent = &root_layer};
static obj owner_view = {.cls = CLS_OWNER, .class_name_str = "UIImageView"};
static obj rgba_img = {.cls = CLS_IMAGE, .w = 40, .h = 40, .alpha_info = 2};
static obj mask_img = {.cls = CLS_IMAGE, .w = 20, .h = 20, .is_mask = 1, .alpha_info = 0};
static obj tint_col = {.cls = CLS_COLOR, .rgba = {.25, .5, .75, .5}};
static obj bg_col = {.cls = CLS_COLOR, .rgba = {.1, .2, .3, 1.0}};
static obj str_resize = {.cls = CLS_STRING, .cstr = "resize"};
static obj str_aspect = {.cls = CLS_STRING, .cstr = "resizeAspect"};
static obj str_stretch = {.cls = CLS_STRING, .cstr = "stretch"};
static obj str_repeat = {.cls = CLS_STRING, .cstr = "repeat"};
static obj str_other_scale = {.cls = CLS_STRING, .cstr = "bogus"};
static obj str_aaaa = {.cls = CLS_STRING, .cstr = "AAAA"};
static obj str_vibrant = {.cls = CLS_STRING, .cstr = "vibrantColorMatrix"};
static obj empty_subs = {.cls = CLS_ARRAY, .count = 0};
static obj filter_arr = {.cls = CLS_ARRAY, .count = 1};
static obj vibrant_flt = {.cls = CLS_FILTER, .enabled = 1};
static obj aware_one = {.cls = CLS_NUMBER, .num = 1.0};
static obj mat_val = {.cls = CLS_VALUE, .objc_type = "{CAColorMatrix=ffffffffffffffffffff}"};

static obj *leaf_contents = &rgba_img;
static obj *leaf_bg;
static obj *leaf_mult;
static obj *leaf_swizzle;
static obj *leaf_scaling;
static obj *leaf_gravity = &str_resize;
static obj *leaf_filters;
static ca_rect leaf_uv = {0, 0, 1, 1};
static ca_rect leaf_center = {0, 0, 1, 1};
static double leaf_scale = 1.0;
static unsigned char leaf_literal;
static ca_affine leaf_transform = {1, 0, 0, 1, 0, 0};

static ca_node root_node = {.frame = {0, 0, 400, 400}, .bounds = {0, 0, 400, 400}, .sx = 1, .sy = 1,
                            .opacity = 1, .count = 1};
static ca_node leaf_node = {.frame = {10, 20, 100, 80}, .bounds = {0, 0, 100, 80}, .sx = 1, .sy = 1,
                            .opacity = 1};
static unsigned extra_solids;

static unsigned upload_calls;
static uint32_t next_tex, next_mat;
static uint8_t last_px[4];

static int nearf(float a, float b) { return fabsf(a - b) <= 1e-4f; }
static int rect_near(const float got[4], float x, float y, float w, float h) {
    return nearf(got[0], x) && nearf(got[1], y) && nearf(got[2], w) && nearf(got[3], h);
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
    return o->class_name_str ? o->class_name_str : "MockObj";
}
static size_t t_type_id(void *p) { return ((obj *)p)->cls; }
static size_t t_cg_type(void) { return CLS_IMAGE; }
static size_t t_unused_type(void) { return 999u; }
static size_t t_iw(void *p) { return ((obj *)p)->w; }
static size_t t_ih(void *p) { return ((obj *)p)->h; }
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
    uint8_t *buf;
    size_t w, h;
    unsigned saves, clips, concats, draws;
    ca_affine last_ct;
} cg_ctx;

static void *t_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    assert(!cg_ctx.buf && buf && bpc == 8 && row == w * 4 && space == ca.rgb && flags == 0x2002);
    cg_ctx.buf = buf;
    cg_ctx.w = w;
    cg_ctx.h = h;
    return &cg_ctx;
}
static void t_clear(void *c, ca_rect r) {
    assert(c == &cg_ctx && r.w == cg_ctx.w && r.h == cg_ctx.h);
    memset(cg_ctx.buf, 0, cg_ctx.w * cg_ctx.h * 4);
}
static void t_translate(void *c, double x, double y) { (void)x; (void)y; assert(c == &cg_ctx); }
static void t_scale_ctm(void *c, double x, double y) { (void)x; (void)y; assert(c == &cg_ctx); }
static void t_concat_ctm(void *c, ca_affine t) { assert(c == &cg_ctx); ++cg_ctx.concats; cg_ctx.last_ct = t; }
static void t_save_gstate(void *c) { assert(c == &cg_ctx); ++cg_ctx.saves; }
static void t_restore_gstate(void *c) { assert(c == &cg_ctx && cg_ctx.saves > 0); --cg_ctx.saves; }
static void t_clip_rect(void *c, ca_rect r) { (void)r; assert(c == &cg_ctx); ++cg_ctx.clips; }
static void t_draw_image(void *c, ca_rect r, void *img) {
    (void)r;
    assert(c == &cg_ctx && !((obj *)img)->is_mask);
    ++cg_ctx.draws;
    /* Write non-white RGB (0, 0, 0) with alpha 200 so AAAA swizzle is observable. */
    size_t n = cg_ctx.w * cg_ctx.h;
    for (size_t i = 0; i < n; ++i) {
        cg_ctx.buf[4 * i + 0] = 0;
        cg_ctx.buf[4 * i + 1] = 0;
        cg_ctx.buf[4 * i + 2] = 0;
        cg_ctx.buf[4 * i + 3] = 200;
    }
}
static void t_ctx_release(void *c) {
    assert(c == &cg_ctx && cg_ctx.buf && cg_ctx.saves == 0);
    cg_ctx.buf = NULL;
}

static uintptr_t t_msg(void *p, void *s, void *arg) {
    if (!p)
        return 0;
    obj *o = p;
    if (s == sel.isKind)
        return arg == &classes[o->cls];
    if (s == sel.at) {
        size_t idx = (size_t)arg;
        assert(o->cls == CLS_ARRAY && idx < o->count);
        return (uintptr_t)o->items[idx];
    }
    if (s == sel.value) {
        assert(o->cls == CLS_FILTER);
        if (arg == ca.aware_key)
            return (uintptr_t)o->aware_val;
        if (arg == ca.matrix_key)
            return (uintptr_t)o->matrix_val;
        return 0;
    }
    assert(0 && "unexpected selector");
    return 0;
}

static void *g_cls(void *p, void *s) {
    assert(s == sel.cls);
    return &classes[((obj *)p)->cls];
}
static void *g_parent(void *p, void *s) {
    assert(s == sel.parent);
    return ((obj *)p)->parent;
}
static void *g_contents(void *p, void *s) {
    assert(s == sel.contents);
    return p == &slice_layer ? leaf_contents : NULL;
}
static void *g_bg(void *p, void *s) {
    assert(s == sel.bg);
    return p == &slice_layer ? leaf_bg : NULL;
}
static void *g_mult(void *p, void *s) {
    assert(s == sel.mult);
    return p == &slice_layer ? leaf_mult : NULL;
}
static void *g_swizzle(void *p, void *s) {
    assert(s == sel.swizzle);
    return p == &slice_layer ? leaf_swizzle : NULL;
}
static void *g_scaling(void *p, void *s) {
    assert(s == sel.contentsScaling);
    return p == &slice_layer ? leaf_scaling : NULL;
}
static unsigned char g_literal(void *p, void *s) {
    assert(s == sel.literalContentsCenter);
    return p == &slice_layer ? leaf_literal : 0;
}
static void *g_gravity(void *p, void *s) {
    assert(s == sel.gravity);
    return p == &slice_layer ? leaf_gravity : &str_resize;
}
static void *g_utf8(void *p, void *s) {
    assert(s == sel.utf8 && ((obj *)p)->cls == CLS_STRING);
    return (void *)((obj *)p)->cstr;
}
static void *g_delegate(void *p, void *s) {
    assert(s == sel.delegate);
    return p == &slice_layer ? &owner_view : NULL;
}
static void *g_filters(void *p, void *s) {
    assert(s == sel.filters);
    return p == &slice_layer ? leaf_filters : NULL;
}
static void *g_subs(void *p, void *s) {
    (void)p;
    assert(s == sel.subs);
    return &empty_subs;
}
static size_t g_count(void *p, void *s) {
    assert(s == sel.count);
    return p ? ((obj *)p)->count : 0;
}
static unsigned char g_enabled(void *p, void *s) {
    assert(s == sel.enabled);
    return p ? ((obj *)p)->enabled : 0;
}
static unsigned char g_zero_u8(void *p, void *s) {
    (void)p;
    (void)s;
    return 0;
}
static double g_zero_f64(void *p, void *s) {
    (void)p;
    (void)s;
    return 0.0;
}
static void *g_type(void *p, void *s) {
    assert(s == sel.type && ((obj *)p)->cls == CLS_FILTER);
    return &str_vibrant;
}
static double g_number(void *p, void *s) {
    assert(s == sel.number && ((obj *)p)->cls == CLS_NUMBER);
    return ((obj *)p)->num;
}
static const char *g_objc_type(void *p, void *s) {
    assert(s == sel.objcType && ((obj *)p)->cls == CLS_VALUE);
    return ((obj *)p)->objc_type;
}
static ca_color_matrix g_matrix_value(void *p, void *s) {
    assert(s == sel.matrixValue && ((obj *)p)->cls == CLS_VALUE);
    return ((obj *)p)->mat;
}
static void g_display(void *p, void *s) {
    (void)p;
    assert(s == sel.display);
}
static unsigned char g_dirty(void *p, void *s) { (void)p; assert(s == sel.needsDisplay); return 0; }
static ca_rect g_rect(void *p, void *s) {
    assert(s == sel.rect);
    return p == &slice_layer ? leaf_uv : (ca_rect){0, 0, 1, 1};
}
static ca_rect g_center(void *p, void *s) {
    assert(s == sel.center);
    return p == &slice_layer ? leaf_center : (ca_rect){0, 0, 1, 1};
}
static double g_scale(void *p, void *s) {
    assert(s == sel.scale);
    return p == &slice_layer ? leaf_scale : 1.0;
}
static ca_affine g_transform(void *p, void *s) {
    assert(s == sel.contentsTransform);
    return p == &slice_layer ? leaf_transform : (ca_affine){1, 0, 0, 1, 0, 0};
}
static ca_rect g_bounds(void *p, void *s) {
    assert(s == sel.bounds);
    return p == &slice_layer ? leaf_node.bounds : root_node.bounds;
}
static float g_opacity(void *p, void *s) {
    assert(s == sel.opacity);
    return p == &slice_layer ? leaf_node.opacity : root_node.opacity;
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *bytes, uint32_t *out) {
    assert(w && h && bytes);
    ++upload_calls;
    memcpy(last_px, bytes, 4);
    *out = ++next_tex;
    return 1;
}
int ca_layer_release(uint32_t handle) {
    assert(handle && handle <= next_tex);
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) {
    (void)coeff;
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

static obj filler_layers[IW_SCENE_MAX_DRAWS];
static const char *r_node(void *l, ca_node *out) {
    if (l == &root_layer) {
        *out = root_node;
        out->count = extra_solids + 1;
        return NULL;
    }
    if (l == &slice_layer) {
        *out = leaf_node;
        return NULL;
    }
    *out = (ca_node){.frame = {0, 0, 4, 4}, .bounds = {0, 0, 4, 4}, .sx = 1, .sy = 1, .opacity = 1};
    return NULL;
}
static void *r_child(void *arr, size_t i) {
    (void)arr;
    if (i < extra_solids)
        return &filler_layers[i];
    assert(i == extra_solids);
    return &slice_layer;
}
static double r_z(void *p) {
    (void)p;
    return 0.0;
}
static const char *r_paint(void *l, const ca_node *n, ca_paint *p) {
    if (l == &root_layer)
        return NULL;
    if (l != &slice_layer) {
        p->rgba[3] = 1.0f;
        return NULL;
    }
    return read_paint(l, n, p);
}

static const char *build_at(uint32_t vw, uint32_t vh, double display_scale) {
    const ca_scene_reader reader = {r_node, r_child, r_z, r_paint, NULL};
    void *roots[] = {&root_layer};
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, 1, vw, vh, display_scale);
}
static void expect_decline(const char *reason, double display_scale) {
    const char *err = build_at(1000, 1000, display_scale);
    assert(err && !strcmp(err, reason) && !scene.header.count);
}

static void reset_defaults(void) {
    slice_layer.class_name_str = "CALayer";
    slice_layer.parent = &root_layer;
    rgba_img.w = 40;
    rgba_img.h = 40;
    leaf_contents = &rgba_img;
    leaf_bg = NULL;
    leaf_mult = NULL;
    leaf_swizzle = NULL;
    leaf_scaling = NULL;
    leaf_gravity = &str_resize;
    leaf_filters = NULL;
    leaf_uv = (ca_rect){0, 0, 1, 1};
    leaf_center = (ca_rect){0, 0, 1, 1};
    leaf_scale = 1.0;
    leaf_literal = 0;
    leaf_transform = (ca_affine){1, 0, 0, 1, 0, 0};
    root_node = (ca_node){.frame = {0, 0, 400, 400}, .bounds = {0, 0, 400, 400}, .sx = 1, .sy = 1,
                          .opacity = 1, .count = 1};
    leaf_node = (ca_node){.frame = {10, 20, 100, 80}, .bounds = {0, 0, 100, 80}, .sx = 1, .sy = 1,
                          .opacity = 1};
    extra_solids = 0;
    validate_only = 0;
}

static void test_nine_slice_scales(void) {
    /* Asymmetric caps (left=6pt, right=10pt, top=4pt, bottom=12pt) on a 40x32 pt
     * image rendered into 100x80 pt at contentsScale 1, 2, 3, 4 on display scales
     * 1, 2, 3, 2. Verifies top-down Y, cap_px / contentsScale * display_scale,
     * single texture upload, and exact 3x3 partition with zero cracks/overlaps. */
    const double cscales[4] = {1.0, 2.0, 3.0, 4.0};
    const double dscales[4] = {1.0, 2.0, 3.0, 2.0};
    for (unsigned s = 0; s < 4; ++s) {
        reset_defaults();
        reset_session();
        upload_calls = 0;
        double cs = cscales[s], ds = dscales[s];
        rgba_img.w = (size_t)(40.0 * cs);
        rgba_img.h = (size_t)(32.0 * cs);
        leaf_scale = cs;
        /* x: [6/40=0.15, 30/40=0.75] (w=0.60); y: [4/32=0.125, 20/32=0.625] (h=0.50) */
        leaf_center = (ca_rect){0.15, 0.125, 0.60, 0.50};

        /* Preflight must validate 9 draws without uploading any texture. */
        validate_only = 1;
        assert(!build_at(1200, 1200, ds) && scene.header.count == 9 && !upload_calls);
        validate_only = 0;

        assert(!build_at(1200, 1200, ds) && scene.header.count == 9 && scene.textures == 9);
        assert(upload_calls == 1);
        uint32_t tex = scene.draws[0].texture;
        assert(tex);

        const float xs[4] = {(float)(10 * ds), (float)(16 * ds), (float)(100 * ds), (float)(110 * ds)};
        const float ys[4] = {(float)(20 * ds), (float)(24 * ds), (float)(88 * ds), (float)(100 * ds)};
        const float us[4] = {0.0f, 0.15f, 0.75f, 1.0f};
        const float vs[4] = {0.0f, 0.125f, 0.625f, 1.0f};
        for (unsigned r = 0; r < 3; ++r) {
            for (unsigned c = 0; c < 3; ++c) {
                IWLayerDraw d = scene.draws[r * 3 + c];
                assert(d.kind == IW_SCENE_TEXTURE && d.texture == tex);
                assert(rect_near(d.dst, xs[c], ys[r], xs[c + 1] - xs[c], ys[r + 1] - ys[r]));
                assert(rect_near(d.uv, us[c], vs[r], us[c + 1] - us[c], vs[r + 1] - vs[r]));
                assert(d.opacity == 1.0f && d.corner == 0.0f);
            }
        }
    }
    reset_session();
}

static void test_three_slice_and_uiswitch(void) {
    /* 1. Horizontal 3-slice (center y=0, h=1 -> 1 Y segment, 3 X segments). */
    reset_defaults();
    rgba_img.w = 60;
    rgba_img.h = 40;
    leaf_scale = 2.0; /* 30x20 pt */
    leaf_center = (ca_rect){0.25, 0.0, 0.5, 1.0}; /* left=7.5pt, right=7.5pt */
    leaf_node.frame = (ca_rect){0, 0, 80, 40};
    leaf_node.bounds = (ca_rect){0, 0, 80, 40};
    assert(!build_at(400, 400, 2.0) && scene.header.count == 3);
    assert(rect_near(scene.draws[0].dst, 0, 0, 15, 80) && rect_near(scene.draws[0].uv, 0, 0, 0.25f, 1));
    assert(rect_near(scene.draws[1].dst, 15, 0, 130, 80) && rect_near(scene.draws[1].uv, 0.25f, 0, 0.5f, 1));
    assert(rect_near(scene.draws[2].dst, 145, 0, 15, 80) && rect_near(scene.draws[2].uv, 0.75f, 0, 0.25f, 1));

    /* 2. Vertical 3-slice (center x=0, w=1 -> 1 X segment, 3 Y segments). */
    leaf_center = (ca_rect){0.0, 0.2, 1.0, 0.6}; /* top=4pt, bottom=4pt */
    assert(!build_at(400, 400, 2.0) && scene.header.count == 3);
    assert(rect_near(scene.draws[0].dst, 0, 0, 160, 8) && rect_near(scene.draws[0].uv, 0, 0, 1, 0.2f));
    assert(rect_near(scene.draws[1].dst, 0, 8, 160, 64) && rect_near(scene.draws[1].uv, 0, 0.2f, 1, 0.6f));
    assert(rect_near(scene.draws[2].dst, 0, 72, 160, 8) && rect_near(scene.draws[2].uv, 0, 0.8f, 1, 0.2f));

    /* 3. UISwitch exact pill track geometry: 93x93px @3x -> 51x31pt @3x.
     * Unstretched Y axis (93 == 93) collapses to 1 segment -> 3 draws total. */
    rgba_img.w = 93;
    rgba_img.h = 93;
    leaf_scale = 3.0;
    leaf_center = (ca_rect){15.0 / 31.0, 15.0 / 31.0, 1.0 / 31.0, 1.0 / 31.0};
    leaf_node.frame = (ca_rect){10, 20, 51, 31};
    leaf_node.bounds = (ca_rect){0, 0, 51, 31};
    assert(!build_at(600, 600, 3.0) && scene.header.count == 3);
    assert(rect_near(scene.draws[0].dst, 30, 60, 45, 93) &&
           rect_near(scene.draws[0].uv, 0, 0, 15.f / 31.f, 1.f));
    assert(rect_near(scene.draws[1].dst, 75, 60, 63, 93) &&
           rect_near(scene.draws[1].uv, 15.f / 31.f, 0, 1.f / 31.f, 1.f));
    assert(rect_near(scene.draws[2].dst, 138, 60, 45, 93) &&
           rect_near(scene.draws[2].uv, 16.f / 31.f, 0, 15.f / 31.f, 1.f));

    /* 4. Zero-width contentsCenter: !literal widens by +/-0.5 texel; literal keeps 0 UV width. */
    rgba_img.w = 20;
    rgba_img.h = 20;
    leaf_scale = 1.0;
    leaf_center = (ca_rect){0.5, 0.0, 0.0, 1.0};
    leaf_node.frame = (ca_rect){0, 0, 40, 20};
    leaf_node.bounds = (ca_rect){0, 0, 40, 20};
    leaf_literal = 0;
    assert(!build_at(200, 200, 1.0) && scene.header.count == 3);
    /* Interior splits 9.5/30.5 move to the pixel edges 9/30 the helper's
     * ceil(edge - 0.5) scissor would use anyway (no f32 seam). */
    assert(rect_near(scene.draws[0].dst, 0, 0, 9, 20) && rect_near(scene.draws[0].uv, 0, 0, 0.475f, 1));
    assert(rect_near(scene.draws[1].dst, 9, 0, 21.0f, 20) &&
           rect_near(scene.draws[1].uv, 0.475f, 0, 0.05f, 1));
    assert(rect_near(scene.draws[2].dst, 30, 0, 10, 20) &&
           rect_near(scene.draws[2].uv, 0.525f, 0, 0.475f, 1));

    leaf_literal = 1;
    assert(!build_at(200, 200, 1.0) && scene.header.count == 3);
    assert(rect_near(scene.draws[0].dst, 0, 0, 10, 20) && rect_near(scene.draws[0].uv, 0, 0, 0.5f, 1));
    assert(rect_near(scene.draws[1].dst, 10, 0, 20, 20) && rect_near(scene.draws[1].uv, 0.5f, 0, 0.0f, 1));
    assert(rect_near(scene.draws[2].dst, 30, 0, 10, 20) && rect_near(scene.draws[2].uv, 0.5f, 0, 0.5f, 1));
    reset_session();
}

static void test_subrect_and_tight_bounds(void) {
    /* contentsRect subrect + contentsCenter: UVs interpolated inside contentsRect. */
    reset_defaults();
    rgba_img.w = 80;
    rgba_img.h = 40;
    leaf_scale = 2.0; /* full = 40x20pt; subrect uv=(0.25,0.5,0.5,0.5) -> 20x10pt */
    leaf_uv = (ca_rect){0.25, 0.5, 0.5, 0.5};
    leaf_center = (ca_rect){0.2, 0.25, 0.6, 0.5}; /* left=4pt, right=4pt, top=2.5pt, bottom=2.5pt */
    leaf_node.frame = (ca_rect){0, 0, 40, 20};
    leaf_node.bounds = (ca_rect){0, 0, 40, 20};
    assert(!build_at(200, 200, 1.0) && scene.header.count == 9);
    /* Top-left corner: dst [0,0,4,2] (split 2.5 -> pixel edge 2), uv [0.25, 0.5, 0.1, 0.125] */
    assert(rect_near(scene.draws[0].dst, 0, 0, 4, 2) &&
           rect_near(scene.draws[0].uv, 0.25f, 0.5f, 0.1f, 0.125f));
    /* Center: dst [4, 2, 32, 15], uv [0.35, 0.625, 0.3, 0.25] */
    assert(rect_near(scene.draws[4].dst, 4, 2, 32, 15) &&
           rect_near(scene.draws[4].uv, 0.35f, 0.625f, 0.3f, 0.25f));
    /* Bottom-right corner: dst [36, 17, 4, 3], uv [0.65, 0.875, 0.1, 0.125] */
    assert(rect_near(scene.draws[8].dst, 36, 17, 4, 3) &&
           rect_near(scene.draws[8].uv, 0.65f, 0.875f, 0.1f, 0.125f));

    /* Tight bounds shrink clamping (matches 23G90 prepare_9_slice 0x18401b2ac):
     * 50x10 pt image, left_cap = 25pt (0.5), right_cap = 15pt (0.3), center = [0.5, 0.7].
     * Target bounds width = 30pt (< 40pt): q1=25, q2=15 -> mid=20 -> 2 slices, center skipped! */
    reset_defaults();
    rgba_img.w = 50;
    rgba_img.h = 10;
    leaf_scale = 1.0;
    leaf_center = (ca_rect){0.5, 0.0, 0.2, 1.0};
    leaf_node.frame = (ca_rect){0, 0, 30, 10};
    leaf_node.bounds = (ca_rect){0, 0, 30, 10};
    assert(!build_at(200, 200, 1.0) && scene.header.count == 2);
    assert(rect_near(scene.draws[0].dst, 0, 0, 20, 10) && rect_near(scene.draws[0].uv, 0, 0, 0.5f, 1));
    assert(rect_near(scene.draws[1].dst, 20, 0, 10, 10) && rect_near(scene.draws[1].uv, 0.7f, 0, 0.3f, 1));

    /* Extreme shrink where p1 > a1: left_cap=40, right_cap=10 in width=30 -> q1=30, q2=20 -> mid=25. */
    leaf_center = (ca_rect){0.8, 0.0, 0.0, 1.0};
    leaf_literal = 1;
    assert(!build_at(200, 200, 1.0) && scene.header.count == 2);
    assert(rect_near(scene.draws[0].dst, 0, 0, 25, 10) && rect_near(scene.draws[0].uv, 0, 0, 0.8f, 1));
    assert(rect_near(scene.draws[1].dst, 25, 0, 5, 10) && rect_near(scene.draws[1].uv, 0.8f, 0, 0.2f, 1));

    /* Non-resize gravity (resizeAspect) stretches nine-slice inside image_box. */
    reset_defaults();
    rgba_img.w = 20;
    rgba_img.h = 10;
    leaf_scale = 1.0;
    leaf_gravity = &str_aspect;
    leaf_center = (ca_rect){0.25, 0.2, 0.5, 0.6}; /* 5pt L/R, 2pt T/B */
    leaf_node.frame = (ca_rect){0, 0, 40, 40};
    leaf_node.bounds = (ca_rect){0, 0, 40, 40}; /* aspect box = [0, 10, 40, 20] */
    assert(!build_at(200, 200, 1.0) && scene.header.count == 9);
    assert(rect_near(scene.draws[0].dst, 0, 10, 5, 2));
    assert(rect_near(scene.draws[4].dst, 5, 12, 30, 16));
    assert(rect_near(scene.draws[8].dst, 35, 28, 5, 2));
    reset_session();
}

static void test_rounded_clip_opacity_swizzle_and_limits(void) {
    /* Rounded layer clip + translucent group opacity + AAAA swizzle + multiply:
     * mask/corner apply to the WHOLE layer box (not per-slice), 9 disjoint slices
     * count as 1 logical primitive so allowsGroupOpacity=1 passes cleanly. */
    reset_defaults();
    reset_session();
    upload_calls = 0;
    rgba_img.w = 20;
    rgba_img.h = 20;
    leaf_scale = 1.0;
    leaf_center = (ca_rect){0.25, 0.25, 0.5, 0.5};
    leaf_swizzle = &str_aaaa;
    leaf_mult = &tint_col;
    leaf_scaling = &str_stretch;
    leaf_node = (ca_node){.frame = {10, 20, 60, 40}, .bounds = {0, 0, 60, 40}, .sx = 1, .sy = 1,
                          .radius = 8, .opacity = 0.5f, .clips = 1, .group_opacity = 1};
    assert(!build_at(400, 400, 2.0) && scene.header.count == 9 && upload_calls == 1);
    /* AAAA splats alpha=200 -> (200,200,200,200) * tint(0.25,0.5,0.75,0.5) -> BGRA(75,50,25,100). */
    assert(last_px[0] == 75 && last_px[1] == 50 && last_px[2] == 25 && last_px[3] == 100);
    for (unsigned i = 0; i < 9; ++i) {
        IWLayerDraw d = scene.draws[i];
        assert(d.kind == IW_SCENE_TEXTURE && d.texture == scene.draws[0].texture);
        assert(rect_near(d.mask, 20, 40, 120, 80) && nearf(d.corner, 16.0f));
        assert(rect_near(d.clip, 20, 40, 120, 80) && nearf(d.opacity, 0.5f));
    }

    /* Translucent group_opacity nine-slice WITH solid background MUST still decline group-opacity! */
    leaf_bg = &bg_col;
    expect_decline("group-opacity", 2.0);
    leaf_bg = NULL;

    /* Partial viewport clip drops offscreen slices cleanly. */
    leaf_node.opacity = 1.0f;
    leaf_node.clips = 0;
    leaf_node.radius = 0;
    leaf_node.frame = (ca_rect){10, 20, 60, 40}; /* dst [20, 40, 120, 80] at scale 2 */
    assert(!build_at(25, 45, 2.0) && scene.header.count == 1);
    assert(rect_near(scene.draws[0].dst, 20, 40, 10, 10));

    /* IW_SCENE_MAX_DRAWS overflow mid-nine-slice declines cleanly with 0 draws. */
    reset_defaults();
    rgba_img.w = 20;
    rgba_img.h = 20;
    leaf_center = (ca_rect){0.25, 0.25, 0.5, 0.5};
    extra_solids = IW_SCENE_MAX_DRAWS - 4;
    expect_decline("draw-limit", 1.0);
    extra_solids = IW_SCENE_MAX_DRAWS - 9;
    assert(!build_at(400, 400, 1.0) && scene.header.count == IW_SCENE_MAX_DRAWS);
    reset_session();
}

static void test_rejections_and_exclusions(void) {
    reset_defaults();
    /* Invalid contentsCenter variants -> nine-slice-center. */
    const ca_rect bad_centers[] = {
        {-0.1, 0, 0.5, 0.5},
        {0, -0.1, 0.5, 0.5},
        {0.2, 0.2, -0.1, 0.5},
        {0.2, 0.2, 0.5, -0.1},
        {0.6, 0.2, 0.5, 0.5},
        {0.2, 0.6, 0.5, 0.5},
        {NAN, 0.2, 0.2, 0.2},
        {0.2, INFINITY, 0.2, 0.2},
    };
    for (unsigned i = 0; i < sizeof(bad_centers) / sizeof(bad_centers[0]); ++i) {
        leaf_center = bad_centers[i];
        expect_decline("nine-slice-center", 1.0);
    }
    leaf_center = (ca_rect){0.25, 0.25, 0.5, 0.5};

    /* Repeat scaling & unknown scaling. */
    leaf_scaling = &str_repeat;
    expect_decline("nine-slice-repeat", 1.0);
    leaf_scaling = &str_other_scale;
    expect_decline("contents-scaling", 1.0);
    leaf_scaling = &str_stretch;

    /* Singular and non-finite contentsTransform on nine-slice MUST decline. */
    leaf_transform = (ca_affine){0, 0, 0, 0, 0, 0};
    expect_decline("nine-slice-contents-transform", 1.0);
    leaf_transform = (ca_affine){1, 0, 0, 1, NAN, 0};
    expect_decline("nine-slice-contents-transform", 1.0);
    leaf_transform = (ca_affine){INFINITY, 0, 0, 1, 0, 0};
    expect_decline("nine-slice-contents-transform", 1.0);
    leaf_transform = (ca_affine){1, 0, 0, 1, 0, 0};

    /* drawing_mask exclusion (CGDrawingLayer and SwiftUI.ImageLayer untinted mask + nine-slice). */
    leaf_contents = &mask_img;
    leaf_mult = &tint_col;
    slice_layer.class_name_str = cg_drawing_layer;
    expect_decline("nine-slice", 1.0);
    slice_layer.class_name_str = swiftui_image_layer;
    expect_decline("nine-slice", 1.0);

    /* Vibrant nine-slice leaf: one coverage piece per slice, all kind 5. */
    slice_layer.class_name_str = "CALayer";
    leaf_contents = &rgba_img;
    leaf_mult = NULL;
    leaf_filters = &filter_arr;
    filter_arr.items[0] = &vibrant_flt;
    vibrant_flt.aware_val = &aware_one;
    vibrant_flt.matrix_val = &mat_val;
    mat_val.mat.coeff[0] = mat_val.mat.coeff[6] = mat_val.mat.coeff[12] = mat_val.mat.coeff[18] = 1.f;
    assert(!build_at(1000, 1000, 1.0));
    unsigned vibrant_pieces = 0;
    for (uint32_t i = 0; i < scene.header.count; ++i) {
        assert(scene.draws[i].kind != IW_SCENE_TEXTURE);
        vibrant_pieces += scene.draws[i].kind == IW_SCENE_VIBRANT_MASK && scene.draws[i].rgba[1] == 1;
    }
    assert(vibrant_pieces >= 3);

    reset_session();
    assert(!rgba_img.refs && !mask_img.refs && !tint_col.refs && !bg_col.refs);
}

static void test_transformed_nine_slice(void) {
    /* Exact Aidoku Settings freeze: UIImageView 42x81 @3x, bounds=71x32,
     * center=(0.940,0.488,0.048,0.025) with horizontal flip contentsTransform. */
    reset_defaults();
    reset_session();
    upload_calls = 0;
    cg_ctx.concats = cg_ctx.draws = cg_ctx.clips = 0;
    rgba_img.w = 42;
    rgba_img.h = 81;
    leaf_scale = 3.0;
    leaf_center = (ca_rect){0.940, 0.488, 0.048, 0.025};
    leaf_node = (ca_node){.frame = {10, 20, 71, 32}, .bounds = {0, 0, 71, 32}, .sx = 1, .sy = 1, .opacity = 1};
    leaf_transform = (ca_affine){-1, 0, 0, 1, 71, 0};

    /* Preflight validates geometry with 0 CG draws & 0 uploads. */
    validate_only = 1;
    assert(!build_at(1080, 2400, 3.0) && scene.header.count == 1 && !upload_calls && !cg_ctx.draws);
    validate_only = 0;

    /* Live capture rasterizes into 1 cached 213x96 texture with all 9 slices. */
    assert(!build_at(1080, 2400, 3.0) && scene.header.count == 1 && upload_calls == 1);
    assert(scene.draws[0].kind == IW_SCENE_TEXTURE && scene.draws[0].texture != 0);
    assert(rect_near(scene.draws[0].dst, 30, 60, 213, 96));
    assert(rect_near(scene.draws[0].uv, 0, 0, 1, 1));
    assert(cg_ctx.concats == 1 && cg_ctx.draws == 9 && cg_ctx.clips == 9);
    assert(cg_ctx.last_ct.a == -1 && cg_ctx.last_ct.tx == 71);
    uint32_t h1 = scene.draws[0].texture;

    /* Second frame hits alpha_cache (0 new uploads, 0 new CG draws). */
    assert(!build_at(1080, 2400, 3.0) && scene.header.count == 1 && upload_calls == 1 &&
           scene.draws[0].texture == h1 && cg_ctx.draws == 9);

    /* Translation shifts image_box; without masksToBounds the contents
     * overflow the bounds (23G90 clips only to the placed image rect). */
    leaf_transform = (ca_affine){1, 0, 0, 1, 7.0, 0.0};
    assert(!build_at(1080, 2400, 3.0) && scene.header.count == 1 && upload_calls == 2 &&
           scene.draws[0].texture != h1);
    assert(rect_near(scene.draws[0].dst, 51, 60, 213, 96));

    /* Even entirely outside the bounds the unclipped contents stay visible. */
    leaf_transform = (ca_affine){1, 0, 0, 1, 200.0, 0.0};
    assert(!build_at(1080, 2400, 3.0) && scene.header.count == 1 && upload_calls == 3);
    assert(rect_near(scene.draws[0].dst, 630, 60, 213, 96));

    /* With masksToBounds the same transform is clipped away: 0 draws. */
    leaf_node.clips = 1;
    assert(!build_at(1080, 2400, 3.0) && scene.header.count == 0 && upload_calls == 3);
    leaf_node.clips = 0;

    reset_session();
    assert(!rgba_img.refs);
}

int main(void) {
    ca.msg = t_msg;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_type;
    ca.back_type = ca.surface_type = ca.ca_surface_type = t_unused_type;
    ca.iw = t_iw;
    ca.ih = t_ih;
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
    ca.concat_ctm = t_concat_ctm;
    ca.save_gstate = t_save_gstate;
    ca.restore_gstate = t_restore_gstate;
    ca.clip_rect = t_clip_rect;
    ca.draw_image = t_draw_image;
    ca.ctx_release = t_ctx_release;
    ca.string_class = &classes[CLS_STRING];
    ca.filter_class = &classes[CLS_FILTER];
    ca.number_class = &classes[CLS_NUMBER];
    ca.value_class = &classes[CLS_VALUE];
    ca.matrix_key = (void *)"inputColorMatrix";
    ca.aware_key = (void *)"inputBackdropAware";

    sel.cls = g_cls;
    sel.parent = g_parent;
    sel.contents = g_contents;
    sel.bg = g_bg;
    sel.mult = g_mult;
    sel.swizzle = g_swizzle;
    sel.contentsScaling = g_scaling;
    sel.literalContentsCenter = g_literal;
    sel.gravity = g_gravity;
    sel.utf8 = g_utf8;
    sel.delegate = g_delegate;
    sel.filters = g_filters;
    sel.subs = g_subs;
    sel.count = g_count;
    sel.enabled = g_enabled;
    sel.captureOnly = g_zero_u8;
    sel.zoom = g_zero_f64;
    sel.type = g_type;
    sel.number = g_number;
    sel.objcType = g_objc_type;
    sel.matrixValue = g_matrix_value;
    sel.special = g_zero_u8;
    sel.display = g_display;
    sel.needsDisplay = g_dirty;
    sel.rect = g_rect;
    sel.center = g_center;
    sel.scale = g_scale;
    sel.contentsTransform = g_transform;
    sel.bounds = g_bounds;
    sel.opacity = g_opacity;
    sel.isKind = &sel.isKind;
    sel.at = &sel.at;
    sel.value = &sel.value;

    logged_label = logged_multiply = 1;
    test_nine_slice_scales();
    test_three_slice_and_uiswitch();
    test_subrect_and_tight_bounds();
    test_rounded_clip_opacity_swizzle_and_limits();
    test_rejections_and_exclusions();
    test_transformed_nine_slice();
    sys_munmap(pixel_buf, pixel_capacity);
    puts("nine slice: 9/3-slice scales 1..4, UISwitch, subrect, zero-span, shrink, rounded/opacity, overflow and exclusions passed");
}
