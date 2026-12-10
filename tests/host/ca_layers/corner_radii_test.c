/* SPDX-License-Identifier: MIT
 * Host tests for 23G90 CALayer per-corner CACornerRadii (_usesCornerRadii),
 * maskedCorners, cornerContents, automatic pill radius, extended-mask SDF
 * encoding, nested rounded clip merging/elision, and classic continuous curve
 * preservation through read_node / read_paint / ca_scene_build / decline.
 */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static unsigned canvas, upload_ops, release_ops, scene_ops, scanout_configs;
static unsigned fail_release_at;
static unsigned char upload_pixel;
static const char *test_output, *test_trace, *test_snapshot;
int ca_layer_connect(const char *path) { (void)path; return !!canvas; }
void ca_layer_disconnect(void) {}
int ca_layer_configure_scanout(uint32_t w, uint32_t h) {
    ++scanout_configs;
    return canvas && w == (CA_CONFIG_RECEIPTS | canvas) && h == canvas;
}
int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *out) {
    (void)w;
    (void)h;
    (void)pixels;
    static uint32_t next = 500;
    ++upload_ops;
    upload_pixel = *(const unsigned char *)pixels;
    *out = ++next;
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) {
    (void)coeff;
    *out = 1;
    return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *out) {
    (void)mat;
    *out = 1;
    return 1;
}
int ca_layer_release(uint32_t handle) { assert(handle); ++release_ops; return 1; }
int ca_layer_release_many(const uint32_t *handles, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (i + 1 == fail_release_at)
            return 0;
        assert(ca_layer_release(handles[i]));
    }
    return 1;
}
int ca_layer_presenter_busy(int64_t now_ns) { (void)now_ns; return 0; }
int ca_layer_submit(const void *scene_pkt, size_t bytes, void *readback, size_t rb_bytes) {
    const IWLayerScene *s = scene_pkt;
    assert(s->width == canvas && bytes == sizeof(*s) + s->count * sizeof(IWLayerDraw));
    assert(readback && (s->output == IW_SCENE_READBACK ? rb_bytes == canvas * canvas * 4 : rb_bytes == 4));
    if (s->output == IW_SCENE_SCANOUT) *(uint32_t *)readback = 0;
    ++scene_ops;
    return 1;
}
const char *lsk_getenv(const char *name) {
    if (!strcmp(name, "FEATUREFLAGS_DISABLED")) return "SwiftUI/Solarium";
    if (!strcmp(name, "IOSWINE_CA_LAYER_OUTPUT")) return test_output;
    if (!strcmp(name, "IOSWINE_CA_SCENE_TRACE")) return test_trace;
    if (!strcmp(name, "IOSWINE_SNAPSHOT")) return test_snapshot;
    return NULL;
}
int present_connected(void) { return !!canvas; }
int present_init_timeout(uint32_t w, uint32_t h, int ms) { (void)w; (void)h; (void)ms; return -1; }
int present_pump(void) { return 0; }
uint32_t present_stride(void) { return canvas * 4; }
uint32_t present_height(void) { return canvas; }
void present_shutdown(void) {}
isws_info_t present_last_info(void) { return (isws_info_t){0}; }
uint64_t present_info_revision(void) { return 0; }
int present_get_visibility(isws_visibility_t *out) { (void)out; return 0; }
static int64_t test_now_ns = 1;
int64_t present_now_ns(void) { return test_now_ns; }

typedef struct {
    const char *class_name;
    void *cls;
} mock_obj;

typedef struct {
    mock_obj base;
    const char *utf8;
} mock_str;

typedef struct {
    mock_obj base;
    double rgba[4];
    void *space;
    int refs;
} mock_color;

typedef struct {
    mock_obj base;
    size_t w, h;
} mock_image;

typedef struct mock_layer mock_layer;
typedef struct {
    mock_obj base;
    void *items[32];
    size_t count;
} mock_array;

struct mock_layer {
    mock_obj base;
    ca_rect frame, bounds;
    ca_transform transform, sub_transform;
    float opacity, shadow;
    double z, radius, border, border_offset, scale, zoom;
    size_t masked_corners;
    unsigned edge_aa;
    void *border_color;
    unsigned char hidden, clips, group_opacity, flipped, uses_radii, enabled, capture_only;
    ca_corner_radii radii;
    mock_str *corner_curve;
    void *corner_contents;
    void *mask;
    void *composite;
    mock_color *bg;
    void *contents;
    mock_array subs, anims, filters, bg_filters;
    mock_obj *delegate;
    ca_rect contents_rect, contents_center;
    mock_str *contents_gravity;
    mock_layer *presentation;
    void *path, *fill_color, *multiply;
    unsigned char dirty, text_tiling, text_pixel;
    mock_array tiles;
};

static int cls_layer_tag, cls_backdrop_tag, cls_shape_tag, cls_string_tag, cls_filter_tag, cls_number_tag;
static int cls_array_tag, cls_value_tag, cls_tinted_tag, cls_label_tag, cls_label_content_tag;
static int cls_metal_tag, cls_tiles_tag, cls_transform_tag, cls_window_tag, cls_ca_window_tag;
static int cls_text_tag, cls_text_tiler_tag, cls_text_tile_tag, cls_host_tag, cls_portal_tag;
static int rgb_space_tag, other_space_tag, path_tag;
static unsigned continuous_path_calls, match_color_calls, is_kind_calls;
static ca_rect last_path_box;
static double last_path_radius;
static unsigned rounded_path_calls, stroke_calls;
static double last_line_width, last_ctm_scale, last_stroke_rgba[4];
static int last_draw_mode = -1;
static int cls_prop_anim_tag;
typedef struct {
    mock_obj base;
    mock_str *key_path;
} mock_anim;
static mock_anim anim_spring, anim_group;
static uint8_t *capture_pixels;

static mock_str str_circular = {{.class_name = "NSString", .cls = &cls_string_tag}, "circular"};
static mock_str str_continuous = {{.class_name = "NSString", .cls = &cls_string_tag}, "continuous"};
static mock_str str_id0 = {{.class_name = "NSString", .cls = &cls_string_tag}, "ID0"};
static mock_str str_resize = {{.class_name = "NSString", .cls = &cls_string_tag}, "resize"};
static mock_str str_gaussian = {{.class_name = "NSString", .cls = &cls_string_tag}, "gaussianBlur"};

static mock_color col_white = {{.class_name = "CGColor"}, {1.0, 1.0, 1.0, 1.0}, NULL, 0};
static mock_color col_sheet = {{.class_name = "CGColor"}, {242.0 / 255.0, 242.0 / 255.0, 247.0 / 255.0, 1.0}, NULL, 0};
static mock_color col_dim = {{.class_name = "CGColor"}, {0.0, 0.0, 0.0, 0.12}, NULL, 0};

static mock_obj owner_drop_shadow = {.class_name = "UIDropShadowView"};
static mock_obj owner_sys_bg = {.class_name = "_UISystemBackgroundView"};
static mock_obj owner_uiview = {.class_name = "UIView"};
static mock_obj owner_corner_img = {.class_name = "CGImage"};

typedef struct {
    mock_obj base;
    mock_str *type;
    unsigned char enabled;
    double radius_val;
} mock_filter;

typedef struct {
    mock_obj base;
    double num;
} mock_number;
static mock_number radius_num = {{.class_name = "NSNumber", .cls = &cls_number_tag}, 10.0};

static ca_transform identity_transform(void) {
    ca_transform t = {0};
    t.cell[0] = t.cell[5] = t.cell[10] = t.cell[15] = 1.0;
    return t;
}

static mock_layer make_layer(double x, double y, double w, double h) {
    return (mock_layer){
        .base = {.class_name = "CALayer", .cls = &cls_layer_tag},
        .frame = {x, y, w, h},
        .bounds = {0, 0, w, h},
        .transform = identity_transform(),
        .sub_transform = identity_transform(),
        .opacity = 1.0f,
        .masked_corners = 15,
        .edge_aa = 15,
        .group_opacity = 1,
        .enabled = 1,
        .scale = 1.0,
        .corner_curve = &str_circular,
        .contents_rect = {0, 0, 1, 1},
        .contents_center = {0, 0, 1, 1},
        .contents_gravity = &str_resize,
    };
}

static ca_corner_radii make_radii(double tl, double tr, double bl, double br) {
    return (ca_corner_radii){
        .bl_w = bl, .bl_h = bl,
        .br_w = br, .br_h = br,
        .tr_w = tr, .tr_h = tr,
        .tl_w = tl, .tl_h = tl,
    };
}

/* Typed getters matching CA_LAYER_TYPED_GETTERS. */
static ca_rect g_bounds(void *o, void *s) { (void)s; return ((mock_layer *)o)->bounds; }
static ca_rect g_frame(void *o, void *s) { (void)s; return ((mock_layer *)o)->frame; }
static void *g_subs(void *o, void *s) { (void)s; return &((mock_layer *)o)->subs; }
static double g_z(void *o, void *s) { (void)s; return ((mock_layer *)o)->z; }
static unsigned char g_hidden(void *o, void *s) { (void)s; return ((mock_layer *)o)->hidden; }
static float g_opacity(void *o, void *s) { (void)s; return ((mock_layer *)o)->opacity; }
static unsigned char g_clips(void *o, void *s) { (void)s; return ((mock_layer *)o)->clips; }
static unsigned char g_group(void *o, void *s) { (void)s; return ((mock_layer *)o)->group_opacity; }
static ca_transform g_transform(void *o, void *s) { (void)s; return ((mock_layer *)o)->transform; }
static ca_transform g_sub_transform(void *o, void *s) { (void)s; return ((mock_layer *)o)->sub_transform; }
static unsigned char g_flipped(void *o, void *s) { (void)s; return ((mock_layer *)o)->flipped; }
static double g_radius(void *o, void *s) { (void)s; return ((mock_layer *)o)->radius; }
static size_t g_corners(void *o, void *s) { (void)s; return ((mock_layer *)o)->masked_corners; }
static void *g_corner_curve(void *o, void *s) { (void)s; return ((mock_layer *)o)->corner_curve; }
static unsigned char g_uses_corner_radii(void *o, void *s) { (void)s; return ((mock_layer *)o)->uses_radii; }
static ca_corner_radii g_corner_radii(void *o, void *s) { (void)s; return ((mock_layer *)o)->radii; }
static void *g_corner_contents(void *o, void *s) { (void)s; return ((mock_layer *)o)->corner_contents; }
static void *g_mask(void *o, void *s) { (void)s; return ((mock_layer *)o)->mask; }
static double g_border(void *o, void *s) { (void)s; return ((mock_layer *)o)->border; }
static void *g_border_color(void *o, void *s) { (void)s; return ((mock_layer *)o)->border_color; }
static double g_border_offset(void *o, void *s) { (void)s; return ((mock_layer *)o)->border_offset; }
static unsigned g_edge_aa(void *o, void *s) { (void)s; return ((mock_layer *)o)->edge_aa; }
static float g_shadow(void *o, void *s) { (void)s; return ((mock_layer *)o)->shadow; }
static ca_size g_shadow_offset(void *o, void *s) { (void)o; (void)s; return (ca_size){2.5, -1.0}; }
static void *g_bg(void *o, void *s) { (void)s; return ((mock_layer *)o)->bg; }
static void *g_contents(void *o, void *s) { (void)s; return ((mock_layer *)o)->contents; }
static ca_rect g_rect(void *o, void *s) { (void)s; return ((mock_layer *)o)->contents_rect; }
static ca_rect g_center(void *o, void *s) { (void)s; return ((mock_layer *)o)->contents_center; }
static void *g_gravity(void *o, void *s) { (void)s; return ((mock_layer *)o)->contents_gravity; }
static double g_scale(void *o, void *s) { (void)s; return ((mock_layer *)o)->scale; }
static ca_affine g_contents_transform(void *o, void *s) { (void)o; (void)s; return (ca_affine){1, 0, 0, 1, 0, 0}; }
static void *g_null(void *o, void *s) { (void)o; (void)s; return NULL; }
static unsigned char g_zero_u8(void *o, void *s) { (void)o; (void)s; return 0; }
static unsigned displays;
static unsigned char g_dirty(void *o, void *s) { (void)s; return ((mock_layer *)o)->dirty; }
static void g_display(void *o, void *s) { (void)s; ((mock_layer *)o)->dirty = 0; ++displays; }
static void *g_presentation(void *o, void *s) { (void)s; return ((mock_layer *)o)->presentation; }
static void *g_anims(void *o, void *s) { (void)s; return &((mock_layer *)o)->anims; }
static void *g_filters(void *o, void *s) { (void)s; return &((mock_layer *)o)->filters; }
static void *g_bg_filters(void *o, void *s) { (void)s; return &((mock_layer *)o)->bg_filters; }
static void *g_composite(void *o, void *s) { (void)s; return ((mock_layer *)o)->composite; }
static size_t g_count(void *o, void *s) { (void)s; return o ? ((mock_array *)o)->count : 0; }
static const char *g_utf8(void *o, void *s) { (void)s; return o ? ((mock_str *)o)->utf8 : NULL; }
static void *g_type(void *o, void *s) { (void)s; return ((mock_filter *)o)->type; }
static unsigned char g_enabled(void *o, void *s) {
    (void)s;
    if (((mock_obj *)o)->cls == &cls_filter_tag)
        return ((mock_filter *)o)->enabled;
    return ((mock_layer *)o)->enabled;
}
static double g_number(void *o, void *s) { (void)s; return ((mock_number *)o)->num; }
static unsigned char g_capture_only(void *o, void *s) { (void)s; return ((mock_layer *)o)->capture_only; }
static double g_zoom(void *o, void *s) { (void)s; return ((mock_layer *)o)->zoom; }
static void *g_cls(void *o, void *s) { (void)s; return o ? ((mock_obj *)o)->cls : NULL; }
static void *g_key_path(void *o, void *s) { (void)s; return ((mock_anim *)o)->key_path; }
static void *g_delegate(void *o, void *s) { (void)s; return ((mock_layer *)o)->delegate; }

