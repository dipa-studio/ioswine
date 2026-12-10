/* SPDX-License-Identifier: MIT
 * Host regression for SwiftUI.ImageLayer: _SwiftUIProxyImage unwrapping,
 * kCALayerContentsSwizzleAAAA alpha-splat + cache isolation, SwiftUI.ImageLayer
 * tinted CG masks, and bounded contents-type diagnostics. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum {
    CLS_LAYER = 0,
    CLS_IMAGE,
    CLS_COLOR,
    CLS_STRING,
    CLS_PROXY,
    CLS_PROXY_SUB,
    CLS_UNKNOWN,
    CLS_COUNT
};
static int classes[CLS_COUNT];

typedef struct obj {
    unsigned cls, refs;
    const char *class_name_str;
    const char *cstr;
    int is_mask, reverse;
    uint8_t samples[4];
    double rgba[4];
} obj;

/* Mirrors 23G90 _SwiftUIProxyImage layout: isa at +0, weak _image at +8. */
typedef struct proxy_obj {
    void *isa;
    void *weak_image;
} proxy_obj;

static obj root_layer = {.cls = CLS_LAYER, .class_name_str = "UIWindowLayer"};
static obj img_layer = {.cls = CLS_LAYER, .class_name_str = "SwiftUI.ImageLayer"};
static obj rgba_img = {.cls = CLS_IMAGE};
static obj mask_img = {.cls = CLS_IMAGE, .is_mask = 1, .reverse = 1, .samples = {255, 128, 0, 64}};
static obj tint_col = {.cls = CLS_COLOR, .rgba = {.25, .5, .75, .5}};
static obj str_rgba = {.cls = CLS_STRING, .cstr = "RGBA"};
static obj str_aaaa = {.cls = CLS_STRING, .cstr = "AAAA"};
static obj str_bgra = {.cls = CLS_STRING, .cstr = "BGRA"};
static obj unknown_obj = {.cls = CLS_UNKNOWN, .class_name_str = "MockMysteryContents"};
static obj cf_desc_str = {.cls = CLS_STRING, .cstr = "MockCFType\nDropped"};
static proxy_obj proxy = {.isa = &classes[CLS_PROXY], .weak_image = &rgba_img};
static proxy_obj proxy_sub = {.isa = &classes[CLS_PROXY_SUB], .weak_image = &rgba_img};

static void *leaf_contents;
static obj *leaf_mult;
static obj *leaf_swizzle;
static ca_node root_node = {.frame = {0, 0, 40, 50}, .bounds = {0, 0, 40, 50}, .sx = 1, .sy = 1,
                            .opacity = 1, .count = 1};
static ca_node leaf_node = {.frame = {4, 6, 2, 2}, .bounds = {0, 0, 2, 2}, .sx = 1, .sy = 1, .opacity = 1};

/* Non-white RGB with distinct alpha values so RGBA vs AAAA is unmistakable. */
static const uint8_t src_bgra[16] = {
    0, 0, 0, 255,
    0, 0, 0, 128,
    50, 100, 150, 0,
    10, 20, 30, 64,
};
static uint8_t last_upload[16];
static unsigned next_handle, draw_calls, desc_calls, weak_loads;
static int mock_ivar_token;
static ptrdiff_t mock_ivar_off = (ptrdiff_t)offsetof(proxy_obj, weak_image);
static const char *mock_ivar_enc = "@";
static int allow_cf_desc = 1;

