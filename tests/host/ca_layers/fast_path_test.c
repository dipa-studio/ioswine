/* SPDX-License-Identifier: MIT
 * Host unit test for 60 fps hot-path optimizations in ca_layer_capture.c:
 *   1. Direct-mapped 64-entry Class -> bitmask cache (hit/miss/collision/shutdown).
 *   2. Animation class cache (hit/miss/shutdown).
 *   3. Zero redundant ObjC sends on steady-state frames:
 *      - allowsGroupOpacity skipped when opacity == 1.0f
 *      - filters fetched once per unclipped container (reused in read_paint)
 *      - CGImage/CABackingStore contents skip isKindOfClass:(CATintedImage)
 *      - cached CGColorRef skips CFGetTypeID
 *      - kCAGravityResize / kCACornerCurveCircular skip UTF8String
 *      - SwiftUI.ImageLayer / CGDrawingLayer / CAShapeLayer skip class_name + isKindOfClass:
 */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum {
    C_BASE = 0,
    C_WINDOW,
    C_SHAPE,
    C_COLOR_SHAPE,
    C_IMAGE_LAYER,
    C_DRAWING_LAYER,
    C_BACKDROP,
    C_LABEL,
    C_VIEW,
    C_STRING,
    C_PROP_ANIM,
    C_GROUP_ANIM,
    C_TINTED,
    C_IMAGE,
    C_COLOR,
    C_COUNT
};
static int cls_tags[C_COUNT];

typedef struct mock_obj {
    void *cls;
    const char *cname;
    const char *utf8;
    size_t tid;
    unsigned refs;
    /* layer fields */
    ca_rect bounds, frame, crect, ccenter;
    ca_transform xform, sub_xform;
    ca_affine cxform;
    float opacity, shadow;
    double radius, scale, border, z;
    size_t masked_corners;
    unsigned char hidden, clips, group, flipped, uses_radii, needs_display;
    struct mock_obj *bg, *contents, *mult, *swizzle, *composite, *filters, *bg_filters, *mask, *delegate;
    struct mock_obj *corner_curve, *gravity_str, *anims, *presentation;
    struct mock_obj *kids[8];
    size_t kid_count;
    /* color */
    double rgba[4];
    /* image */
    size_t iw, ih;
    unsigned char is_mask;
    /* anim */
    struct mock_obj *key_path;
} mock_obj;

static unsigned cnt_is_kind, cnt_class_name, cnt_group, cnt_filters, cnt_type_id, cnt_utf8;
static mock_obj rgb_space;
static mock_obj str_resize = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "resize"};
static mock_obj str_circular = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "circular"};
static mock_obj str_opacity = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "opacity"};
static mock_obj str_key0 = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "k0"};
static mock_obj col_red = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {1, 0, 0, 1}};
static mock_obj img_rgba = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 4, .ih = 4, .is_mask = 0};
static mock_obj img_mask = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 4, .ih = 4, .is_mask = 1};
static mock_obj del_view = {.cls = &cls_tags[C_VIEW], .cname = "UIView"};

