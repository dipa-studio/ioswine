/* SPDX-License-Identifier: MIT
 * End-to-end host regression suite for IWM2 op21 IW_VIBRANT_MATRIX and op20
 * kind5 IW_SCENE_VIBRANT_MASK through ca_scene_build / read_paint /
 * read_contents / register_vibrant / reset_session. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    CLS_LAYER = 0,
    CLS_WINDOW,
    CLS_CA_WINDOW,
    CLS_BACKDROP,
    CLS_HOST,
    CLS_PORTAL,
    CLS_METAL,
    CLS_FILTER,
    CLS_STRING,
    CLS_NUMBER,
    CLS_VALUE,
    CLS_TINTED,
    CLS_IMAGE,
    CLS_STORE,
    CLS_SURFACE,
    CLS_CA_SURFACE,
    CLS_COLOR,
    CLS_ARRAY,
    CLS_SHADOW_VIEW,
    CLS_COUNT
};

static int classes[CLS_COUNT];

typedef struct obj {
    unsigned cls;
    unsigned refs;
    /* layer */
    struct obj *parent;
    const char *class_name_str;
    /* image / store / tinted / surface */
    struct obj *image;
    struct obj *tint;
    struct obj *inner_surface;
    int is_mask;
    uint32_t alpha_info;
    /* color */
    double rgba[4];
    /* filter */
    const char *filter_type_str;
    unsigned char enabled;
    struct obj *aware_val;
    struct obj *matrix_val;
    /* number */
    double num;
    /* value */
    const char *objc_type;
    ca_color_matrix mat;
    /* array */
    struct obj *items[4];
    size_t count;
} obj;

static obj root_layer = {.cls = CLS_LAYER, .class_name_str = "UIWindowLayer"};
static obj mid_layer = {.cls = CLS_LAYER, .parent = &root_layer, .class_name_str = "CALayer"};
static obj leaf_layer = {.cls = CLS_LAYER, .parent = &mid_layer, .class_name_str = "CALayer"};
static obj empty_subs = {.cls = CLS_ARRAY, .count = 0};
static obj non_empty_subs = {.cls = CLS_ARRAY, .count = 1};
static obj filter_list = {.cls = CLS_ARRAY, .count = 1};
static obj vibrant_filter = {.cls = CLS_FILTER, .filter_type_str = "vibrantColorMatrix", .enabled = 1};
static obj extra_filter = {.cls = CLS_FILTER, .filter_type_str = "gaussianBlur", .enabled = 0};
static obj aware_num = {.cls = CLS_NUMBER, .num = 1.0};
static obj matrix_val = {.cls = CLS_VALUE, .objc_type = "{CAColorMatrix=ffffffffffffffffffff}"};
static obj alpha_img = {.cls = CLS_IMAGE, .is_mask = 0, .alpha_info = 2};
static obj mask_img = {.cls = CLS_IMAGE, .is_mask = 1, .alpha_info = 0};
static obj opaque_img = {.cls = CLS_IMAGE, .is_mask = 0, .alpha_info = 0};
static obj store_obj = {.cls = CLS_STORE};
static obj tinted_obj = {.cls = CLS_TINTED};
static obj surface_obj = {.cls = CLS_SURFACE};
static obj ca_surface_obj = {.cls = CLS_CA_SURFACE, .inner_surface = &surface_obj};
static obj bg_color = {.cls = CLS_COLOR, .rgba = {0.2, 0.3, 0.4, 0.5}};
static obj tint_color = {.cls = CLS_COLOR, .rgba = {0.1, 0.2, 0.9, 0.75}};
static obj mult_color = {.cls = CLS_COLOR, .rgba = {1.0, 0.5, 0.25, 0.5}};

static const uint32_t measured_23g90_bits[20] = {
    0x3f99ba5eu, 0xbf1670b0u, 0xbde82060u, 0x00000000u, 0x3dcccccdU,
    0xbe98fbcau, 0x3f69bd51u, 0xbde9fb61u, 0x00000000u, 0x3dcccccdU,
    0xbe99728au, 0xbf1617a0u, 0x3fb16873u, 0x00000000u, 0x3dcccccdU,
    0x00000000u, 0x00000000u, 0x00000000u, 0x3f800000u, 0x00000000u,
};

static obj *leaf_contents;
static obj *leaf_bg;
static obj *leaf_mult;
static obj *leaf_filters;
static obj *leaf_subs;
static int add_sub_on_display;
static int hide_leaf;

static ca_node root_node = {
    .frame = {0, 0, 100, 100}, .bounds = {0, 0, 100, 100}, .sx = 1, .sy = 1, .opacity = 1};