static void *t_msg(void *obj, void *selector, void *arg) {
    if (selector == sel.drawSelf && sel.drawSelf) {
        assert(arg == capture_pixels);
        capture_pixels[0] = ((mock_layer *)obj)->text_pixel;
        capture_pixels[3] = 255;
        return NULL;
    }
    if (selector == sel.at)
        return ((mock_array *)obj)->items[(size_t)arg];
    if (selector == sel.animForKey)
        return arg == (void *)&anim_spring ? (void *)&anim_spring : (void *)&anim_group;
    if (selector == sel.isKind) {
        ++is_kind_calls;
        return (void *)(uintptr_t)(obj && ((mock_obj *)obj)->cls == arg);
    }
    if (selector == sel.value && ((mock_obj *)obj)->cls == &cls_filter_tag && arg == ca.radius_key) {
        radius_num.num = ((mock_filter *)obj)->radius_val;
        return &radius_num;
    }
    return NULL;
}

static const char *t_class_name(void *obj) { return obj ? ((mock_obj *)obj)->class_name : "nil"; }
static size_t t_type_id(void *obj) { (void)obj; return 1; }
static size_t t_cg_type(void) { return 1; }
static size_t t_other_type(void) { return 2; }
static mock_color *tracked_colors[4];
static void *t_retain(void *obj) {
    for (unsigned i = 0; i < 4; ++i)
        if (tracked_colors[i] && obj == tracked_colors[i])
            ++tracked_colors[i]->refs;
    return obj;
}
static void t_release(void *obj) {
    for (unsigned i = 0; i < 4; ++i) {
        if (tracked_colors[i] && obj == tracked_colors[i]) {
            assert(tracked_colors[i]->refs > 0);
            --tracked_colors[i]->refs;
        }
    }
}
static size_t t_iw(void *img) { return ((mock_image *)img)->w; }
static size_t t_ih(void *img) { return ((mock_image *)img)->h; }
static unsigned char t_is_mask(void *img) { (void)img; return 0; }
static void *t_color_space(void *color) { return ((mock_color *)color)->space; }
static void *t_match_color(void *space, uint32_t intent, void *color, void *opts) {
    (void)space;
    (void)intent;
    (void)opts;
    ++match_color_calls;
    return t_retain(color);
}
static size_t t_components(void *color) { (void)color; return 4; }
static const double *t_values(void *color) { return ((mock_color *)color)->rgba; }
static void *t_bitmap(void *data, size_t w, size_t h, size_t bpc, size_t stride, void *cs, uint32_t info) {
    (void)data;
    (void)w;
    (void)h;
    (void)bpc;
    (void)stride;
    (void)cs;
    (void)info;
    return &rgb_space_tag;
}
static void t_ctx_release(void *ctx) { (void)ctx; }
static void t_draw_image(void *ctx, ca_rect r, void *img) { (void)ctx; (void)r; (void)img; }
static void t_clear(void *ctx, ca_rect r) { (void)ctx; (void)r; }
static void t_translate(void *ctx, double x, double y) { (void)ctx; (void)x; (void)y; }
static void t_scale_ctm(void *ctx, double sx, double sy) {
    (void)ctx;
    (void)sy;
    last_ctm_scale = sx;
}
static void t_stroke_color(void *ctx, double r, double g, double b, double a) {
    (void)ctx;
    last_stroke_rgba[0] = r;
    last_stroke_rgba[1] = g;
    last_stroke_rgba[2] = b;
    last_stroke_rgba[3] = a;
    ++stroke_calls;
}
static void t_line_width(void *ctx, double w) { (void)ctx; last_line_width = w; }
static void *t_rounded_path(ca_rect r, double rx, double ry, const void *t) {
    assert(rx == ry && !t && 2 * rx <= r.w && 2 * rx <= r.h);
    last_path_box = r;
    last_path_radius = rx;
    ++rounded_path_calls;
    return &path_tag;
}
static void t_fill_color(void *ctx, double r, double g, double b, double a) {
    (void)ctx;
    (void)r;
    (void)g;
    (void)b;
    (void)a;
}
static void *t_continuous_path(ca_rect r, double rx, double ry, const void *t) {
    assert(rx == ry && !t);
    last_path_box = r;
    last_path_radius = rx;
    ++continuous_path_calls;
    return &path_tag;
}
static void t_add_path(void *ctx, void *p) { (void)ctx; (void)p; }
static void t_draw_path(void *ctx, int mode) { (void)ctx; last_draw_mode = mode; }

static void init_env(void) {
    memset(&ca, 0, sizeof(ca));
    memset(&sel, 0, sizeof(sel));
    ca.msg = (void *)t_msg;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.cg_type = t_cg_type;
    ca.back_type = t_other_type;
    ca.surface_type = t_other_type;
    ca.ca_surface_type = t_other_type;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.iw = t_iw;
    ca.ih = t_ih;
    ca.is_mask = t_is_mask;
    ca.match_color = t_match_color;
    ca.color_space = t_color_space;
    ca.components = t_components;
    ca.values = t_values;
    ca.bitmap = t_bitmap;
    ca.ctx_release = t_ctx_release;
    ca.draw_image = t_draw_image;
    ca.clear = t_clear;
    ca.translate = t_translate;
    ca.scale_ctm = t_scale_ctm;
    ca.fill_color = t_fill_color;
    ca.continuous_path = t_continuous_path;
    ca.rounded_path = t_rounded_path;
    ca.stroke_color = t_stroke_color;
    ca.line_width = t_line_width;
    ca.property_animation = &cls_prop_anim_tag;
    ca.add_path = t_add_path;
    ca.draw_path = t_draw_path;
    ca.rgb = &rgb_space_tag;
    ca.radius_key = &cls_number_tag;
    ca.base_layer = &cls_layer_tag;
    ca.backdrop = &cls_backdrop_tag;
    ca.shape_layer = &cls_shape_tag;
    ca.string_class = &cls_string_tag;
    ca.filter_class = &cls_filter_tag;
    ca.number_class = &cls_number_tag;
    ca.array_class = &cls_array_tag;
    ca.value_class = &cls_value_tag;
    ca.tinted = &cls_tinted_tag;
    ca.label = &cls_label_tag;
    ca.label_content = &cls_label_content_tag;
    ca.metal = &cls_metal_tag;
    ca.tiles = &cls_tiles_tag;
    ca.transform_layer = &cls_transform_tag;
    ca.window_layer = &cls_window_tag;
    ca.ca_window_layer = &cls_ca_window_tag;
    ca.text_layer = &cls_text_tag;
    ca.text_tiler = &cls_text_tiler_tag;
    ca.text_tile = &cls_text_tile_tag;
    ca.layer_host = &cls_host_tag;
    ca.portal_layer = &cls_portal_tag;
    ca.ready = 1;

    sel.bounds = (void *)g_bounds;
    sel.frame = (void *)g_frame;
    sel.subs = (void *)g_subs;
    sel.z = (void *)g_z;
    sel.hidden = (void *)g_hidden;
    sel.opacity = (void *)g_opacity;
    sel.clips = (void *)g_clips;
    sel.group = (void *)g_group;
    sel.transform = (void *)g_transform;
    sel.subTransform = (void *)g_sub_transform;
    sel.flipped = (void *)g_flipped;
    sel.radius = (void *)g_radius;
    sel.corners = (void *)g_corners;
    sel.cornerCurve = (void *)g_corner_curve;
    sel.usesCornerRadii = (void *)g_uses_corner_radii;
    sel.cornerRadii = (void *)g_corner_radii;
    sel.cornerContents = (void *)g_corner_contents;
    sel.mask = (void *)g_mask;
    sel.border = (void *)g_border;
    sel.borderColor = (void *)g_border_color;
    sel.borderOffset = (void *)g_border_offset;
    sel.edgeAA = (void *)g_edge_aa;
    sel.animForKey = (void *)(uintptr_t)0x104;
    sel.keyPath = (void *)g_key_path;
    sel.shadow = (void *)g_shadow;
    sel.bg = (void *)g_bg;
    sel.contents = (void *)g_contents;
    sel.rect = (void *)g_rect;
    sel.center = (void *)g_center;
    sel.gravity = (void *)g_gravity;
    sel.scale = (void *)g_scale;
    sel.contentsTransform = (void *)g_contents_transform;
    sel.swizzle = (void *)g_null;
    sel.contentsScaling = (void *)g_null;
    sel.literalContentsCenter = (void *)g_zero_u8;
    sel.display = (void *)g_display;
    sel.needsDisplay = (void *)g_dirty;
    sel.presentation = (void *)g_presentation;
    sel.animations = (void *)g_anims;
    sel.mult = (void *)g_null;
    sel.filters = (void *)g_filters;
    sel.bgFilters = (void *)g_bg_filters;
    sel.composite = (void *)g_composite;
    sel.count = (void *)g_count;
    sel.at = (void *)(uintptr_t)0x101;
    sel.isKind = (void *)(uintptr_t)0x102;
    sel.utf8 = (void *)g_utf8;
    sel.type = (void *)g_type;
    sel.name = (void *)g_null;
    sel.enabled = (void *)g_enabled;
    sel.value = (void *)(uintptr_t)0x103;
    sel.number = (void *)g_number;
    sel.captureOnly = (void *)g_capture_only;
    sel.zoom = (void *)g_zoom;
    sel.cls = (void *)g_cls;
    sel.special = (void *)g_zero_u8;
    sel.delegate = (void *)g_delegate;
    sel.text = (void *)g_null;
    sel.richText = (void *)g_null;
}