static const char *t_class_name(void *o) {
    ++cnt_class_name;
    return o ? ((mock_obj *)o)->cname : "nil";
}
static size_t t_type_id(void *o) {
    ++cnt_type_id;
    return o ? ((mock_obj *)o)->tid : 0;
}
static void *t_retain(void *o) {
    if (o)
        ++((mock_obj *)o)->refs;
    return o;
}
static void t_release(void *o) {
    if (o)
        --((mock_obj *)o)->refs;
}
static size_t t_cg_tid(void) { return 10; }
static size_t t_back_tid(void) { return 11; }
static size_t t_surf_tid(void) { return 12; }
static size_t t_casurf_tid(void) { return 13; }
static size_t t_color_tid(void) { return 90; }
static size_t t_iw(void *o) { return ((mock_obj *)o)->iw; }
static size_t t_ih(void *o) { return ((mock_obj *)o)->ih; }
static unsigned char t_is_mask(void *o) { return ((mock_obj *)o)->is_mask; }
static void *t_color_space(void *o) { (void)o; return &rgb_space; }
static size_t t_components(void *o) { (void)o; return 4; }
static const double *t_values(void *o) { return ((mock_obj *)o)->rgba; }
static void *t_bitmap(void *p, size_t w, size_t h, size_t bpc, size_t stride, void *cs, uint32_t fmt) {
    (void)w; (void)h; (void)bpc; (void)stride; (void)cs; (void)fmt;
    return p;
}
static void t_ctx_release(void *ctx) { (void)ctx; }
static void t_clear(void *ctx, ca_rect r) { (void)ctx; (void)r; }
static void t_draw_image(void *ctx, ca_rect r, void *img) { (void)ctx; (void)r; (void)img; }
static void t_clip_mask(void *ctx, ca_rect r, void *img) { (void)ctx; (void)r; (void)img; }
static void t_fill_color(void *ctx, double r, double g, double b, double a) {
    (void)ctx; (void)r; (void)g; (void)b; (void)a;
}
static void t_fill(void *ctx, ca_rect r) { (void)ctx; (void)r; }

static unsigned char g_hidden(void *o, void *s) { (void)s; return ((mock_obj *)o)->hidden; }
static void *g_cls(void *o, void *s) { (void)s; return ((mock_obj *)o)->cls; }
static void *g_anims(void *o, void *s) { (void)s; return ((mock_obj *)o)->anims; }
static float g_opacity(void *o, void *s) { (void)s; return ((mock_obj *)o)->opacity; }
static ca_transform g_xform(void *o, void *s) { (void)s; return ((mock_obj *)o)->xform; }
static ca_transform g_sub_xform(void *o, void *s) { (void)s; return ((mock_obj *)o)->sub_xform; }
static ca_rect g_bounds(void *o, void *s) { (void)s; return ((mock_obj *)o)->bounds; }
static ca_rect g_frame(void *o, void *s) { (void)s; return ((mock_obj *)o)->frame; }
static unsigned char g_clips(void *o, void *s) { (void)s; return ((mock_obj *)o)->clips; }
static unsigned char g_flipped(void *o, void *s) { (void)s; return ((mock_obj *)o)->flipped; }
static void *g_subs(void *o, void *s) {
    (void)s;
    mock_obj *m = o;
    return m->kid_count ? m : NULL;
}
static size_t g_count(void *o, void *s) { (void)s; return o ? ((mock_obj *)o)->kid_count : 0; }
static unsigned char g_group(void *o, void *s) {
    (void)s;
    ++cnt_group;
    return ((mock_obj *)o)->group;
}
static void *g_null(void *o, void *s) { (void)o; (void)s; return NULL; }
static unsigned char g_uses_radii(void *o, void *s) { (void)s; return ((mock_obj *)o)->uses_radii; }
static double g_radius(void *o, void *s) { (void)s; return ((mock_obj *)o)->radius; }
static size_t g_corners(void *o, void *s) { (void)s; return ((mock_obj *)o)->masked_corners; }
static void *g_corner_curve(void *o, void *s) { (void)s; return ((mock_obj *)o)->corner_curve; }
static void *g_mask(void *o, void *s) { (void)s; return ((mock_obj *)o)->mask; }
static void *g_composite(void *o, void *s) { (void)s; return ((mock_obj *)o)->composite; }
static void *g_bg_filters(void *o, void *s) { (void)s; return ((mock_obj *)o)->bg_filters; }
static void *g_filters(void *o, void *s) {
    (void)s;
    ++cnt_filters;
    return ((mock_obj *)o)->filters;
}
static float g_shadow(void *o, void *s) { (void)s; return ((mock_obj *)o)->shadow; }
static double g_border(void *o, void *s) { (void)s; return ((mock_obj *)o)->border; }
static void *g_bg(void *o, void *s) { (void)s; return ((mock_obj *)o)->bg; }
static void *g_contents(void *o, void *s) { (void)s; return ((mock_obj *)o)->contents; }
static void *g_mult(void *o, void *s) { (void)s; return ((mock_obj *)o)->mult; }
static void *g_swizzle(void *o, void *s) { (void)s; return ((mock_obj *)o)->swizzle; }
static ca_rect g_crect(void *o, void *s) { (void)s; return ((mock_obj *)o)->crect; }
static ca_rect g_ccenter(void *o, void *s) { (void)s; return ((mock_obj *)o)->ccenter; }
static void *g_gravity(void *o, void *s) { (void)s; return ((mock_obj *)o)->gravity_str; }
static double g_scale(void *o, void *s) { (void)s; return ((mock_obj *)o)->scale; }
static ca_affine g_cxform(void *o, void *s) { (void)s; return ((mock_obj *)o)->cxform; }
static unsigned char g_needs_display(void *o, void *s) { (void)s; return ((mock_obj *)o)->needs_display; }
static void *g_delegate(void *o, void *s) { (void)s; return ((mock_obj *)o)->delegate; }
static double g_z(void *o, void *s) { (void)s; return ((mock_obj *)o)->z; }
static unsigned char g_special(void *o, void *s) { (void)o; (void)s; return 0; }
static const char *g_utf8(void *o, void *s) {
    (void)s;
    ++cnt_utf8;
    return o ? ((mock_obj *)o)->utf8 : NULL;
}
static void *g_key_path(void *o, void *s) { (void)s; return ((mock_obj *)o)->key_path; }
static void *g_presentation(void *o, void *s) { (void)s; return ((mock_obj *)o)->presentation; }

