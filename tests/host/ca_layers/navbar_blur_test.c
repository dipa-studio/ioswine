/* SPDX-License-Identifier: MIT
 * Host regression for IWM2 op 22 IW_BACKDROP_MATERIAL and op 20 kind 6
 * IW_SCENE_BACKDROP_MATERIAL through ca_scene_build / read_paint /
 * register_material / reset_session / filter_detail. Covers exact measured
 * Yattee Browsing scrolled nav-bar values, partial subsets, no-op skips,
 * 64-entry cache/limit/reset, helper errors, wrong order/range rejections,
 * and kinds 3/4/5 isolation. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    CLS_LAYER = 0,
    CLS_BACKDROP,
    CLS_FILTER,
    CLS_STRING,
    CLS_NUMBER,
    CLS_ARRAY,
    CLS_ARRAY_MUTABLE,
    CLS_VALUE,
    CLS_IMAGE,
    CLS_OWNER,
    CLS_LABEL_CONTENT,
    CLS_TEXT_LAYER,
    CLS_LABEL,
    CLS_COUNT
};
static int classes[CLS_COUNT];

typedef struct obj {
    unsigned cls, refs;
    const char *class_name_str;
    const char *cstr;
    struct obj *parent;
    /* filter */
    struct obj *filter_type;
    unsigned char enabled;
    struct obj *radius_val, *amount_val, *values_val, *aware_val, *matrix_val;
    /* number / value / array */
    double num;
    const char *objc_type;
    ca_color_matrix mat;
    struct obj *items[8];
    size_t count;
} obj;

static obj root_layer = {.cls = CLS_LAYER, .class_name_str = "UIWindowLayer"};
static obj nav_layer = {.cls = CLS_BACKDROP, .class_name_str = "UICABackdropLayer", .parent = &root_layer, .enabled = 1};
static obj owner_view = {.cls = CLS_OWNER, .class_name_str = "_UIVisualEffectBackdropView"};
static obj label_owner = {.cls = CLS_LABEL, .class_name_str = "UILabel"};
static obj *leaf_delegate = &owner_view;
static obj s_luma = {.cls = CLS_STRING, .cstr = "luminanceCurveMap"};
static obj s_sat = {.cls = CLS_STRING, .cstr = "colorSaturate"};
static obj s_bright = {.cls = CLS_STRING, .cstr = "colorBrightness"};
static obj s_blur = {.cls = CLS_STRING, .cstr = "gaussianBlur"};
static obj s_vibrant = {.cls = CLS_STRING, .cstr = "vibrantColorMatrix"};
static obj s_resize = {.cls = CLS_STRING, .cstr = "resize"};
static obj empty_arr = {.cls = CLS_ARRAY, .count = 0};
static obj filter_arr = {.cls = CLS_ARRAY};

static obj n_luma_amt = {.cls = CLS_NUMBER, .num = 0.75};
static obj n_v0 = {.cls = CLS_NUMBER, .num = 0.80};
static obj n_v1 = {.cls = CLS_NUMBER, .num = 0.90};
static obj n_v2 = {.cls = CLS_NUMBER, .num = 1.10};
static obj n_v3 = {.cls = CLS_NUMBER, .num = 0.825};
static obj luma_vals = {.cls = CLS_ARRAY_MUTABLE, .class_name_str = "__NSArrayM", .count = 4,
                        .items = {&n_v0, &n_v1, &n_v2, &n_v3}};
static obj n_sat = {.cls = CLS_NUMBER, .num = 1.1};
static obj n_bright = {.cls = CLS_NUMBER, .num = 0.1};
static obj n_blur = {.cls = CLS_NUMBER, .num = 22.5};
static obj n_aware = {.cls = CLS_NUMBER, .num = 1.0};
static obj v_matrix = {.cls = CLS_VALUE, .objc_type = "{CAColorMatrix=ffffffffffffffffffff}"};
static obj alpha_img = {.cls = CLS_IMAGE};

static obj f_luma = {.cls = CLS_FILTER, .filter_type = &s_luma, .enabled = 1,
                     .amount_val = &n_luma_amt, .values_val = &luma_vals};