static const ca_scene_reader test_reader = {read_node, child_at, z_position, read_paint, release_children};

static const char *build(mock_layer *root, uint32_t w, uint32_t h, double scale) {
    void *roots[] = {root};
    return ca_scene_build(&scene, &test_reader, roots, 1, w, h, scale);
}

/* Exact replica of gpu/backdrop/shaders/quad.glsl weight() for pixel-center verification. */
static float quad_glsl_weight(const IWLayerDraw *d, float px, float py) {
    if (d->corner == 0.0f)
        return d->opacity;
    float hx = d->mask[2] * 0.5f, hy = d->mask[3] * 0.5f;
    float r = fminf(d->corner, fminf(hx, hy));
    float dx = fabsf(px - (d->mask[0] + hx)) - hx + r;
    float dy = fabsf(py - (d->mask[1] + hy)) - hy + r;
    float mx = fmaxf(dx, 0.0f), my = fmaxf(dy, 0.0f);
    float sdf = hypotf(mx, my) + fminf(fmaxf(dx, dy), 0.0f) - r;
    float c = 0.5f - sdf;
    if (c < 0.0f)
        c = 0.0f;
    if (c > 1.0f)
        c = 1.0f;
    return d->opacity * c;
}

static void assert_rect(const float r[4], float x, float y, float w, float h) {
    assert(fabsf(r[0] - x) < 1e-4f && fabsf(r[1] - y) < 1e-4f && fabsf(r[2] - w) < 1e-4f &&
           fabsf(r[3] - h) < 1e-4f);
}

/* 1. Real 23G90 Yattee Browsing hierarchy: scaled recessed Home card + modal
 *    UIDropShadowView page sheet + nav-bar blur + inset-grouped list cards
 *    (top, middle, bottom, single-row) + ClassicScroll label eligibility. */
static void test_yattee_browsing_hierarchy(void) {
    mock_layer win = make_layer(0, 0, 360, 800);

    /* Scaled-back presenting Home card (uniform 328/360 scale, top corners 10pt). */
    mock_layer recessed = make_layer(16, 10, 328, 728);
    recessed.bounds = (ca_rect){0, 0, 360, 799.0243902439024};
    recessed.transform.cell[0] = recessed.transform.cell[5] = 328.0 / 360.0;
    recessed.uses_radii = 1;
    recessed.radii = make_radii(10, 10, 0, 0);
    recessed.corner_curve = &str_continuous;
    recessed.clips = 1;
    recessed.bg = &col_white;
    recessed.delegate = &owner_drop_shadow;

    mock_layer dim = make_layer(0, 0, 360, 800);
    dim.bg = &col_dim;

    /* UIDropShadowView non-clipping wrapper (bg = nil, even heterogeneous radii ignored). */
    mock_layer drop_shadow = make_layer(0, 20, 360, 780);
    drop_shadow.uses_radii = 1;
    drop_shadow.radii = make_radii(10, 10, 39, 39);
    drop_shadow.corner_curve = &str_continuous;
    drop_shadow.clips = 0;
    drop_shadow.delegate = &owner_drop_shadow;

    /* firstCornerClippingDescendant: top-only 10pt continuous cornerRadii + clips=1! */
    mock_layer sheet = make_layer(0, 0, 360, 780);
    sheet.uses_radii = 1;
    sheet.radii = make_radii(10, 10, 0, 0);
    sheet.corner_curve = &str_continuous;
    sheet.clips = 1;
    sheet.bg = &col_sheet;
    sheet.delegate = &owner_uiview;

    /* Nav-bar backdrop at top of sheet: MUST inherit sheet's top-only 30px rounded mask! */
    mock_layer navbar_bd = make_layer(0, 0, 360, 44);
    navbar_bd.base.cls = &cls_backdrop_tag;
    navbar_bd.base.class_name = "UICABackdropLayer";
    mock_filter blur = {{.class_name = "CAFilter", .cls = &cls_filter_tag}, &str_gaussian, 1, 8.0};
    navbar_bd.filters.items[0] = &blur;
    navbar_bd.filters.count = 1;

    /* Cell 0 (top cell of INTERFACE card): _UISystemBackgroundView -> type-1 fill view + label. */
    mock_layer cell0_bg = make_layer(16, 148, 328, 60);
    cell0_bg.uses_radii = 1;
    cell0_bg.radii = make_radii(10, 10, 0, 0);
    cell0_bg.corner_curve = &str_continuous;
    cell0_bg.clips = 0;
    cell0_bg.delegate = &owner_sys_bg;
    mock_layer cell0_fill = make_layer(0, 0, 328, 60);
    cell0_fill.uses_radii = 1;
    cell0_fill.radii = make_radii(10, 10, 0, 0);
    cell0_fill.corner_curve = &str_continuous;
    cell0_fill.clips = 1;
    cell0_fill.bg = &col_white;
    cell0_bg.subs.items[0] = &cell0_fill;
    cell0_bg.subs.count = 1;

    /* Cell 1 (middle cell): _usesCornerRadii = 1 with all zeros + label image. */
    mock_layer cell1_fill = make_layer(16, 208, 328, 44);
    cell1_fill.uses_radii = 1;
    cell1_fill.radii = make_radii(0, 0, 0, 0);
    cell1_fill.corner_curve = &str_continuous;
    cell1_fill.clips = 1;
    cell1_fill.bg = &col_white;
    mock_image label_img = {{.class_name = "CGImage"}, 120, 40};
    mock_layer cell1_label = make_layer(32, 220, 120, 20);
    cell1_label.contents = &label_img;

    /* Cell 2 (bottom cell): bottom-only 10pt cornerRadii. */
    mock_layer cell2_fill = make_layer(16, 252, 328, 60);
    cell2_fill.uses_radii = 1;
    cell2_fill.radii = make_radii(0, 0, 10, 10);
    cell2_fill.corner_curve = &str_continuous;
    cell2_fill.clips = 1;
    cell2_fill.bg = &col_white;

    /* Cell 3 (single-row card like "Help"): all 4 corners = 10pt. */
    mock_layer cell3_fill = make_layer(16, 350, 328, 44);
    cell3_fill.uses_radii = 1;
    cell3_fill.radii = make_radii(10, 10, 10, 10);
    cell3_fill.corner_curve = &str_continuous;
    cell3_fill.clips = 1;
    cell3_fill.bg = &col_white;

    sheet.subs.items[0] = &navbar_bd;
    sheet.subs.items[1] = &cell0_bg;
    sheet.subs.items[2] = &cell1_fill;
    sheet.subs.items[3] = &cell1_label;
    sheet.subs.items[4] = &cell2_fill;
    sheet.subs.items[5] = &cell3_fill;
    sheet.subs.count = 6;

    drop_shadow.subs.items[0] = &sheet;
    drop_shadow.subs.count = 1;

    win.subs.items[0] = &recessed;
    win.subs.items[1] = &dim;
    win.subs.items[2] = &drop_shadow;
    win.subs.count = 3;

    /* Preflight validation must NOT set logged_corner_radii. */
    logged_corner_radii = 0;
    validate_only = 1;
    assert(!build(&win, 1080, 2400, 3.0) && !logged_corner_radii);
    validate_only = 0;

    /* Real build at 3x (1080x2400). */
    assert(!build(&win, 1080, 2400, 3.0) && logged_corner_radii == 1);
    /* Draws: 0=recessed, 1=dim, 2=sheet_bg, 3=navbar_bd, 4=cell0_fill,
     *        5=cell1_fill, 6=cell1_label, 7=cell2_fill, 8=cell3_fill */
    assert(scene.header.count == 9);

    /* 0: Recessed Home card (top-only, scaled radius = 10 * 3 * (328/360) = 27.3333 px). */
    const IWLayerDraw *d0 = &scene.draws[0];
    float rec_r = (float)(10.0 * 3.0 * (328.0 / 360.0));
    assert(d0->kind == IW_SCENE_SOLID && fabsf(d0->corner - rec_r) < 1e-3f);
    assert_rect(d0->dst, 48, 30, 984, 2184);
    assert_rect(d0->mask, 48, 30, 984, 2184 + rec_r + 1.0f);
    assert(quad_glsl_weight(d0, 48.5f, 30.5f) == 0.0f);     /* TL rounded */
    assert(quad_glsl_weight(d0, 1031.5f, 30.5f) == 0.0f);   /* TR rounded */
    assert(quad_glsl_weight(d0, 48.5f, 2213.5f) == 1.0f);   /* BL sharp */
    assert(quad_glsl_weight(d0, 1031.5f, 2213.5f) == 1.0f); /* BR sharp */

    /* 2: Modal sheet background (top-only 30px at y=60..2400). */
    const IWLayerDraw *d2 = &scene.draws[2];
    assert(d2->kind == IW_SCENE_SOLID && d2->corner == 30.0f);
    assert_rect(d2->dst, 0, 60, 1080, 2340);
    assert_rect(d2->mask, 0, 60, 1080, 2371);
    assert(quad_glsl_weight(d2, 0.5f, 60.5f) == 0.0f);      /* TL rounded */
    assert(quad_glsl_weight(d2, 1079.5f, 60.5f) == 0.0f);   /* TR rounded */
    assert(quad_glsl_weight(d2, 0.5f, 2399.5f) == 1.0f);    /* BL sharp */
    assert(quad_glsl_weight(d2, 1079.5f, 2399.5f) == 1.0f); /* BR sharp */

    /* 3: Nav-bar backdrop at top of modal sheet inherits sheet's top-only mask. */
    const IWLayerDraw *d3 = &scene.draws[3];
    assert(d3->kind == IW_SCENE_BACKDROP && d3->corner == 30.0f);
    assert_rect(d3->dst, 0, 60, 1080, 132);
    assert_rect(d3->mask, 0, 60, 1080, 2371);

    /* 4: Cell 0 (top inset-grouped cell): top-only 30px, dst={48, 504, 984, 180}. */
    const IWLayerDraw *d4 = &scene.draws[4];
    assert(d4->kind == IW_SCENE_SOLID && d4->corner == 30.0f);
    assert_rect(d4->dst, 48, 504, 984, 180);
    assert_rect(d4->mask, 48, 504, 984, 211);
    assert(quad_glsl_weight(d4, 48.5f, 504.5f) == 0.0f);
    assert(quad_glsl_weight(d4, 1031.5f, 504.5f) == 0.0f);
    assert(quad_glsl_weight(d4, 48.5f, 683.5f) == 1.0f);
    assert(quad_glsl_weight(d4, 1031.5f, 683.5f) == 1.0f);

    /* 5 & 6: Middle cell white fill + label MUST have corner==0 (elided outer sheet mask!). */
    const IWLayerDraw *d5 = &scene.draws[5];
    const IWLayerDraw *d6 = &scene.draws[6];
    assert(d5->kind == IW_SCENE_SOLID && d5->corner == 0.0f);
    assert_rect(d5->mask, 0, 0, 0, 0);
    assert(d6->kind == IW_SCENE_TEXTURE && d6->corner == 0.0f);
    assert_rect(d6->mask, 0, 0, 0, 0);

    /* 7: Cell 2 (bottom inset-grouped cell): bottom-only 30px, dst={48, 816, 984, 180}. */
    const IWLayerDraw *d7 = &scene.draws[7];
    assert(d7->kind == IW_SCENE_SOLID && d7->corner == 30.0f);
    assert_rect(d7->dst, 48, 816, 984, 180);
    assert_rect(d7->mask, 48, 785, 984, 211);
    assert(quad_glsl_weight(d7, 48.5f, 816.5f) == 1.0f);
    assert(quad_glsl_weight(d7, 1031.5f, 816.5f) == 1.0f);
    assert(quad_glsl_weight(d7, 48.5f, 995.5f) == 0.0f);
    assert(quad_glsl_weight(d7, 1031.5f, 995.5f) == 0.0f);

    /* 8: Cell 3 (single-row card): all 4 corners = 30px, unextended mask. */
    const IWLayerDraw *d8 = &scene.draws[8];
    assert(d8->kind == IW_SCENE_SOLID && d8->corner == 30.0f);
    assert_rect(d8->dst, 48, 1110, 984, 132);
    assert_rect(d8->mask, 48, 1110, 984, 132);
    assert(quad_glsl_weight(d8, 48.5f, 1110.5f) == 0.0f);
    assert(quad_glsl_weight(d8, 1031.5f, 1110.5f) == 0.0f);
    assert(quad_glsl_weight(d8, 48.5f, 1241.5f) == 0.0f);
    assert(quad_glsl_weight(d8, 1031.5f, 1241.5f) == 0.0f);
    assert(quad_glsl_weight(d8, 540.5f, 1176.5f) == 1.0f);
}