static ca_node mid_node = {.frame = {4, 6, 40, 40},
                           .bounds = {0, 0, 40, 40},
                           .sx = 1,
                           .sy = 1,
                           .radius = 5,
                           .opacity = 0.5f,
                           .clips = 1,
                           .count = 1};
static ca_node leaf_node = {
    .frame = {2, 3, 28, 27}, .bounds = {0, 0, 28, 27}, .sx = 1, .sy = 1, .opacity = 1};

static unsigned tex_uploads, tex_releases, mat_registrations;
static uint32_t next_tex = 100, next_mat = 500;
static uint32_t last_released_tex, forced_mat_handle;
static int fail_mat_register;
static uint8_t last_tex_upload[16];
static float last_registered_matrix[20];
static unsigned clip_mask_calls, draw_image_calls;
static double last_fill_rgba[4];

static void *t_retain(void *p) {
    assert(p);
    ++((obj *)p)->refs;
    return p;
}
static void t_release(void *p) {
    assert(p && ((obj *)p)->refs);
    --((obj *)p)->refs;
}
static size_t t_type_id(void *p) { return ((obj *)p)->cls; }
static size_t t_cg_type(void) { return CLS_IMAGE; }
static size_t t_back_type(void) { return CLS_STORE; }
static size_t t_surface_type(void) { return CLS_SURFACE; }
static size_t t_ca_surface_type(void) { return CLS_CA_SURFACE; }
static void *t_back_image(void *p) { return ((obj *)p)->image ? t_retain(((obj *)p)->image) : NULL; }
static void *t_back_tint(void *p) { return ((obj *)p)->tint ? t_retain(((obj *)p)->tint) : NULL; }
static void *t_ca_surface(void *p) {
    return ((obj *)p)->inner_surface ? t_retain(((obj *)p)->inner_surface) : NULL;
}
static size_t t_dim(void *p) {
    assert(((obj *)p)->cls == CLS_IMAGE);
    return 2;
}
static unsigned char t_is_mask(void *p) { return (unsigned char)((obj *)p)->is_mask; }
static uint32_t t_alpha_info(void *p) { return ((obj *)p)->alpha_info; }
static const char *t_class_name(void *p) {
    obj *o = p;
    return o->class_name_str ? o->class_name_str : "MockObj";
}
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
    int clipped;
} cg_ctx;

static void *t_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    assert(!cg_ctx.buf && buf && w == 2 && h == 2 && bpc == 8 && row == 8 && space == ca.rgb &&
           flags == 0x2002);
    cg_ctx.buf = buf;
    cg_ctx.clipped = 0;
    return &cg_ctx;
}
static void t_clear(void *c, ca_rect r) {
    assert(c == &cg_ctx && !r.x && !r.y && r.w == 2 && r.h == 2);
    memset(cg_ctx.buf, 0, 16);
}
static void t_clip_mask(void *c, ca_rect r, void *img) {
    assert(c == &cg_ctx && !r.x && !r.y && r.w == 2 && r.h == 2 && ((obj *)img)->cls == CLS_IMAGE);
    ++clip_mask_calls;
    cg_ctx.clipped = 1;
}
static void t_fill_color(void *c, double r, double g, double b, double a) {
    assert(c == &cg_ctx);
    last_fill_rgba[0] = r;
    last_fill_rgba[1] = g;
    last_fill_rgba[2] = b;
    last_fill_rgba[3] = a;
}
static void t_fill(void *c, ca_rect r) {
    assert(c == &cg_ctx && cg_ctx.clipped && !r.x && !r.y && r.w == 2 && r.h == 2);
    static const uint8_t cov[4] = {255, 128, 64, 0};
    for (unsigned i = 0; i < 4; ++i) {
        double a = cov[i] * last_fill_rgba[3];
        cg_ctx.buf[4 * i + 0] = (uint8_t)(a * last_fill_rgba[2] + .5);
        cg_ctx.buf[4 * i + 1] = (uint8_t)(a * last_fill_rgba[1] + .5);
        cg_ctx.buf[4 * i + 2] = (uint8_t)(a * last_fill_rgba[0] + .5);
        cg_ctx.buf[4 * i + 3] = (uint8_t)(a + .5);
    }
}
static void t_draw_image(void *c, ca_rect r, void *img) {
    assert(c == &cg_ctx && !r.x && !r.y && r.w == 2 && r.h == 2 && !((obj *)img)->is_mask);
    ++draw_image_calls;
    static const uint8_t px[16] = {10, 20, 30, 200, 40, 50, 60, 128, 0, 0, 0, 0, 70, 80, 90, 255};
    memcpy(cg_ctx.buf, px, 16);
}
static void t_ctx_release(void *c) {
    assert(c == &cg_ctx && cg_ctx.buf);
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
    assert(0 && "unexpected msg selector");
    return 0;
}