static void *t_retain(void *p) {
    assert(p);
    ++((obj *)p)->refs;
    return p;
}
static void t_release(void *p) {
    assert(p && ((obj *)p)->refs);
    --((obj *)p)->refs;
}
static void *t_get_class(const char *name) {
    if (!strcmp(name, "_SwiftUIProxyImage"))
        return &classes[CLS_PROXY];
    return NULL;
}
static const char *t_class_name(void *p) {
    if (p == &proxy)
        return "_SwiftUIProxyImage";
    if (p == &proxy_sub)
        return "_SwiftUIProxyImageSubclass";
    obj *o = p;
    return o->class_name_str ? o->class_name_str : "MockObj";
}
static size_t t_type_id(void *p) {
    if (p == &proxy)
        return CLS_PROXY;
    if (p == &proxy_sub)
        return CLS_PROXY_SUB;
    return ((obj *)p)->cls == CLS_UNKNOWN ? 77u : ((obj *)p)->cls;
}
static size_t t_cg_type(void) { return CLS_IMAGE; }
static size_t t_zero_type(void) { return 999u; }
static size_t t_dim(void *p) {
    assert(t_type_id(p) == CLS_IMAGE);
    return 2;
}
static unsigned char t_is_mask(void *p) { return (unsigned char)((obj *)p)->is_mask; }
static uint32_t t_alpha_info(void *p) { return ((obj *)p)->is_mask ? 0u : 2u; }
static size_t t_bpc(void *p) {
    (void)p;
    return 8;
}
static const double *t_decode(void *p) {
    static const double rev[] = {1, 0};
    return ((obj *)p)->reverse ? rev : NULL;
}
static void *t_get_ivar(void *cls, const char *name) {
    if (cls == &classes[CLS_PROXY] && !strcmp(name, "_image"))
        return &mock_ivar_token;
    return NULL;
}
static ptrdiff_t t_ivar_offset(void *ivar) {
    assert(ivar == &mock_ivar_token);
    return mock_ivar_off;
}
static const char *t_ivar_type(void *ivar) {
    assert(ivar == &mock_ivar_token);
    return mock_ivar_enc;
}
static void *t_load_weak(void **slot) {
    assert(slot == &proxy.weak_image);
    ++weak_loads;
    return *slot ? t_retain(*slot) : NULL;
}
static void *t_type_id_desc(size_t tid) {
    ++desc_calls;
    if (allow_cf_desc && tid == 77u)
        return t_retain(&cf_desc_str);
    return NULL;
}
static unsigned char t_cf_cstr(void *s, char *buf, ptrdiff_t cap, uint32_t enc) {
    assert(s == &cf_desc_str && enc == 0x08000100 && cap > 0);
    size_t n = strlen(cf_desc_str.cstr);
    if ((ptrdiff_t)n >= cap)
        return 0;
    memcpy(buf, cf_desc_str.cstr, n + 1);
    return 1;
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
    uint8_t *bytes;
    obj *clip;
    double rgba[4];
} cg_ctx;

static void *t_bitmap(void *bytes, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    assert(!cg_ctx.bytes && bytes && w == 2 && h == 2 && bpc == 8 && row == 8 && space == ca.rgb &&
           flags == 0x2002);
    cg_ctx.bytes = bytes;
    cg_ctx.clip = NULL;
    return &cg_ctx;
}
static void t_clear(void *p, ca_rect r) {
    assert(p == &cg_ctx && !r.x && !r.y && r.w == 2 && r.h == 2);
    memset(cg_ctx.bytes, 0, 16);
}
static void t_clip_mask(void *p, ca_rect r, void *img) {
    assert(p == &cg_ctx && !r.x && !r.y && r.w == 2 && r.h == 2 && ((obj *)img)->is_mask);
    cg_ctx.clip = img;
}
static void t_fill_color(void *p, double r, double g, double b, double a) {
    assert(p == &cg_ctx);
    cg_ctx.rgba[0] = r;
    cg_ctx.rgba[1] = g;
    cg_ctx.rgba[2] = b;
    cg_ctx.rgba[3] = a;
}
static void t_fill(void *p, ca_rect r) {
    assert(p == &cg_ctx && cg_ctx.clip && !r.x && !r.y && r.w == 2 && r.h == 2);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned s = cg_ctx.clip->samples[i];
        unsigned cov = cg_ctx.clip->reverse ? s : 255u - s;
        if (!cov)
            continue;
        double a = cov * cg_ctx.rgba[3];
        for (unsigned c = 0; c < 3; ++c)
            cg_ctx.bytes[4 * i + c] = (uint8_t)(a * cg_ctx.rgba[2 - c] + .5);
        cg_ctx.bytes[4 * i + 3] = (uint8_t)(a + .5);
    }
}
static void t_draw_image(void *p, ca_rect r, void *img) {
    assert(p == &cg_ctx && !r.x && !r.y && r.w == 2 && r.h == 2 && !((obj *)img)->is_mask);
    memcpy(cg_ctx.bytes, src_bgra, sizeof(src_bgra));
}
static void t_ctx_release(void *p) {
    assert(p == &cg_ctx && cg_ctx.bytes);
    cg_ctx.bytes = NULL;
}

static uintptr_t t_msg(void *p, void *s, void *arg) {
    if (!p)
        return 0;
    if (s == sel.isKind) {
        if (p == &proxy)
            return arg == &classes[CLS_PROXY];
        if (p == &proxy_sub)
            return arg == &classes[CLS_PROXY_SUB] || arg == &classes[CLS_PROXY];
        return arg == &classes[((obj *)p)->cls];
    }
    if (s == sel.drawSelf) {
        ++draw_calls;
        assert(0 && "SwiftUI.ImageLayer must never invoke drawInContext:");
    }
    assert(0 && "unexpected selector");
    return 0;
}