/* 2. Exhaustive verification of all 16 corner masks via both cornerRadii and
 *    classic cornerRadius + maskedCorners + circular. */
static void test_all_sixteen_masks(void) {
    const unsigned representable[16] = {1, 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 0, 1, 0, 0, 1};
    for (unsigned mode = 0; mode < 2; ++mode) {
        for (unsigned mask = 0; mask < 16; ++mask) {
            mock_layer l = make_layer(20, 30, 100, 60);
            l.bg = &col_white;
            l.clips = 1;
            if (mode == 0) {
                /* 23G90 UICornerConfiguration path: _usesCornerRadii=1, continuous. */
                l.uses_radii = 1;
                l.corner_curve = &str_continuous;
                l.radii = make_radii((mask & 1) ? 12 : 0, (mask & 2) ? 12 : 0,
                                     (mask & 4) ? 12 : 0, (mask & 8) ? 12 : 0);
                /* Stale classic fields must be ignored when _usesCornerRadii==1! */
                l.radius = 999.0;
                l.masked_corners = 0;
            } else {
                /* Classic circular cornerRadius + maskedCorners path. */
                l.uses_radii = 0;
                l.corner_curve = &str_circular;
                l.radius = 12.0;
                l.masked_corners = mask;
            }
            const char *err = build(&l, 400, 400, 2.0);
            if (!representable[mask]) {
                assert(err && !strcmp(err, "corner-shape"));
                continue;
            }
            assert(!err && scene.header.count == 1);
            const IWLayerDraw *d = &scene.draws[0];
            if (mask == 0) {
                assert(d->corner == 0.0f);
                assert_rect(d->mask, 0, 0, 0, 0);
                continue;
            }
            assert(d->corner == 24.0f);
            /* dst = {40, 60, 200, 120}; test all 4 pixel corners! */
            float tl = quad_glsl_weight(d, 40.5f, 60.5f);
            float tr = quad_glsl_weight(d, 239.5f, 60.5f);
            float bl = quad_glsl_weight(d, 40.5f, 179.5f);
            float br = quad_glsl_weight(d, 239.5f, 179.5f);
            assert(((mask & 1) ? tl == 0.0f : tl == 1.0f));
            assert(((mask & 2) ? tr == 0.0f : tr == 1.0f));
            assert(((mask & 4) ? bl == 0.0f : bl == 1.0f));
            assert(((mask & 8) ? br == 0.0f : br == 1.0f));
            assert(quad_glsl_weight(d, 140.5f, 120.5f) == 1.0f);
        }
    }
    /* Single-edge radius larger than h/2 (h=12, r=10, top-only): fits cleanly! */
    mock_layer thin = make_layer(10, 10, 100, 12);
    thin.bg = &col_white;
    thin.clips = 1;
    thin.uses_radii = 1;
    thin.radii = make_radii(10, 10, 0, 0);
    thin.corner_curve = &str_continuous;
    assert(!build(&thin, 400, 400, 2.0) && scene.header.count == 1);
    const IWLayerDraw *dt = &scene.draws[0];
    assert(dt->corner == 20.0f);
    assert(quad_glsl_weight(dt, 20.5f, 20.5f) == 0.0f);   /* TL rounded */
    assert(quad_glsl_weight(dt, 219.5f, 20.5f) == 0.0f);  /* TR rounded */
    assert(quad_glsl_weight(dt, 20.5f, 43.5f) == 1.0f);   /* BL sharp */
    assert(quad_glsl_weight(dt, 219.5f, 43.5f) == 1.0f);  /* BR sharp */
}

/* 3. Validation, edge cases, automatic pill, cornerContents, and classic continuous curve. */
static void test_edge_cases_and_rejections(void) {
    /* cornerContents != nil must decline corner-contents. */
    mock_layer l = make_layer(0, 0, 100, 50);
    l.bg = &col_white;
    l.corner_contents = &owner_corner_img;
    assert(!strcmp(build(&l, 200, 200, 1.0), "corner-contents"));
    l.corner_contents = NULL;

    /* Elliptical cornerRadii (w != h with both > 0) declines elliptical-corner. */
    l.uses_radii = 1;
    l.radii = (ca_corner_radii){.tl_w = 10, .tl_h = 6};
    assert(!strcmp(build(&l, 200, 200, 1.0), "elliptical-corner"));

    /* Partial zero (w > 0, h == 0) treats corner as sharp (matches MaskCorners::begin). */
    l.radii = (ca_corner_radii){.tl_w = 10, .tl_h = 0, .tr_w = 0, .tr_h = 10};
    assert(!build(&l, 200, 200, 1.0) && scene.header.count == 1 && scene.draws[0].corner == 0.0f);

    /* Negative or NaN cornerRadii declines geometry. */
    l.radii = (ca_corner_radii){.tl_w = -1, .tl_h = 10};
    assert(!strcmp(build(&l, 200, 200, 1.0), "geometry"));
    l.radii = (ca_corner_radii){.tl_w = NAN, .tl_h = 10};
    assert(!strcmp(build(&l, 200, 200, 1.0), "geometry"));

    /* Heterogeneous nonzero radii on painted/clipping layer declines corner-shape. */
    l.radii = make_radii(16, 16, 8, 8);
    assert(!strcmp(build(&l, 200, 200, 1.0), "corner-shape"));
    /* Exercise decline() corner-shape diagnostic with usesRadii=1 + radii1000. */
    scene.failed_layer = &l;
    last_error = NULL;
    assert(!decline("corner-shape"));
    last_error = NULL;
    scene.failed_layer = NULL;

    /* Unknown curve (e.g. kCACornerCurveID0) declines corner-shape even with bg == nil. */
    l.radii = make_radii(10, 10, 10, 10);
    l.corner_curve = &str_id0;
    l.bg = NULL;
    assert(!strcmp(build(&l, 200, 200, 1.0), "corner-shape"));
    l.corner_curve = &str_circular;
    l.bg = &col_white;

    /* kCALayerCornerRadiusAutomaticPill (0x7ffc000000000000) resolves to min(w,h)/2. */
    l.uses_radii = 0;
    uint64_t pill_bits = 0x7ffc000000000000ULL;
    memcpy(&l.radius, &pill_bits, sizeof(l.radius));
    l.masked_corners = 15;
    assert(!build(&l, 200, 200, 2.0) && scene.header.count == 1 && scene.draws[0].corner == 50.0f);

    /* Classic continuous-curve leaf fill still uses CGPathCreateWithContinuousRoundedRect. */
    continuous_path_calls = 0;
    l.radius = 10.0;
    l.corner_curve = &str_continuous;
    l.clips = 1;
    assert(!build(&l, 200, 200, 1.0) && scene.header.count == 1);
    assert(scene.draws[0].kind == IW_SCENE_TEXTURE && scene.draws[0].corner == 0.0f &&
           continuous_path_calls == 1);

    /* A classic continuous-curve group covers its background and child once. */
    mock_layer child = make_layer(10, 10, 20, 20);
    child.bg = &col_sheet;
    l.subs.items[0] = &child;
    l.subs.count = 1;
    assert(!build(&l, 200, 200, 1.0) && scene.header.count == 4);
    assert(scene.draws[0].kind == IW_SCENE_BEGIN_CLIP && scene.draws[0].texture &&
           scene.draws[1].kind == IW_SCENE_SOLID && scene.draws[2].kind == IW_SCENE_SOLID &&
           scene.draws[3].kind == IW_SCENE_END_CLIP);
    l.subs.count = 0;

    /* Classic continuous-curve WITH partial maskedCorners declines corner-shape. */
    l.masked_corners = 3;
    assert(!strcmp(build(&l, 200, 200, 1.0), "corner-shape"));
}

/* Classic UIAlertController: the dimming knockout and its immediate effect
 * view get the same continuous radius and clip (UIKitCore 0x18abb72f4..7334).
 * Verify native geometry, pixel phase, real backdrop paint order, inherited
 * opacity and texture lifetime, including the first preflight without a helper. */
static void test_alert_clip(void) {
    reset_session();
    mock_layer parent = make_layer(4.25, 16.75, 110, 63);
    parent.radius = 13;
    parent.clips = 1;
    parent.corner_curve = &str_continuous;
    parent.opacity = 0.8f;
    parent.bounds.x = 2;
    mock_layer effect = make_layer(2, 0, 110, 63);
    effect.radius = 13;
    effect.clips = 1;
    effect.corner_curve = &str_continuous;
    mock_layer blur = make_layer(0, 0, 110, 63);
    blur.base.cls = &cls_backdrop_tag;
    blur.radius = 13;
    blur.corner_curve = &str_continuous;
    blur.clips = 0; /* The real alert clips the backdrop's own paint. */
    mock_filter gaussian = {{.class_name = "CAFilter", .cls = &cls_filter_tag}, &str_gaussian, 1, 8.0};
    blur.filters = (mock_array){.items = {&gaussian}, .count = 1};
    mock_layer tint = make_layer(0, 0, 110, 63);
    tint.bg = &col_sheet;
    effect.subs = (mock_array){.items = {&blur, &tint}, .count = 2};
    parent.subs = (mock_array){.items = {&effect}, .count = 1};
    continuous_path_calls = 0;
    validate_only = 1;
    assert(!build(&parent, 300, 240, 2) && !continuous_path_calls);
    validate_only = 0;
    assert(!build(&parent, 300, 240, 2) && continuous_path_calls == 1 && scene.header.count == 4);
    assert(last_path_box.x == 0.25 && last_path_box.y == 0.25 &&
           last_path_box.w == 110 && last_path_box.h == 63 && last_path_radius == 13);
    IWLayerDraw *begin = &scene.draws[0];
    assert(begin->kind == IW_SCENE_BEGIN_CLIP && begin->opacity == 0.8f && begin->corner == 0);
    assert_rect(begin->dst, 8, 33, 221, 127);
    assert_rect(begin->clip, 8.5f, 33.5f, 220, 126);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].sigma == 16 && scene.draws[1].opacity == 1);
    assert(scene.draws[2].kind == IW_SCENE_SOLID && scene.draws[2].opacity == 1 &&
           scene.draws[3].kind == IW_SCENE_END_CLIP);
    uint32_t handle = begin->texture;
    parent.frame.x += 1;
    assert(!build(&parent, 300, 240, 2) && begin->texture == handle && continuous_path_calls == 1);
    parent.frame.x += 0.25;
    assert(!build(&parent, 300, 240, 2) && begin->texture != handle && continuous_path_calls == 2);
    parent.mask = &owner_corner_img;
    assert(!strcmp(build(&parent, 300, 240, 2), "layer-mask") && !scene.header.count);
    parent.mask = NULL;
    parent.masked_corners = 3;
    assert(!strcmp(build(&parent, 300, 240, 2), "corner-shape"));

    mock_image image = {{.class_name = "CGImage"}, 48, 48};
    mock_layer feather = make_layer(4, 5, 48, 48);
    int cls_image_layer;
    feather.base = (mock_obj){.class_name = "SwiftUI.ImageLayer", .cls = &cls_image_layer};
    feather.contents = &image;
    feather.corner_curve = &str_continuous;
    feather.clips = 1;
    uint32_t previous_mask = 0, backing = 0;
    const double radii[] = {6.157, 14.991};
    for (unsigned i = 0; i < 2; ++i) {
        feather.radius = radii[i];
        assert(!build(&feather, 300, 240, 3) && scene.header.count == 3);
        assert(scene.draws[0].kind == IW_SCENE_BEGIN_CLIP && scene.draws[0].texture != previous_mask);
        assert(last_path_radius == radii[i]);
        assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture != scene.draws[0].texture);
        assert(!i || scene.draws[1].texture == backing);
        assert(scene.draws[2].kind == IW_SCENE_END_CLIP);
        previous_mask = scene.draws[0].texture;
        backing = scene.draws[1].texture;
    }
    reset_session();
}