static void *msg_dispatch(void *obj, void *cmd, void *arg) {
    if (cmd == sel.at) {
        size_t idx = (size_t)arg;
        return ((mock_obj *)obj)->kids[idx];
    }
    if (cmd == sel.animForKey) {
        mock_obj *m = obj;
        return m->anims ? m->anims->kids[0] : NULL;
    }
    if (cmd == sel.isKind) {
        ++cnt_is_kind;
        mock_obj *m = obj;
        if (!m)
            return (void *)0;
        if (m->cls == arg)
            return (void *)1;
        if (arg == &cls_tags[C_SHAPE] && m->cls == &cls_tags[C_COLOR_SHAPE])
            return (void *)1;
        return (void *)0;
    }
    return NULL;
}

static uint32_t next_tex = 100;
int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *handle) {
    (void)w; (void)h; (void)pixels;
    *handle = ++next_tex;
    return 1;
}
int ca_layer_release(uint32_t handle) { (void)handle; return 1; }
int ca_layer_release_many(const uint32_t *handles, size_t count) { (void)handles; (void)count; return 1; }
int ca_layer_register_matrix(const float coeff[20], uint32_t *handle) { (void)coeff; *handle = 1; return 1; }
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle) { (void)mat; *handle = 1; return 1; }
int ca_layer_connect(const char *path) { (void)path; return 1; }
void ca_layer_disconnect(void) {}
int ca_layer_configure_scanout(uint32_t w, uint32_t h) { (void)w; (void)h; return 1; }
int ca_layer_presenter_busy(int64_t now_ns) { (void)now_ns; return 0; }
int ca_layer_submit(const void *s, size_t b, void *r, size_t rb) {
    (void)b;
    if (((const IWLayerScene *)s)->output == IW_SCENE_SCANOUT) {
        assert(rb == sizeof(uint32_t));
        *(uint32_t *)r = 0;
    }
    return 1;
}
void present_shutdown(void) {}
int present_connected(void) { return 1; }
int present_init_timeout(uint32_t w, uint32_t h, int f) { (void)w; (void)h; (void)f; return 0; }
uint32_t present_stride(void) { return 400; }
uint32_t present_height(void) { return 100; }
int present_pump(void) { return 0; }
uint64_t present_info_revision(void) { return 0; }
int present_get_visibility(isws_visibility_t *v) { (void)v; return 0; }
int64_t present_now_ns(void) { return 1; }
const char *lsk_getenv(const char *n) { (void)n; return NULL; }