static obj f_sat = {.cls = CLS_FILTER, .filter_type = &s_sat, .enabled = 1, .amount_val = &n_sat};
static obj f_bright = {.cls = CLS_FILTER, .filter_type = &s_bright, .enabled = 1, .amount_val = &n_bright};
static obj f_blur = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &n_blur};
static obj f_vibrant = {.cls = CLS_FILTER, .filter_type = &s_vibrant, .enabled = 1,
                        .aware_val = &n_aware, .matrix_val = &v_matrix};

static obj *leaf_contents;
static obj *leaf_filters;
static ca_node root_node = {.frame = {0, 0, 360, 800}, .bounds = {0, 0, 360, 800}, .sx = 1, .sy = 1,
                            .opacity = 1, .count = 1};
static ca_node nav_node = {.frame = {0, 0, 360, 100}, .bounds = {0, 0, 360, 100}, .sx = 1, .sy = 1,
                           .opacity = 1};

static unsigned mat_rpcs, vib_rpcs, tex_releases, tex_uploads;
static uint32_t next_mat = 700, next_vib = 900, next_tex = 100, forced_mat_handle;
static int fail_mat_rpc;
static IWBackdropMaterial last_registered;

static int nearf(float a, float b) { return fabsf(a - b) <= 1e-6f; }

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
static size_t t_dim(void *p) {
    (void)p;
    return 2;
}
static unsigned char t_not_mask(void *p) {
    (void)p;
    return 0;
}
static uint32_t t_alpha_info(void *p) {
    (void)p;
    return 2; /* PremultipliedFirst */
}
static uint8_t cg_dummy[16];
static void *t_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    (void)w;
    (void)h;
    (void)bpc;
    (void)row;
    (void)space;
    (void)flags;
    return buf;
}
static void t_clear(void *c, ca_rect r) {
    (void)r;
    memset(c, 0, 16);
}
static void t_draw_image(void *c, ca_rect r, void *img) {
    (void)r;
    (void)img;
    memset(c, 255, 16);
}
static void t_ctx_release(void *c) { (void)c; }