/* 4. Nested rounded clips: merging, subsumption, corner-clear child, conflict, and
 *    fractional straight-edge AA preservation. */
static void test_nested_rounded_clips(void) {
    /* UIDropShadowView dual clippers: same box top (0x3, r=10) + bottom (0xc, r=10) -> 0xf! */
    mock_layer outer = make_layer(10, 20, 100, 80);
    outer.clips = 1;
    outer.uses_radii = 1;
    outer.radii = make_radii(10, 10, 0, 0);
    outer.corner_curve = &str_continuous;

    mock_layer inner = make_layer(0, 0, 100, 80);
    inner.clips = 1;
    inner.uses_radii = 1;
    inner.radii = make_radii(0, 0, 10, 10);
    inner.corner_curve = &str_continuous;
    inner.bg = &col_white;
    outer.subs.items[0] = &inner;
    outer.subs.count = 1;

    assert(!build(&outer, 400, 400, 2.0) && scene.header.count == 1);
    assert(scene.draws[0].corner == 20.0f);
    assert_rect(scene.draws[0].mask, 20, 40, 200, 160);

    /* Same box, different radii on disjoint top/bottom -> declines nested-rounded-clip. */
    inner.radii = make_radii(0, 0, 14, 14);
    assert(!strcmp(build(&outer, 400, 400, 2.0), "nested-rounded-clip"));

    /* iOS 26 sheet in flight: the same pair with the bottom corners below the
     * screen. Only the top arcs reach a pixel, so the outer mask alone is exact
     * (presentation values must not fall back to the committed model). */
    outer.frame = (ca_rect){10, 150, 100, 80};
    assert(!build(&outer, 400, 400, 2.0) && scene.header.count == 1);
    assert(scene.draws[0].corner == 20.0f);
    /* Mirrored: top corners above the screen, the inner bottom mask alone. */
    outer.frame = (ca_rect){10, -30, 100, 80};
    assert(!build(&outer, 400, 400, 2.0) && scene.header.count == 1);
    assert(scene.draws[0].corner == 28.0f);
    outer.frame = (ca_rect){10, 20, 100, 80};

    /* Same box, superset with larger radius subsumes outer. */
    inner.radii = make_radii(14, 14, 14, 14);
    assert(!build(&outer, 400, 400, 2.0) && scene.draws[0].corner == 28.0f);

    /* Child flush with outer's SHARP bottom edge (clear of outer's top-only arcs!) -> OK! */
    mock_layer footer = make_layer(0, 50, 100, 30);
    footer.clips = 1;
    footer.uses_radii = 1;
    footer.radii = make_radii(0, 0, 8, 8);
    footer.corner_curve = &str_continuous;
    footer.bg = &col_white;
    outer.subs.items[0] = &footer;
    assert(!build(&outer, 400, 400, 2.0) && scene.header.count == 1);
    assert(scene.draws[0].corner == 16.0f);
    assert_rect(scene.draws[0].mask, 20, 140 - 17, 200, 60 + 17);

    /* Child overlapping outer's active top-left arc -> declines nested-rounded-clip. */
    footer.frame = (ca_rect){0, 5, 50, 30};
    footer.bounds = (ca_rect){0, 0, 50, 30};
    assert(!strcmp(build(&outer, 400, 400, 2.0), "nested-rounded-clip"));

    /* iOS 26 sheet: circular close button inside the sheet's large top-left arc.
     * The circle lies inside the outer rounded rect, so its own mask is exact. */
    mock_layer sheet = make_layer(10, 20, 150, 120);
    sheet.clips = 1;
    sheet.uses_radii = 1;
    sheet.radii = make_radii(38, 38, 0, 0);
    sheet.corner_curve = &str_continuous;
    mock_layer close = make_layer(10, 10, 22, 22);
    close.radius = 11;
    close.bg = &col_white;
    sheet.subs.items[0] = &close;
    sheet.subs.count = 1;
    assert(!build(&sheet, 400, 400, 2.0) && scene.header.count == 1);
    assert(scene.draws[0].corner == 22.0f);
    assert_rect(scene.draws[0].mask, 40, 60, 44, 44);
    /* A rounded child poking out of the arc still declines. */
    close.frame = (ca_rect){1, 1, 22, 22};
    assert(!strcmp(build(&sheet, 400, 400, 2.0), "nested-rounded-clip"));
    /* Child corners clipped away by the sheet: the sheet mask alone is exact. */
    mock_layer wide = make_layer(-20, 0, 190, 200);
    wide.clips = 1;
    wide.radius = 6;
    wide.bg = &col_white;
    sheet.subs.items[0] = &wide;
    assert(!build(&sheet, 400, 400, 2.0) && scene.header.count == 1);
    assert(scene.draws[0].corner == 76.0f);

    /* Fractional outer edge keeps mask on flush child, elides on inset child. */
    mock_layer frac = make_layer(10.25, 20, 100, 80);
    frac.clips = 1;
    frac.uses_radii = 1;
    frac.radii = make_radii(10, 10, 0, 0);
    frac.corner_curve = &str_continuous;
    mock_layer flush_child = make_layer(0, 30, 50, 20);
    flush_child.bg = &col_white;
    mock_layer inset_child = make_layer(2, 30, 50, 20);
    inset_child.bg = &col_sheet;
    frac.subs.items[0] = &flush_child;
    frac.subs.items[1] = &inset_child;
    frac.subs.count = 2;
    assert(!build(&frac, 400, 400, 1.0) && scene.header.count == 2);
    assert(scene.draws[0].corner == 10.0f); /* touches fractional m.x=10.25 -> keep mask */
    assert(scene.draws[1].corner == 0.0f);  /* >= 0.5 inside & clear of corners -> elided */
}

/* Live Feather 2.9.0 Settings (zeus, 082): the app-icon header overlays a
 * SwiftUI CALayer with a 1 pt continuous rounded borderWidth/borderColor on
 * a clipped SwiftUI.ImageLayer inside a rounded list cell. 23G90
 * -[CALayer _renderBorderInContext:] strokes CGRectInset(bounds, w/2, w/2)
 * with radius cornerRadius - w/2, above contents and sublayers. */