static mock_obj make_layer(void *cls, const char *cname, double x, double y, double w, double h) {
    mock_obj l = {0};
    l.cls = cls;
    l.cname = cname;
    l.bounds = (ca_rect){0, 0, w, h};
    l.frame = (ca_rect){x, y, w, h};
    l.crect = (ca_rect){0, 0, 1, 1};
    l.ccenter = (ca_rect){0, 0, 1, 1};
    l.xform.cell[0] = l.xform.cell[5] = l.xform.cell[10] = l.xform.cell[15] = 1.0;
    l.sub_xform.cell[0] = l.sub_xform.cell[5] = l.sub_xform.cell[10] = l.sub_xform.cell[15] = 1.0;
    l.cxform = (ca_affine){1, 0, 0, 1, 0, 0};
    l.opacity = 1.0f;
    l.scale = 1.0;
    l.masked_corners = 15u;
    l.corner_curve = &str_circular;
    l.gravity_str = &str_resize;
    l.delegate = &del_view;
    return l;
}

static void init_runtime(void) {
    ca = (typeof(ca)){0};
    sel = (typeof(sel)){0};
    ca.msg = (void *)msg_dispatch;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_tid;
    ca.back_type = t_back_tid;
    ca.surface_type = t_surf_tid;
    ca.ca_surface_type = t_casurf_tid;
    ca.cg_color_type = t_color_tid;
    ca.cg_tid = 10;
    ca.back_tid = 11;
    ca.surface_tid = 12;
    ca.ca_surface_tid = 13;
    ca.cg_color_tid = 90;
    ca.iw = t_iw;
    ca.ih = t_ih;
    ca.is_mask = t_is_mask;
    ca.rgb = &rgb_space;
    ca.color_space = t_color_space;
    ca.components = t_components;
    ca.values = t_values;
    ca.bitmap = t_bitmap;
    ca.ctx_release = t_ctx_release;
    ca.clear = t_clear;
    ca.draw_image = t_draw_image;
    ca.clip_mask = t_clip_mask;
    ca.fill_color = t_fill_color;
    ca.fill = t_fill;
    ca.base_layer = &cls_tags[C_BASE];
    ca.window_layer = &cls_tags[C_WINDOW];
    ca.shape_layer = &cls_tags[C_SHAPE];
    ca.backdrop = &cls_tags[C_BACKDROP];
    ca.label = &cls_tags[C_LABEL];
    ca.tinted = &cls_tags[C_TINTED];
    ca.string_class = &cls_tags[C_STRING];
    ca.property_animation = &cls_tags[C_PROP_ANIM];
    ca.animation_group = &cls_tags[C_GROUP_ANIM];
    ca.gravity_resize = &str_resize;
    ca.curve_circular = &str_circular;
    ca.ready = 1;

    sel.hidden = (void *)g_hidden;
    sel.cls = (void *)g_cls;
    sel.animations = (void *)g_anims;
    sel.opacity = (void *)g_opacity;
    sel.transform = (void *)g_xform;
    sel.subTransform = (void *)g_sub_xform;
    sel.bounds = (void *)g_bounds;
    sel.frame = (void *)g_frame;
    sel.clips = (void *)g_clips;
    sel.flipped = (void *)g_flipped;
    sel.subs = (void *)g_subs;
    sel.count = (void *)g_count;
    sel.group = (void *)g_group;
    sel.cornerContents = (void *)g_null;
    sel.usesCornerRadii = (void *)g_uses_radii;
    sel.radius = (void *)g_radius;
    sel.corners = (void *)g_corners;
    sel.cornerCurve = (void *)g_corner_curve;
    sel.mask = (void *)g_mask;
    sel.composite = (void *)g_composite;
    sel.bgFilters = (void *)g_bg_filters;
    sel.filters = (void *)g_filters;
    sel.shadow = (void *)g_shadow;
    sel.border = (void *)g_border;
    sel.bg = (void *)g_bg;
    sel.contents = (void *)g_contents;
    sel.mult = (void *)g_mult;
    sel.swizzle = (void *)g_swizzle;
    sel.rect = (void *)g_crect;
    sel.center = (void *)g_ccenter;
    sel.gravity = (void *)g_gravity;
    sel.scale = (void *)g_scale;
    sel.contentsTransform = (void *)g_cxform;
    sel.needsDisplay = (void *)g_needs_display;
    sel.delegate = (void *)g_delegate;
    sel.z = (void *)g_z;
    sel.special = (void *)g_special;
    sel.utf8 = (void *)g_utf8;
    sel.keyPath = (void *)g_key_path;
    sel.presentation = (void *)g_presentation;
    sel.at = (void *)0x101;
    sel.isKind = (void *)0x102;
    sel.animForKey = (void *)0x103;
}