static uintptr_t t_msg(void *p, void *s, void *arg) {
    if (!p)
        return 0;
    obj *o = p;
    if (s == sel.isKind) {
        if (o->cls == CLS_ARRAY_MUTABLE && arg == &classes[CLS_ARRAY])
            return 1;
        return arg == &classes[o->cls];
    }
    if (s == sel.at) {
        size_t idx = (size_t)arg;
        assert((o->cls == CLS_ARRAY || o->cls == CLS_ARRAY_MUTABLE) && idx < o->count);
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
static void *g_nil(void *p, void *s) {
    (void)p;
    (void)s;
    return NULL;
}
static void *g_delegate(void *p, void *s) {
    assert(s == sel.delegate);
    return p == &nav_layer ? leaf_delegate : NULL;
}
static void *g_text(void *p, void *s) {
    (void)p;
    assert(s == sel.text);
    return &s_resize;
}
static void *g_filters(void *p, void *s) {
    assert(s == sel.filters);
    return p == &nav_layer ? leaf_filters : NULL;
}
static void *g_contents(void *p, void *s) {
    assert(s == sel.contents);
    return p == &nav_layer ? leaf_contents : NULL;
}
static void *g_subs(void *p, void *s) {
    (void)p;
    assert(s == sel.subs);
    return &empty_arr;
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
    return ((obj *)p)->filter_type;
}
static void *g_utf8(void *p, void *s) {
    assert(s == sel.utf8 && ((obj *)p)->cls == CLS_STRING);
    return (void *)((obj *)p)->cstr;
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
static ca_rect g_unit(void *p, void *s) {
    (void)p;
    (void)s;
    return (ca_rect){0, 0, 1, 1};
}
static void *g_gravity(void *p, void *s) {
    (void)p;
    assert(s == sel.gravity);
    return &s_resize;
}
static double g_scale(void *p, void *s) {
    (void)p;
    assert(s == sel.scale);
    return 3.0;
}
static ca_rect g_bounds(void *p, void *s) {
    assert(s == sel.bounds);
    return p == &nav_layer ? nav_node.bounds : root_node.bounds;
}
static float g_opacity(void *p, void *s) {
    assert(s == sel.opacity);
    return p == &nav_layer ? nav_node.opacity : root_node.opacity;
}
static ca_affine g_identity(void *p, void *s) {
    (void)p;
    assert(s == sel.contentsTransform);
    return (ca_affine){1, 0, 0, 1, 0, 0};
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *bytes, uint32_t *out) {
    (void)w;
    (void)h;
    (void)bytes;
    ++tex_uploads;
    *out = ++next_tex;
    return 1;
}
int ca_layer_release(uint32_t handle) {
    /* Op 22 material handles (>= 700) must NEVER be passed to op 7 release. */
    assert(handle >= 101 && handle < 700);
    ++tex_releases;
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) {
    (void)coeff;
    ++vib_rpcs;
    *out = ++next_vib;
    return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *out) {
    assert(mat && out);
    ++mat_rpcs;
    last_registered = *mat;
    if (fail_mat_rpc) {
        *out = 0;
        return 0;
    }
    if (forced_mat_handle == UINT32_MAX) {
        *out = 0;
        return 1;
    }
    *out = forced_mat_handle ? forced_mat_handle : ++next_mat;
    return 1;
}
void ca_layer_disconnect(void) {}

static const char *r_node(void *l, ca_node *out) {
    *out = l == &root_layer ? root_node : nav_node;
    return NULL;
}
static void *r_child(void *arr, size_t i) {
    (void)arr;
    assert(!i);
    return &nav_layer;
}
static double r_z(void *p) {
    (void)p;
    return 0.0;
}
static const char *r_paint(void *l, const ca_node *n, ca_paint *p) {
    if (l == &root_layer) {
        p->rgba[0] = p->rgba[1] = p->rgba[2] = p->rgba[3] = 1.0f;
        return NULL;
    }
    return read_paint(l, n, p);
}
static const char *build_at(double scale) {
    const ca_scene_reader reader = {r_node, r_child, r_z, r_paint, NULL};
    void *roots[] = {&root_layer};
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, 1, 1080, 2400, scale);
}
static void expect_decline(const char *reason, double scale) {
    const char *err = build_at(scale);
    assert(err && !strcmp(err, reason) && !scene.header.count && scene.failed_layer == &nav_layer);
}

static void reset_yattee_chain(void) {
    nav_layer.cls = CLS_BACKDROP;
    nav_layer.enabled = 1;
    nav_layer.parent = &root_layer;
    nav_node = (ca_node){.frame = {0, 0, 360, 100}, .bounds = {0, 0, 360, 100}, .sx = 1, .sy = 1,
                         .opacity = 1};
    leaf_contents = NULL;
    leaf_delegate = &owner_view;
    leaf_filters = &filter_arr;
    n_luma_amt.cls = CLS_NUMBER;
    n_luma_amt.num = 0.75;
    n_v0.cls = n_v1.cls = n_v2.cls = n_v3.cls = CLS_NUMBER;
    n_v0.num = 0.80;
    n_v1.num = 0.90;
    n_v2.num = 1.10;
    n_v3.num = 0.825;
    luma_vals.cls = CLS_ARRAY_MUTABLE;
    luma_vals.count = 4;
    luma_vals.items[0] = &n_v0;
    luma_vals.items[1] = &n_v1;
    luma_vals.items[2] = &n_v2;
    luma_vals.items[3] = &n_v3;
    n_sat.cls = CLS_NUMBER;
    n_sat.num = 1.1;
    n_bright.cls = CLS_NUMBER;
    n_bright.num = 0.1;
    n_blur.cls = CLS_NUMBER;
    n_blur.num = 22.5;
    f_luma = (obj){.cls = CLS_FILTER, .filter_type = &s_luma, .enabled = 1,
                   .amount_val = &n_luma_amt, .values_val = &luma_vals};
    f_sat = (obj){.cls = CLS_FILTER, .filter_type = &s_sat, .enabled = 1, .amount_val = &n_sat};
    f_bright = (obj){.cls = CLS_FILTER, .filter_type = &s_bright, .enabled = 1, .amount_val = &n_bright};
    f_blur = (obj){.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &n_blur};
    filter_arr.count = 4;
    filter_arr.items[0] = &f_luma;
    filter_arr.items[1] = &f_sat;
    filter_arr.items[2] = &f_bright;
    filter_arr.items[3] = &f_blur;
    fail_mat_rpc = 0;
    forced_mat_handle = 0;
    validate_only = 0;
}

static void test_single_variable_blur(void) {
    reset_yattee_chain();
    obj type = {.cls = CLS_STRING, .cstr = "variableBlur"};
    f_blur.filter_type = &type;
    filter_arr.count = 1;
    filter_arr.items[0] = &f_blur;
    assert(!build_at(3) && scene.backdrops == 1 && scene.draws[1].kind == IW_SCENE_BACKDROP &&
           scene.draws[1].sigma == 67.5f);
    n_blur.num = 10000;
    assert(!build_at(3) && scene.backdrops == 1 && scene.draws[1].sigma <= 128);
    n_blur.num = -1;
    assert(!build_at(3) && !scene.backdrops);
    n_blur.num = 0;
    assert(!build_at(3) && !scene.backdrops);
    f_blur.radius_val = NULL;
    assert(!build_at(3) && !scene.backdrops);
    f_blur.radius_val = &type;
    expect_decline("blur-radius", 3);
    f_blur.enabled = 0;
    assert(!build_at(3) && !scene.backdrops);
    f_blur.enabled = 1;
    nav_layer.cls = CLS_LAYER;
    expect_decline("filter-order-or-type", 3);
    puts("CABackdropLayer variableBlur: accepted uniform blur, radius limits, no-ops and invalid input checked");
    reset_yattee_chain();
}

static void test_yattee_chain_and_subsets(void) {
    reset_yattee_chain();
    reset_session();
    mat_rpcs = 0;
    logged_material = 0;

    /* Preflight validates kind 6 with placeholder handle 1 and zero op22 RPCs. */
    validate_only = 1;
    assert(!build_at(3.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL && !scene.draws[1].texture);
    assert(scene.draws[1].rgba[0] == 1.0f && scene.draws[1].rgba[1] == 0.0f &&
           scene.draws[1].rgba[2] == 0.0f && scene.draws[1].rgba[3] == 0.0f);
    assert(nearf(scene.draws[1].sigma, 67.5f) && !mat_rpcs && !material_count);
    validate_only = 0;

    /* Real Yattee Browsing scrolled nav-bar chain: exact measured values. */
    assert(!build_at(3.0) && scene.header.count == 2 && scene.backdrops == 1);
    IWLayerDraw d = scene.draws[1];
    assert(d.kind == IW_SCENE_BACKDROP_MATERIAL && !d.texture && nearf(d.sigma, 67.5f));
    assert(d.rgba[0] == 701.0f && d.rgba[1] == 0.0f && d.rgba[2] == 0.0f && d.rgba[3] == 0.0f);
    assert(d.uv[0] == 0 && d.uv[1] == 0 && d.uv[2] == 0 && d.uv[3] == 0);
    assert(mat_rpcs == 1 && material_count == 1 && logged_material == 1);
    assert(last_registered.flags == (IW_MAT_LUMA_CURVE | IW_MAT_SATURATE | IW_MAT_BRIGHTNESS));
    assert(nearf(last_registered.luma_values[0], 0.80f) && nearf(last_registered.luma_values[1], 0.90f) &&
           nearf(last_registered.luma_values[2], 1.10f) && nearf(last_registered.luma_values[3], 0.825f));
    assert(nearf(last_registered.luma_amount, 0.75f) && nearf(last_registered.saturation, 1.1f) &&
           nearf(last_registered.brightness, 0.1f));
    char accepted_line[256];
    size_t accepted_len = format_accepted(accepted_line, sizeof(accepted_line), 1, 0);
    assert(accepted_len < sizeof(accepted_line));
    accepted_line[accepted_len] = '\0';
    assert(strstr(accepted_line, " vibrant=0 backdrops=1 output=scanout\n") != NULL);

    /* Identical material on next frame hits cache (0 new op22 RPCs). */
    assert(!build_at(3.0) && scene.draws[1].rgba[0] == 701.0f && mat_rpcs == 1);

    /* Backdrop with both pre-blur material and contents emits kind 6 then kind 2. */
    unsigned uploads_before = tex_uploads;
    leaf_contents = &alpha_img;
    assert(!build_at(3.0) && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL && scene.draws[1].rgba[0] == 701.0f);
    assert(scene.draws[2].kind == IW_SCENE_TEXTURE && scene.draws[2].texture &&
           tex_uploads == uploads_before + 1);
    leaf_contents = NULL;

    /* Partial subsets: [luma, blur] with unset inputAmount (defaults to 1.0) and [-4, 4] values. */
    f_luma.amount_val = NULL;
    n_v0.num = -4.0;
    n_v3.num = 4.0;
    filter_arr.count = 2;
    filter_arr.items[0] = &f_luma;
    filter_arr.items[1] = &f_blur;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL && mat_rpcs == 2);
    assert(last_registered.flags == IW_MAT_LUMA_CURVE && nearf(last_registered.luma_amount, 1.0f));
    assert(nearf(last_registered.luma_values[0], -4.0f) && nearf(last_registered.luma_values[3], 4.0f));
    assert(last_registered.saturation == 1.0f && last_registered.brightness == 0.0f);

    /* [sat, bright, blur] with negative brightness. */
    n_bright.num = -0.25;
    filter_arr.count = 3;
    filter_arr.items[0] = &f_sat;
    filter_arr.items[1] = &f_bright;
    filter_arr.items[2] = &f_blur;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL && mat_rpcs == 3);
    assert(last_registered.flags == (IW_MAT_SATURATE | IW_MAT_BRIGHTNESS));
    assert(last_registered.luma_amount == 0.0f && nearf(last_registered.saturation, 1.1f) &&
           nearf(last_registered.brightness, -0.25f));

    /* [bright] alone with NO gaussianBlur -> kind 6 with sigma == 0 (even on non-uniform scale). */
    filter_arr.count = 1;
    filter_arr.items[0] = &f_bright;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL);
    assert(scene.draws[1].sigma == 0.0f && last_registered.flags == IW_MAT_BRIGHTNESS);
    assert(last_registered.saturation == 1.0f && nearf(last_registered.brightness, -0.25f));
    nav_node.sx = 2.0;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL && scene.draws[1].sigma == 0.0f);
    filter_arr.count = 2;
    filter_arr.items[1] = &f_blur;
    expect_decline("blur-scale", 3.0);
    nav_node.sx = 1.0;

    /* No-op skips: luma(amount=0), sat(1.0), bright(0.0), disabled filters -> plain kind 3, 0 op22 RPCs. */
    reset_yattee_chain();
    unsigned before = mat_rpcs;
    n_luma_amt.num = 0.0;
    n_sat.num = 1.0;
    n_bright.num = 0.0;
    assert(!build_at(3.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && nearf(scene.draws[1].sigma, 67.5f));
    assert(mat_rpcs == before);

    /* All no-ops without blur -> no backdrop draw emitted. */
    filter_arr.count = 3;
    assert(!build_at(3.0) && scene.header.count == 1 && mat_rpcs == before);

    /* -0.0f canonicalizes to +0.0f in material cache. */
    reset_yattee_chain();
    filter_arr.count = 2;
    filter_arr.items[0] = &f_luma;
    filter_arr.items[1] = &f_blur;
    n_v0.num = 0.0;
    assert(!build_at(3.0));
    float h_pos0 = scene.draws[1].rgba[0];
    unsigned after_pos = mat_rpcs;
    n_v0.num = -0.0;
    assert(!build_at(3.0) && scene.draws[1].rgba[0] == h_pos0 && mat_rpcs == after_pos);

    reset_session();
    assert(!material_count);
}