static void test_border(void) {
    reset_session();
    static mock_color gray = {{.class_name = "CGColor"}, {0.5, 0.5, 0.5, 0.3}, NULL, 0};
    static mock_color clear = {{.class_name = "CGColor"}, {0.5, 0.5, 0.5, 0.0}, NULL, 0};
    mock_layer win = make_layer(0, 0, 360, 800);
    win.bg = &col_white;
    mock_layer row = make_layer(16, 100.25, 328, 90);
    row.uses_radii = 1;
    row.radii = make_radii(10, 10, 10, 10);
    row.corner_curve = &str_continuous;
    row.clips = 1;
    row.bg = &col_white;
    mock_image icon = {{.class_name = "CGImage"}, 180, 180};
    int cls_image_layer;
    mock_layer image = make_layer(16, 15, 60, 60);
    image.base = (mock_obj){.class_name = "SwiftUI.ImageLayer", .cls = &cls_image_layer};
    image.contents = &icon;
    image.radius = 13.5;
    image.corner_curve = &str_continuous;
    image.clips = 1;
    mock_layer border = make_layer(16, 15, 60, 60);
    border.radius = 13.5;
    border.corner_curve = &str_continuous;
    border.border = 1;
    border.border_color = &gray;
    row.subs = (mock_array){.items = {&image, &border}, .count = 2};
    win.subs = (mock_array){.items = {&row}, .count = 1};

    continuous_path_calls = rounded_path_calls = stroke_calls = 0;
    validate_only = 1;
    assert(!build(&win, 1080, 2400, 3) && !continuous_path_calls && !stroke_calls);
    validate_only = 0;
    assert(!build(&win, 1080, 2400, 3) && scene.header.count == 6);
    assert(scene.draws[0].kind == IW_SCENE_SOLID && scene.draws[1].kind == IW_SCENE_SOLID);
    assert(scene.draws[2].kind == IW_SCENE_BEGIN_CLIP && scene.draws[3].kind == IW_SCENE_TEXTURE &&
           scene.draws[4].kind == IW_SCENE_END_CLIP);
    const IWLayerDraw *b = &scene.draws[5];
    /* dst = {96, 345.75, 180, 180}: pixel-aligned box, 0.25 pt phase. */
    assert(b->kind == IW_SCENE_TEXTURE && b->texture && b->corner == 0 && b->opacity == 1);
    assert_rect(b->dst, 96, 345, 180, 181);
    assert_rect(b->uv, 0, 0, 1, 1);
    assert(stroke_calls == 1 && last_draw_mode == 2 && last_line_width == 1 && last_ctm_scale == 3);
    assert(last_stroke_rgba[0] == 0.5f && last_stroke_rgba[3] == 0.3f);
    double phase = 0.25;
    assert(fabs(last_path_box.x - 0.5) < 1e-9 && fabs(last_path_box.y - (phase + 0.5)) < 1e-9 &&
           last_path_box.w == 59 && last_path_box.h == 59 && last_path_radius == 13);
    /* An integral pixel move reuses the stroke; a fractional one re-strokes. */
    uint32_t handle = b->texture;
    row.frame.x += 1;
    assert(!build(&win, 1080, 2400, 3) && scene.draws[5].texture == handle && stroke_calls == 1);
    row.frame.x += 0.25;
    assert(!build(&win, 1080, 2400, 3) && scene.draws[5].texture != handle && stroke_calls == 2);
    row.frame.x = 16;

    /* Border above contents and sublayers; own rounded clip does not re-mask it. */
    mock_layer card = make_layer(10, 10, 100, 40);
    card.radius = 8;
    card.clips = 1;
    card.bg = &col_sheet;
    card.border = 2;
    card.border_color = &gray;
    mock_layer child = make_layer(0, 0, 100, 40);
    child.bg = &col_white;
    card.subs = (mock_array){.items = {&child}, .count = 1};
    rounded_path_calls = 0;
    assert(!build(&card, 200, 200, 2) && scene.header.count == 3);
    assert(scene.draws[0].kind == IW_SCENE_SOLID && scene.draws[0].corner == 16);
    assert(scene.draws[1].kind == IW_SCENE_SOLID && scene.draws[1].corner == 16);
    assert(scene.draws[2].kind == IW_SCENE_TEXTURE && scene.draws[2].corner == 0);
    assert_rect(scene.draws[2].dst, 20, 20, 200, 80);
    assert(rounded_path_calls == 1 && last_path_radius == 7 && last_line_width == 2);
    assert(last_path_box.x == 1 && last_path_box.y == 1 && last_path_box.w == 98 && last_path_box.h == 38);
    /* Group opacity over two overlapping primitives is never faked. */
    card.opacity = 0.5f;
    card.subs.count = 0;
    assert(!strcmp(build(&card, 200, 200, 2), "group-opacity"));
    card.group_opacity = 0;
    assert(!build(&card, 200, 200, 2) && scene.header.count == 2 && scene.draws[1].opacity == 0.5f);
    card.opacity = 1;
    card.group_opacity = 1;
    /* Sharp borders (radius 0) stroke a plain rect; huge radius is clamped. */
    card.radius = 0;
    assert(!build(&card, 200, 200, 2) && last_path_radius == 0);
    card.radius = 500;
    assert(!build(&card, 200, 200, 2) && last_path_radius == 19);
    card.radius = 8;

    /* Invisible borders draw nothing, exactly like CA. */
    card.border_color = &clear;
    assert(!build(&card, 200, 200, 2) && scene.header.count == 1);
    card.border_color = NULL;
    assert(!build(&card, 200, 200, 2) && scene.header.count == 1);
    card.border_color = &gray;
    card.border = -1;
    assert(!build(&card, 200, 200, 2) && scene.header.count == 1);
    card.border = 2;

    /* Shapes where CPU and render-server borders could differ are declined. */
    card.masked_corners = 3; /* a top-only fill is fine, its CPU border is not */
    assert(!strcmp(build(&card, 200, 200, 2), "border-shape"));
    card.clips = 0;
    card.bg = NULL;
    assert(!strcmp(build(&card, 200, 200, 2), "border-shape"));
    scene.failed_layer = &card;
    last_error = NULL;
    assert(!decline("border-shape"));
    last_error = NULL;
    scene.failed_layer = NULL;
    card.masked_corners = 15;
    card.uses_radii = 1;
    card.radii = make_radii(8, 8, 0, 0);
    assert(!strcmp(build(&card, 200, 200, 2), "border-shape"));
    card.radii = make_radii(0, 0, 0, 0);
    reset_session(); /* drop the identical cached radius-0 stroke */
    rounded_path_calls = 0;
    assert(!build(&card, 200, 200, 2) && rounded_path_calls == 1 && last_path_radius == 0);
    card.uses_radii = 0;
    card.corner_curve = &str_id0;
    assert(!strcmp(build(&card, 200, 200, 2), "corner-shape"));
    card.corner_curve = &str_circular;
    card.edge_aa = 0;
    assert(!strcmp(build(&card, 200, 200, 2), "border-antialiasing"));
    card.edge_aa = 15;
    card.border_offset = 1;
    assert(!strcmp(build(&card, 200, 200, 2), "border-offset"));
    card.border_offset = 0;
    card.border = 40;
    assert(!strcmp(build(&card, 200, 200, 2), "border-extent"));
    card.border = NAN; /* fcmp unordered: CA's b.le skips the border */
    assert(!build(&card, 200, 200, 2) && !scene.header.count);
    card.border = INFINITY;
    assert(!strcmp(build(&card, 200, 200, 2), "geometry"));
    card.border = 2;
    card.transform.cell[0] = 2;
    assert(!strcmp(build(&card, 200, 200, 2), "border-scale"));
    card.transform.cell[0] = 1;
    reset_session();
}

/* presentation-animation stays a hold-and-retry decline; its diagnostic names
 * only animation classes and known CALayer keyPaths, never app keys. */
static void test_animation_detail(void) {
    static mock_str path_position = {{.class_name = "NSString", .cls = &cls_string_tag}, "position"};
    static mock_str path_custom = {{.class_name = "NSString", .cls = &cls_string_tag}, "appSecretProperty"};
    anim_spring = (mock_anim){{.class_name = "CASpringAnimation", .cls = &cls_prop_anim_tag}, &path_position};
    anim_group = (mock_anim){{.class_name = "CAAnimationGroup", .cls = &cls_layer_tag}, &path_custom};
    mock_layer l = make_layer(0, 0, 10, 10);
    l.anims = (mock_array){.items = {&anim_spring, &anim_group}, .count = 2};
    assert(!strcmp(build(&l, 100, 100, 1), "presentation-animation"));
    animation_detail(&l);
    anim_group.base.cls = &cls_prop_anim_tag;
    animation_detail(&l);
}

static void test_per_frame_caches(void) {
    /* 1. Retained CGColorRef cache & DeviceRGB space fast path. */
    reset_session();
    connected = 1;
    validate_only = 0;
    cache.epoch = 10;
    mock_color srgb = {{.class_name = "CGColor"}, {0.25, 0.5, 0.75, 1.0}, &other_space_tag, 0};
    mock_color devrgb = {{.class_name = "CGColor"}, {0.1, 0.2, 0.3, 0.8}, &rgb_space_tag, 0};
    mock_color bad = {{.class_name = "CGColor"}, {NAN, 0.0, 0.0, 1.0}, &other_space_tag, 0};
    tracked_colors[0] = &srgb;
    tracked_colors[1] = &devrgb;
    tracked_colors[2] = &bad;
    tracked_colors[3] = NULL;
    match_color_calls = 0;
    float out[4] = {0};
    assert(read_color(&srgb, out) && match_color_calls == 1 && srgb.refs == 1);
    assert(fabsf(out[0] - 0.25f) < 1e-6f && fabsf(out[1] - 0.5f) < 1e-6f &&
           fabsf(out[2] - 0.75f) < 1e-6f && fabsf(out[3] - 1.0f) < 1e-6f);
    /* Second read hits cache with zero match_color calls. */
    assert(read_color(&srgb, out) && match_color_calls == 1 && srgb.refs == 1);
    /* DeviceRGB fast path skips match_color even on cache miss, then caches. */
    assert(read_color(&devrgb, out) && match_color_calls == 1 && devrgb.refs == 1);
    assert(fabsf(out[0] - 0.1f) < 1e-6f && fabsf(out[3] - 0.8f) < 1e-6f);
    /* Invalid non-finite color fails without caching or retaining. */
    assert(!read_color(&bad, out) && match_color_calls == 2 && bad.refs == 0);
    /* Preflight/disconnected mode never retains into color_cache. */
    reset_session();
    assert(srgb.refs == 0 && devrgb.refs == 0);
    connected = 0;
    assert(read_color(&srgb, out) && srgb.refs == 0);

    /* 2. Per-session class & delegate caches skip repeated isKindOfClass:. */
    reset_session();
    connected = 1;
    validate_only = 0;
    cache.epoch = 20;
    mock_obj view_delegate = {.class_name = "UIView", .cls = &owner_uiview};
    mock_layer root = make_layer(0, 0, 200, 200);
    mock_layer c0 = make_layer(0, 0, 50, 50);
    mock_layer c1 = make_layer(50, 0, 50, 50);
    mock_layer c2 = make_layer(100, 0, 50, 50);
    c0.bg = &srgb;
    c1.bg = &srgb;
    c2.bg = &devrgb;
    c0.delegate = &view_delegate;
    c1.delegate = &view_delegate;
    c2.delegate = &view_delegate;
    root.subs.items[0] = &c0;
    root.subs.items[1] = &c1;
    root.subs.items[2] = &c2;
    root.subs.count = 3;
    match_color_calls = 0;
    is_kind_calls = 0;
    assert(!build(&root, 200, 200, 1.0) && scene.header.count == 3);
    assert(match_color_calls == 1); /* srgb matched once, devrgb fast-pathed */
    assert(is_kind_calls > 0 && class_cache_count == 1 && delegate_cache_count == 1);
    /* Second frame: zero match_color calls and zero isKindOfClass: calls! */
    is_kind_calls = 0;
    cache.epoch = 21;
    assert(!build(&root, 200, 200, 1.0) && scene.header.count == 3);
    assert(match_color_calls == 1 && is_kind_calls == 0);
    assert(srgb.refs == 1 && devrgb.refs == 1);
    reset_session();
    assert(srgb.refs == 0 && devrgb.refs == 0 && !class_cache_count && !delegate_cache_count);
    memset(tracked_colors, 0, sizeof(tracked_colors));
}

/* End-to-end production entry point with typed Apple getters and op 7/10/20
 * spies. Each mock CGPathCreateCopy produces a distinct immutable object. */