int main(void) {
    init_runtime();
    connected = 1;
    validate_only = 0;
    cache.epoch = 1;

    /* 1. Direct-mapped 64-entry class_cache hit/miss/collision/shutdown unit checks. */
    void *fake_classes[80];
    int dummy_tags[80];
    for (int i = 0; i < 80; ++i)
        fake_classes[i] = &dummy_tags[i];
    assert(lookup_class_flags(fake_classes[0]) == 0);
    store_class_flags(fake_classes[0], CA_CLS_COMPUTED | CA_CLS_BACKDROP);
    assert(lookup_class_flags(fake_classes[0]) == (CA_CLS_COMPUTED | CA_CLS_BACKDROP));
    assert(class_cache_count == 1);
    /* Re-storing same class updates flags without inflating class_cache_count. */
    store_class_flags(fake_classes[0], CA_CLS_COMPUTED | CA_CLS_TEXT);
    assert(lookup_class_flags(fake_classes[0]) == (CA_CLS_COMPUTED | CA_CLS_TEXT));
    assert(class_cache_count == 1);
    /* Inserting >64 distinct classes exercises direct-mapped replacement safely (no overflow). */
    for (int i = 0; i < 80; ++i)
        store_class_flags(fake_classes[i], CA_CLS_COMPUTED | (uint32_t)(i & 1 ? CA_CLS_TEXT : CA_CLS_BACKDROP));
    assert(class_cache_count <= CA_CLASS_CACHE_SIZE);
    /* Last inserted class is guaranteed resident. */
    assert(lookup_class_flags(fake_classes[79]) == (CA_CLS_COMPUTED | CA_CLS_TEXT));
    /* Shutdown clears all caches. */
    ca_layer_capture_shutdown();
    assert(class_cache_count == 0 && delegate_cache_count == 0);
    for (unsigned i = 0; i < CA_CLASS_CACHE_SIZE; ++i)
        assert(!class_cache[i].cls && !class_cache[i].flags);
    for (unsigned i = 0; i < CA_ANIM_CACHE_SIZE; ++i)
        assert(!anim_class_cache[i].cls && !anim_class_cache[i].kind);

    /* 2. Full 60 Hz frame walk: verify zero wasted ObjC sends on steady-state frame 2+. */
    init_runtime();
    connected = 1;
    validate_only = 0;
    cache.epoch = 10;

    mock_obj root = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 100, 100);
    mock_obj container = make_layer(&cls_tags[C_BASE], "CALayer", 0, 0, 100, 100);
    mock_obj solid_leaf = make_layer(&cls_tags[C_BASE], "CALayer", 0, 0, 40, 40);
    solid_leaf.bg = &col_red;
    solid_leaf.radius = 6.0; /* exercises kCACornerCurveCircular fast path */
    mock_obj img_leaf = make_layer(&cls_tags[C_BASE], "CALayer", 40, 0, 40, 40);
    img_leaf.contents = &img_rgba; /* exercises type_id before isKindOfClass:(CATintedImage) + kCAGravityResize */
    mock_obj swift_img = make_layer(&cls_tags[C_IMAGE_LAYER], swiftui_image_layer, 0, 40, 40, 40);
    swift_img.contents = &img_mask;
    swift_img.mult = &col_red; /* exercises CA_CLS_NAME_CACHED + CA_CLS_IMAGE_LAYER */

    /* Active opacity animation on an extra leaf to exercise anim_class_cache. */
    mock_obj anim_leaf = make_layer(&cls_tags[C_BASE], "CALayer", 40, 40, 20, 20);
    mock_obj anim_pose = anim_leaf;
    anim_pose.opacity = 0.5f;
    mock_obj anim_obj = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CABasicAnimation", .key_path = &str_opacity};
    mock_obj anim_keys = {.kid_count = 1, .kids = {&anim_obj}};
    anim_leaf.anims = &anim_keys;
    anim_leaf.presentation = &anim_pose;
    anim_leaf.bg = &col_red;
    (void)str_key0;

    container.kids[0] = &solid_leaf;
    container.kids[1] = &img_leaf;
    container.kids[2] = &swift_img;
    container.kids[3] = &anim_leaf;
    container.kid_count = 4;
    root.kids[0] = &container;
    root.kid_count = 1;

    ca_scene_reader reader = {
        .node = read_node,
        .child = child_at,
        .z_position = z_position,
        .paint = read_paint,
    };
    void *roots[1] = {&root};

    /* Frame 1: warms class_cache, color_cache, anim_class_cache, texture_cache. */
    cnt_is_kind = cnt_class_name = cnt_group = cnt_filters = cnt_type_id = cnt_utf8 = 0;
    const char *err = ca_scene_build(&scene, &reader, roots, 1, 100, 100, 1.0);
    assert(!err && scene.header.count == 4);
    assert(class_cache_count == 3); /* UIWindowLayer, CALayer, SwiftUI.ImageLayer */
    assert(cnt_is_kind > 0);

    /* Frame 2: steady-state 60 Hz frame! */
    cache.epoch = 11;
    cnt_is_kind = cnt_class_name = cnt_group = cnt_filters = cnt_type_id = cnt_utf8 = 0;
    err = ca_scene_build(&scene, &reader, roots, 1, 100, 100, 1.0);
    assert(!err && scene.header.count == 4);
    /* Zero isKindOfClass: across all 6 layers (including CGImage contents + active CABasicAnimation)! */
    assert(cnt_is_kind == 0);
    /* Zero object_getClassName across all 6 layers (including SwiftUI.ImageLayer untinted mask)! */
    assert(cnt_class_name == 0);
    /* allowsGroupOpacity called ONLY on anim_leaf (opacity=0.5), NOT on the 5 opacity=1.0 layers! */
    assert(cnt_group == 1);
    /* filters called ONCE per layer (6 layers total), NOT twice on unclipped containers root+container! */
    assert(cnt_filters == 6);
    /* CFGetTypeID called ONLY for the 2 CGImage contents (img_rgba, img_mask), NOT for cached col_red! */
    assert(cnt_type_id == 2);
    /* UTF8String called ONLY for the 1 animated keyPath ("opacity"), NOT for kCAGravityResize or kCACornerCurveCircular! */
    assert(cnt_utf8 == 1);

    /* Shutdown releases retained color_cache entries and clears all caches. */
    ca_layer_capture_shutdown();
    assert(col_red.refs == 0);
    assert(class_cache_count == 0 && delegate_cache_count == 0);
    puts("fast path: 64-entry direct-mapped class/anim caches, zero redundant ObjC sends & shutdown passed");
    return 0;
}