static void test_cache_limit_and_helper_errors(void) {
    reset_yattee_chain();
    reset_session();
    unsigned base = mat_rpcs;

    /* Helper failure and out-of-range handles -> helper-backdrop-material, cache untouched. */
    fail_mat_rpc = 1;
    expect_decline("helper-backdrop-material", 3.0);
    assert(mat_rpcs == base + 1 && !material_count);
    fail_mat_rpc = 0;

    forced_mat_handle = UINT32_MAX; /* returns 0 */
    expect_decline("helper-backdrop-material", 3.0);
    assert(!material_count);
    forced_mat_handle = IW_SCENE_MAX_MATERIAL_HANDLE + 1;
    expect_decline("helper-backdrop-material", 3.0);
    assert(!material_count);

    /* Exact boundary handle 2^24 accepted. */
    forced_mat_handle = IW_SCENE_MAX_MATERIAL_HANDLE;
    assert(!build_at(3.0) && (uint32_t)scene.draws[1].rgba[0] == IW_SCENE_MAX_MATERIAL_HANDLE);
    reset_session();
    forced_mat_handle = 0;

    /* Fill all 64 distinct materials; 65th declines with backdrop-material-limit. */
    base = mat_rpcs;
    filter_arr.count = 1;
    filter_arr.items[0] = &f_bright;
    for (unsigned i = 0; i < IW_SCENE_MAX_MATERIALS; ++i) {
        n_bright.num = 0.01 * (double)(i + 1);
        assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_BACKDROP_MATERIAL);
    }
    assert(material_count == IW_SCENE_MAX_MATERIALS && mat_rpcs == base + IW_SCENE_MAX_MATERIALS);
    /* Cached handle still hits at limit=64. */
    n_bright.num = 0.01;
    assert(!build_at(3.0) && mat_rpcs == base + IW_SCENE_MAX_MATERIALS);
    /* 65th declines without touching helper. */
    n_bright.num = 0.99;
    expect_decline("backdrop-material-limit", 3.0);
    assert(mat_rpcs == base + IW_SCENE_MAX_MATERIALS);

    /* Disconnect/reset clears material_cache without calling op 7 release. */
    unsigned rel_before = tex_releases;
    reset_session();
    assert(!material_count && tex_releases == rel_before);
    assert(!build_at(3.0) && material_count == 1 && mat_rpcs == base + IW_SCENE_MAX_MATERIALS + 1);
    reset_session();
}