static void *g_cls(void *p, void *s) {
    assert(s == sel.cls);
    if (p == &proxy)
        return &classes[CLS_PROXY];
    if (p == &proxy_sub)
        return &classes[CLS_PROXY_SUB];
    return &classes[((obj *)p)->cls];
}
static void *g_contents(void *p, void *s) {
    assert(p == &img_layer && s == sel.contents);
    return leaf_contents;
}
static void *g_mult(void *p, void *s) {
    assert(p == &img_layer && s == sel.mult);
    return leaf_mult;
}
static void *g_swizzle(void *p, void *s) {
    assert(p == &img_layer && s == sel.swizzle);
    return leaf_swizzle;
}
static void *g_utf8(void *p, void *s) {
    assert(s == sel.utf8 && ((obj *)p)->cls == CLS_STRING);
    return (void *)((obj *)p)->cstr;
}
static void *g_gravity(void *p, void *s) {
    assert(p == &img_layer && s == sel.gravity);
    return &str_rgba; /* unused when gravity returns resize below */
}
static obj str_resize = {.cls = CLS_STRING, .cstr = "resize"};
static void *g_gravity_resize(void *p, void *s) {
    (void)g_gravity;
    assert(p == &img_layer && s == sel.gravity);
    return &str_resize;
}
static void *g_nil(void *p, void *s) {
    (void)s;
    assert(p == &img_layer);
    return NULL;
}
static size_t g_zero_count(void *p, void *s) {
    assert(!p && s == sel.count);
    return 0;
}
static unsigned char g_special(void *p, void *s) {
    assert(p == &classes[CLS_LAYER] && s == sel.special);
    return 0;
}
static unsigned char g_zero_u8(void *p, void *s) {
    (void)s;
    assert(p == &img_layer);
    return 0;
}
static void g_display(void *p, void *s) { assert(p == &img_layer && s == sel.display); }
static unsigned char g_dirty(void *p, void *s) { assert(p == &img_layer && s == sel.needsDisplay); return 0; }
static ca_rect g_unit_rect(void *p, void *s) {
    (void)s;
    assert(p == &img_layer);
    return (ca_rect){0, 0, 1, 1};
}
static double g_scale(void *p, void *s) {
    assert(p == &img_layer && s == sel.scale);
    return 2.0;
}
static ca_affine g_identity(void *p, void *s) {
    assert(p == &img_layer && s == sel.contentsTransform);
    return (ca_affine){1, 0, 0, 1, 0, 0};
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *bytes, uint32_t *out) {
    assert(w == 2 && h == 2 && bytes);
    memcpy(last_upload, bytes, sizeof(last_upload));
    *out = ++next_handle;
    return 1;
}
int ca_layer_release(uint32_t handle) {
    assert(handle && handle <= next_handle);
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) {
    (void)coeff;
    (void)out;
    assert(0 && "unexpected vibrant matrix registration");
    return 0;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *out) {
    (void)mat;
    (void)out;
    assert(0 && "unexpected backdrop material registration");
    return 0;
}
void ca_layer_disconnect(void) {}