enum { CAP_IMAGE = 1, CAP_STORE, CAP_SURFACE };
typedef struct {
    mock_obj base;
    unsigned type;
    unsigned char pixel, mask;
    void *image, *tint;
    uint32_t seed;
    unsigned char plane[16];
} capture_source;
typedef struct {
    unsigned pixel, owned;
} capture_path;
static unsigned path_copies, snapshot_releases, bitmap_contexts;
static capture_path *active_path;
static mock_str str_nonzero = {{.class_name = "NSString", .cls = &cls_string_tag}, "non-zero"};
static void *g_path(void *o, void *s) {
    (void)s;
    return ((mock_layer *)o)->path;
}
static void *g_fill_color(void *o, void *s) {
    (void)s;
    return ((mock_layer *)o)->fill_color;
}
static void *g_multiply(void *o, void *s) {
    (void)s;
    return ((mock_layer *)o)->multiply;
}
static void *g_rule(void *o, void *s) {
    (void)o;
    (void)s;
    return &str_nonzero;
}
static void *g_tiles(void *o, void *s) {
    (void)s;
    return &((mock_layer *)o)->tiles;
}
static unsigned char g_tiling(void *o, void *s) {
    (void)s;
    return ((mock_layer *)o)->text_tiling;
}
static unsigned char cap_path_empty(void *p) {
    (void)p;
    return 0;
}
static unsigned char cap_path_rect(void *p, ca_rect *r) {
    (void)p;
    (void)r;
    return 0;
}
static ca_rect cap_path_bounds(void *p) {
    (void)p;
    return (ca_rect){0, 0, 2, 2};
}
static size_t cap_elements(void *p) {
    (void)p;
    return 4;
}
static capture_path snapshots[40];
static void *cap_path_copy(void *p) {
    ++path_copies;
    for (unsigned i = 0; i < 40; ++i) {
        if (!snapshots[i].owned) {
            snapshots[i] = (capture_path){((capture_path *)p)->pixel, 1};
            return &snapshots[i];
        }
    }
    assert(0);
    return NULL;
}
static unsigned char cap_equal(void *a, void *b) {
    return ((capture_path *)a)->pixel == ((capture_path *)b)->pixel;
}
static void *cap_retain(void *p) {
    for (unsigned i = 0; i < 40; ++i) {
        if (p == &snapshots[i]) {
            assert(snapshots[i].owned);
            ++snapshots[i].owned;
        }
    }
    return t_retain(p);
}
static void cap_release(void *p) {
    for (unsigned i = 0; i < 40; ++i) {
        if (p == &snapshots[i]) {
            assert(snapshots[i].owned);
            if (!--snapshots[i].owned)
                ++snapshot_releases;
        }
    }
    t_release(p);
}
static void *cap_bitmap(void *data, size_t w, size_t h, size_t bpc, size_t row, void *cs, uint32_t fmt) {
    assert(w && h && bpc == 8 && row == w * 4 && cs == ca.rgb && fmt == 0x2002);
    ++bitmap_contexts;
    capture_pixels = data;
    return data;
}
static void cap_clear(void *ctx, ca_rect r) {
    memset(ctx, 0, (size_t)r.w * (size_t)r.h * 4);
}
static void cap_draw_image(void *ctx, ca_rect r, void *p) {
    (void)r;
    ((uint8_t *)ctx)[0] = ((capture_source *)p)->pixel;
    ((uint8_t *)ctx)[3] = 255;
}
static void cap_add_path(void *ctx, void *p) {
    (void)ctx;
    active_path = p == &path_tag ? NULL : p;
}
static void cap_draw_path(void *ctx, int mode) {
    (void)mode;
    ((uint8_t *)ctx)[0] = active_path ? active_path->pixel : 255;
    ((uint8_t *)ctx)[3] = 255;
}
static void cap_fill(void *ctx, ca_rect box) {
    (void)box;
    ((uint8_t *)ctx)[3] = 255;
}
static void *g_image(void *p, void *s) {
    (void)s;
    return ((capture_source *)p)->image;
}
static void *g_tint(void *p, void *s) {
    (void)s;
    return ((capture_source *)p)->tint;
}
static void *cap_copy_image(void *p) {
    return t_retain(g_image(p, NULL));
}
static void *cap_copy_tint(void *p) {
    return t_retain(g_tint(p, NULL));
}
static size_t cap_type(void *p) {
    return ((capture_source *)p)->type;
}
static unsigned char cap_mask(void *p) {
    return ((capture_source *)p)->mask;
}
static size_t cap_two(void *p) {
    (void)p;
    return 2;
}
static uint32_t cap_format(void *p) {
    (void)p;
    return 0x42475241u;
}
static uint32_t cap_compression(void *p, size_t i) {
    (void)p;
    (void)i;
    return 0;
}
static size_t cap_planes(void *p) {
    (void)p;
    return 1;
}
static size_t cap_zero(void *p, size_t i) {
    (void)p;
    (void)i;
    return 0;
}
static size_t cap_dim(void *p, size_t i) {
    (void)i;
    return cap_two(p);
}
static size_t cap_bpe(void *p, size_t i) {
    (void)p;
    (void)i;
    return 4;
}
static size_t cap_pitch(void *p, size_t i) {
    (void)p;
    (void)i;
    return 8;
}
static size_t cap_size(void *p) {
    (void)p;
    return 16;
}
static void *cap_plane(void *p, size_t i) {
    (void)i;
    return ((capture_source *)p)->plane;
}
static int cap_lock(void *p, uint32_t flags, uint32_t *seed) {
    assert(flags == 1);
    *seed = ((capture_source *)p)->seed;
    return 0;
}
static int cap_unlock(void *p, uint32_t flags, uint32_t *seed) {
    (void)p;
    assert(flags == 1 && !seed);
    return 0;
}

static void capture_fixture(void) {
    reset_session();
    last_error = NULL;
    retry_at = 0;
    init_env();
    canvas = 96;
    ca.cg_tid = CAP_IMAGE;
    ca.back_tid = CAP_STORE;
    ca.surface_tid = CAP_SURFACE;
    ca.ca_surface_tid = 4;
    ca.type_id = cap_type;
    ca.back_image = cap_copy_image;
    ca.back_tint = cap_copy_tint;
    ca.iw = ca.ih = cap_two;
    ca.is_mask = cap_mask;
    ca.lock = cap_lock;
    ca.unlock = cap_unlock;
    ca.format = cap_format;
    ca.compression = cap_compression;
    ca.planes = cap_planes;
    ca.sw = ca.sh = cap_dim;
    ca.bpe = cap_bpe;
    ca.stride = cap_pitch;
    ca.alloc_size = cap_size;
    ca.offset = cap_zero;
    ca.plane = cap_plane;
    ca.retain = cap_retain;
    ca.release = cap_release;
    ca.copy_path = cap_path_copy;
    cache.paths_equal = cap_equal;
    ca.path_empty = cap_path_empty;
    ca.path_rect = cap_path_rect;
    ca.path_elements = cap_elements;
    ca.path_bounds = cap_path_bounds;
    ca.bitmap = cap_bitmap;
    ca.clear = cap_clear;
    ca.draw_image = cap_draw_image;
    ca.clip_mask = cap_draw_image;
    ca.fill = cap_fill;
    ca.add_path = cap_add_path;
    ca.draw_path = cap_draw_path;
    sel.image = g_image;
    sel.tint = g_tint;
    sel.path = g_path;
    sel.fillRule = g_rule;
    sel.fillColor = g_fill_color;
    sel.strokeColor = g_null;
    sel.mult = g_multiply;
    sel.textTiles = g_tiles;
    sel.usesTiles = g_tiling;
    sel.drawSelf = &sel.drawSelf;
    logged_shape = logged_label = logged_multiply = 1;
    upload_ops = release_ops = scene_ops = scanout_configs = bitmap_contexts = displays = 0;
}

static void test_static_capture(void) {
    capture_fixture();
    capture_source image = {.type = CAP_IMAGE, .pixel = 11}, replacement = {.type = CAP_IMAGE, .pixel = 99};
    capture_source mask = {.type = CAP_IMAGE, .mask = 1, .pixel = 212};
    capture_source store = {.type = CAP_STORE, .image = &image};
    capture_source tinted = {.base.cls = &cls_tinted_tag, .image = &mask, .tint = &col_sheet};
    capture_source surface = {.type = CAP_SURFACE, .plane = {13, 0, 0, 255}};
    mock_layer root = make_layer(0, 0, 96, 96), leaves[23];
    capture_path paths[17];
    for (unsigned i = 0; i < 23; ++i) {
        leaves[i] = make_layer(4 * i, 0, 3, 3);
        root.subs.items[root.subs.count++] = &leaves[i];
        if (i < 17) {
            paths[i] = (capture_path){i + 1, 0};
            leaves[i].base.cls = ca.shape_layer;
            leaves[i].path = &paths[i];
            leaves[i].fill_color = &col_white;
        }
    }
    leaves[17].contents = &store;
    leaves[18].contents = &tinted;
    leaves[19].contents = &mask;
    leaves[19].multiply = &col_white;
    leaves[19].base.class_name = cg_drawing_layer;
    leaves[20].contents = &surface;
    for (unsigned i = 21; i <= 22; ++i) {
        leaves[i].corner_curve = &str_continuous;
        leaves[i].radius = 1.5;
        leaves[i].bg = &col_white;
        leaves[i].border = .5;
        leaves[i].border_color = &col_sheet;
    }
    void *roots[] = {&root};
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) == 1);
    assert(path_copies == 17 && uploads == 23 && hits == 2 && upload_ops == 23 && scene_ops == 1);
    assert(scene.draws[scene.header.count - 4].texture == scene.draws[scene.header.count - 2].texture);
    assert(scene.draws[scene.header.count - 3].texture == scene.draws[scene.header.count - 1].texture);
    unsigned contexts = bitmap_contexts;
    for (unsigned i = 0; i < 120; ++i) {
        assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) == 0);
        assert(uploads == 0 && hits == 25 && path_copies == 17 && bitmap_contexts == contexts && !displays);
        assert(scene_ops == 1 && upload_ops == 23 && release_ops == 0 && !last_error && connected);
    }
    paths[4].pixel = 143; /* same path address, bounds and element count, different curve */
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 1 && upload_pixel == 143);
    assert(path_copies == 18 && snapshot_releases == 0 && release_ops == 0);
    store.image = &replacement;
    leaves[17].dirty = 1;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 1 && upload_pixel == 99 &&
           displays == 1);
    ++surface.seed;
    surface.plane[0] = 79;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 1 && upload_pixel == 79);
    tinted.image = &image;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 1 && upload_pixel == 11);
    leaves[20].frame.x += 1;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 0);
    leaves[22].radius = 1;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 2 && scene_ops == 7);
    assert(!ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && !uploads && scene_ops == 7);
    /* A peer that accepted only part of the sweep cannot own the next scene.
     * Retire the entire old session and upload even its surviving handles again. */
    root.subs.count = 3;
    cache.epoch += CA_LRU_MAX_IDLE_FRAMES;
    fail_release_at = 2;
    assert(!ca_layer_capture(NULL, roots, 1, canvas, canvas, 1));
    assert(equal(last_error, "helper-release") && !connected && scene_ops == 7 && !resident_textures);
    test_now_ns = retry_at;
    fail_release_at = 0;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 3 && scene_ops == 8);
    reset_session();
    assert(snapshot_releases == path_copies);
    puts("static capture: 17 vector paths + store, tint, drawing mask, surface, sibling pills/borders; 120 "
         "ticks: 0 rasters/uploads/releases/submits; mutations visible on first tick");
}

static void test_source_atop_leaf(void) {
    capture_fixture();
    validate_only = 1;
    mock_str atop = {{.class_name = "NSString", .cls = &cls_string_tag}, "sourceAtop"};
    capture_source image = {.type = CAP_IMAGE, .pixel = 123};
    mock_layer parent = make_layer(0, 0, 96, 96), under = make_layer(0, 0, 40, 40);
    mock_layer leaf = make_layer(0, 0, 40, 40);
    leaf.base.class_name = cg_drawing_layer;
    leaf.contents = &image;
    leaf.opacity = 0.112f;
    leaf.composite = &atop;
    parent.subs.items[0] = &under;
    parent.subs.items[1] = &leaf;
    parent.subs.count = 2;

    under.bg = &col_white;
    assert(!build(&parent, 96, 96, 1) && scene.opaque_atop == 1 && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].opacity == leaf.opacity);
    IWLayerDraw equivalent = scene.draws[1];
    leaf.composite = NULL;
    assert(!build(&parent, 96, 96, 1) && !memcmp(&scene.draws[1], &equivalent, sizeof(equivalent)));
    leaf.composite = &atop;

    under.bg = &col_dim; /* Previous accepted frame and layer.opaque are not proof. */
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha") && !scene.header.count);
    under.bg = NULL;
    under.contents = &image; /* Its pixels might be opaque, but geometry cannot prove it. */
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha"));
    under.contents = NULL;
    under.bg = &col_white;
    mock_layer clipped = make_layer(0, 0, 20, 40);
    clipped.clips = 1;
    clipped.subs.items[0] = &under;
    clipped.subs.count = 1;
    parent.subs.items[0] = &clipped;
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha"));
    parent.subs.items[0] = &under;
    under.frame.x = 0.75;
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha"));
    under.frame.x = 0;
    under.radius = 5;
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha"));
    under.radius = 0;
    under.z = 1; /* A solid painted later doesn't cover this destination yet. */
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha"));
    under.z = 0;
    leaf.mask = &under;
    assert(!strcmp(build(&parent, 96, 96, 1), "layer-mask"));
    leaf.mask = NULL;
    leaf.bg = &col_white;
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-leaf"));
    leaf.bg = NULL;
    mock_layer group = make_layer(0, 0, 40, 40);
    group.subs.items[0] = &leaf;
    group.subs.count = 1;
    parent.subs.items[1] = &group;
    assert(!strcmp(build(&parent, 96, 96, 1), "source-atop-destination-alpha"));
    /* A covering solid from another window also cannot satisfy the proof. */
    void *roots[] = {&under, &leaf};
    assert(!strcmp(ca_scene_build(&scene, &test_reader, roots, 2, 96, 96, 1), "source-atop-destination-alpha"));
    assert(!scene.header.count);
    validate_only = 0;
    /* Exercise publication and subsequent failed proof with the normal capture entry point. */
    parent.subs.items[1] = &leaf;
    void *window[] = {&parent};
    assert(ca_layer_capture(NULL, window, 1, canvas, canvas, 1) && scene_ops == 1 && scene.opaque_atop == 1);
    under.opacity = 0.9f;
    assert(!ca_layer_capture(NULL, window, 1, canvas, canvas, 1) && scene_ops == 1);
    assert(!strcmp(last_error, "source-atop-destination-alpha"));
    reset_session();
    canvas = 0;
}