/* Typed getters for CA_LAYER_TYPED_GETTERS. */
static void *g_bg(void *p, void *s) {
    assert(s == sel.bg);
    return p == &leaf_layer ? leaf_bg : NULL;
}
static void *g_filters(void *p, void *s) {
    assert(s == sel.filters);
    return p == &leaf_layer ? leaf_filters : NULL;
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
    return (void *)((obj *)p)->filter_type_str;
}
static void *g_utf8(void *p, void *s) {
    assert(s == sel.utf8);
    return p;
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
static void *g_cls(void *p, void *s) {
    assert(s == sel.cls);
    return &classes[((obj *)p)->cls];
}
static void *g_parent(void *p, void *s) {
    assert(s == sel.parent);
    return ((obj *)p)->parent;
}
static void g_display(void *p, void *s) {
    assert(s == sel.display);
    if (p == &leaf_layer && add_sub_on_display)
        leaf_subs = &non_empty_subs;
}
static unsigned char g_dirty(void *p, void *s) {
    assert(s == sel.needsDisplay);
    return p == &leaf_layer && add_sub_on_display;
}
static void *g_contents(void *p, void *s) {
    assert(s == sel.contents);
    return p == &leaf_layer ? leaf_contents : NULL;
}
static void *g_subs(void *p, void *s) {
    assert(s == sel.subs);
    return p == &leaf_layer ? leaf_subs : &empty_subs;
}
static void *g_mult(void *p, void *s) {
    assert(s == sel.mult);
    return p == &leaf_layer ? leaf_mult : NULL;
}
static void *g_image(void *p, void *s) {
    assert(s == sel.image);
    return ((obj *)p)->image;
}
static void *g_tint(void *p, void *s) {
    assert(s == sel.tint);
    return ((obj *)p)->tint;
}
static obj shadow_view = {.cls = CLS_SHADOW_VIEW};
static obj *leaf_delegate;
static void *g_delegate(void *p, void *s) {
    assert(s == sel.delegate);
    return p == &leaf_layer ? leaf_delegate : NULL;
}
static void *g_swizzle(void *p, void *s) {
    (void)p;
    assert(s == sel.swizzle || s == sel.contentsScaling);
    return NULL;
}
static ca_rect g_rect(void *p, void *s) {
    (void)p;
    assert(s == sel.rect);
    return (ca_rect){0, 0, 1, 1};
}
static ca_rect g_center(void *p, void *s) {
    (void)p;
    assert(s == sel.center);
    return (ca_rect){0, 0, 1, 1};
}
static void *g_gravity(void *p, void *s) {
    (void)p;
    assert(s == sel.gravity);
    return (void *)"resize";
}
static double g_scale(void *p, void *s) {
    (void)p;
    assert(s == sel.scale);
    return 2.0;
}
static ca_rect g_bounds(void *p, void *s) {
    (void)p;
    assert(s == sel.bounds);
    return leaf_node.bounds;
}
static float g_opacity(void *p, void *s) {
    (void)p;
    assert(s == sel.opacity);
    return leaf_node.opacity;
}
static ca_affine g_contents_transform(void *p, void *s) {
    (void)p;
    assert(s == sel.contentsTransform);
    return (ca_affine){1, 0, 0, 1, 0, 0};
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *bytes, uint32_t *handle) {
    assert(((w == 2 && h == 2) || (w == 1 && h == 1)) && bytes);
    ++tex_uploads;
    memcpy(last_tex_upload, bytes, (size_t)w * h * 4);
    *handle = ++next_tex;
    return 1;
}
int ca_layer_release(uint32_t handle) {
    /* Matrix handles live in [500, ...) or forced range; op7 must ONLY release op10 textures. */
    assert(handle >= 101 && handle <= next_tex);
    ++tex_releases;
    last_released_tex = handle;
    return 1;
}
int ca_layer_release_many(const uint32_t *handles, size_t n) {
    for (size_t i = 0; i < n; ++i)
        assert(ca_layer_release(handles[i]));
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *handle) {
    for (unsigned i = 0; i < 20; ++i)
        assert(__builtin_isfinite(coeff[i]));
    ++mat_registrations;
    memcpy(last_registered_matrix, coeff, sizeof(last_registered_matrix));
    if (fail_mat_register) {
        *handle = 0;
        return 0;
    }
    if (forced_mat_handle == UINT32_MAX) {
        *handle = 0;
        return 1;
    }
    *handle = forced_mat_handle ? forced_mat_handle : ++next_mat;
    return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle) {
    (void)mat;
    (void)handle;
    assert(0 && "unexpected backdrop material registration");
    return 0;
}
void ca_layer_disconnect(void) {}

static const char *r_node(void *l, ca_node *out) {
    if (l == &root_layer) {
        *out = root_node;
        out->count = 1;
        return NULL;
    }
    if (l == &mid_layer) {
        *out = mid_node;
        out->count = hide_leaf ? 0 : 1;
        return NULL;
    }
    assert(l == &leaf_layer);
    *out = leaf_node;
    return NULL;
}
static void *r_child(void *arr, size_t i) {
    (void)arr;
    assert(!i);
    return NULL;
}
static void *r_child_tree(void *arr, size_t i) {
    assert(!i);
    return arr;
}
static double r_z(void *p) {
    (void)p;
    return 0.0;
}
static const char *r_paint(void *l, const ca_node *n, ca_paint *p) {
    if (l == &root_layer) {
        p->rgba[0] = 0.9f;
        p->rgba[1] = 0.9f;
        p->rgba[2] = 0.9f;
        p->rgba[3] = 1.0f;
        return NULL;
    }
    if (l == &mid_layer)
        return NULL;
    return read_paint(l, n, p);
}
static const char *r_node_tree(void *l, ca_node *out) {
    const char *err = r_node(l, out);
    if (l == &root_layer)
        out->children = &mid_layer;
    else if (l == &mid_layer)
        out->children = &leaf_layer;
    return err;
}

static const char *build_frame(void) {
    const ca_scene_reader reader = {r_node_tree, r_child_tree, r_z, r_paint, NULL};
    void *roots[] = {&root_layer};
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, 1, 200, 200, 2.0);
}
static void gc_stale_textures(void) {
    assert(sweep_textures());
}
static void expect_decline(const char *reason) {
    const char *err = build_frame();
    assert(err && !strcmp(err, reason) && !scene.header.count && scene.failed_layer == &leaf_layer);
}
static void reset_leaf_valid(void) {
    leaf_layer.cls = CLS_LAYER;
    leaf_layer.parent = &mid_layer;
    leaf_layer.class_name_str = "CALayer";
    mid_layer.cls = CLS_LAYER;
    mid_layer.parent = &root_layer;
    leaf_node = (ca_node){.frame = {2, 3, 28, 27}, .bounds = {0, 0, 28, 27}, .sx = 1, .sy = 1, .opacity = 1};
    leaf_contents = &alpha_img;
    leaf_bg = NULL;
    leaf_mult = NULL;
    leaf_filters = &filter_list;
    leaf_subs = &empty_subs;
    add_sub_on_display = 0;
    hide_leaf = 0;
    filter_list.count = 1;
    filter_list.items[0] = &vibrant_filter;
    vibrant_filter.cls = CLS_FILTER;
    vibrant_filter.filter_type_str = "vibrantColorMatrix";
    vibrant_filter.enabled = 1;
    vibrant_filter.aware_val = &aware_num;
    vibrant_filter.matrix_val = &matrix_val;
    aware_num.cls = CLS_NUMBER;
    aware_num.num = 1.0;
    matrix_val.cls = CLS_VALUE;
    matrix_val.objc_type = "{CAColorMatrix=ffffffffffffffffffff}";
    memcpy(matrix_val.mat.coeff, measured_23g90_bits, sizeof(measured_23g90_bits));
    alpha_img.alpha_info = 2;
    ca.alpha_info = t_alpha_info;
    fail_mat_register = 0;
    forced_mat_handle = 0;
    validate_only = 0;
}