static void test_rejections_and_isolation(void) {
    reset_yattee_chain();
    reset_session();
    unsigned base = mat_rpcs;

    /* Wrong filter orders -> filter-order-or-type. */
    filter_arr.count = 2;
    filter_arr.items[0] = &f_blur;
    filter_arr.items[1] = &f_luma;
    expect_decline("filter-order-or-type", 3.0);

    filter_arr.items[0] = &f_blur;
    filter_arr.items[1] = &f_bright;
    expect_decline("filter-order-or-type", 3.0);

    filter_arr.items[0] = &f_bright;
    filter_arr.items[1] = &f_sat;
    expect_decline("filter-order-or-type", 3.0);

    filter_arr.items[0] = &f_sat;
    filter_arr.items[1] = &f_luma;
    expect_decline("filter-order-or-type", 3.0);

    filter_arr.items[0] = &f_luma;
    filter_arr.items[1] = &f_luma;
    expect_decline("filter-order-or-type", 3.0);

    /* Mixed pre-blur + blur + post-blur saturate -> filter-order-or-type. */
    filter_arr.count = 3;
    filter_arr.items[0] = &f_luma;
    filter_arr.items[1] = &f_blur;
    filter_arr.items[2] = &f_sat;
    expect_decline("filter-order-or-type", 3.0);

    /* Non-backdrop layer with luminanceCurveMap or colorBrightness -> filter-order-or-type. */
    nav_layer.cls = CLS_LAYER;
    filter_arr.count = 1;
    filter_arr.items[0] = &f_luma;
    expect_decline("filter-order-or-type", 3.0);
    filter_arr.items[0] = &f_bright;
    expect_decline("filter-order-or-type", 3.0);
    nav_layer.cls = CLS_BACKDROP;

    /* Out-of-range / malformed parameters. */
    reset_yattee_chain();
    n_luma_amt.num = -0.01;
    expect_decline("backdrop-luma-amount", 3.0);
    n_luma_amt.num = 1.01;
    expect_decline("backdrop-luma-amount", 3.0);
    n_luma_amt.num = NAN;
    expect_decline("backdrop-luma-amount", 3.0);
    n_luma_amt.cls = CLS_STRING;
    expect_decline("backdrop-luma-amount", 3.0);
    n_luma_amt.cls = CLS_NUMBER;
    n_luma_amt.num = 0.75;

    f_luma.values_val = NULL;
    expect_decline("backdrop-luma-values", 3.0);
    f_luma.values_val = &n_sat; /* not an array */
    expect_decline("backdrop-luma-values", 3.0);
    f_luma.values_val = &luma_vals;
    luma_vals.count = 3;
    expect_decline("backdrop-luma-values", 3.0);
    luma_vals.count = 5;
    expect_decline("backdrop-luma-values", 3.0);
    luma_vals.count = 4;
    n_v2.cls = CLS_STRING;
    expect_decline("backdrop-luma-values", 3.0);
    n_v2.cls = CLS_NUMBER;
    n_v2.num = 4.01;
    expect_decline("backdrop-luma-values", 3.0);
    n_v2.num = -4.01;
    expect_decline("backdrop-luma-values", 3.0);
    n_v2.num = NAN;
    expect_decline("backdrop-luma-values", 3.0);
    n_v2.num = 1.10;

    f_bright.amount_val = NULL;
    expect_decline("backdrop-brightness", 3.0);
    f_bright.amount_val = &n_bright;
    n_bright.num = -1.01;
    expect_decline("backdrop-brightness", 3.0);
    n_bright.num = 1.01;
    expect_decline("backdrop-brightness", 3.0);
    n_bright.num = NAN;
    expect_decline("backdrop-brightness", 3.0);
    n_bright.num = 0.1;

    n_sat.num = 4.01;
    expect_decline("blur-saturation", 3.0);
    n_sat.num = -0.1;
    expect_decline("blur-saturation", 3.0);
    n_sat.num = 1.1;

    /* Physical sigma > 128 declines blur-scale BEFORE registering op 22 material. */
    n_blur.num = 50.0; /* 50 * 3 = 150 > 128 */
    expect_decline("blur-scale", 3.0);
    n_blur.num = 22.5;
    assert(mat_rpcs == base && !material_count);

    /* Existing kinds 3, 4, and 5 remain 100% unaffected. */
    filter_arr.count = 1;
    filter_arr.items[0] = &f_blur;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_BACKDROP && nearf(scene.draws[1].sigma, 67.5f));
    assert(mat_rpcs == base);

    filter_arr.count = 2;
    filter_arr.items[0] = &f_blur;
    filter_arr.items[1] = &f_sat;
    n_sat.num = 1.8;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_GAUSSIAN_SATURATE);
    assert(nearf(scene.draws[1].sigma, 67.5f) && nearf(scene.draws[1].rgba[0], 1.8f) && mat_rpcs == base);

    /* Kind 5 vibrant leaf unaffected. */
    nav_layer.cls = CLS_LAYER;
    leaf_contents = &alpha_img;
    filter_arr.count = 1;
    filter_arr.items[0] = &f_vibrant;
    v_matrix.mat.coeff[0] = v_matrix.mat.coeff[6] = v_matrix.mat.coeff[12] = v_matrix.mat.coeff[18] = 1.f;
    unsigned uploads_before = tex_uploads;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK && vib_rpcs == 1);
    assert(tex_uploads == uploads_before + 1 && mat_rpcs == base);

    /* Leaf text/label layers with rendered contents succeed (never false missing-text-backing);
     * without contents they still decline missing-text-backing. */
    filter_arr.count = 0;
    nav_layer.cls = CLS_LABEL_CONTENT;
    leaf_contents = &alpha_img;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture);
    leaf_contents = NULL;
    expect_decline("missing-text-backing", 3.0);
    nav_layer.cls = CLS_TEXT_LAYER;
    leaf_contents = &alpha_img;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture);
    leaf_contents = NULL;
    expect_decline("missing-text-backing", 3.0);
    nav_layer.cls = CLS_LAYER;
    leaf_delegate = &label_owner;
    leaf_contents = &alpha_img;
    assert(!build_at(3.0) && scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture);
    leaf_contents = NULL;
    expect_decline("missing-text-backing", 3.0);
    leaf_delegate = &owner_view;

    reset_session();
    assert(!alpha_img.refs && !material_count && !matrix_count);
}

