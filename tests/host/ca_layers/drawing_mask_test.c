/* The real contents reader, texture cache and scene builder. CoreGraphics
 * and Objective-C are fixture calls; no Apple framework runs on the host. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { LAYER, IMAGE, COLOR, STORE, WRAPPER, DERIVED_WRAPPER };
static int classes[6];
typedef struct object {
    unsigned kind, refs;
    struct object *image, *tint;
    uint8_t samples[4];
    int mask, reverse;
    double rgba[4];
} object;
static object layer = {.kind = LAYER}, root = {.kind = LAYER}, store = {.kind = STORE};
static object wrapper = {.kind = WRAPPER};
static object mask = {.kind = IMAGE, .samples = {255, 128, 0, 64}, .mask = 1, .reverse = 1};
static object clear_mask = {.kind = IMAGE, .samples = {255, 255, 255, 255}, .mask = 1};
static object color = {.kind = COLOR, .rgba = {.25, .5, .75, .5}};
static object red = {.kind = COLOR, .rgba = {1, 0, 0, 1}};
static object *contents, *multiply;
static const char *owner_class = cg_drawing_layer, *alignment = "right";
static ca_rect crop = {.5, 0, .5, 1}, center = {0, 0, 1, 1};
static const ca_affine identity = {1, 0, 0, 1, 0, 0};
static ca_affine mapping;
static double intrinsic_scale = 2;
static ca_node leaf = {.frame = {2, 3, 2, 1}, .bounds = {1.5, -2, 2, 1}, .sx = 1, .sy = 1, .opacity = .5f};
static ca_node parent = {.frame = {0, 0, 3.75, 4}, .bounds = {0, 0, 3.75, 4}, .sx = 1, .sy = 1,
                         .opacity = .5f, .clips = 1, .count = 1};
static uint8_t native[16] = {7, 8, 9, 255, 60, 31, 17, 128, 0, 0, 0, 0, 3, 7, 19, 64};
static uint8_t last_upload[16];
static unsigned next_handle, released_handle, native_draws, fail_upload;

static void *retain(void *p) {
    assert(p);
    ++((object *)p)->refs;
    return p;
}
static void release(void *p) {
    assert(p && ((object *)p)->refs);
    --((object *)p)->refs;
}
static void *copy_image(void *p) { return ((object *)p)->image ? retain(((object *)p)->image) : NULL; }
static void *copy_tint(void *p) { return ((object *)p)->tint ? retain(((object *)p)->tint) : NULL; }
static size_t type_id(void *p) { return ((object *)p)->kind; }
static size_t image_type(void) { return IMAGE; }
static size_t store_type(void) { return STORE; }
static size_t dimension(void *p) { assert(type_id(p) == IMAGE); return 2; }
static unsigned char is_mask(void *p) { return ((object *)p)->mask; }
static uint32_t alpha_info(void *p) { assert(is_mask(p)); return 0; }
static size_t bit_depth(void *p) { assert(is_mask(p)); return 8; }
static const double *decode(void *p) {
    static const double reverse[] = {1, 0};
    return ((object *)p)->reverse ? reverse : NULL;
}
static const char *class_name(void *p) { assert(p == &layer); return owner_class; }
static void *match(void *rgb, uint32_t intent, void *p, void *opts) {
    assert(rgb == ca.rgb && !intent && !opts && type_id(p) == COLOR);
    return retain(p);
}
static const double *components(void *p) { return ((object *)p)->rgba; }
static size_t four(void *p) { assert(type_id(p) == COLOR); return 4; }

/* Nonuniform native pixels, including transparent positions. Deliberately
 * skip writes to transparent pixels: the producer must clear reused memory. */