static const char *r_node(void *l, ca_node *out) {
    *out = l == &root_layer ? root_node : leaf_node;
    return NULL;
}
static void *r_child(void *arr, size_t i) {
    (void)arr;
    assert(!i);
    return &img_layer;
}
static double r_z(void *p) {
    assert(p == &img_layer);
    return 0.0;
}
static const char *r_paint(void *l, const ca_node *n, ca_paint *p) {
    if (l == &root_layer) {
        p->rgba[3] = 1;
        return NULL;
    }
    return read_paint(l, n, p);
}
static const char *build(void) {
    const ca_scene_reader reader = {r_node, r_child, r_z, r_paint, NULL};
    void *roots[] = {&root_layer};
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, 1, 40, 50, 2.0);
}
static uint32_t expect_tex(void) {
    assert(!build() && scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    return scene.draws[1].texture;
}
static void expect_decline(const char *reason) {
    const char *err = build();
    assert(err && !strcmp(err, reason) && !scene.header.count && scene.failed_layer == &img_layer);
}

static void test_proxy_unwrap_and_safety(void) {
    img_layer.class_name_str = swiftui_image_layer;
    leaf_contents = &proxy;
    proxy.weak_image = &rgba_img;
    leaf_mult = NULL;
    leaf_swizzle = NULL;

    /* Lazy discovery of _SwiftUIProxyImage when ca.proxy_image starts NULL. */
    ca.proxy_image = NULL;
    ca.proxy_image_offset = 0;
    validate_only = 1;
    assert(expect_tex() == 1 && !next_handle && !rgba_img.refs && weak_loads == 1 &&
           ca.proxy_image == &classes[CLS_PROXY]);
    validate_only = 0;

    /* Real upload unwraps weak CGImage, caches by CGImage, balances own_image. */
    uint32_t h_proxy = expect_tex();
    assert(h_proxy && rgba_img.refs == 1 && weak_loads == 2 && !memcmp(last_upload, src_bgra, sizeof(src_bgra)));
    /* Direct CGImage hits the exact same cache handle with zero extra uploads. */
    leaf_contents = &rgba_img;
    assert(expect_tex() == h_proxy && next_handle == h_proxy && rgba_img.refs == 1 && weak_loads == 2);
    /* Proxy again still hits cache and balances own_image retain/release. */
    leaf_contents = &proxy;
    assert(expect_tex() == h_proxy && next_handle == h_proxy && rgba_img.refs == 1 && weak_loads == 3);

    /* Subclass of _SwiftUIProxyImage must decline (exact class required). */
    leaf_contents = &proxy_sub;
    expect_decline("contents-type");
    assert(logged_contents_type == 1);

    /* Cleared weak _image -> proxy-image decline, no crash. */
    leaf_contents = &proxy;
    proxy.weak_image = NULL;
    expect_decline("proxy-image");

    /* Non-CGImage stored in _image -> proxy-image decline and balanced release. */
    proxy.weak_image = &unknown_obj;
    expect_decline("proxy-image");
    assert(!unknown_obj.refs);
    proxy.weak_image = &rgba_img;

    /* Reject malformed ivar metadata cleanly (encoding, low offset, unaligned). */
    ca.proxy_image = NULL;
    ca.proxy_image_offset = 0;
    mock_ivar_enc = "^v";
    expect_decline("contents-type");
    assert(!ca.proxy_image);
    mock_ivar_enc = "@";
    mock_ivar_off = 0;
    expect_decline("contents-type");
    assert(!ca.proxy_image);
    mock_ivar_off = (ptrdiff_t)sizeof(void *) + 1;
    expect_decline("contents-type");
    assert(!ca.proxy_image);
    mock_ivar_off = (ptrdiff_t)offsetof(proxy_obj, weak_image);

    reset_session();
    assert(!rgba_img.refs && !unknown_obj.refs);
}

static void test_contents_swizzle_and_masks(void) {
    img_layer.class_name_str = swiftui_image_layer;
    leaf_contents = &proxy;
    proxy.weak_image = &rgba_img;
    leaf_mult = NULL;
    leaf_swizzle = NULL;

    /* NULL and "RGBA" share one cache handle and leave RGB unchanged. */
    uint32_t h_rgba = expect_tex();
    assert(h_rgba && !memcmp(last_upload, src_bgra, sizeof(src_bgra)));
    leaf_swizzle = &str_rgba;
    assert(expect_tex() == h_rgba && next_handle == h_rgba);

    /* "AAAA" without multiply -> white premultiplied by source alpha (A,A,A,A). */
    leaf_swizzle = &str_aaaa;
    uint32_t h_aaaa_white = expect_tex();
    assert(h_aaaa_white != h_rgba);
    const uint8_t want_white[16] = {
        255, 255, 255, 255,
        128, 128, 128, 128,
        0, 0, 0, 0,
        64, 64, 64, 64,
    };
    assert(!memcmp(last_upload, want_white, sizeof(want_white)));

    /* "AAAA" with multiply -> RGB discarded, alpha tinted by multiply color. */
    leaf_mult = &tint_col;
    uint32_t h_aaaa_tint = expect_tex();
    assert(h_aaaa_tint != h_aaaa_white && h_aaaa_tint != h_rgba);
    const uint8_t want_tint[16] = {
        96, 64, 32, 128,
        48, 32, 16, 64,
        0, 0, 0, 0,
        24, 16, 8, 32,
    };
    assert(!memcmp(last_upload, want_tint, sizeof(want_tint)));
    /* Switching back to "RGBA" + same multiply creates a distinct entry (no collision). */
    leaf_swizzle = &str_rgba;
    uint32_t h_rgba_tint = expect_tex();
    assert(h_rgba_tint != h_aaaa_tint && last_upload[0] == 0 && last_upload[1] == 0 &&
           last_upload[2] == 0 && last_upload[3] == 128);

    /* Unknown swizzle string and non-string swizzle decline with zero leaks. */
    leaf_swizzle = &str_bgra;
    expect_decline("contents-swizzle");
    leaf_swizzle = &unknown_obj;
    expect_decline("contents-swizzle");
    assert(!unknown_obj.refs);

    /* SwiftUI.ImageLayer + _SwiftUIProxyImage CG mask + AAAA + multiply:
     * mask clip+fill tints once and MUST NOT splat tinted RGB back to white. */
    proxy.weak_image = &mask_img;
    leaf_swizzle = &str_aaaa;
    leaf_mult = &tint_col;
    uint32_t h_mask = expect_tex();
    assert(h_mask && !memcmp(last_upload, want_tint, sizeof(want_tint)));
    /* Mangled Swift class name also works when multiply is present. */
    img_layer.class_name_str = swiftui_image_layer_mangled;
    assert(expect_tex() == h_mask && next_handle == h_mask);
    /* SwiftUI.ImageLayer CG mask without multiply MUST decline (no drawInContext:). */
    leaf_mult = NULL;
    expect_decline("untinted-image-mask");
    assert(!draw_calls);
    /* CGDrawingLayer untinted mask + AAAA without multiply declines cleanly. */
    img_layer.class_name_str = cg_drawing_layer;
    expect_decline("contents-swizzle");
    assert(!draw_calls);

    reset_session();
    assert(!rgba_img.refs && !mask_img.refs && !tint_col.refs && !unknown_obj.refs);
}

static void test_contents_type_diagnostic(void) {
    img_layer.class_name_str = swiftui_image_layer;
    leaf_contents = &unknown_obj;
    leaf_mult = &tint_col;
    leaf_swizzle = &str_aaaa;
    logged_contents_type = 0;
    desc_calls = 0;
    allow_cf_desc = 1;

    /* First unknown contents logs once and releases the copied CFTypeID description. */
    expect_decline("contents-type");
    assert(logged_contents_type == 1 && desc_calls == 1 && !cf_desc_str.refs && !tint_col.refs);
    /* Second unknown contents does not repeat diagnostic calls. */
    expect_decline("contents-type");
    assert(desc_calls == 1);
    /* NULL CFCopyTypeIDDescription is handled cleanly too. */
    logged_contents_type = 0;
    allow_cf_desc = 0;
    expect_decline("contents-type");
    assert(logged_contents_type == 1 && desc_calls == 2 && !cf_desc_str.refs);
}

int main(void) {
    ca.msg = t_msg;
    ca.get_class = t_get_class;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_type;
    ca.back_type = ca.surface_type = ca.ca_surface_type = t_zero_type;
    ca.iw = ca.ih = t_dim;
    ca.is_mask = t_is_mask;
    ca.alpha_info = t_alpha_info;
    ca.bits_per_component = t_bpc;
    ca.decode = t_decode;
    ca.type_id_desc = t_type_id_desc;
    ca.cf_cstr = t_cf_cstr;
    ca.get_ivar = t_get_ivar;
    ca.ivar_offset = t_ivar_offset;
    ca.ivar_type = t_ivar_type;
    ca.load_weak = t_load_weak;
    ca.string_class = &classes[CLS_STRING];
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

    sel.cls = g_cls;
    sel.contents = g_contents;
    sel.mult = g_mult;
    sel.swizzle = g_swizzle;
    sel.utf8 = g_utf8;
    sel.gravity = g_gravity_resize;
    sel.bg = sel.delegate = sel.filters = sel.contentsScaling = g_nil;
    sel.count = g_zero_count;
    sel.special = g_special;
    sel.literalContentsCenter = g_zero_u8;
    sel.display = g_display;
    sel.needsDisplay = g_dirty;
    sel.rect = sel.center = g_unit_rect;
    sel.scale = g_scale;
    sel.contentsTransform = g_identity;
    sel.isKind = &sel.isKind;
    sel.drawSelf = &sel.drawSelf;

    logged_label = logged_multiply = 1;
    test_proxy_unwrap_and_safety();
    test_contents_swizzle_and_masks();
    test_contents_type_diagnostic();
    sys_munmap(pixel_buf, pixel_capacity);
    puts("image layer: _SwiftUIProxyImage unwrap, AAAA swizzle/cache, tinted mask and contents-type diag passed");
}