static void test_happy_path_and_caching(void) {
    reset_leaf_valid();
    /* Preflight validation must not touch op10 or op21. */
    validate_only = 1;
    assert(!build_frame() && scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    assert(scene.draws[1].texture == 1 && scene.draws[1].rgba[0] == 1.f && scene.draws[1].rgba[1] == 1.f);
    assert(!tex_uploads && !mat_registrations && !matrix_count);
    validate_only = 0;

    /* Real frame 1: exact 23G90 matrix + PremultipliedFirst alpha CGImage. */
    assert(!build_frame() && scene.header.count == 2);
    IWLayerDraw d = scene.draws[1];
    assert(d.kind == IW_SCENE_VIBRANT_MASK && d.texture == 101);
    assert(!memcmp(d.dst, (float[]){12, 18, 56, 54}, 16));
    assert(!memcmp(d.clip, (float[]){12, 18, 56, 54}, 16));
    assert(!memcmp(d.mask, (float[]){8, 12, 80, 80}, 16));
    assert(!memcmp(d.uv, (float[]){0, 0, 1, 1}, 16));
    assert(!memcmp(d.rgba, (float[]){501.f, 1.f, 0.f, 0.f}, 16));
    assert(d.opacity == 0.5f && d.corner == 10.f && d.sigma == 0.f);
    assert(tex_uploads == 1 && draw_image_calls == 1 && mat_registrations == 1 && matrix_count == 1);
    assert(!memcmp(last_registered_matrix, measured_23g90_bits, sizeof(measured_23g90_bits)));
    char accepted_line[256];
    size_t accepted_len = format_accepted(accepted_line, sizeof(accepted_line), 1, 0);
    assert(accepted_len < sizeof(accepted_line));
    accepted_line[accepted_len] = '\0';
    assert(strstr(accepted_line, " vibrant=1 backdrops=0 output=scanout\n") != NULL);

    /* Frame 2: reuse both texture and matrix handle across frames. */
    assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    assert(scene.draws[1].texture == 101 && scene.draws[1].rgba[0] == 501.f);
    assert(tex_uploads == 1 && draw_image_calls == 1 && mat_registrations == 1 && !tex_releases);

    /* Frame 3: hide vibrant leaf -> retained across 1 idle frame by LRU; once
     * idle past CA_LRU_MAX_IDLE_FRAMES, op10 texture is GC'd via op7 while op21
     * matrix is NOT released. */
    hide_leaf = 1;
    assert(!build_frame() && scene.header.count == 1);
    accepted_len = format_accepted(accepted_line, sizeof(accepted_line), 1, 0);
    assert(accepted_len < sizeof(accepted_line));
    accepted_line[accepted_len] = '\0';
    assert(strstr(accepted_line, " vibrant=0 backdrops=0 output=scanout\n") != NULL);
    gc_stale_textures();
    assert(tex_releases == 0 && matrix_count == 1 && alpha_img.refs == 1);
    cache.epoch += CA_LRU_MAX_IDLE_FRAMES;
    gc_stale_textures();
    assert(tex_releases == 1 && last_released_tex == 101 && matrix_count == 1 && !alpha_img.refs);

    /* Frame 4: restore vibrant leaf -> texture re-uploaded, matrix STILL reused with 0 op21 RPCs. */
    hide_leaf = 0;
    assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    assert(scene.draws[1].texture == 102 && scene.draws[1].rgba[0] == 501.f);
    assert(tex_uploads == 2 && draw_image_calls == 2 && mat_registrations == 1);

    /* All valid alpha-bearing CGImageAlphaInfo values (1, 2, 3, 4, 7). */
    const uint32_t valid_alphas[] = {1, 2, 3, 4, 7};
    for (unsigned i = 0; i < 5; ++i) {
        alpha_img.alpha_info = valid_alphas[i];
        assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    }

    /* Untinted CGImage mask on vibrant leaf: alpha coverage only (white clip_mask fill). */
    unsigned before_clips = clip_mask_calls;
    leaf_contents = &mask_img;
    assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    assert(clip_mask_calls == before_clips + 1);
    assert(last_fill_rgba[0] == 1 && last_fill_rgba[1] == 1 && last_fill_rgba[2] == 1 &&
           last_fill_rgba[3] == 1);
    assert(last_tex_upload[3] == 255 && last_tex_upload[7] == 128 && last_tex_upload[11] == 64 &&
           last_tex_upload[15] == 0);

    /* CABackingStore returning alpha-bearing CGImage balances retained refs. */
    store_obj.image = &alpha_img;
    store_obj.tint = NULL;
    leaf_contents = &store_obj;
    assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);

    /* CATintedImage wrapping CGImage mask + tint color scales alpha coverage. */
    tinted_obj.image = &mask_img;
    tinted_obj.tint = &tint_color;
    leaf_contents = &tinted_obj;
    assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    assert(last_tex_upload[3] == (uint8_t)(255 * 0.75 + .5));

    /* Boundary handle values: 1 and 2^24 (exact f32 roundtrip). */
    reset_session();
    assert(!matrix_count && !alpha_img.refs && !mask_img.refs && !tint_color.refs);
    reset_leaf_valid();
    forced_mat_handle = 1;
    assert(!build_frame() && (uint32_t)scene.draws[1].rgba[0] == 1u);
    matrix_val.mat.coeff[0] += 1.f;
    forced_mat_handle = IW_SCENE_MAX_MATRIX_HANDLE;
    assert(!build_frame() && (uint32_t)scene.draws[1].rgba[0] == IW_SCENE_MAX_MATRIX_HANDLE);
    reset_session();
    assert(!matrix_count && !alpha_img.refs);
}