static struct {
    uint8_t *bytes;
    int channels, phase;
    object *clip;
    double rgba[4];
} ctx;
static void *bitmap(void *bytes, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    assert(!ctx.bytes && bytes && w == 2 && h == 2 && bpc == 8);
    assert((space == ca.rgb && flags == 0x2002 && row == 8) || (!space && flags == 7 && row == 2));
    ctx.bytes = bytes;
    ctx.channels = (int)(row / w);
    ctx.clip = NULL;
    ctx.phase = 0;
    return &ctx;
}
static void rect_call(void *p, ca_rect r) { assert(p == &ctx && ctx.bytes && !r.x && !r.y && r.w == 2 && r.h == 2); }
static void clear(void *p, ca_rect r) { rect_call(p, r); memset(ctx.bytes, 0, 4 * ctx.channels); }
static void translate(void *p, double x, double y) {
    assert(p == &ctx && ctx.channels == 4);
    assert((ctx.phase == 0 && x == 0 && y == 2) || (ctx.phase == 2 && x == -leaf.bounds.x && y == -leaf.bounds.y));
    ++ctx.phase;
}
static void scale(void *p, double x, double y) {
    assert(p == &ctx && ctx.phase++ == 1 && x == intrinsic_scale && y == -x);
}
static void clip(void *p, ca_rect box, void *image) {
    rect_call(p, box);
    assert(type_id(image) == IMAGE && is_mask(image));
    ctx.clip = image;
}
static void fill_color(void *p, double r, double g, double b, double a) {
    assert(p == &ctx);
    memcpy(ctx.rgba, (double[]){r, g, b, a}, sizeof(ctx.rgba));
}
static void fill(void *p, ca_rect box) {
    rect_call(p, box);
    assert(ctx.clip);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned s = ctx.clip->samples[i];
        unsigned coverage = ctx.clip->reverse ? s : 255 - s;
        double a = coverage * ctx.rgba[3];
        if (!coverage)
            continue;
        if (ctx.channels == 1)
            ctx.bytes[i] = (uint8_t)(a + .5);
        else {
            for (unsigned c = 0; c < 3; ++c)
                ctx.bytes[4 * i + c] = (uint8_t)(a * ctx.rgba[2 - c] + .5);
            ctx.bytes[4 * i + 3] = (uint8_t)(a + .5);
        }
    }
}
static void draw_image(void *p, ca_rect box, void *image) {
    rect_call(p, box);
    assert(!is_mask(image) && ctx.channels == 4);
    memcpy(ctx.bytes, native, sizeof(native));
}
static void close_ctx(void *p) { assert(p == &ctx && ctx.bytes); ctx.bytes = NULL; }
static uintptr_t msg(void *p, void *sel_arg, void *arg) {
    if (sel_arg == sel.isKind)
        return p && (arg == &classes[type_id(p)] || (type_id(p) == DERIVED_WRAPPER && arg == ca.tinted));
    assert(sel_arg == sel.drawSelf && p == &layer && arg == &ctx && ctx.phase == 3 && ctx.channels == 4);
    ++native_draws;
    for (unsigned i = 0; i < sizeof(native); i += 4)
        if (native[i + 3])
            memcpy(ctx.bytes + i, native + i, 4);
    return 0;
}

/* Each selector is also its correctly typed getter in this host fixture. */
static void *mult_get(void *p, void *s) { assert(p == &layer && s == sel.mult); return multiply; }
static void *cls_get(void *p, void *s) { assert(s == sel.cls); return &classes[type_id(p)]; }
static void *image_get(void *p, void *s) { assert(s == sel.image); return ((object *)p)->image; }
static void *tint_get(void *p, void *s) { assert(s == sel.tint); return ((object *)p)->tint; }
static void *gravity_get(void *p, void *s) { assert(p == &layer && s == sel.gravity); return (void *)alignment; }
static void *utf8_get(void *p, void *s) { assert(s == sel.utf8); return p; }
static void *contents_get(void *p, void *s) { assert(p == &layer && s == sel.contents); return contents; }
static void *nil_get(void *p, void *s) { (void)s; assert(p == &layer); return NULL; }
static size_t nil_count(void *p, void *s) { assert(!p && s == sel.count); return 0; }
static unsigned char special(void *p, void *s) { assert(p == &classes[LAYER] && s == sel.special); return 0; }
static unsigned char zero_u8(void *p, void *s) { (void)s; assert(p == &layer); return 0; }
static void display(void *p, void *s) { assert(p == &layer && s == sel.display); }
static ca_rect rect_get(void *p, void *s) { assert(p == &layer && s == sel.rect); return crop; }
static ca_rect center_get(void *p, void *s) { assert(p == &layer && s == sel.center); return center; }
static double scale_get(void *p, void *s) { assert(p == &layer && s == sel.scale); return intrinsic_scale; }
static ca_affine transform_get(void *p, void *s) { assert(p == &layer && s == sel.contentsTransform); return mapping; }