static void test_shadow_decline_detail(void) {
    capture_fixture();
    mock_layer layer = make_layer(0, 0, 40, 42);
    layer.shadow = 0.35f;
    layer.bg = &col_white;
    layer.clips = 1;
    sel.shadowColor = g_bg;
    sel.shadowRadius = g_border_offset;
    sel.shadowOffset = g_shadow_offset;
    sel.shadowPath = g_null;
    layer.border_offset = 3.0;
    assert(!strcmp(build(&layer, 96, 96, 1), "shadow") && !scene.header.count);
    shadow_detail(&layer);
    reset_session();
    canvas = 0;
}

static void test_text_entry_capture(void) {
    capture_fixture();
    mock_layer field = make_layer(0, 0, 24, 12), caret = make_layer(2, 2, 1, 7), pose = caret;
    field.bg = &col_sheet;
    caret.bg = &col_white;
    field.subs.items[field.subs.count++] = &caret;
    mock_str path = {{.class_name = "NSString", .cls = &cls_string_tag}, "opacity"};
    anim_spring = (mock_anim){{.class_name = "CAKeyframeAnimation", .cls = &cls_prop_anim_tag}, &path};
    caret.anims = (mock_array){.items = {&anim_spring}, .count = 1};
    caret.presentation = &pose;
    void *roots[] = {&field};
    for (unsigned i = 0; i < 10; ++i) {
        test_now_ns += 600000000;
        pose.opacity = (i & 1) ? 0 : .75f;
        assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1));
        assert(connected && !last_error && scene.header.count == ((i & 1) ? 1u : 2u));
        if (!(i & 1))
            assert(scene.draws[1].opacity == .75f);
    }
    path.utf8 = "backgroundColor";
    anim_spring.base.class_name = "CABasicAnimation";
    pose.bg = &col_dim;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && scene.draws[1].rgba[3] == (float).12);
    caret.presentation = NULL; /* no render-server presentation object */
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && scene.draws[1].rgba[3] == 1);
    caret.presentation = &pose;
    path.utf8 = "position";
    anim_spring.base.class_name = "CASpringAnimation";
    pose.frame.x = 5;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && scene.draws[1].dst[0] == 5);
    path.utf8 = "bounds";
    pose.frame.w = pose.bounds.w = 3;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && scene.draws[1].dst[2] == 3);
    path.utf8 = "transform";
    pose.transform.cell[1] = .5; /* unrepresentable sample: model geometry */
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && scene.draws[1].dst[0] == 2);
    assert(!uploads && !hold_until_ns && !last_error && scanout_configs == 1);

    /* A parent fade over overlapping children cannot be expressed as a
     * per-primitive multiplier: it becomes a full-coverage clip group whose
     * END mixes the painted children with the saved destination at .3. */
    caret.anims.count = 0;
    path.utf8 = "opacity";
    field.anims = (mock_array){.items = {&anim_spring}, .count = 1};
    field.presentation = &pose;
    pose.opacity = .3f;
    field.frame.x = 1;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1));
    assert(scene.draws[0].kind == IW_SCENE_BEGIN_CLIP && scene.draws[0].opacity == .3f && connected && !last_error);
    assert(scene.draws[1].opacity == 1 && scene.draws[2].opacity == 1 &&
           scene.draws[scene.header.count - 1].kind == IW_SCENE_END_CLIP);

    mock_layer tile = make_layer(0, 0, 24, 12);
    capture_source empty_store = {.base.class_name = "CABackingStore", .type = CAP_STORE};
    tile.base = (mock_obj){"_UITextTiledLayer", ca.text_tiler};
    tile.text_tiling = 1;
    tile.contents = &empty_store;
    tile.text_pixel = 53;
    roots[0] = &tile;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 1 && upload_pixel == 53);
    assert(!ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && !uploads && !last_error && connected);
    tile.text_pixel = 91;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && uploads == 1 && upload_pixel == 91);
    tile.tiles.items[tile.tiles.count++] = &caret;
    assert(!ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && equal(last_error, "backing-image"));
    retry_at = 0;
    last_error = NULL;
    canvas = 0;
    puts("text entry: blink over 6 seconds, background/geometry animation, missing presentation and enabled "
         "empty tiler passed");
}

static void test_accept_receipts(void) {
    capture_fixture();
    mock_layer l = make_layer(0, 0, 10, 10);
    l.bg = &col_white;
    void *roots[] = {&l};
    int channel[2];
    assert(!pipe(channel));
    int saved = dup(2);
    assert(saved >= 0 && dup2(channel[1], 2) == 2);
    close(channel[1]);
    test_trace = NULL;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1)); /* first */
    ++l.frame.x;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1)); /* quiet */
    test_trace = "0";
    ++l.frame.x;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1)); /* quiet */
    test_trace = "1";
    ++l.frame.x;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1)); /* traced */
    test_trace = "0";
    scene.failed_layer = NULL;
    assert(!decline("presentation-animation") && connected);
    test_now_ns += 100000000;
    assert(!ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && !last_error); /* same retained scene */
    ++l.frame.x;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1)); /* recovery */
    test_output = "readback";
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1)); /* mode change */
    test_output = NULL;
    assert(ca_layer_capture(NULL, roots, 1, canvas, canvas, 1) && scanout_configs == 2);
    assert(dup2(saved, 2) == 2);
    close(saved);
    char log[4096] = {0};
    ssize_t n = read(channel[0], log, sizeof(log) - 1);
    assert(n > 0 && n < (ssize_t)sizeof(log) - 1);
    close(channel[0]);
    unsigned receipts = 0;
    for (char *at = log; (at = strstr(at, "[ca-layers] accepted")); ++at)
        ++receipts;
    assert(receipts == 5 && scene_ops == 7);
    reset_session();
    test_trace = NULL;
    canvas = 0;
    puts("accept receipts: first, trace=1, decline recovery and output changes logged; ordinary submissions "
         "quiet");
}

/* Overcast 64 continuous-corner thumbnail cards: caps offscreen BEGIN_CLIP
 * render-pass splits at 4 and downgrades remaining 60 cards to inline
 * fragment-shader rounded-rect clips with 0 extra coverage textures. */
static void test_overcast_continuous_clip_cap(void) {
    reset_session();
    static int cls_img_tag;
    mock_layer win = make_layer(0, 0, 390, 844);
    mock_layer rows[4];
    mock_layer cards[64];
    mock_image thumbs[64];
    for (unsigned r = 0; r < 4; ++r) {
        rows[r] = make_layer(0, r * 200.0, 390, 200);
        win.subs.items[r] = &rows[r];
    }
    win.subs.count = 4;
    for (unsigned i = 0; i < 64; ++i) {
        unsigned r = i / 16, c = i % 16;
        thumbs[i] = (mock_image){{.class_name = "CGImage"}, 20, 20};
        cards[i] = make_layer((c % 8) * 44.0 + 4.0, (c / 8) * 80.0 + 4.0, 40, 40);
        cards[i].base = (mock_obj){.class_name = "SwiftUI.ImageLayer", .cls = &cls_img_tag};
        cards[i].contents = &thumbs[i];
        cards[i].corner_curve = &str_continuous;
        cards[i].radius = 8.0;
        cards[i].clips = 1;
        rows[r].subs.items[c] = &cards[i];
        rows[r].subs.count = c + 1;
    }
    continuous_path_calls = 0;
    assert(!build(&win, 780, 1688, 2.0));
    unsigned begin_clips = 0, inline_rounded = 0;
    for (unsigned i = 0; i < scene.header.count; ++i) {
        if (scene.draws[i].kind == IW_SCENE_BEGIN_CLIP)
            ++begin_clips;
        else if (scene.draws[i].kind == IW_SCENE_TEXTURE && scene.draws[i].corner == 16.0f)
            ++inline_rounded;
    }
    assert(scene.path_clips == 4 && begin_clips == 4 && continuous_path_calls == 1);
    assert(inline_rounded == 60);
    reset_session();
    puts("wave16: Overcast 64 continuous-corner cards capped at 4 pathClips + 60 inline rounded clips passed");
}

int main(void) {
    init_env();
    test_yattee_browsing_hierarchy();
    test_all_sixteen_masks();
    test_edge_cases_and_rejections();
    test_nested_rounded_clips();
    test_alert_clip();
    test_overcast_continuous_clip_cap();
    test_border();
    test_animation_detail();
    test_per_frame_caches();
    test_static_capture();
    test_source_atop_leaf();
    test_shadow_decline_detail();
    test_text_entry_capture();
    test_accept_receipts();
    scene.failed_layer = NULL;
    /* GPU-only scanout mode (IOSWINE_SNAPSHOT=0 / unset): transient scene
     * declines keep the helper connection & resident caches alive even past
     * 500 ms; actual helper/control/table errors still tear down immediately. */
    test_snapshot = "0";
    connected = 1;
    last = (IWLayerScene){.width = 360, .height = 800, .output = IW_SCENE_SCANOUT};
    unsigned before_hold = accepted;
    assert(decline("presentation-animation") == 0 && connected);
    assert(last.width == 360 && accepted == before_hold && hold_until_ns > test_now_ns);
    test_now_ns = hold_until_ns + 5000000000LL;
    assert(decline("presentation-animation") == 0 && connected && last.width == 360);
    assert(decline("no-complete-visible-windows") == 0 && connected && last.width == 360);
    assert(decline("helper-scene") == 0 && !connected && !last.width && !hold_until_ns);
    connected = 1;
    last = (IWLayerScene){.width = 360, .height = 800, .output = IW_SCENE_SCANOUT};
    assert(decline("helper-release") == 0 && !connected && !last.width);
    /* With CPU snapshot fallback active (IOSWINE_SNAPSHOT=1): animation holds
     * for 500 ms then resets, and non-animation declines reset immediately. */
    test_snapshot = "1";
    connected = 1;
    last = (IWLayerScene){.width = 360, .height = 800, .output = IW_SCENE_SCANOUT};
    assert(decline("presentation-animation") == 0 && connected && hold_until_ns > test_now_ns);
    test_now_ns = hold_until_ns;
    assert(decline("presentation-animation") == 0 && !connected && !last.width && !hold_until_ns);
    connected = 1;
    last = (IWLayerScene){.width = 360, .height = 800, .output = IW_SCENE_SCANOUT};
    assert(decline("no-complete-visible-windows") == 0 && !connected && !last.width);
    test_snapshot = NULL;
    ca_layer_capture_shutdown();
    assert(!logged_corner_radii);
    puts("corner radii: 23G90 CACornerRadii, all 16 masks, SDF coverage, nested clips, borders, caches and edge cases passed");
    return 0;
}