static void test_limit_and_helper_errors(void) {
    reset_leaf_valid();
    reset_session();
    unsigned base_reg = mat_registrations;
    /* Helper op21 rejection -> helper-vibrant-matrix, cache stays empty. */
    fail_mat_register = 1;
    expect_decline("helper-vibrant-matrix");
    assert(mat_registrations == base_reg + 1 && !matrix_count);
    fail_mat_register = 0;

    /* Out-of-range handles returned by helper (0 and 2^24+1) -> helper-vibrant-matrix. */
    forced_mat_handle = UINT32_MAX; /* mock returns handle 0 */
    expect_decline("helper-vibrant-matrix");
    assert(!matrix_count);
    forced_mat_handle = IW_SCENE_MAX_MATRIX_HANDLE + 1;
    expect_decline("helper-vibrant-matrix");
    assert(!matrix_count);
    forced_mat_handle = 0;

    /* Fill all 64 distinct matrices; 65th declines with vibrant-matrix-limit. */
    base_reg = mat_registrations;
    for (unsigned i = 0; i < IW_SCENE_MAX_MATRICES; ++i) {
        matrix_val.mat.coeff[0] = (float)(10 + i);
        assert(!build_frame() && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    }
    assert(matrix_count == IW_SCENE_MAX_MATRICES && mat_registrations == base_reg + IW_SCENE_MAX_MATRICES);
    /* Existing cached matrix still hits even at limit=64. */
    matrix_val.mat.coeff[0] = 10.f;
    assert(!build_frame() && mat_registrations == base_reg + IW_SCENE_MAX_MATRICES);
    /* 65th distinct matrix declines without sending op21. */
    matrix_val.mat.coeff[0] = 999.f;
    expect_decline("vibrant-matrix-limit");
    assert(mat_registrations == base_reg + IW_SCENE_MAX_MATRICES);

    /* Disconnect/reset_session clears cache without issuing op7 for matrix handles. */
    unsigned rel_before = tex_releases;
    reset_session();
    assert(!matrix_count && tex_releases == rel_before && !alpha_img.refs);
    assert(!build_frame() && matrix_count == 1 && mat_registrations == base_reg + IW_SCENE_MAX_MATRICES + 1);
    reset_session();
}

static void test_rejections_and_mask_isolation(void) {
    reset_leaf_valid();
    reset_session();
    unsigned base_reg = mat_registrations;

    /* aware != 1 */
    vibrant_filter.aware_val = NULL;
    expect_decline("vibrant-aware");
    vibrant_filter.aware_val = &aware_num;
    aware_num.num = 0.0;
    expect_decline("vibrant-aware");
    aware_num.num = 2.0;
    expect_decline("vibrant-aware");
    aware_num.num = -1.0;
    expect_decline("vibrant-aware");
    aware_num.num = NAN;
    expect_decline("vibrant-aware");
    aware_num.cls = CLS_STRING;
    expect_decline("vibrant-aware");
    aware_num.cls = CLS_NUMBER;
    aware_num.num = 1.0;

    /* _UIShadowView leaves inputBackdropAware unset: kind 5 mode 2 (source-over),
     * only with a helper that announced scene-vibrant-over-v1. */
    vibrant_filter.aware_val = NULL;
    leaf_delegate = &shadow_view;
    expect_decline("vibrant-aware");
    int saved_connected = connected;
    connected |= CA_LAYER_VIBRANT_OVER;
    assert(!build_frame() && scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK);
    assert(scene.draws[1].rgba[1] == 2.f && scene.draws[1].texture);
    leaf_delegate = NULL;
    expect_decline("vibrant-aware");
    connected = saved_connected;
    vibrant_filter.aware_val = &aware_num;

    /* Nonfinite or malformed inputColorMatrix */
    vibrant_filter.matrix_val = NULL;
    expect_decline("vibrant-input-matrix");
    vibrant_filter.matrix_val = &matrix_val;
    matrix_val.cls = CLS_STRING;
    expect_decline("vibrant-input-matrix");
    matrix_val.cls = CLS_VALUE;
    matrix_val.objc_type = "{CGRect={CGPoint=dd}{CGSize=dd}}";
    expect_decline("vibrant-input-matrix");
    matrix_val.objc_type = "{CAColorMatrix=ffffffffffffffffffff}";
    matrix_val.mat.coeff[7] = NAN;
    expect_decline("vibrant-input-matrix");
    matrix_val.mat.coeff[7] = INFINITY;
    expect_decline("vibrant-input-matrix");
    matrix_val.mat.coeff[7] = -INFINITY;
    expect_decline("vibrant-input-matrix");
    memcpy(matrix_val.mat.coeff, measured_23g90_bits, sizeof(measured_23g90_bits));

    /* Non-leaf & leaf layout rejections */
    leaf_node.count = 1;
    expect_decline("vibrant-leaf-layout");
    leaf_node.count = 0;
    leaf_node.native_shape = 1;
    expect_decline("shape-plus-contents");
    leaf_node.native_shape = 0;
    leaf_bg = &bg_color;
    expect_decline("vibrant-leaf-layout");
    leaf_bg = NULL;
    /* Aidoku SearchViewController: a childless 15x9 pt CATintedImage vibrant
     * leaf at layer opacity 0.6 is one primitive weighted by 0.6 (and by
     * the 0.5 parent): mix(B, M(B), coverage * 0.3). */
    leaf_node.opacity = 0.6f;
    assert(!build_frame() && scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_VIBRANT_MASK &&
           scene.draws[1].opacity == 0.5f * 0.6f);
    leaf_node.opacity = 1.0f;
    reset_session();
    base_reg = mat_registrations;
    add_sub_on_display = 1;
    expect_decline("vibrant-leaf-changed");
    add_sub_on_display = 0;
    leaf_subs = &empty_subs;
    leaf_contents = NULL;
    expect_decline("vibrant-coverage");
    leaf_contents = &alpha_img;

    /* Filter slot / backdrop class rejections */
    leaf_layer.cls = CLS_BACKDROP;
    leaf_layer.enabled = 1;
    expect_decline("filter-order-or-type");
    leaf_layer.enabled = 0;
    leaf_layer.cls = CLS_LAYER;
    filter_list.count = 2;
    filter_list.items[1] = &extra_filter;
    expect_decline("filter-order-or-type");
    filter_list.count = 1;

    /* Non-alpha rejections */
    leaf_contents = &opaque_img;
    opaque_img.alpha_info = 0; /* kCGImageAlphaNone */
    expect_decline("vibrant-non-alpha");
    opaque_img.alpha_info = 5; /* kCGImageAlphaNoneSkipLast */
    expect_decline("vibrant-non-alpha");
    opaque_img.alpha_info = 6; /* kCGImageAlphaNoneSkipFirst */
    expect_decline("vibrant-non-alpha");
    /* Tinted wrapper around opaque non-alpha CGImage still declines. */
    tinted_obj.image = &opaque_img;
    tinted_obj.tint = &tint_color;
    leaf_contents = &tinted_obj;
    expect_decline("vibrant-non-alpha");
    /* Missing CGImageGetAlphaInfo symbol conservatively rejects non-mask image. */
    leaf_contents = &alpha_img;
    ca.alpha_info = NULL;
    expect_decline("vibrant-non-alpha");
    ca.alpha_info = t_alpha_info;

    /* Detached / hosted layer and IOSurface / CAIOSurface rejections */
    leaf_layer.parent = NULL;
    expect_decline("vibrant-detached");
    leaf_layer.parent = &mid_layer;
    leaf_layer.cls = CLS_WINDOW;
    expect_decline("vibrant-detached");
    leaf_layer.cls = CLS_CA_WINDOW;
    expect_decline("vibrant-detached");
    leaf_layer.cls = CLS_HOST;
    expect_decline("vibrant-detached");
    leaf_layer.cls = CLS_PORTAL;
    expect_decline("vibrant-detached");
    leaf_layer.cls = CLS_METAL;
    expect_decline("vibrant-detached");
    leaf_layer.cls = CLS_LAYER;
    mid_layer.cls = CLS_HOST;
    expect_decline("vibrant-detached");
    mid_layer.cls = CLS_PORTAL;
    expect_decline("vibrant-detached");
    mid_layer.cls = CLS_METAL;
    expect_decline("vibrant-detached");
    mid_layer.cls = CLS_LAYER;
    leaf_contents = &surface_obj;
    expect_decline("vibrant-detached");
    leaf_contents = &ca_surface_obj;
    expect_decline("vibrant-detached");
    assert(!surface_obj.refs); /* retained CAIOSurfaceGetIOSurface must be balanced */

    /* None of the rejected paths above may ever register an op21 matrix. */
    assert(mat_registrations == base_reg && !matrix_count);

    /* Ordinary untinted-image-mask STILL declines (no interference with Yattee mask work). */
    leaf_filters = NULL;
    leaf_contents = &mask_img;
    expect_decline("untinted-image-mask");
    /* Disabled vibrantColorMatrix is inactive and must NOT bypass untinted-image-mask. */
    leaf_filters = &filter_list;
    vibrant_filter.enabled = 0;
    expect_decline("untinted-image-mask");
    /* CGDrawingLayer without vibrant filter still uses normal IW_SCENE_TEXTURE path. */
    leaf_filters = NULL;
    leaf_layer.class_name_str = cg_drawing_layer;
    leaf_mult = &mult_color;
    assert(!build_frame() && scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(mat_registrations == base_reg);

    /* Solid-fill vibrant separator leaf (contents == NULL, backgroundColor != NULL):
     * UIAlertController's _UIVisualEffectContentView separator uses a 1x1 opaque mask
     * with backgroundColor alpha folded into draw.opacity and no underlying solid draw. */
    leaf_layer.class_name_str = "CALayer";
    leaf_mult = NULL;
    leaf_filters = &filter_list;
    vibrant_filter.enabled = 1;
    leaf_contents = NULL;
    leaf_bg = &bg_color;
    bg_color.rgba[3] = 0.5;
    assert(!build_frame() && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_VIBRANT_MASK && scene.draws[1].texture != 0);
    assert(fabs(scene.draws[1].opacity - 0.25) < 1e-5); /* mid_node 0.5 * bg alpha 0.5 */
    uint32_t solid_tex = scene.draws[1].texture;
    assert(!build_frame() && scene.header.count == 2 && scene.draws[1].texture == solid_tex);
    bg_color.rgba[3] = 1.0;
    leaf_bg = NULL;

    reset_session();
    assert(!alpha_img.refs && !mask_img.refs && !opaque_img.refs && !surface_obj.refs &&
           !tint_color.refs && !mult_color.refs && !bg_color.refs);
}

int main(void) {
    (void)r_child;
    ca.msg = t_msg;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_type;
    ca.back_type = t_back_type;
    ca.surface_type = t_surface_type;
    ca.ca_surface_type = t_ca_surface_type;
    ca.back_image = t_back_image;
    ca.back_tint = t_back_tint;
    ca.ca_surface = t_ca_surface;
    ca.iw = ca.ih = t_dim;
    ca.is_mask = t_is_mask;
    ca.alpha_info = t_alpha_info;
    ca.rgb = &classes[CLS_COLOR];
    ca.match_color = t_match_color;
    ca.components = t_components;
    ca.values = t_values;
    ca.bitmap = t_bitmap;
    ca.clear = t_clear;
    ca.clip_mask = t_clip_mask;
    ca.fill_color = t_fill_color;
    ca.fill = t_fill;
    ca.draw_image = t_draw_image;
    ca.ctx_release = t_ctx_release;

    ca.backdrop = &classes[CLS_BACKDROP];
    ca.tinted = &classes[CLS_TINTED];
    ca.filter_class = &classes[CLS_FILTER];
    ca.string_class = &classes[CLS_STRING];
    ca.number_class = &classes[CLS_NUMBER];
    ca.value_class = &classes[CLS_VALUE];
    ca.metal = &classes[CLS_METAL];
    ca.window_layer = &classes[CLS_WINDOW];
    ca.ca_window_layer = &classes[CLS_CA_WINDOW];
    ca.layer_host = &classes[CLS_HOST];
    ca.portal_layer = &classes[CLS_PORTAL];
    ca.shadow_view = &classes[CLS_SHADOW_VIEW];
    ca.matrix_key = (void *)"inputColorMatrix";
    ca.aware_key = (void *)"inputBackdropAware";

    sel.bg = g_bg;
    sel.filters = g_filters;
    sel.count = g_count;
    sel.enabled = g_enabled;
    sel.captureOnly = g_zero_u8;
    sel.zoom = g_zero_f64;
    sel.type = g_type;
    sel.utf8 = g_utf8;
    sel.number = g_number;
    sel.objcType = g_objc_type;
    sel.matrixValue = g_matrix_value;
    sel.cls = g_cls;
    sel.special = g_zero_u8;
    sel.parent = g_parent;
    sel.display = g_display;
    sel.needsDisplay = g_dirty;
    sel.contents = g_contents;
    sel.subs = g_subs;
    sel.mult = g_mult;
    sel.image = g_image;
    sel.tint = g_tint;
    sel.delegate = g_delegate;
    sel.swizzle = g_swizzle;
    sel.contentsScaling = g_swizzle;
    sel.literalContentsCenter = g_zero_u8;
    sel.rect = g_rect;
    sel.center = g_center;
    sel.gravity = g_gravity;
    sel.scale = g_scale;
    sel.bounds = g_bounds;
    sel.opacity = g_opacity;
    sel.contentsTransform = g_contents_transform;
    sel.isKind = &sel.isKind;
    sel.at = &sel.at;
    sel.value = &sel.value;

    logged_label = logged_multiply = 1;
    logged_vibrant = 0;

    test_happy_path_and_caching();
    assert(logged_vibrant == 1);
    test_limit_and_helper_errors();
    test_rejections_and_mask_isolation();
    sys_munmap(pixel_buf, pixel_capacity);
    puts("vibrant mask: op21 caching/limit/reset/errors, kind5 geometry, aware/leaf/non-alpha/detached "
         "rejections, untinted-image-mask isolation passed");
}