int ca_layer_upload(uint32_t w, uint32_t h, const void *bytes, uint32_t *out) {
    assert(w == 2 && h == 2 && bytes);
    if (fail_upload) return 0;
    memcpy(last_upload, bytes, sizeof(last_upload));
    *out = ++next_handle;
    return 1;
}
int ca_layer_release(uint32_t handle) { assert(handle && handle <= next_handle); released_handle = handle; return 1; }
int ca_layer_register_matrix(const float coeff[20], uint32_t *handle) {
    (void)coeff;
    (void)handle;
    assert(0 && "drawing_mask_test must not register vibrant matrices");
    return 0;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle) {
    (void)mat;
    (void)handle;
    assert(0 && "drawing_mask_test must not register backdrop materials");
    return 0;
}
void ca_layer_disconnect(void) {}

static const char *node(void *l, ca_node *out) { *out = l == &root ? parent : leaf; return NULL; }
static void *child(void *array, size_t i) { (void)array; assert(!i); return &layer; }
static double z(void *p) { assert(p == &layer); return 0; }
static const char *paint(void *l, const ca_node *n, ca_paint *p) {
    if (l == &root) {
        p->rgba[3] = 1; /* an erroneous partial frame would still contain this background */
        return NULL;
    }
    return read_paint(l, n, p);
}
static const char *build(void) {
    const ca_scene_reader reader = {node, child, z, paint, NULL};
    void *roots[] = {&root};
    ++cache.epoch;
    return ca_scene_build(&scene, &reader, roots, 1, 40, 50, 2);
}
static uint32_t painted(void) {
    assert(!build() && scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    return scene.draws[1].texture;
}
static void rejected(const char *reason) {
    const char *error = build();
    assert(error && !strcmp(error, reason) && !scene.header.count && scene.failed_layer == &layer);
}

static void explicit_color(void) {
    multiply = &color;
    contents = &mask;
    owner_class = "_TtC7SwiftUIP33_863CCF9D49B535DAEB1C7D61BEE53B5914RBDrawingLayer";
    rejected("untinted-image-mask");
    owner_class = cg_drawing_layer;
    validate_only = 1;
    assert(painted() == 1 && !next_handle && !native_draws);
    validate_only = 0;
    uint32_t h = painted();
    assert(h && !native_draws && !memcmp(last_upload, (uint8_t[]){96,64,32,128, 48,32,16,64, 0,0,0,0, 24,16,8,32}, 16));
    assert(!memcmp(scene.draws[1].dst, (float[]){7,6,1,2}, 16));
    assert(!memcmp(scene.draws[1].clip, (float[]){4,6,3.5,2}, 16));
    assert(!memcmp(scene.draws[1].uv, (float[]){.5f,0,.5f,1}, 16) && scene.draws[1].opacity == .25f);
    crop = (ca_rect){0,0,1,1};
    assert(painted() == h && next_handle == h);
    contents = &store;
    store.image = &mask;
    assert(painted() == h && mask.refs == 1);
    multiply = &red;
    assert(painted() != h && last_upload[0] == 0 && last_upload[2] == 255 && last_upload[3] == 255);
    store.image = &clear_mask; /* stable backing-store object, different immutable image and decode */
    assert(painted() && !memcmp(last_upload, (uint8_t[16]){0}, 16));
    store.image = NULL;
    rejected("backing-image");
    contents = NULL;
    assert(!build() && scene.header.count == 1); /* removed contents drops the former scene draw */
    contents = &wrapper;
    wrapper.image = &mask;
    wrapper.kind = DERIVED_WRAPPER;
    rejected("untinted-image-mask");
    wrapper.kind = WRAPPER;
    wrapper.tint = &red; /* longstanding template paint, then independent multiply */
    multiply = &color;
    assert(painted() && !memcmp(last_upload, (uint8_t[]){0,0,32,128}, 4));
    wrapper.tint = NULL;
    assert(painted() == h);
    object ordinary = {.kind = IMAGE};
    contents = &ordinary;
    multiply = NULL;
    assert(painted() && !memcmp(last_upload, native, sizeof(native)));
    reset_session();
    assert(!ordinary.refs && !red.refs && !mask.refs && !clear_mask.refs && !color.refs);
}

static void native_color(void) {
    contents = &store;
    store.image = &mask;
    multiply = NULL;
    alignment = "center";
    leaf.bounds.w = 1;
    leaf.frame.w = 1;
    uint32_t h = painted();
    assert(h && native_draws == 1 && !memcmp(last_upload, native, sizeof(native)));
    assert(painted() == h && native_draws == 2 && layer.refs == 1 && !mask.refs);
    native[1] = 83; /* same mask identity, new native color */
    uint32_t h2 = painted();
    assert(h2 != h && released_handle == h && !memcmp(last_upload, native, sizeof(native)));
    store.image = &clear_mask; /* old native color must not survive an empty committed backing */
    assert(!build() && scene.header.count == 1 && released_handle == h2);
    assert(!build() && scene.header.count == 1 && next_handle == h2);
    store.image = &mask;
    native[3] = 0; /* absent paint cannot explain the committed covered sample */
    rejected("drawing-mask-coverage");
    native[3] = 255;
    uint32_t h3 = painted();
    assert(h3 != h2 && !memcmp(last_upload, native, sizeof(native)));
    ++native[0];
    fail_upload = 1;
    rejected("helper-drawing-mask");
    assert(released_handle == h3 && !layer.refs);
    fail_upload = 0;
    assert(painted() != h3 && !memcmp(last_upload, native, sizeof(native)));
    center.w = .5;
    rejected("nine-slice");
    center.w = 1;
    mapping.tx = 1;
    rejected("drawing-mask-contents-transform");
    mapping = identity;
    intrinsic_scale = 9;
    rejected("drawing-mask-scale");
    intrinsic_scale = 2;
    leaf.bounds.w = 4;
    rejected("drawing-mask-bounds");
    leaf.bounds.w = 1;
    leaf.count = 1;
    rejected("drawing-mask-bounds");
    leaf.count = 0;
    ca_paint p = {.backing_scale = 50};
    ca_texture_key key = {.image = &mask};
    assert(!strcmp(drawing_mask(&layer, &leaf, &p, key, 2, 2, 2, identity, 0), "drawing-mask-bounds"));
    assert(!strcmp(drawing_mask(&layer, &leaf, &p, key, 40, 50, 2, identity, 1), "drawing-mask-extent"));
    assert(!logged_text_draw);
    reset_session();
    assert(!layer.refs && !mask.refs && !clear_mask.refs);
}

static ca_damage_imp invalidated;
static unsigned forwarded, installations;
static void *drawing_class(const char *name) { assert(equal(name, cg_drawing_layer)); return &classes[LAYER]; }
static void *super_class(void *cls) { assert(cls == &classes[LAYER]); return &root; }
static void *damage_method(void *cls, void *cmd) { assert(cls == &root && cmd == sel.damage); return &root; }
static const char *method_types(void *m) { assert(m == &root); return "fixture"; }
static unsigned char add_method(void *cls, void *cmd, ca_damage_imp imp, const char *types) {
    assert(cls == &classes[LAYER] && cmd == sel.damage && equal(types, "fixture"));
    ++installations;
    invalidated = imp;
    return 1;
}
static void forward_damage(void *receiver, void *cmd, ca_rect r) {
    void *super[2];
    memcpy(super, receiver, sizeof(super));
    assert(super[0] == &layer && super[1] == &root && cmd == sel.damage && r.w == 2);
    ++forwarded;
}

static void native_invalidation(void) {
    ca.get_class = drawing_class; ca.superclass = super_class; ca.instance_method = damage_method;
    ca.method_types = method_types; ca.add_method = add_method; ca.msg_super = forward_damage;
    leaf.cls = &classes[LAYER];
    sel.damage = &sel.damage;
    unsigned draws = native_draws;
    uint32_t first = painted();
    assert(first && native_draws == draws + 1 && installations == 1 && mask.refs == 1);
    for (unsigned i = 0; i < 60; ++i)
        assert(painted() == first && native_draws == draws + 1 && installations == 1);
    native[1]++; /* same committed mask, independently invalidated SwiftUI paint */
    invalidated(&layer, sel.damage, (ca_rect){0,0,2,2});
    assert(painted() != first && forwarded == 1 && native_draws == draws + 2 && !memcmp(last_upload,native,16));
    leaf.bounds.x = 0;
    assert(painted() && native_draws == draws + 3);
    store.image = &clear_mask;
    assert(!build() && scene.header.count == 1 && native_draws == draws + 4);
    assert(!build() && scene.header.count == 1 && native_draws == draws + 4);
    reset_session();
    assert(!mask.refs && !clear_mask.refs && !layer.refs);
    puts("native drawing mask: 60 static ticks without drawing, same-mask paint invalidation and transparent hit passed");
}

int main(void) {
    ca.msg = msg;
    ca.class_name = class_name;
    ca.type_id = type_id;
    ca.cg_type = image_type;
    ca.back_type = store_type;
    ca.back_image = copy_image;
    ca.back_tint = copy_tint;
    ca.retain = retain;
    ca.release = release;
    ca.iw = ca.ih = dimension;
    ca.is_mask = is_mask;
    ca.alpha_info = alpha_info;
    ca.bits_per_component = bit_depth;
    ca.decode = decode;
    ca.tinted = &classes[WRAPPER];
    ca.rgb = &classes[COLOR];
    ca.match_color = match;
    ca.components = four;
    ca.values = components;
    ca.bitmap = bitmap;
    ca.clear = clear;
    ca.clip_mask = clip;
    ca.fill = fill;
    ca.fill_color = fill_color;
    ca.draw_image = draw_image;
    ca.translate = translate;
    ca.scale_ctm = scale;
    ca.ctx_release = close_ctx;
    sel.mult = mult_get;
    sel.cls = cls_get;
    sel.image = image_get;
    sel.tint = tint_get;
    sel.gravity = gravity_get;
    sel.utf8 = utf8_get;
    sel.rect = rect_get;
    sel.center = center_get;
    sel.scale = scale_get;
    sel.contentsTransform = transform_get;
    sel.bg = sel.delegate = sel.filters = sel.swizzle = sel.contentsScaling = nil_get;
    sel.count = nil_count;
    sel.special = special;
    sel.literalContentsCenter = zero_u8;
    sel.contents = contents_get;
    sel.display = display;
    sel.needsDisplay = zero_u8;
    sel.isKind = &sel.isKind;
    sel.drawSelf = &sel.drawSelf;
    logged_label = logged_multiply = 1;
    mapping = identity;
    explicit_color();
    native_color();
    native_invalidation();
    sys_munmap(pixel_buf, pixel_capacity);
    puts("drawing mask: committed coverage, actual paint, geometry, replacement, empty and retry passed");
}