int main(void) {
    (void)cg_dummy;
    ca.msg = t_msg;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_type;
    ca.back_type = ca.surface_type = ca.ca_surface_type = t_unused_type;
    ca.iw = ca.ih = t_dim;
    ca.is_mask = t_not_mask;
    ca.alpha_info = t_alpha_info;
    ca.rgb = &classes[CLS_OWNER];
    ca.bitmap = t_bitmap;
    ca.clear = t_clear;
    ca.draw_image = t_draw_image;
    ca.ctx_release = t_ctx_release;
    ca.backdrop = &classes[CLS_BACKDROP];
    ca.label = &classes[CLS_LABEL];
    ca.label_content = &classes[CLS_LABEL_CONTENT];
    ca.text_layer = &classes[CLS_TEXT_LAYER];
    ca.filter_class = &classes[CLS_FILTER];
    ca.string_class = &classes[CLS_STRING];
    ca.number_class = &classes[CLS_NUMBER];
    ca.array_class = &classes[CLS_ARRAY];
    ca.value_class = &classes[CLS_VALUE];
    ca.radius_key = (void *)"inputRadius";
    ca.amount_key = (void *)"inputAmount";
    ca.values_key = (void *)"inputValues";
    ca.aware_key = (void *)"inputBackdropAware";
    ca.matrix_key = (void *)"inputColorMatrix";

    sel.cls = g_cls;
    sel.parent = g_parent;
    sel.bg = sel.composite = sel.bgFilters = sel.mult = sel.swizzle = sel.contentsScaling = sel.richText = g_nil;
    sel.delegate = g_delegate;
    sel.text = g_text;
    sel.filters = g_filters;
    sel.contents = g_contents;
    sel.subs = g_subs;
    sel.count = g_count;
    sel.enabled = g_enabled;
    sel.captureOnly = g_zero_u8;
    sel.zoom = g_zero_f64;
    sel.type = g_type;
    sel.utf8 = g_utf8;
    sel.number = g_number;
    sel.objcType = g_objc_type;
    sel.matrixValue = g_matrix_value;
    sel.special = g_zero_u8;
    sel.literalContentsCenter = g_zero_u8;
    sel.display = g_display;
    sel.needsDisplay = g_dirty;
    sel.rect = sel.center = g_unit;
    sel.gravity = g_gravity;
    sel.scale = g_scale;
    sel.bounds = g_bounds;
    sel.opacity = g_opacity;
    sel.contentsTransform = g_identity;
    sel.isKind = &sel.isKind;
    sel.at = &sel.at;
    sel.value = &sel.value;

    logged_label = logged_multiply = logged_blur = logged_vibrant = 1;
    test_single_variable_blur();
    test_yattee_chain_and_subsets();
    test_cache_limit_and_helper_errors();
    test_rejections_and_isolation();
    sys_munmap(pixel_buf, pixel_capacity);
    puts("navbar blur: op22 caching/limit/reset/errors, Yattee 4-filter chain, subsets, no-ops, order/range rejections and kind3/4/5 isolation passed");
}
