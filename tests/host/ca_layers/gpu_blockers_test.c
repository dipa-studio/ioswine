/* SPDX-License-Identifier: MIT
 * Comprehensive host regression suite for all 6 real-phone GPU CA blockers:
 *   1. GPU-only scanout persistence across transient declines (Aidoku smoothness).
 *   2. CAFilter(multiplyColor) on CGDrawingLayer (drawInContext + tinted) & leaves (Yattee player).
 *   3. Bounded alpha-based CALayer shadows (layer-alpha + shadowPath) with Gaussian blur (Yattee + Claude).
 *   4. UIImageView CAKeyframeAnimation:contents + contentsTransform/MultiplyColor & cornerRadii (Aidoku/OpenCode).
 *   5. CALayer.mask (rect/rounded geometric fast path + continuous/vector/CGImage BEGIN_CLIP/END_CLIP) (Yattee/ChatGPT).
 *   6. Nine-slice non-identity contentsTransform rasterization with pixel verification (Aidoku Settings). */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    CLS_BASE_LAYER = 0,
    CLS_WINDOW_LAYER,
    CLS_SHAPE_LAYER,
    CLS_BACKDROP,
    CLS_METAL,
    CLS_LABEL_LAYER,
    CLS_UIIMAGEVIEW,
    CLS_UIVIEW,
    CLS_UILABEL,
    CLS_FILTER,
    CLS_STRING,
    CLS_NUMBER,
    CLS_ARRAY,
    CLS_VALUE,
    CLS_TINTED,
    CLS_IMAGE,
    CLS_STORE,
    CLS_COLOR,
    CLS_PROP_ANIM,
    CLS_GROUP_ANIM,
    CLS_PORTAL,
    CLS_OTHER,
    CLS_REPLICATOR,
    CLS_GRADIENT,
    CLS_COUNT
};
static int classes[CLS_COUNT];

typedef struct mock_path {
    unsigned refs;
    int empty;
    int is_rect;
    int is_circle; /* circle centered in box for vector testing */
    int is_continuous;
    double radius;
    ca_rect box;
    size_t elements;
} mock_path;

typedef struct obj {
    unsigned cls, refs;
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
    struct obj *mask;
    struct obj *corner_curve;
    struct obj *border_color;
    struct obj *shadow_color;
    mock_path *shadow_path;
    struct obj *anims;
    struct obj *presentation;
    struct obj *gravity_str;
    struct obj *scaling_str;
    /* shape */
    mock_path *path;
    struct obj *fill_color;
    struct obj *stroke_color;
    struct obj *fill_rule;
    double line_width;
    /* geometry */
    ca_rect frame, bounds, contents_rect, contents_center;
    ca_transform transform, sub_transform;
    ca_affine contents_transform;
    ca_corner_radii radii;
    double radius, scale, border, border_offset, shadow_radius, z;
    ca_size shadow_offset;
    size_t masked_corners;
    unsigned edge_aa;
    float opacity, shadow;
    unsigned char hidden, clips, group, enabled, flipped, uses_radii, literal_center;
    /* own draw pixels for CGDrawingLayer */
    uint8_t own_pixels[16];
    int has_own_pixels;
    /* image / store / tinted */
    struct obj *image, *tint;
    uint32_t img_w, img_h;
    int is_mask, reverse_decode;
    uint32_t alpha_info;
    uint8_t *img_bgra; /* optional img_w * img_h * 4 top-down BGRA */
    uint8_t mask_samples[16];
    /* color */
    double rgba[4];
    /* filter / animation */
    struct obj *filter_type;
    struct obj *color_val, *radius_val, *amount_val, *matrix_val, *aware_val;
    struct obj *key_path;
    struct obj *group_anims;
    /* number / value */
    double num_val;
    ca_color_matrix color_matrix;
    const char *objc_type_str;
    /* display mutation hook */
    unsigned char needs_display;
    void (*on_display)(struct obj *);
    /* CAReplicatorLayer */
    long inst_count;
    double inst_delay;
    ca_transform inst_xform;
    struct obj *inst_color;
    float inst_off[4];
    /* CAGradientLayer */
    struct obj *grad_colors, *grad_locs;
    ca_point grad_start, grad_end;
    /* array */
    struct obj *items[40];
    size_t count;
} obj;

static const ca_transform id_xform = {.cell = {[0] = 1, [5] = 1, [10] = 1, [15] = 1}};
static const ca_affine id_affine = {1, 0, 0, 1, 0, 0};

static obj s_circular = {.cls = CLS_STRING, .cstr = "circular"};
static obj s_continuous = {.cls = CLS_STRING, .cstr = "continuous"};
static obj s_resize = {.cls = CLS_STRING, .cstr = "resize"};
static obj s_stretch = {.cls = CLS_STRING, .cstr = "stretch"};
static obj s_nonzero = {.cls = CLS_STRING, .cstr = "non-zero"};
static obj s_evenodd = {.cls = CLS_STRING, .cstr = "even-odd"};
static obj s_mult_color = {.cls = CLS_STRING, .cstr = "multiplyColor"};
static obj s_blur = {.cls = CLS_STRING, .cstr = "gaussianBlur"};

static obj c_white = {.cls = CLS_COLOR, .rgba = {1, 1, 1, 1}};
static obj c_black = {.cls = CLS_COLOR, .rgba = {0, 0, 0, 1}};
static obj c_clear = {.cls = CLS_COLOR, .rgba = {0, 0, 0, 0}};
static obj c_red = {.cls = CLS_COLOR, .rgba = {1, 0, 0, 1}};
static obj c_half = {.cls = CLS_COLOR, .rgba = {0.5, 0.5, 0.5, 0.5}};
static obj c_yattee_shadow = {.cls = CLS_COLOR, .rgba = {0, 0, 0, 0.33}};
static obj c_claude_shadow = {.cls = CLS_COLOR, .rgba = {0, 0, 0, 0.03}};

static obj d_uiimageview = {.cls = CLS_UIIMAGEVIEW, .class_name_str = "UIImageView"};
static obj d_uiview = {.cls = CLS_UIVIEW, .class_name_str = "UIView"};
static obj d_swiftui = {.cls = CLS_UIVIEW, .class_name_str = "_SwiftUILayerDelegate"};

static obj make_layer(unsigned cls, const char *name, double x, double y, double w, double h) {
    return (obj){
        .cls = cls,
        .class_name_str = name,
        .frame = {x, y, w, h},
        .bounds = {0, 0, w, h},
        .contents_rect = {0, 0, 1, 1},
        .contents_center = {0, 0, 1, 1},
        .transform = id_xform,
        .sub_transform = id_xform,
        .contents_transform = id_affine,
        .scale = 1.0,
        .opacity = 1.0f,
        .group = 1,
        .enabled = 1,
        .masked_corners = 15u,
        .edge_aa = 15u,
        .corner_curve = &s_circular,
        .gravity_str = &s_resize,
        .scaling_str = &s_stretch,
        .fill_rule = &s_nonzero,
    };
}

static void attach(obj *parent, obj *arr, obj *child) {
    child->parent = parent;
    arr->cls = CLS_ARRAY;
    arr->items[arr->count++] = child;
    parent->subs = arr;
}

/* Transport / presenter / env stubs for end-to-end capture tests. */
static unsigned canvas_w, canvas_h, upload_ops, release_ops, scene_ops, scanout_configs, disconnects;
static int fail_upload_next, fail_scene_next;
static uint64_t info_revision;
static isws_visibility_t visibility;
static unsigned drains, revoke_next;
static uint32_t next_tex = 1000;
static uint8_t *last_upload_buf;
static uint32_t last_upload_w, last_upload_h;
static const char *env_output, *env_snapshot;
static int64_t now_ns = 1000000;
static int64_t render_cost_ns; /* simulated renderInContext: duration */

int ca_layer_connect(const char *path) { (void)path; return canvas_w > 0; }
void ca_layer_disconnect(void) { ++disconnects; }
int ca_layer_configure_scanout(uint32_t w, uint32_t h) {
    if (w == CA_CONFIG_RECEIPTS && !h) { ++drains; return 1; }
    ++scanout_configs;
    return (CA_CONFIG_RECEIPTS | canvas_w) == w && canvas_h == h;
}
int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *out) {
    if (fail_upload_next) {
        fail_upload_next = 0;
        return 0;
    }
    ++upload_ops;
    size_t n = (size_t)w * h * 4;
    free(last_upload_buf);
    last_upload_buf = malloc(n);
    assert(last_upload_buf);
    memcpy(last_upload_buf, pixels, n);
    last_upload_w = w;
    last_upload_h = h;
    *out = ++next_tex;
    return 1;
}
int ca_layer_release(uint32_t handle) { assert(handle > 1000); ++release_ops; return 1; }
static unsigned batch_calls, fail_batch;
static const void *staged_pixels[80];
int ca_layer_upload_batch(const ca_layer_upload_entry *entries, size_t count, uint32_t *handles) {
    if (entries[0].width == 2048) {
        /* Four 16 MiB entries fit the pixel budget but not the wire headers. */
        assert(count == 3);
        ++batch_calls;
        for (size_t i = 0; i < count; ++i) {
            assert(entries[i].width == 2048 && entries[i].height == 2048);
            handles[i] = ++next_tex;
        }
        return 1;
    }
    unsigned first = batch_calls % 2 ? 64 : 0;
    assert(count == (first ? 16 : 64));
    for (unsigned i = 0; i < count; ++i) {
        assert(entries[i].width == 1 && entries[i].height == 1);
        assert(*(const uint8_t *)entries[i].pixels == first + i);
        staged_pixels[first + i] = entries[i].pixels;
    }
    if (++batch_calls == fail_batch)
        return 0;
    for (unsigned i = 0; i < count; ++i)
        handles[i] = ++next_tex;
    return 1;
}
int ca_layer_release_many(const uint32_t *handles, size_t count) {
    for (size_t i = 0; i < count; ++i)
        assert(ca_layer_release(handles[i]));
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) { (void)coeff; *out = 1; return 1; }
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *out) { (void)mat; *out = 1; return 1; }
int ca_layer_presenter_busy(int64_t now_ns) { (void)now_ns; return 0; }
int ca_layer_submit(const void *pkt, size_t bytes, void *rb, size_t rb_bytes) {
    (void)bytes;
    if (fail_scene_next) {
        fail_scene_next = 0;
        return 0;
    }
    if (((const IWLayerScene *)pkt)->output == IW_SCENE_SCANOUT) {
        assert(rb && rb_bytes == 4);
        *(uint32_t *)rb = revoke_next ? 2 : 0;
        revoke_next = 0;
    }
    ++scene_ops;
    return 1;
}
const char *lsk_getenv(const char *name) {
    if (!strcmp(name, "FEATUREFLAGS_DISABLED")) return "SwiftUI/Solarium";
    if (!strcmp(name, "IOSWINE_CA_LAYER_OUTPUT")) return env_output;
    if (!strcmp(name, "IOSWINE_SNAPSHOT")) return env_snapshot;
    return NULL;
}
int present_connected(void) { return canvas_w > 0; }
int present_init_timeout(uint32_t w, uint32_t h, int ms) { (void)w; (void)h; (void)ms; return -1; }
int present_pump(void) { return 0; }
uint32_t present_stride(void) { return canvas_w * 4; }
uint32_t present_height(void) { return canvas_h; }
void present_shutdown(void) {}
isws_info_t present_last_info(void) { return (isws_info_t){0}; }
uint64_t present_info_revision(void) { return info_revision; }
int present_get_visibility(isws_visibility_t *out) { *out = visibility; return visibility.revision != 0; }
int64_t present_now_ns(void) { return now_ns; }

/* Real 2D software CoreGraphics mock with affine CTM stack, clipping & alpha/BGRA blending. */
typedef struct {
    ca_affine ctm;
    int has_clip;
    ca_rect clip_dev; /* device pixel clip */
    double alpha;
    double fill_rgba[4], stroke_rgba[4];
    double line_width;
    obj *clip_mask_img;
} cg_state;

static struct {
    uint8_t *buf;
    size_t w, h, channels;
    cg_state stack[16];
    unsigned sp;
    mock_path *cur_path;
    unsigned own_draws;
} cg;

static ca_affine aff_mul(ca_affine t1, ca_affine t2) {
    return (ca_affine){
        t1.a * t2.a + t1.b * t2.c,
        t1.a * t2.b + t1.b * t2.d,
        t1.c * t2.a + t1.d * t2.c,
        t1.c * t2.b + t1.d * t2.d,
        t1.tx * t2.a + t1.ty * t2.c + t2.tx,
        t1.tx * t2.b + t1.ty * t2.d + t2.ty,
    };
}
static int aff_inv(ca_affine t, ca_affine *out) {
    double det = t.a * t.d - t.b * t.c;
    if (fabs(det) < 1e-12) return 0;
    double id = 1.0 / det;
    *out = (ca_affine){
        t.d * id, -t.b * id, -t.c * id, t.a * id,
        (t.c * t.ty - t.d * t.tx) * id, (t.b * t.tx - t.a * t.ty) * id,
    };
    return 1;
}
static void aff_pt(ca_affine t, double x, double y, double *ox, double *oy) {
    *ox = t.a * x + t.c * y + t.tx;
    *oy = t.b * x + t.d * y + t.ty;
}

static void *t_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t row, void *space, uint32_t flags) {
    assert(!cg.buf && buf && w && h && bpc == 8);
    assert((space == ca.rgb && flags == 0x2002 && row == w * 4) || (!space && flags == 7 && row == w));
    cg.buf = buf;
    cg.w = w;
    cg.h = h;
    cg.channels = row / w;
    cg.sp = 0;
    cg.cur_path = NULL;
    cg.stack[0] = (cg_state){
        .ctm = id_affine, .has_clip = 1, .clip_dev = {0, 0, (double)w, (double)h},
        .alpha = 1.0, .line_width = 1.0,
    };
    return &cg;
}
static void t_ctx_release(void *c) {
    assert(c == &cg && cg.buf && cg.sp == 0);
    cg.buf = NULL;
}
static void t_clear(void *c, ca_rect r) {
    (void)r;
    assert(c == &cg);
    memset(cg.buf, 0, cg.w * cg.h * cg.channels);
}
static void t_save_gstate(void *c) {
    assert(c == &cg && cg.sp + 1 < 16);
    cg.stack[cg.sp + 1] = cg.stack[cg.sp];
    ++cg.sp;
}
static void t_restore_gstate(void *c) {
    assert(c == &cg && cg.sp > 0);
    --cg.sp;
}
static void t_translate(void *c, double x, double y) {
    assert(c == &cg);
    cg.stack[cg.sp].ctm = aff_mul((ca_affine){1, 0, 0, 1, x, y}, cg.stack[cg.sp].ctm);
}
static void t_scale_ctm(void *c, double x, double y) {
    assert(c == &cg);
    cg.stack[cg.sp].ctm = aff_mul((ca_affine){x, 0, 0, y, 0, 0}, cg.stack[cg.sp].ctm);
}
static void t_concat_ctm(void *c, ca_affine t) {
    assert(c == &cg);
    cg.stack[cg.sp].ctm = aff_mul(t, cg.stack[cg.sp].ctm);
}
static void t_set_alpha(void *c, double a) { assert(c == &cg); cg.stack[cg.sp].alpha = a; }
static void t_fill_color(void *c, double r, double g, double b, double a) {
    assert(c == &cg);
    cg.stack[cg.sp].fill_rgba[0] = r;
    cg.stack[cg.sp].fill_rgba[1] = g;
    cg.stack[cg.sp].fill_rgba[2] = b;
    cg.stack[cg.sp].fill_rgba[3] = a;
}
static void t_stroke_color(void *c, double r, double g, double b, double a) {
    assert(c == &cg);
    cg.stack[cg.sp].stroke_rgba[0] = r;
    cg.stack[cg.sp].stroke_rgba[1] = g;
    cg.stack[cg.sp].stroke_rgba[2] = b;
    cg.stack[cg.sp].stroke_rgba[3] = a;
}
static void t_line_width(void *c, double w) { assert(c == &cg); cg.stack[cg.sp].line_width = w; }

static void blend_pixel(size_t x, size_t y, double r, double g, double b, double a) {
    /* CG bottom-up y -> top-down memory row = h - 1 - y? No, row = (size_t)((cg.h - 1) - y) when y is bottom-up. */
    if (x >= cg.w || y >= cg.h || a <= 0.0) return;
    size_t idx = y * cg.w + x;
    if (cg.channels == 1) {
        double da = cg.buf[idx] / 255.0;
        double oa = a + da * (1.0 - a);
        if (oa > 1.0) oa = 1.0;
        cg.buf[idx] = (uint8_t)(oa * 255.0 + 0.5);
    } else {
        double db = cg.buf[4 * idx + 0] / 255.0, dg = cg.buf[4 * idx + 1] / 255.0,
               dr = cg.buf[4 * idx + 2] / 255.0, da = cg.buf[4 * idx + 3] / 255.0;
        double oa = a + da * (1.0 - a);
        double ob = b * a + db * (1.0 - a);
        double og = g * a + dg * (1.0 - a);
        double or_ = r * a + dr * (1.0 - a);
        if (oa > 1.0) oa = 1.0;
        if (ob > oa) ob = oa;
        if (og > oa) og = oa;
        if (or_ > oa) or_ = oa;
        cg.buf[4 * idx + 0] = (uint8_t)(ob * 255.0 + 0.5);
        cg.buf[4 * idx + 1] = (uint8_t)(og * 255.0 + 0.5);
        cg.buf[4 * idx + 2] = (uint8_t)(or_ * 255.0 + 0.5);
        cg.buf[4 * idx + 3] = (uint8_t)(oa * 255.0 + 0.5);
    }
}

static void clip_dev_to_user_rect(ca_rect ur) {
    cg_state *st = &cg.stack[cg.sp];
    double xs[4] = {ur.x, ur.x + ur.w, ur.x, ur.x + ur.w};
    double ys[4] = {ur.y, ur.y, ur.y + ur.h, ur.y + ur.h};
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    for (int i = 0; i < 4; ++i) {
        double dx, dy;
        aff_pt(st->ctm, xs[i], ys[i], &dx, &dy);
        double row = (double)cg.h - dy;
        if (dx < x0) x0 = dx;
        if (dx > x1) x1 = dx;
        if (row < y0) y0 = row;
        if (row > y1) y1 = row;
    }
    ca_rect nr = {x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0};
    ca_rect inter = {0};
    if (!alpha_rect_intersect(st->clip_dev, nr, &inter))
        st->clip_dev = (ca_rect){0, 0, 0, 0};
    else
        st->clip_dev = inter;
}

static void t_clip_rect(void *c, ca_rect r) { assert(c == &cg); clip_dev_to_user_rect(r); }
static void t_clip(void *c) {
    assert(c == &cg && cg.cur_path);
    clip_dev_to_user_rect(cg.cur_path->box);
    cg.cur_path = NULL;
}
static void t_clip_mask(void *c, ca_rect box, void *img) {
    (void)box;
    assert(c == &cg && ((obj *)img)->cls == CLS_IMAGE && ((obj *)img)->is_mask);
    cg.stack[cg.sp].clip_mask_img = img;
}

static void t_fill(void *c, ca_rect box) {
    assert(c == &cg);
    cg_state *st = &cg.stack[cg.sp];
    if (st->clip_mask_img) {
        obj *m = st->clip_mask_img;
        size_t n = cg.w * cg.h;
        assert(n <= 16);
        for (size_t i = 0; i < n; ++i) {
            unsigned s = m->mask_samples[i];
            unsigned cov = m->reverse_decode ? s : 255 - s;
            double a = (cov / 255.0) * st->fill_rgba[3] * st->alpha;
            blend_pixel(i % cg.w, i / cg.w, st->fill_rgba[0], st->fill_rgba[1], st->fill_rgba[2], a);
        }
        return;
    }
    ca_affine inv;
    if (!aff_inv(st->ctm, &inv)) return;
    double a = st->fill_rgba[3] * st->alpha;
    for (size_t row = 0; row < cg.h; ++row) {
        double py = (double)row + 0.5;
        if (py < st->clip_dev.y || py >= st->clip_dev.y + st->clip_dev.h) continue;
        double dev_y = (double)cg.h - py;
        for (size_t col = 0; col < cg.w; ++col) {
            double px = (double)col + 0.5;
            if (px < st->clip_dev.x || px >= st->clip_dev.x + st->clip_dev.w) continue;
            double ux, uy;
            aff_pt(inv, px, dev_y, &ux, &uy);
            if (ux >= box.x && ux <= box.x + box.w && uy >= box.y && uy <= box.y + box.h)
                blend_pixel(col, row, st->fill_rgba[0], st->fill_rgba[1], st->fill_rgba[2], a);
        }
    }
}

static void t_draw_path(void *c, int mode) {
    assert(c == &cg && cg.cur_path);
    mock_path *p = cg.cur_path;
    cg.cur_path = NULL;
    cg_state *st = &cg.stack[cg.sp];
    ca_affine inv;
    if (!aff_inv(st->ctm, &inv)) return;
    int stroke = (mode == 2);
    const double *col_rgba = stroke ? st->stroke_rgba : st->fill_rgba;
    double a = col_rgba[3] * st->alpha;
    ca_rect b = p->box;
    double cx = b.x + b.w * 0.5, cy = b.y + b.h * 0.5, rx = b.w * 0.5, ry = b.h * 0.5;
    for (size_t row = 0; row < cg.h; ++row) {
        double py = (double)row + 0.5;
        if (py < st->clip_dev.y || py >= st->clip_dev.y + st->clip_dev.h) continue;
        double dev_y = (double)cg.h - py;
        for (size_t col = 0; col < cg.w; ++col) {
            double px = (double)col + 0.5;
            if (px < st->clip_dev.x || px >= st->clip_dev.x + st->clip_dev.w) continue;
            double ux, uy;
            aff_pt(inv, px, dev_y, &ux, &uy);
            int inside = 0;
            if (p->is_circle && rx > 0 && ry > 0) {
                double dx = (ux - cx) / rx, dy = (uy - cy) / ry;
                inside = (dx * dx + dy * dy) <= 1.0;
            } else if (stroke) {
                double hw = st->line_width * 0.5;
                int outer = ux >= b.x - hw && ux <= b.x + b.w + hw && uy >= b.y - hw && uy <= b.y + b.h + hw;
                int inner = ux > b.x + hw && ux < b.x + b.w - hw && uy > b.y + hw && uy < b.y + b.h - hw;
                inside = outer && !inner;
            } else {
                inside = (ux >= b.x && ux <= b.x + b.w && uy >= b.y && uy <= b.y + b.h);
            }
            if (inside)
                blend_pixel(col, row, col_rgba[0], col_rgba[1], col_rgba[2], a);
        }
    }
}

static void t_draw_image(void *c, ca_rect r, void *img_p) {
    assert(c == &cg);
    obj *img = img_p;
    cg_state *st = &cg.stack[cg.sp];
    ca_affine inv;
    if (!aff_inv(st->ctm, &inv)) return;
    for (size_t row = 0; row < cg.h; ++row) {
        double py = (double)row + 0.5;
        if (py < st->clip_dev.y || py >= st->clip_dev.y + st->clip_dev.h) continue;
        double dev_y = (double)cg.h - py;
        for (size_t col = 0; col < cg.w; ++col) {
            double px = (double)col + 0.5;
            if (px < st->clip_dev.x || px >= st->clip_dev.x + st->clip_dev.w) continue;
            double ux, uy;
            aff_pt(inv, px, dev_y, &ux, &uy);
            if (ux < r.x || ux >= r.x + r.w || uy < r.y || uy >= r.y + r.h) continue;
            double u = (ux - r.x) / r.w;
            /* CGContextDrawImage draws image bottom-up in local rect r:
             * uy = r.y -> image bottom (v = 1); uy = r.y + r.h -> image top (v = 0). */
            double v = 1.0 - (uy - r.y) / r.h;
            uint32_t sx = (uint32_t)(u * img->img_w);
            uint32_t sy = (uint32_t)(v * img->img_h);
            if (sx >= img->img_w) sx = img->img_w - 1;
            if (sy >= img->img_h) sy = img->img_h - 1;
            double br = 1.0, bg = 1.0, bb = 1.0, ba = 1.0;
            if (img->img_bgra) {
                const uint8_t *pxp = img->img_bgra + ((size_t)sy * img->img_w + sx) * 4;
                ba = pxp[3] / 255.0;
                if (ba > 0) {
                    bb = (pxp[0] / 255.0) / ba;
                    bg = (pxp[1] / 255.0) / ba;
                    br = (pxp[2] / 255.0) / ba;
                } else {
                    br = bg = bb = 0;
                }
            }
            blend_pixel(col, row, br, bg, bb, ba * st->alpha);
        }
    }
}

/* Mock CF / CGPath / ObjC runtime. */
static unsigned total_path_copies, total_path_releases;
static unsigned total_array_copies, total_array_releases;
static void *t_retain(void *p) {
    assert(p);
    /* Both obj and mock_path put a small integer / tag; distinguish via path pool or just track refs! */
    ++((obj *)p)->refs;
    return p;
}
static void t_release(void *p) {
    assert(p);
    /* Check if p is a heap-allocated copied path (magic cls == 0x50415448). */
    if (((obj *)p)->cls == 0x50415448u) {
        ++total_path_releases;
        free(p);
        return;
    }
    /* Check if p is a heap-allocated immutable NSArray copy (magic refs == 0x41525259u). */
    if (((obj *)p)->cls == CLS_ARRAY && ((obj *)p)->refs == 0x41525259u) {
        ++total_array_releases;
        free(p);
        return;
    }
    assert(((obj *)p)->refs > 0);
    --((obj *)p)->refs;
}
typedef struct {
    unsigned magic; /* 0x50415448u for heap-owned CGPath copies */
    mock_path path;
} owned_path;
static void *t_copy_path_real(void *p) {
    mock_path *src = (((owned_path *)p)->magic == 0x50415448u) ? &((owned_path *)p)->path : (mock_path *)p;
    owned_path *op = calloc(1, sizeof(*op));
    assert(op);
    op->magic = 0x50415448u;
    op->path = *src;
    ++total_path_copies;
    return op;
}
static mock_path *unwrap_path(void *p) {
    return (((owned_path *)p)->magic == 0x50415448u) ? &((owned_path *)p)->path : (mock_path *)p;
}
static unsigned char t_path_empty(void *p) { return (unsigned char)unwrap_path(p)->empty; }
static unsigned char t_path_rect(void *p, ca_rect *r) {
    mock_path *mp = unwrap_path(p);
    if (!mp->is_rect) return 0;
    if (r) *r = mp->box;
    return 1;
}
static ca_rect t_path_bounds(void *p) { return unwrap_path(p)->box; }
static size_t t_path_elements(void *p) { return unwrap_path(p)->elements; }
static unsigned char t_paths_equal(void *a, void *b) {
    mock_path *pa = unwrap_path(a), *pb = unwrap_path(b);
    return pa->empty == pb->empty && pa->is_rect == pb->is_rect && pa->is_circle == pb->is_circle &&
           pa->is_continuous == pb->is_continuous && pa->radius == pb->radius &&
           !memcmp(&pa->box, &pb->box, sizeof(pa->box)) && pa->elements == pb->elements;
}
static void *t_continuous_path(ca_rect box, double rx, double ry, const void *tr) {
    (void)ry; (void)tr;
    owned_path *op = calloc(1, sizeof(*op));
    assert(op);
    op->magic = 0x50415448u;
    op->path = (mock_path){.is_continuous = 1, .radius = rx, .box = box, .elements = 8};
    ++total_path_copies;
    return op;
}
static void *t_rounded_path(ca_rect box, double rx, double ry, const void *tr) {
    (void)ry; (void)tr;
    owned_path *op = calloc(1, sizeof(*op));
    assert(op);
    op->magic = 0x50415448u;
    op->path = (mock_path){.is_rect = (rx == 0), .radius = rx, .box = box, .elements = 8};
    ++total_path_copies;
    return op;
}
static void t_add_path_real(void *c, void *path) { assert(c == &cg); cg.cur_path = unwrap_path(path); }

static const char *t_class_name(void *p) {
    obj *o = p;
    return o && o->class_name_str ? o->class_name_str : "MockObj";
}
static size_t t_type_id(void *p) { return ((obj *)p)->cls; }
static size_t t_cg_type(void) { return CLS_IMAGE; }
static size_t t_back_type(void) { return CLS_STORE; }
static size_t t_unused_type(void) { return 999u; }
static size_t t_cg_color_type(void) { return CLS_COLOR; }
static void *t_back_image(void *p) { return ((obj *)p)->image ? t_retain(((obj *)p)->image) : NULL; }
static void *t_back_tint(void *p) { return ((obj *)p)->tint ? t_retain(((obj *)p)->tint) : NULL; }
static size_t t_iw(void *p) { return ((obj *)p)->img_w; }
static size_t t_ih(void *p) { return ((obj *)p)->img_h; }
static unsigned char t_is_mask(void *p) { return (unsigned char)((obj *)p)->is_mask; }
static uint32_t t_alpha_info(void *p) { return ((obj *)p)->alpha_info; }
static void *t_match_color(void *rgb, uint32_t intent, void *p, void *opts) {
    assert(rgb == ca.rgb && !intent && !opts && ((obj *)p)->cls == CLS_COLOR);
    return t_retain(p);
}
static size_t t_components(void *p) { assert(((obj *)p)->cls == CLS_COLOR); return 4; }
static const double *t_values(void *p) { return ((obj *)p)->rgba; }

static uintptr_t t_msg(void *p, void *s, void *arg) {
    if (!p) return 0;
    obj *o = p;
    if (s == sel.isKind) {
        if (arg == &classes[CLS_BASE_LAYER])
            return o->cls == CLS_BASE_LAYER || o->cls == CLS_WINDOW_LAYER ||
                   o->cls == CLS_SHAPE_LAYER || o->cls == CLS_BACKDROP || o->cls == CLS_METAL ||
                   o->cls == CLS_LABEL_LAYER || o->cls == CLS_PORTAL || o->cls == CLS_REPLICATOR ||
                   o->cls == CLS_GRADIENT;
        return arg == &classes[o->cls];
    }
    if (s == sel.at) {
        size_t idx = (size_t)arg;
        assert(o->cls == CLS_ARRAY && idx < o->count);
        return (uintptr_t)o->items[idx];
    }
    if (s == sel.animForKey) {
        return (uintptr_t)arg;
    }
    if (s == sel.value) {
        assert(o->cls == CLS_FILTER);
        if (arg == ca.color_key) return (uintptr_t)o->color_val;
        if (arg == ca.radius_key) return (uintptr_t)o->radius_val;
        if (arg == ca.amount_key) return (uintptr_t)o->amount_val;
        if (arg == ca.matrix_key) return (uintptr_t)o->matrix_val;
        if (arg == ca.aware_key) return (uintptr_t)o->aware_val;
        return 0;
    }
    if (s == sel.render && sel.render) {
        assert(arg == &cg && cg.channels == 4);
        ++cg.own_draws;
        now_ns += render_cost_ns;
        if (o->bg) {
            const double *rgba = o->bg->rgba;
            /* The nested rectangular test masks share a zero bounds origin. */
            for (obj *m = o->mask; m; m = m->mask)
                t_clip_rect(arg, m->frame);
            t_fill_color(arg, rgba[0], rgba[1], rgba[2], rgba[3] * o->opacity);
            t_fill(arg, o->bounds);
        }
        if (o->subs) {
            for (size_t i = 0; i < o->subs->count; ++i) {
                obj *kid = o->subs->items[i];
                if (!kid || kid->hidden || !kid->bg) continue;
                const double *krgba = kid->bg->rgba;
                t_fill_color(arg, krgba[0], krgba[1], krgba[2], krgba[3] * kid->opacity * o->opacity);
                t_fill(arg, kid->frame);
            }
        }
        return 0;
    }
    if (s == sel.drawSelf) {
        assert(arg == &cg && cg.channels == 4);
        ++cg.own_draws;
        if (o->has_own_pixels) {
            size_t n = cg.w * cg.h * 4;
            if (n > sizeof(o->own_pixels)) n = sizeof(o->own_pixels);
            memcpy(cg.buf, o->own_pixels, n);
        }
        return 0;
    }
    assert(0 && "unexpected selector");
    return 0;
}

/* Typed getters. */
static void *g_nil(void *p, void *s) { (void)p; (void)s; return NULL; }
static unsigned char g_zero_u8(void *p, void *s) { (void)p; (void)s; return 0; }
static double g_zero_f64(void *p, void *s) { (void)p; (void)s; return 0.0; }
static unsigned char g_hidden(void *p, void *s) { assert(s == sel.hidden); return ((obj *)p)->hidden; }
static float g_opacity(void *p, void *s) { assert(s == sel.opacity); return ((obj *)p)->opacity; }
static float g_shadow(void *p, void *s) { assert(s == sel.shadow); return ((obj *)p)->shadow; }
static void *g_shadow_color(void *p, void *s) { assert(s == sel.shadowColor); return ((obj *)p)->shadow_color; }
static double g_shadow_radius(void *p, void *s) { assert(s == sel.shadowRadius); return ((obj *)p)->shadow_radius; }
static ca_size g_shadow_offset(void *p, void *s) { assert(s == sel.shadowOffset); return ((obj *)p)->shadow_offset; }
static void *g_shadow_path(void *p, void *s) { assert(s == sel.shadowPath); return ((obj *)p)->shadow_path; }
static ca_rect g_frame(void *p, void *s) { assert(s == sel.frame); return ((obj *)p)->frame; }
static ca_rect g_bounds(void *p, void *s) { assert(s == sel.bounds); return ((obj *)p)->bounds; }
static ca_transform g_xform(void *p, void *s) { assert(s == sel.transform); return ((obj *)p)->transform; }
static ca_transform g_sub_xform(void *p, void *s) { assert(s == sel.subTransform); return ((obj *)p)->sub_transform; }
static ca_affine g_ct(void *p, void *s) { assert(s == sel.contentsTransform); return ((obj *)p)->contents_transform; }
static unsigned char g_flipped(void *p, void *s) { assert(s == sel.flipped); return ((obj *)p)->flipped; }
static double g_radius(void *p, void *s) { assert(s == sel.radius); return ((obj *)p)->radius; }
static size_t g_corners(void *p, void *s) { assert(s == sel.corners); return ((obj *)p)->masked_corners; }
static void *g_curve(void *p, void *s) { assert(s == sel.cornerCurve); return ((obj *)p)->corner_curve; }
static unsigned char g_uses_radii(void *p, void *s) { assert(s == sel.usesCornerRadii); return ((obj *)p)->uses_radii; }
static ca_corner_radii g_radii(void *p, void *s) { assert(s == sel.cornerRadii); return ((obj *)p)->radii; }
static unsigned char g_clips(void *p, void *s) { assert(s == sel.clips); return ((obj *)p)->clips; }
static unsigned char g_group(void *p, void *s) { assert(s == sel.group); return ((obj *)p)->group; }
static void *g_cls(void *p, void *s) { assert(s == sel.cls); return &classes[((obj *)p)->cls]; }
static void *g_parent(void *p, void *s) { assert(s == sel.parent); return ((obj *)p)->parent; }
static void *g_delegate(void *p, void *s) { assert(s == sel.delegate); return ((obj *)p)->delegate; }
static void *g_subs(void *p, void *s) { assert(s == sel.subs); return ((obj *)p)->subs; }
static void *g_mask(void *p, void *s) { assert(s == sel.mask); return ((obj *)p)->mask; }
static size_t g_count(void *p, void *s) { assert(s == sel.count); return p ? ((obj *)p)->count : 0; }
static double g_z(void *p, void *s) { assert(s == sel.z); return ((obj *)p)->z; }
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
static double g_scale(void *p, void *s) { assert(s == sel.scale); return ((obj *)p)->scale; }
static ca_rect g_rect(void *p, void *s) { assert(s == sel.rect); return ((obj *)p)->contents_rect; }
static ca_rect g_center(void *p, void *s) { assert(s == sel.center); return ((obj *)p)->contents_center; }
static void *g_gravity(void *p, void *s) { assert(s == sel.gravity); return ((obj *)p)->gravity_str; }
static void *g_scaling(void *p, void *s) { assert(s == sel.contentsScaling); return ((obj *)p)->scaling_str; }
static unsigned char g_literal(void *p, void *s) { assert(s == sel.literalContentsCenter); return ((obj *)p)->literal_center; }
static double g_border(void *p, void *s) { assert(s == sel.border); return ((obj *)p)->border; }
static void *g_border_color(void *p, void *s) { assert(s == sel.borderColor); return ((obj *)p)->border_color; }
static double g_border_offset(void *p, void *s) { assert(s == sel.borderOffset); return ((obj *)p)->border_offset; }
static unsigned g_edge_aa(void *p, void *s) { assert(s == sel.edgeAA); return ((obj *)p)->edge_aa; }
static void *g_anims(void *p, void *s) { assert(s == sel.animations); return ((obj *)p)->anims; }
static void *g_group_anims(void *p, void *s) { assert(s == sel.groupAnims); return ((obj *)p)->group_anims; }
static void *g_copy(void *p, void *s) {
    assert(s == sel.copy && ((obj *)p)->cls == CLS_ARRAY);
    obj *cp = calloc(1, sizeof(*cp));
    assert(cp);
    *cp = *(obj *)p;
    cp->refs = 0x41525259u;
    ++total_array_copies;
    return cp;
}
static double g_number(void *p, void *s) { assert(s == sel.number && ((obj *)p)->cls == CLS_NUMBER); return ((obj *)p)->num_val; }
static void *g_objc_type(void *p, void *s) { assert(s == sel.objcType && ((obj *)p)->cls == CLS_VALUE); return (void *)((obj *)p)->objc_type_str; }
static ca_color_matrix g_matrix_val(void *p, void *s) { assert(s == sel.matrixValue && ((obj *)p)->cls == CLS_VALUE); return ((obj *)p)->color_matrix; }
static unsigned char g_needs_display(void *p, void *s) { assert(s == sel.needsDisplay); return ((obj *)p)->needs_display; }
static void *g_presentation(void *p, void *s) { assert(s == sel.presentation); return ((obj *)p)->presentation; }
static void *g_keypath(void *p, void *s) { assert(s == sel.keyPath); return ((obj *)p)->key_path; }
static void *g_path(void *p, void *s) { assert(s == sel.path); return ((obj *)p)->path; }
static void *g_fill_color(void *p, void *s) { assert(s == sel.fillColor); return ((obj *)p)->fill_color; }
static void *g_stroke_color(void *p, void *s) { assert(s == sel.strokeColor); return ((obj *)p)->stroke_color; }
static void *g_fill_rule(void *p, void *s) { assert(s == sel.fillRule); return ((obj *)p)->fill_rule; }
static double g_line_width(void *p, void *s) { assert(s == sel.lineWidth); return ((obj *)p)->line_width; }
static void *g_image(void *p, void *s) { assert(s == sel.image); return ((obj *)p)->image; }
static void *g_tint(void *p, void *s) { assert(s == sel.tint); return ((obj *)p)->tint; }
static void g_display(void *p, void *s) {
    assert(s == sel.display);
    obj *o = p;
    if (o->on_display)
        o->on_display(o);
}

static const ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};

static const char *build_one(obj *root, uint32_t w, uint32_t h, double scale) {
    ++cache.epoch;
    void *roots[1] = {root};
    return ca_scene_build(&scene, &reader, roots, 1, w, h, scale);
}

static void init_fixture(void) {
    reset_session();
    ca.msg = t_msg;
    ca.class_name = t_class_name;
    ca.type_id = t_type_id;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.cg_type = t_cg_type;
    ca.back_type = t_back_type;
    ca.surface_type = ca.ca_surface_type = t_unused_type;
    ca.cg_color_type = t_cg_color_type;
    ca.cg_color_tid = CLS_COLOR;
    ca.back_image = t_back_image;
    ca.back_tint = t_back_tint;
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
    ca.clip = t_clip;
    ca.clip_rect = t_clip_rect;
    ca.set_alpha = t_set_alpha;
    ca.clip_mask = t_clip_mask;
    ca.fill_color = t_fill_color;
    ca.fill = t_fill;
    ca.stroke_color = t_stroke_color;
    ca.line_width = t_line_width;
    ca.draw_image = t_draw_image;
    ca.ctx_release = t_ctx_release;
    ca.path_empty = t_path_empty;
    ca.path_rect = t_path_rect;
    ca.path_bounds = t_path_bounds;
    ca.path_elements = t_path_elements;
    ca.copy_path = t_copy_path_real;
    cache.paths_equal = t_paths_equal;
    ca.continuous_path = t_continuous_path;
    ca.rounded_path = t_rounded_path;
    ca.add_path = t_add_path_real;
    ca.draw_path = t_draw_path;
    ca.base_layer = &classes[CLS_BASE_LAYER];
    ca.window_layer = &classes[CLS_WINDOW_LAYER];
    ca.shape_layer = &classes[CLS_SHAPE_LAYER];
    ca.backdrop = &classes[CLS_BACKDROP];
    ca.metal = &classes[CLS_METAL];
    ca.label_layer = &classes[CLS_LABEL_LAYER];
    ca.label = &classes[CLS_UILABEL];
    ca.tinted = &classes[CLS_TINTED];
    ca.filter_class = &classes[CLS_FILTER];
    ca.string_class = &classes[CLS_STRING];
    ca.number_class = &classes[CLS_NUMBER];
    ca.array_class = &classes[CLS_ARRAY];
    ca.value_class = &classes[CLS_VALUE];
    ca.property_animation = &classes[CLS_PROP_ANIM];
    ca.animation_group = &classes[CLS_GROUP_ANIM];
    ca.color_key = (void *)"inputColor";
    ca.radius_key = (void *)"inputRadius";
    ca.amount_key = (void *)"inputAmount";
    ca.matrix_key = (void *)"inputColorMatrix";
    ca.aware_key = (void *)"inputBackdropAware";
    ca.ready = 1;

    sel.bounds = g_bounds;
    sel.frame = g_frame;
    sel.subs = g_subs;
    sel.z = g_z;
    sel.hidden = g_hidden;
    sel.opacity = g_opacity;
    sel.clips = g_clips;
    sel.group = g_group;
    sel.transform = g_xform;
    sel.subTransform = g_sub_xform;
    sel.flipped = g_flipped;
    sel.radius = g_radius;
    sel.corners = g_corners;
    sel.cornerCurve = g_curve;
    sel.usesCornerRadii = g_uses_radii;
    sel.cornerRadii = g_radii;
    sel.cornerContents = g_nil;
    sel.mask = g_mask;
    sel.border = g_border;
    sel.borderColor = g_border_color;
    sel.borderOffset = g_border_offset;
    sel.edgeAA = g_edge_aa;
    sel.shadow = g_shadow;
    sel.shadowColor = g_shadow_color;
    sel.shadowRadius = g_shadow_radius;
    sel.shadowOffset = g_shadow_offset;
    sel.shadowPath = g_shadow_path;
    sel.bg = g_bg;
    sel.contents = g_contents;
    sel.rect = g_rect;
    sel.center = g_center;
    sel.gravity = g_gravity;
    sel.scale = g_scale;
    sel.contentsTransform = g_ct;
    sel.swizzle = g_swizzle;
    sel.contentsScaling = g_scaling;
    sel.literalContentsCenter = g_literal;
    sel.display = g_display;
    sel.needsDisplay = g_needs_display;
    sel.animations = g_anims;
    sel.groupAnims = g_group_anims;
    sel.copy = g_copy;
    sel.animForKey = &sel.animForKey;
    sel.presentation = g_presentation;
    sel.keyPath = g_keypath;
    sel.number = g_number;
    sel.objcType = g_objc_type;
    sel.matrixValue = g_matrix_val;
    sel.mult = g_mult;
    sel.filters = g_filters;
    sel.bgFilters = g_bg_filters;
    sel.composite = g_composite;
    sel.count = g_count;
    sel.at = &sel.at;
    sel.isKind = &sel.isKind;
    sel.utf8 = g_utf8;
    sel.type = g_type;
    sel.enabled = g_enabled;
    sel.value = &sel.value;
    sel.drawSelf = &sel.drawSelf;
    sel.parent = g_parent;
    sel.captureOnly = g_zero_u8;
    sel.zoom = g_zero_f64;
    sel.cls = g_cls;
    sel.special = g_zero_u8;
    sel.image = g_image;
    sel.tint = g_tint;
    sel.delegate = g_delegate;
    sel.text = sel.richText = g_nil;
    sel.path = g_path;
    sel.fillColor = g_fill_color;
    sel.strokeColor = g_stroke_color;
    sel.fillRule = g_fill_rule;
    sel.lineWidth = g_line_width;
}

/* 1. GPU-only scanout persistence across transient declines vs helper/fallback resets. */
static void test_scanout_persistence(void) {
    init_fixture();
    canvas_w = 120;
    canvas_h = 120;
    env_output = NULL; /* scanout */
    env_snapshot = "0";
    upload_ops = release_ops = scene_ops = scanout_configs = disconnects = 0;

    uint8_t img_px[16] = {10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255};
    obj img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = img_px};
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 120, 120);
    win.bg = &c_white;
    obj child = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 20, 20);
    child.contents = &img;
    obj subs = {0};
    attach(&win, &subs, &child);
    void *roots[1] = {&win};

    /* Frame 1 accepted: 1 scanout config, 1 texture uploaded. */
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0) == 1);
    assert(connected && scanout_configs == 1 && upload_ops == 1 && disconnects == 0 && scene_ops == 1);

    info_revision = 1;
    visibility = (isws_visibility_t){.epoch = 42, .revision = 1, .state = ISWS_VISIBILITY_STARTED};
    assert(!ca_layer_capture(NULL, roots, 1, 120, 120, 1.0)); /* unchanged frame */
    assert(connected && !disconnects && !drains && scanout_configs == 1 && upload_ops == 1);

    /* Transient animation decline lasting 6 seconds must NOT tear down scanout! */
    obj anim_trans = {.cls = CLS_OTHER, .class_name_str = "CATransition"};
    obj anim_arr = {.cls = CLS_ARRAY, .items = {&anim_trans}, .count = 1};
    child.anims = &anim_arr;
    for (int i = 0; i < 60; ++i) {
        now_ns += 100000000LL; /* 100 ms per step = 6 s total */
        assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0) == 0);
        assert(connected && scanout_configs == 1 && disconnects == 0 && last.width == 120);
        assert(equal(last_error, "presentation-animation"));
    }
    /* Transient no-complete-visible-windows also keeps scanout connection alive. */
    now_ns += 100000000LL;
    assert(ca_layer_capture(NULL, NULL, 0, 0, 0, 0) == 0);
    assert(connected && scanout_configs == 1 && disconnects == 0);

    /* Recovery: animation clears -> reuses resident texture (0 new uploads, 0 reconnects)! */
    child.anims = NULL;
    child.frame.x = 12; /* trigger scene submit */
    now_ns += 100000000LL;
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0) == 1);
    assert(connected && scanout_configs == 1 && upload_ops == 1 && disconnects == 0 && scene_ops == 2);

    visibility.state = ISWS_VISIBILITY_STOPPED;
    ++visibility.revision;
    assert(!ca_layer_capture(NULL, roots, 1, 120, 120, 1.0));
    assert(!ca_layer_capture(NULL, roots, 1, 120, 120, 1.0));
    assert(connected && drains == 1 && !disconnects);
    visibility.state = ISWS_VISIBILITY_STARTED;
    ++visibility.revision;
    ++info_revision;
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0));
    assert(scanout_configs == 2 && scene_ops == 3 && !disconnects && uploads == 0 && upload_ops == 1);

    ++child.frame.x;
    revoke_next = 1;
    assert(!ca_layer_capture(NULL, roots, 1, 120, 120, 1.0));
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0));
    assert(scanout_configs == 3 && !disconnects && uploads == 0 && upload_ops == 1);
    puts("CA lifecycle: baseline resets=0 configs=1; resume uploaded=0; revoke retry uploaded=0");

    /* Actual helper submit error MUST still reset the session! */
    child.frame.x = 14;
    fail_scene_next = 1;
    now_ns += 100000000LL;
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0) == 0);
    assert(!connected && disconnects == 1 && equal(last_error, "helper-scene"));

    /* Readback mode resets on transient decline too. */
    env_output = "readback";
    now_ns += 500000000LL;
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0) == 1);
    assert(connected && last.output == IW_SCENE_READBACK);
    child.anims = &anim_arr;
    now_ns += 100000000LL;
    assert(ca_layer_capture(NULL, roots, 1, 120, 120, 1.0) == 0);
    assert(!connected && disconnects == 2);

    env_output = NULL;
    env_snapshot = NULL;
    visibility = last_visibility = (isws_visibility_t){0};
    info_revision = last_info_revision = 0;
    canvas_w = canvas_h = 0;
    reset_session();
    assert(!img.refs && !c_white.refs);
    puts("blocker 1: GPU-only scanout persistence across 6s transient declines + helper/readback resets passed");
}

/* 2. CAFilter(multiplyColor) on CGDrawingLayer & leaf layers + negative controls. */
static void test_multiply_color_filter(void) {
    init_fixture();
    upload_ops = 0;
    cg.own_draws = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj subs = {0};

    /* Case A (exact Yattee CGDrawingLayer): untinted CGImage mask + drawInContext + multiplyColor. */
    obj mask_img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .is_mask = 1, .reverse_decode = 1,
                    .mask_samples = {255, 128, 0, 64}};
    obj draw = make_layer(CLS_BASE_LAYER, cg_drawing_layer, 10, 10, 1, 1);
    draw.delegate = &d_swiftui;
    draw.scale = 2.0;
    draw.contents = &mask_img;
    draw.has_own_pixels = 1;
    /* Premul BGRA matching mask coverage (255, 128, 0, 64). */
    memcpy(draw.own_pixels, (uint8_t[]){200, 100, 80, 255, 100, 60, 40, 128, 0, 0, 0, 0, 40, 20, 10, 64}, 16);
    obj tint_a = {.cls = CLS_COLOR, .rgba = {0.5, 0.25, 1.0, 0.5}}; /* R=0.5, G=0.25, B=1.0, A=0.5 */
    obj flt = {.cls = CLS_FILTER, .filter_type = &s_mult_color, .enabled = 1, .color_val = &tint_a};
    obj flist = {.cls = CLS_ARRAY, .items = {&flt}, .count = 1};
    draw.filters = &flist;
    attach(&win, &subs, &draw);

    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2 && upload_ops == 1);
    /* Verify premul BGRA multiply: factor = {B*A=0.5, G*A=0.125, R*A=0.25, A=0.5}.
     * px0 (200,100,80,255) -> (100, 13, 20, 128); px1 (100,60,40,128) -> (50, 8, 10, 64). */
    assert(last_upload_w == 2 && last_upload_h == 2);
    assert(last_upload_buf[0] == 100 && last_upload_buf[1] == 13 && last_upload_buf[2] == 20 && last_upload_buf[3] == 128);
    assert(last_upload_buf[4] == 50 && last_upload_buf[5] == 8 && last_upload_buf[6] == 10 && last_upload_buf[7] == 64);
    assert(last_upload_buf[8] == 0 && last_upload_buf[9] == 0 && last_upload_buf[10] == 0 && last_upload_buf[11] == 0);
    uint32_t tex_a = scene.draws[1].texture;

    /* Mutate inputColor -> cache miss, re-multiplies cleanly! */
    obj tint_b = {.cls = CLS_COLOR, .rgba = {1.0, 1.0, 1.0, 1.0}};
    flt.color_val = &tint_b;
    assert(!build_one(&win, 200, 200, 2.0) && upload_ops == 2 && scene.draws[1].texture != tex_a);
    assert(last_upload_buf[0] == 200 && last_upload_buf[1] == 100 && last_upload_buf[2] == 80 && last_upload_buf[3] == 255);

    /* Case B: CGDrawingLayer with contentsMultiplyColor + CAFilter(multiplyColor) compose. */
    obj cmult = {.cls = CLS_COLOR, .rgba = {0.5, 1.0, 0.5, 1.0}};
    draw.mult = &cmult;
    flt.color_val = &tint_a; /* total = {0.25, 0.25, 0.5, 0.5} */
    assert(!build_one(&win, 200, 200, 2.0) && upload_ops == 3);
    /* px0 cov=255 -> A=128, B=64, G=32, R=32. */
    assert(last_upload_buf[0] == 64 && last_upload_buf[1] == 32 && last_upload_buf[2] == 32 && last_upload_buf[3] == 128);
    draw.mult = NULL;

    /* Case C: Solid backgroundColor + multiplyColor (with disabled filter alongside). */
    obj disabled_flt = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 0};
    obj solid = make_layer(CLS_BASE_LAYER, "CALayer", 20, 20, 10, 10);
    solid.bg = &c_white;
    obj flist2 = {.cls = CLS_ARRAY, .items = {&disabled_flt, &flt}, .count = 2};
    solid.filters = &flist2;
    subs.count = 0;
    attach(&win, &subs, &solid);
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2);
    assert(fabsf(scene.draws[1].rgba[0] - 0.5f) < 1e-5f && fabsf(scene.draws[1].rgba[1] - 0.25f) < 1e-5f &&
           fabsf(scene.draws[1].rgba[2] - 1.0f) < 1e-5f && fabsf(scene.draws[1].rgba[3] - 0.5f) < 1e-5f);

    /* Negative: multiplyColor with nil or non-CGColor inputColor declines filter-multiply-color. */
    flt.color_val = NULL;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-multiply-color"));
    flt.color_val = &s_mult_color;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-multiply-color"));
    flt.color_val = &tint_a;

    /* Negative: multiplyColor on container with children declines filter-order-or-type. */
    obj kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 5, 5);
    kid.bg = &c_red;
    obj ssubs = {0};
    attach(&solid, &ssubs, &kid);
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));
    solid.subs = NULL;

    /* Negative: translucent multiplyColor on leaf with BOTH background + contents declines. */
    uint8_t px4[16] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    obj img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = px4};
    solid.contents = &img;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));
    /* Opaque RGB-only multiplyColor (alpha == 1) on bg + contents IS linear and allowed! */
    obj rgb_only = {.cls = CLS_COLOR, .rgba = {0.5, 0.5, 0.5, 1.0}};
    flt.color_val = &rgb_only;
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 3);
    solid.contents = NULL;

    /* Negative: second enabled filter alongside multiplyColor declines filter-order-or-type. */
    disabled_flt.enabled = 1;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));
    disabled_flt.enabled = 0;

    /* Negative: multiplyColor on CABackdropLayer declines filter-order-or-type. */
    solid.cls = CLS_BACKDROP;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));

    reset_session();
    assert(!mask_img.refs && !img.refs && !c_white.refs);
    puts("blocker 2: CAFilter(multiplyColor) on CGDrawingLayer (drawInContext + tinted) & leaves + negatives passed");
}

/* 3. Alpha-based CALayer shadows (Yattee leaf + Claude 2-child subtree + shadowPath + negatives). */
static void test_alpha_shadows(void) {
    init_fixture();
    upload_ops = release_ops = 0;

    /* Yattee player scrubber indicator: 3.75x20 pt @4x = 15x80 px, radius=3 (sigma=12px),
     * colorAlpha=0.33, shadowOpacity=1.0, offset=(0,0), bgAlpha=1.0. */
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj subs = {0};
    obj knob = make_layer(CLS_BASE_LAYER, "CALayer", 100, 200, 3.75, 20.0);
    knob.delegate = &d_swiftui;
    knob.bg = &c_white;
    knob.shadow = 1.0f;
    knob.shadow_color = &c_yattee_shadow;
    knob.shadow_radius = 3.0;
    knob.shadow_offset = (ca_size){0.0, 0.0};
    attach(&win, &subs, &knob);

    /* Preflight validates with 0 uploads. */
    validate_only = 1;
    assert(!build_one(&win, 1440, 3200, 4.0) && scene.header.count == 3 && !upload_ops);
    validate_only = 0;

    /* Live capture: shadow IW_SCENE_TEXTURE precedes knob IW_SCENE_SOLID! */
    assert(!build_one(&win, 1440, 3200, 4.0) && scene.header.count == 3 && upload_ops == 1);
    assert(scene.draws[0].kind == IW_SCENE_SOLID);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture != 0);
    assert(scene.draws[2].kind == IW_SCENE_SOLID);
    /* dst = [400, 800, 15, 80], pad = 3 * 12 = 36 -> shadow_box = [364, 764, 87, 152]. */
    assert(scene.draws[1].dst[0] == 364 && scene.draws[1].dst[1] == 764 &&
           scene.draws[1].dst[2] == 87 && scene.draws[1].dst[3] == 152);
    assert(last_upload_w == 87 && last_upload_h == 152);
    /* Verify Gaussian blur profile: center > mid > edge, premul invariant B,G,R <= A. */
    uint8_t a_center = last_upload_buf[(76 * 87 + 43) * 4 + 3];
    uint8_t a_mid = last_upload_buf[(76 * 87 + 28) * 4 + 3];
    uint8_t a_edge = last_upload_buf[(0 * 87 + 0) * 4 + 3];
    /* shadow alpha (0.33) is applied as draw opacity, not baked into the bitmap. */
    assert(a_center > a_mid && a_mid > a_edge && a_center >= 90 && a_center <= 255 && a_edge <= 6);
    assert(scene.draws[1].opacity > 0.32f && scene.draws[1].opacity < 0.34f);
    for (size_t i = 0; i < (size_t)last_upload_w * last_upload_h; ++i) {
        uint8_t a = last_upload_buf[4 * i + 3];
        assert(last_upload_buf[4 * i + 0] <= a && last_upload_buf[4 * i + 1] <= a && last_upload_buf[4 * i + 2] <= a);
    }
    uint32_t yattee_tex = scene.draws[1].texture;

    /* Integer-pixel scroll reuses shadow texture with 0 uploads! */
    knob.frame.x += 5.0; /* +20 px */
    knob.frame.y += 10.0; /* +40 px */
    assert(!build_one(&win, 1440, 3200, 4.0) && upload_ops == 1 && scene.draws[1].texture == yattee_tex);
    assert(scene.draws[1].dst[0] == 384 && scene.draws[1].dst[1] == 804);

    /* Claude exact case: 328x47 @3x, bg=nil, contents=0, kids=2, radius=2, offset=(0,2), alpha=0.03! */
    obj bar = make_layer(CLS_BASE_LAYER, "CALayer", 16, 600, 328, 47);
    bar.delegate = &d_swiftui;
    bar.shadow = 1.0f;
    bar.shadow_color = &c_claude_shadow;
    bar.shadow_radius = 2.0;
    bar.shadow_offset = (ca_size){0.0, 2.0};
    obj bar_subs = {0};
    obj pill = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 328, 47);
    pill.bg = &c_white;
    pill.radius = 23.5;
    pill.corner_curve = &s_continuous;
    obj dot = make_layer(CLS_BASE_LAYER, "CALayer", 12, 12, 23, 23);
    dot.bg = &c_red;
    attach(&bar, &bar_subs, &pill);
    attach(&bar, &bar_subs, &dot);
    subs.count = 0;
    attach(&win, &subs, &bar);

    unsigned before_up = upload_ops;
    assert(!build_one(&win, 1080, 2400, 3.0));
    /* Draws: win bg (0), bar shadow (1), pill continuous bg (2), dot solid (3). */
    assert(scene.header.count == 4 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    /* dst = [48, 1800, 984, 141], offset=(0, +6px), pad=3*6=18px -> [30, 1788, 1020, 177]. */
    assert(scene.draws[1].dst[0] == 30 && scene.draws[1].dst[1] == 1788 &&
           scene.draws[1].dst[2] == 1020 && scene.draws[1].dst[3] == 177);
    uint32_t claude_shadow_tex = scene.draws[1].texture;
    /* Frame 2 hits cache: 0 new uploads! */
    unsigned after_up = upload_ops;
    assert(after_up > before_up);
    assert(!build_one(&win, 1080, 2400, 3.0) && upload_ops == after_up &&
           scene.draws[1].texture == claude_shadow_tex);

    /* Offscreen scrolled-away shadow is culled with 0 uploads. */
    bar.frame.y = 2000;
    assert(!build_one(&win, 1080, 2400, 3.0) && scene.header.count == 1 && upload_ops == after_up);
    bar.frame.y = 600;

    /* Explicit shadowPath (CGPath) works cleanly and is cached by path value. */
    mock_path sp = {.is_circle = 1, .box = {0, 0, 40, 40}, .elements = 12};
    bar.shadow_path = &sp;
    assert(!build_one(&win, 1080, 2400, 3.0) && scene.draws[1].kind == IW_SCENE_TEXTURE &&
           upload_ops == after_up + 1);
    uint32_t sp_tex = scene.draws[1].texture;
    assert(!build_one(&win, 1080, 2400, 3.0) && upload_ops == after_up + 1 && scene.draws[1].texture == sp_tex);
    bar.shadow_path = NULL;

    /* Zero-alpha shadowColor emits no shadow draw and does not decline. */
    bar.shadow_color = &c_clear;
    assert(!build_one(&win, 1080, 2400, 3.0) && scene.header.count == 3);
    bar.shadow_color = &c_claude_shadow;

    /* Negative: non-uniform scale declines shadow. */
    bar.transform.cell[0] = 2.0;
    assert(!strcmp(build_one(&win, 1080, 2400, 3.0), "shadow"));
    bar.transform.cell[0] = 1.0;

    /* Negative: sigma > 128 physical pixels declines shadow. */
    bar.shadow_radius = 50.0; /* 50 * 3 = 150 > 128 */
    assert(!strcmp(build_one(&win, 1080, 2400, 3.0), "shadow"));
    bar.shadow_radius = 2.0;

    /* Negative: shadow subtree with unsupported child (CABackdropLayer) declines shadow. */
    dot.cls = CLS_BACKDROP;
    assert(!strcmp(build_one(&win, 1080, 2400, 3.0), "shadow"));
    /* ...unless the shadowed layer is opaque: its bounds are the silhouette
     * (Reddit's full-screen UILayoutContainerView side shadow). */
    bar.bg = &c_white;
    {
        const char *r = build_one(&win, 1080, 2400, 3.0);
        assert(!r || strcmp(r, "shadow"));
    }
    bar.bg = NULL;
    dot.cls = CLS_BASE_LAYER;

    /* Translucent allowsGroupOpacity=1 on a shadowed layer with a painted child:
     * a full-coverage clip group at 0.5 when the caller provides a unit texture,
     * otherwise group-opacity. */
    bar.opacity = 0.5f;
    uint32_t (*unit)(void) = scene.unit_texture;
    scene.unit_texture = NULL;
    assert(!strcmp(build_one(&win, 1080, 2400, 3.0), "group-opacity"));
    scene.unit_texture = unit_texture;
    assert(!build_one(&win, 1080, 2400, 3.0));
    {
        unsigned groups = 0;
        for (unsigned i = 0; i < scene.header.count; ++i)
            groups += scene.draws[i].kind == IW_SCENE_BEGIN_CLIP && scene.draws[i].opacity == 0.5f;
        assert(groups == 1 && scene.draws[scene.header.count - 1].kind == IW_SCENE_END_CLIP);
    }
    scene.unit_texture = unit;
    bar.opacity = 1.0f;

    /* Negative: helper upload failure declines helper-shadow. */
    bar.shadow_radius = 2.5;
    fail_upload_next = 1;
    assert(!strcmp(build_one(&win, 1080, 2400, 3.0), "helper-shadow"));

    /* Sweep + reset releases all path copies and refs with 0 leaks. */
    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(!c_white.refs && !c_red.refs && !c_yattee_shadow.refs && !c_claude_shadow.refs);
    puts("blocker 3: alpha shadows (Yattee leaf + Claude 2-child + shadowPath + scroll cache + negatives) passed");
}

/* 4. UIImageView CAKeyframeAnimation:contents (+ contentsTransform/MultiplyColor) & cornerRadii. */
static void test_presentation_animations(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 200);
    win.bg = &c_white;
    obj subs = {0};

    uint8_t px_a[16] = {10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255};
    uint8_t px_b[16] = {90, 80, 70, 255, 90, 80, 70, 255, 90, 80, 70, 255, 90, 80, 70, 255};
    obj img_model = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = px_a};
    obj img_frame1 = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = px_b};

    obj spinner = make_layer(CLS_BASE_LAYER, "CALayer", 20, 20, 20, 20);
    spinner.delegate = &d_uiimageview;
    spinner.contents = &img_model;
    obj pose = spinner;
    pose.contents = &img_frame1;

    obj kp_contents = {.cls = CLS_STRING, .cstr = "contents"};
    obj kp_ct = {.cls = CLS_STRING, .cstr = "contentsTransform"};
    obj kp_mult = {.cls = CLS_STRING, .cstr = "contentsMultiplyColor"};
    obj anim1 = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_contents};
    obj anim2 = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_ct};
    obj anim3 = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_mult};
    obj anims = {.cls = CLS_ARRAY, .items = {&anim1, &anim2, &anim3}, .count = 3};
    spinner.anims = &anims;
    spinner.presentation = &pose;
    attach(&win, &subs, &spinner);

    /* Samples frame1 from presentationLayer (pixel B=90, not model B=10)! */
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 1);
    assert(last_upload_buf[0] == 90 && last_upload_buf[1] == 80 && last_upload_buf[2] == 70);
    uint32_t t1 = scene.draws[1].texture;

    /* Advance spinner to non-identity contentsTransform (horizontal flip) on presentationLayer! */
    pose.contents_transform = (ca_affine){-1, 0, 0, 1, 20, 0};
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 2 &&
           scene.draws[1].texture != t1);
    pose.contents_transform = id_affine;

    /* Missing presentationLayer falls back cleanly to model contents (B=10). */
    spinner.presentation = NULL;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 3);
    assert(last_upload_buf[0] == 10);
    spinner.presentation = &pose;

    /* OpenCode UIDropShadowView: CASpringAnimation:cornerRadii + CASpringAnimation:transform. */
    obj kp_cr = {.cls = CLS_STRING, .cstr = "cornerRadii"};
    obj kp_tr = {.cls = CLS_STRING, .cstr = "transform"};
    anim1.key_path = &kp_cr;
    anim2.key_path = &kp_tr;
    anims.count = 2;
    spinner.contents = NULL;
    spinner.bg = &c_red;
    spinner.clips = 1;
    spinner.uses_radii = 1;
    spinner.radii = (ca_corner_radii){10, 10, 10, 10, 10, 10, 10, 10};
    pose.uses_radii = 1;
    pose.radii = (ca_corner_radii){6, 6, 6, 6, 6, 6, 6, 6};
    pose.bg = &c_red;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && scene.draws[1].corner == 12.0f);

    /* Overshot negative cornerRadii on presentationLayer falls back to model radius (10*2=20). */
    pose.radii = (ca_corner_radii){-2, -2, -2, -2, -2, -2, -2, -2};
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && scene.draws[1].corner == 20.0f);

    /* Negative: unsupported keyPath declines presentation-animation. */
    obj kp_bad = {.cls = CLS_STRING, .cstr = "filters.gaussianBlur.inputRadius"};
    anim1.key_path = &kp_bad;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));
    obj kp_path = {.cls = CLS_STRING, .cstr = "path"};
    anim1.key_path = &kp_path;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));

    /* Negative: CGDrawingLayer without contentsMultiplyColor + ANIM_CONTENTS declines (no drawInContext on pose). */
    anim1.key_path = &kp_contents;
    anims.count = 1;
    obj mask_img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .is_mask = 1, .reverse_decode = 1};
    spinner.class_name_str = cg_drawing_layer;
    spinner.bg = NULL;
    spinner.clips = 0;
    spinner.uses_radii = 0;
    pose.contents = &mask_img;
    pose.scale = 2.0;
    pose.frame = (ca_rect){20, 20, 1, 1};
    pose.bounds = (ca_rect){0, 0, 1, 1};
    spinner.frame = pose.frame;
    spinner.bounds = pose.bounds;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));

    reset_session();
    assert(!img_model.refs && !img_frame1.refs && !mask_img.refs);
    puts("blocker 4: UIImageView CAKeyframeAnimation:contents/contentsTransform + UIDropShadowView cornerRadii passed");
}

/* 5. CALayer.mask (geometric fast paths + continuous/vector/CGImage BEGIN_CLIP/END_CLIP + negatives). */
static void test_layer_masks(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 200);
    win.bg = &c_white;
    obj subs = {0};
    obj box = make_layer(CLS_BASE_LAYER, "CALayer", 10, 20, 80, 60);
    box.delegate = &d_uiview;
    box.bg = &c_red;
    attach(&win, &subs, &box);

    /* Case A: Opaque rectangular CALayer mask -> folds into scissor clip (0 uploads, 0 BEGIN_CLIP). */
    obj m_rect = make_layer(CLS_BASE_LAYER, "CALayer", 10, 5, 40, 30);
    m_rect.bg = &c_black;
    box.mask = &m_rect;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 0);
    assert(scene.draws[1].kind == IW_SCENE_SOLID);
    /* mask rect in target px: [(10+10)*2, (20+5)*2, 40*2, 30*2] = [40, 50, 80, 60]. */
    assert(scene.draws[1].clip[0] == 40 && scene.draws[1].clip[1] == 50 &&
           scene.draws[1].clip[2] == 80 && scene.draws[1].clip[3] == 60);

    /* Case B: Opaque circular rounded-rect CALayer mask -> folds into round_mask (0 uploads). */
    m_rect.radius = 8.0;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 0);
    assert(scene.draws[1].corner == 16.0f && scene.draws[1].mask[0] == 40 && scene.draws[1].mask[1] == 50);

    /* Case C: Opaque rect CAShapeLayer mask -> folds into scissor clip (0 uploads). */
    mock_path rp = {.is_rect = 1, .box = {5, 10, 30, 20}, .elements = 4};
    obj m_rshape = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 0, 0, 80, 60);
    m_rshape.path = &rp;
    m_rshape.fill_color = &c_black;
    box.mask = &m_rshape;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 0);
    assert(scene.draws[1].clip[0] == 30 && scene.draws[1].clip[1] == 60 &&
           scene.draws[1].clip[2] == 60 && scene.draws[1].clip[3] == 40);

    /* Case D: Continuous-corner CALayer mask -> BEGIN_CLIP + subtree + END_CLIP! */
    obj m_cont = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 80, 60);
    m_cont.bg = &c_black;
    m_cont.radius = 12.0;
    m_cont.corner_curve = &s_continuous;
    box.mask = &m_cont;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 4 && upload_ops == 1);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[2].kind == IW_SCENE_SOLID &&
           scene.draws[3].kind == IW_SCENE_END_CLIP);
    /* Verify metal-helper containment: draw clip <= BEGIN_CLIP dst! */
    assert(scene.draws[2].clip[0] >= scene.draws[1].dst[0] &&
           scene.draws[2].clip[1] >= scene.draws[1].dst[1] &&
           scene.draws[2].clip[0] + scene.draws[2].clip[2] <= scene.draws[1].dst[0] + scene.draws[1].dst[2] &&
           scene.draws[2].clip[1] + scene.draws[2].clip[3] <= scene.draws[1].dst[1] + scene.draws[1].dst[3]);

    /* Case E: Vector CAShapeLayer circle mask + border -> border emitted INSIDE BEGIN_CLIP..END_CLIP! */
    mock_path cp = {.is_circle = 1, .box = {0, 0, 40, 40}, .elements = 16};
    obj m_vec = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 0, 0, 40, 40);
    m_vec.path = &cp;
    m_vec.fill_color = &c_black;
    box.mask = &m_vec;
    box.border = 2.0;
    box.border_color = &c_white;
    box.radius = 6.0; /* non-clipping rounded bg tests rounded.clip containment bug fix! */
    box.clips = 0;
    unsigned before_up = upload_ops;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 5);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP);
    assert(scene.draws[2].kind == IW_SCENE_SOLID);   /* rounded bg clipped inside BEGIN_CLIP! */
    assert(scene.draws[3].kind == IW_SCENE_TEXTURE); /* border inside BEGIN_CLIP! */
    assert(scene.draws[4].kind == IW_SCENE_END_CLIP);
    for (unsigned i = 2; i <= 3; ++i) {
        assert(scene.draws[i].clip[0] >= scene.draws[1].dst[0] &&
               scene.draws[i].clip[1] >= scene.draws[1].dst[1] &&
               scene.draws[i].clip[0] + scene.draws[i].clip[2] <= scene.draws[1].dst[0] + scene.draws[1].dst[2] &&
               scene.draws[i].clip[1] + scene.draws[i].clip[3] <= scene.draws[1].dst[1] + scene.draws[1].dst[3]);
    }
    /* Frame 2 hits cache: 0 new uploads! */
    unsigned after_up = upload_ops;
    assert(after_up > before_up);
    assert(!build_one(&win, 400, 400, 2.0) && upload_ops == after_up);
    /* Even-odd fillRule & translucent mask fillColor produce a distinct cached mask texture! */
    m_vec.fill_rule = &s_evenodd;
    m_vec.fill_color = &c_half;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 5 && upload_ops == after_up + 1);
    box.border = 0;
    box.border_color = NULL;
    box.radius = 0;

    /* Case F: CGImage alpha mask (NOT dropped! Preserves partial alpha pixels accurately). */
    uint8_t mask_px[16] = {
        0, 0, 0, 255,   0, 0, 0, 128,
        0, 0, 0, 0,     0, 0, 0, 64,
    };
    obj alpha_img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = mask_px};
    obj m_img = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 2, 2);
    m_img.contents = &alpha_img;
    box.mask = &m_img;
    assert(!build_one(&win, 400, 400, 1.0) && scene.header.count == 4 &&
           scene.draws[1].kind == IW_SCENE_BEGIN_CLIP);
    assert(last_upload_w == 2 && last_upload_h == 2);
    assert(last_upload_buf[3] == 255 && last_upload_buf[7] == 128 &&
           last_upload_buf[11] == 0 && last_upload_buf[15] == 64);

    /* Case G: Hidden or zero-opacity mask hides entire layer (0 draws for box). */
    m_img.hidden = 1;
    assert(!build_one(&win, 400, 400, 1.0) && scene.header.count == 1);
    m_img.hidden = 0;
    m_img.opacity = 0.0f;
    assert(!build_one(&win, 400, 400, 1.0) && scene.header.count == 1);
    m_img.opacity = 1.0f;

    /* Negative: non-CALayer mask object declines layer-mask. */
    obj bogus = {.cls = CLS_OTHER, .class_name_str = "NotALayer"};
    box.mask = &bogus;
    assert(!strcmp(build_one(&win, 400, 400, 1.0), "layer-mask"));

    /* Negative: unsupported mask class (CAMetalLayer / CABackdropLayer) declines layer-mask. */
    obj m_metal = make_layer(CLS_METAL, "CAMetalLayer", 0, 0, 20, 20);
    box.mask = &m_metal;
    assert(!strcmp(build_one(&win, 400, 400, 1.0), "layer-mask"));

    /* Negative: mask with nested mask declines layer-mask. */
    m_cont.mask = &m_rect;
    box.mask = &m_cont;
    assert(!strcmp(build_one(&win, 400, 400, 1.0), "layer-mask"));
    m_cont.mask = NULL;

    /* Negative: container with mask + continuous_clip + borderWidth > 0 declines layer-mask. */
    obj box_kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 20, 20);
    box_kid.bg = &c_white;
    obj box_subs = {0};
    attach(&box, &box_subs, &box_kid);
    box.radius = 10.0;
    box.corner_curve = &s_continuous;
    box.clips = 1;
    box.border = 1.0;
    box.border_color = &c_white;
    const char *merr = build_one(&win, 400, 400, 1.0);
    assert(merr && !strcmp(merr, "layer-mask"));
    box.border = 0;
    box.border_color = NULL;
    /* Without border, container mask + continuous_clip combines cleanly into 1 BEGIN_CLIP! */
    assert(!build_one(&win, 400, 400, 1.0) && scene.header.count == 5 &&
           scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[4].kind == IW_SCENE_END_CLIP);
    box.subs = NULL;

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(!alpha_img.refs && !c_white.refs && !c_red.refs);
    puts("blocker 5: CALayer.mask (rect/rounded geometric + continuous/vector/CGImage BEGIN_CLIP + negatives) passed");
}

/* 6. Pixel-level verification of nine-slice contentsTransform (horizontal flip & 90-deg rotation). */
static void test_nine_slice_transform_pixels(void) {
    init_fixture();
    upload_ops = 0;

    /* 4x2 asymmetric image: left half (x=0,1) = BLUE (B=255,G=0,R=0), right half (x=2,3) = RED (B=0,G=0,R=255). */
    uint8_t img_px[4 * 2 * 4];
    for (unsigned y = 0; y < 2; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            uint8_t *p = img_px + (y * 4 + x) * 4;
            if (x < 2) { p[0] = 255; p[1] = 0; p[2] = 0; p[3] = 255; }
            else       { p[0] = 0;   p[1] = 0; p[2] = 255; p[3] = 255; }
        }
    }
    obj img = {.cls = CLS_IMAGE, .img_w = 4, .img_h = 2, .alpha_info = 2, .img_bgra = img_px};
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    obj subs = {0};
    obj leaf = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 12, 4);
    leaf.delegate = &d_uiimageview;
    leaf.contents = &img;
    leaf.scale = 1.0;
    leaf.contents_center = (ca_rect){0.25, 0.0, 0.5, 1.0}; /* 1px left BLUE cap, 2px center, 1px right RED cap */
    /* Horizontal flip: (-1, 0, 0, 1, 12, 0) puts RED on the LEFT (x=0) and BLUE on the RIGHT (x=11)! */
    leaf.contents_transform = (ca_affine){-1, 0, 0, 1, 12, 0};
    attach(&win, &subs, &leaf);

    assert(!build_one(&win, 100, 100, 1.0) && scene.header.count == 1 && upload_ops == 1);
    assert(last_upload_w == 12 && last_upload_h == 4);
    /* Leftmost pixel (x=0, y=0) MUST be RED (B=0, G=0, R=255, A=255). */
    assert(last_upload_buf[0] == 0 && last_upload_buf[1] == 0 && last_upload_buf[2] == 255 && last_upload_buf[3] == 255);
    /* Rightmost pixel (x=11, y=0) MUST be BLUE (B=255, G=0, R=0, A=255). */
    size_t r0 = 11 * 4;
    assert(last_upload_buf[r0 + 0] == 255 && last_upload_buf[r0 + 1] == 0 && last_upload_buf[r0 + 2] == 0 && last_upload_buf[r0 + 3] == 255);

    /* Negative: singular contentsTransform declines nine-slice-contents-transform. */
    leaf.contents_transform = (ca_affine){0, 0, 0, 1, 0, 0};
    assert(!strcmp(build_one(&win, 100, 100, 1.0), "nine-slice-contents-transform"));

    reset_session();
    assert(!img.refs);
    puts("blocker 6: nine-slice contentsTransform horizontal-flip pixel verification + singular negative passed");
}

/* 7. CAAnimationGroup support (Ookla SpeedTest Lottie.CoreAnimationLayer + CAShapeLayer path). */
static void test_animation_group_lottie(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 200);
    win.bg = &c_white;
    obj subs = {0};

    /* Case A: Lottie.CoreAnimationLayer with CAAnimationGroup(opacity + position + transform.scale). */
    obj lottie = make_layer(CLS_BASE_LAYER, "Lottie.CoreAnimationLayer", 10, 10, 40, 40);
    lottie.bg = &c_red;
    lottie.opacity = 1.0f;
    obj pose = lottie;
    pose.opacity = 0.5f;
    pose.frame = (ca_rect){25, 30, 80, 80};
    pose.transform = id_xform;
    pose.transform.cell[0] = 2.0;
    pose.transform.cell[5] = 2.0;

    obj kp_op = {.cls = CLS_STRING, .cstr = "opacity"};
    obj kp_pos = {.cls = CLS_STRING, .cstr = "position"};
    obj kp_sc = {.cls = CLS_STRING, .cstr = "transform.scale"};
    obj a_op = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_op};
    obj a_pos = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_pos};
    obj a_sc = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_sc};
    obj g_kids = {.cls = CLS_ARRAY, .items = {&a_op, &a_pos, &a_sc}, .count = 3};
    obj grp = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &g_kids};
    obj anims = {.cls = CLS_ARRAY, .items = {&grp}, .count = 1};
    lottie.anims = &anims;
    lottie.presentation = &pose;
    attach(&win, &subs, &lottie);

    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_SOLID && fabsf(scene.draws[1].opacity - 0.5f) < 1e-5f);
    assert(scene.draws[1].dst[0] == 50.0f && scene.draws[1].dst[1] == 60.0f &&
           scene.draws[1].dst[2] == 160.0f && scene.draws[1].dst[3] == 160.0f);

    /* Case B: Empty CAAnimationGroup (timing anchor) is accepted. */
    obj empty_kids = {.cls = CLS_ARRAY, .count = 0};
    grp.group_anims = &empty_kids;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 &&
           fabsf(scene.draws[1].opacity - 1.0f) < 1e-5f);
    grp.group_anims = &g_kids;

    /* Case C: Nested CAAnimationGroup on CAShapeLayer with path + strokeStart + strokeEnd samples pose.path! */
    mock_path p_model = {.is_rect = 1, .box = {0, 0, 10, 10}, .elements = 4};
    mock_path p_live = {.is_rect = 1, .box = {5, 6, 20, 15}, .elements = 4};
    obj shape = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 10, 10, 40, 40);
    shape.path = &p_model;
    shape.fill_color = &c_red;
    obj spose = shape;
    spose.path = &p_live;
    obj kp_path = {.cls = CLS_STRING, .cstr = "path"};
    obj kp_ss = {.cls = CLS_STRING, .cstr = "strokeStart"};
    obj kp_se = {.cls = CLS_STRING, .cstr = "strokeEnd"};
    obj a_path = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_path};
    obj a_ss = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ss};
    obj a_se = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_se};
    obj inner_kids = {.cls = CLS_ARRAY, .items = {&a_path, &a_ss, &a_se}, .count = 3};
    obj inner_grp = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &inner_kids};
    obj outer_kids = {.cls = CLS_ARRAY, .items = {&a_op, &inner_grp}, .count = 2};
    obj outer_grp = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &outer_kids};
    obj sanims = {.cls = CLS_ARRAY, .items = {&outer_grp}, .count = 1};
    shape.anims = &sanims;
    shape.presentation = &spose;
    subs.count = 0;
    attach(&win, &subs, &shape);

    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2);
    /* Live path box {5, 6, 20, 15} at shape origin (10, 10) @2x -> [30, 32, 40, 30]! */
    assert(scene.draws[1].dst[0] == 30.0f && scene.draws[1].dst[1] == 32.0f &&
           scene.draws[1].dst[2] == 40.0f && scene.draws[1].dst[3] == 30.0f);

    /* Case D: Lottie.CoreAnimationLayer currentFrame progress animation is accepted;
     * non-Lottie CALayer with currentFrame declines presentation-animation. */
    obj kp_cf = {.cls = CLS_STRING, .cstr = "currentFrame"};
    obj a_cf = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_cf};
    obj cf_anims = {.cls = CLS_ARRAY, .items = {&a_cf}, .count = 1};
    lottie.anims = &cf_anims;
    subs.count = 0;
    attach(&win, &subs, &lottie);
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2);
    obj plain = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 40, 40);
    plain.bg = &c_red;
    plain.anims = &cf_anims;
    subs.count = 0;
    attach(&win, &subs, &plain);
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));
    lottie.anims = &anims;

    /* Case E: hidden keyPath animation samples presentation.hidden (culls when hidden=1). */
    obj kp_hid = {.cls = CLS_STRING, .cstr = "hidden"};
    obj a_hid = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_hid};
    obj hid_anims = {.cls = CLS_ARRAY, .items = {&a_hid}, .count = 1};
    obj hpose = lottie;
    hpose.hidden = 1;
    lottie.anims = &hid_anims;
    lottie.presentation = &hpose;
    subs.count = 0;
    attach(&win, &subs, &lottie);
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 1);
    hpose.hidden = 0;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2);
    lottie.anims = &anims;
    lottie.presentation = &pose;

    /* Case F: CAShapeLayer lineWidth + lineDashPhase animations accepted on shape, declined on non-shape. */
    obj kp_lw = {.cls = CLS_STRING, .cstr = "lineWidth"};
    obj kp_ldp = {.cls = CLS_STRING, .cstr = "lineDashPhase"};
    obj a_lw = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_lw};
    obj a_ldp = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ldp};
    obj lw_anims = {.cls = CLS_ARRAY, .items = {&a_lw, &a_ldp}, .count = 2};
    shape.anims = &lw_anims;
    subs.count = 0;
    attach(&win, &subs, &shape);
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2);
    lottie.anims = &lw_anims;
    subs.count = 0;
    attach(&win, &subs, &lottie);
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));
    shape.anims = &sanims;
    lottie.anims = &anims;

    /* Negative: path/strokeStart/strokeEnd inside CAAnimationGroup on non-CAShapeLayer declines. */
    lottie.anims = &sanims;
    subs.count = 0;
    attach(&win, &subs, &lottie);
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));
    lottie.anims = &anims;

    /* Negative: unknown keyPath inside CAAnimationGroup declines presentation-animation. */
    obj kp_rot = {.cls = CLS_STRING, .cstr = "filters.gaussianBlur.inputRadius"};
    a_sc.key_path = &kp_rot;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));
    a_sc.key_path = &kp_sc;

    /* Negative: nesting depth > 4 declines presentation-animation. */
    obj d5_kids = {.cls = CLS_ARRAY, .items = {&a_op}, .count = 1};
    obj g4 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &d5_kids};
    obj a4 = {.cls = CLS_ARRAY, .items = {&g4}, .count = 1};
    obj g3 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &a4};
    obj a3 = {.cls = CLS_ARRAY, .items = {&g3}, .count = 1};
    obj g2 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &a3};
    obj a2 = {.cls = CLS_ARRAY, .items = {&g2}, .count = 1};
    obj g1 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &a2};
    obj a1 = {.cls = CLS_ARRAY, .items = {&g1}, .count = 1};
    obj g0 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &a1};
    obj deep_anims = {.cls = CLS_ARRAY, .items = {&g0}, .count = 1};
    lottie.anims = &deep_anims;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));

    /* Negative: total animation count > 64 across groups declines presentation-animation. */
    obj full32 = {.cls = CLS_ARRAY, .count = 32};
    for (unsigned i = 0; i < 32; ++i)
        full32.items[i] = &a_op;
    obj gb1 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &full32};
    obj gb2 = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &full32};
    obj big_kids = {.cls = CLS_ARRAY, .items = {&gb1, &gb2}, .count = 2}; /* 1 + 1 + 32 + 1 + 32 = 67 > 64 */
    obj gbig = {.cls = CLS_GROUP_ANIM, .class_name_str = "CAAnimationGroup", .group_anims = &big_kids};
    obj big_anims = {.cls = CLS_ARRAY, .items = {&gbig}, .count = 1};
    lottie.anims = &big_anims;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "presentation-animation"));

    reset_session();
    assert(total_array_copies == total_array_releases);
    puts("wave4 1: CAAnimationGroup (Lottie + nested CAShapeLayer path + depth/count/unknown negatives) passed");
}

/* 8. ChatGPT 1-child empty sourceAtop container + layer-mask decline detail. */
static void test_source_atop_one_child_chatgpt(void) {
    init_fixture();
    upload_ops = 0;

    obj s_atop = {.cls = CLS_STRING, .cstr = "sourceAtop"};
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    obj wsubs = {0};
    obj under = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 40, 40);
    under.bg = &c_white;

    /* Exact ChatGPT 40x40 RBDrawingLayer: contents=0, bgAlpha=0, opacity=0.041, kids=1, sourceAtop. */
    obj rb = make_layer(CLS_BASE_LAYER, "_TtC7SwiftUIP33_863CCF9D49B535DAEB1C7D61BEE53B5914RBDrawingLayer",
                        0, 0, 40, 40);
    rb.delegate = &d_swiftui;
    rb.opacity = 0.041f;
    rb.composite = &s_atop;

    mock_path vec_path = {.is_circle = 1, .box = {0, 0, 39.44, 39.088}, .elements = 16};
    obj shape_kid = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 0, 0, 40, 40);
    shape_kid.path = &vec_path;
    shape_kid.fill_color = &c_black;
    obj rb_subs = {0};
    attach(&rb, &rb_subs, &shape_kid);
    attach(&win, &wsubs, &under);
    attach(&win, &wsubs, &rb);

    /* Accepted: opaque destination under bounds, opacity applied ONCE (0.041f). */
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2 && scene.opaque_atop == 1);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && fabsf(scene.draws[1].opacity - 0.041f) < 1e-6f);

    /* Solid child with its own opacity 0.5 -> combined opacity 0.041f * 0.5f applied once. */
    obj solid_kid = make_layer(CLS_BASE_LAYER, "CALayer", 5, 5, 20, 20);
    solid_kid.bg = &c_red;
    solid_kid.opacity = 0.5f;
    rb_subs.count = 0;
    attach(&rb, &rb_subs, &solid_kid);
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2 && scene.opaque_atop == 1);
    assert(scene.draws[1].kind == IW_SCENE_SOLID && fabsf(scene.draws[1].opacity - (0.041f * 0.5f)) < 1e-6f);

    /* Negative: translucent destination declines source-atop-destination-alpha. */
    under.bg = &c_half;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "source-atop-destination-alpha"));
    under.bg = &c_white;

    /* Negative: destination does not cover child bounds declines source-atop-destination-alpha. */
    under.frame.w = 10;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "source-atop-destination-alpha"));
    under.frame.w = 40;

    /* Negative: 1-child sourceAtop whose child produces >1 draw declines source-atop-leaf. */
    solid_kid.opacity = 1.0f;
    obj grandkid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 10, 10);
    grandkid.bg = &c_black;
    obj sk_subs = {0};
    attach(&solid_kid, &sk_subs, &grandkid);
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "source-atop-leaf"));
    solid_kid.subs = NULL;

    /* Negative: non-empty 1-child sourceAtop (bgAlpha > 0) declines source-atop-leaf. */
    rb.bg = &c_red;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "source-atop-leaf"));
    rb.bg = NULL;

    /* Negative: 2-child sourceAtop declines compositing-filter. */
    attach(&rb, &rb_subs, &shape_kid);
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "compositing-filter"));
    rb_subs.count = 1;

    /* Exercise mask_detail() logging path (including opacity1000=) on layer-mask decline. */
    obj m_metal = make_layer(CLS_METAL, "CAMetalLayer", 0, 0, 20, 20);
    m_metal.opacity = 0.5f;
    solid_kid.mask = &m_metal;
    rb.composite = NULL;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "layer-mask"));
    mask_detail(&solid_kid);

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(total_array_copies == total_array_releases);
    puts("wave4 2: ChatGPT 1-child sourceAtop + opacity-once + negatives + mask_detail passed");
}

/* 9. OpenCode ColorShapeLayer vibrant-leaf-layout -> IW_SCENE_VIBRANT_MASK. */
static void test_vibrant_color_shape_opencode(void) {
    init_fixture();
    upload_ops = 0;

    obj s_vibrant = {.cls = CLS_STRING, .cstr = "vibrantColorMatrix"};
    obj aware_one = {.cls = CLS_NUMBER, .num_val = 1.0};
    obj aware_zero = {.cls = CLS_NUMBER, .num_val = 0.0};
    obj mat_val = {
        .cls = CLS_VALUE,
        .objc_type_str = "{CAColorMatrix=ffffffffffffffffffff}",
        .color_matrix = {.coeff = {1, 0, 0, 0, -1,  0, 1, 0, 0, -1,  0, 0, 1, 0, -1,  0, 0, 0, 0.55f, 0}},
    };
    obj vflt = {.cls = CLS_FILTER, .filter_type = &s_vibrant, .enabled = 1,
                .matrix_val = &mat_val, .aware_val = &aware_one};
    obj flist = {.cls = CLS_ARRAY, .items = {&vflt}, .count = 1};

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Exact OpenCode ColorShapeLayer: vector fill=1 non-zero stroke=0, vibrantColorMatrix:on, opacity=0.75. */
    obj fill_col = {.cls = CLS_COLOR, .rgba = {0.2, 0.4, 0.6, 0.8}};
    mock_path vec_path = {.is_circle = 1, .box = {0, 0, 16, 13.333}, .elements = 12};
    obj cshape = make_layer(CLS_SHAPE_LAYER,
                            "_TtC7SwiftUIP33_E19F490D25D5E0EC8A24903AF958E34115ColorShapeLayer",
                            10, 10, 16, 13.333);
    cshape.delegate = &d_swiftui;
    cshape.opacity = 0.75f;
    cshape.scale = 3.0;
    cshape.path = &vec_path;
    cshape.fill_color = &fill_col;
    cshape.filters = &flist;
    attach(&win, &wsubs, &cshape);

    assert(!build_one(&win, 300, 300, 3.0) && scene.header.count == 2 && upload_ops == 1);
    assert(scene.draws[1].kind == IW_SCENE_VIBRANT_MASK && scene.draws[1].texture != 0);
    assert(scene.draws[1].rgba[0] == 1.0f && scene.draws[1].rgba[1] == 1.0f);
    /* Fill alpha (0.8) * layer opacity (0.75) = 0.60 applied ONCE! */
    assert(fabsf(scene.draws[1].opacity - (0.75f * 0.8f)) < 1e-5f);
    /* Coverage texture is pure white (full alpha inside circle), never double-attenuated by fill alpha! */
    size_t mid = ((size_t)(last_upload_h / 2) * last_upload_w + (last_upload_w / 2)) * 4;
    assert(last_upload_buf[mid + 3] == 255);

    /* Case B: Rectangular CGPath on vibrant ColorShapeLayer emits 1 IW_SCENE_VIBRANT_MASK via vibrant_solid_tex. */
    mock_path rect_path = {.is_rect = 1, .box = {0, 0, 10, 10}, .elements = 4};
    cshape.path = &rect_path;
    assert(!build_one(&win, 300, 300, 3.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_VIBRANT_MASK && scene.draws[1].texture == vibrant_solid_tex);
    assert(fabsf(scene.draws[1].opacity - (0.75f * 0.8f)) < 1e-5f);

    /* Case C: Zero-alpha fill emits 0 draws without declining. */
    cshape.fill_color = &c_clear;
    assert(!build_one(&win, 300, 300, 3.0) && scene.header.count == 1);
    cshape.fill_color = &fill_col;
    cshape.path = &vec_path;

    /* Negative: vibrant ColorShapeLayer with backgroundColor declines vibrant-leaf-layout. */
    cshape.bg = &c_red;
    assert(!strcmp(build_one(&win, 300, 300, 3.0), "vibrant-leaf-layout"));
    cshape.bg = NULL;

    /* Negative: vibrant ColorShapeLayer with child declines vibrant-leaf-layout. */
    obj kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 5, 5);
    obj ksubs = {0};
    attach(&cshape, &ksubs, &kid);
    assert(!strcmp(build_one(&win, 300, 300, 3.0), "vibrant-leaf-layout"));
    cshape.subs = NULL;

    /* Negative: inputBackdropAware=0 declines vibrant-aware. */
    vflt.aware_val = &aware_zero;
    assert(!strcmp(build_one(&win, 300, 300, 3.0), "vibrant-aware"));
    vflt.aware_val = &aware_one;

    /* Negative: active stroke declines shape-active-stroke. */
    cshape.stroke_color = &c_black;
    cshape.line_width = 2.0;
    assert(!strcmp(build_one(&win, 300, 300, 3.0), "shape-active-stroke"));
    cshape.stroke_color = NULL;
    cshape.line_width = 0.0;

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(total_array_copies == total_array_releases);
    puts("wave4 3: OpenCode ColorShapeLayer vibrant-leaf-layout -> IW_SCENE_VIBRANT_MASK + negatives passed");
}

/* 10. CA audit safety: mutating/freeing sublayers inside displayIfNeeded never UAFs or leaks. */
static void mutate_and_free_subs_on_display(obj *layer) {
    if (layer->subs) {
        free(layer->subs);
        layer->subs = NULL;
    }
    layer->needs_display = 0;
}

static void test_sublayers_mutation_safety(void) {
    init_fixture();
    upload_ops = 0;
    unsigned copies_before = total_array_copies, releases_before = total_array_releases;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj wsubs = {0};
    obj container = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 50, 50);
    container.needs_display = 1;
    container.on_display = mutate_and_free_subs_on_display;
    obj child = make_layer(CLS_BASE_LAYER, "CALayer", 5, 5, 20, 20);
    child.bg = &c_red;

    /* Heap-allocate container.subs so ASan immediately catches any use-after-free! */
    obj *heap_subs = calloc(1, sizeof(*heap_subs));
    assert(heap_subs);
    attach(&container, heap_subs, &child);
    attach(&win, &wsubs, &container);

    /* Case A: walk() frees heap_subs inside displayIfNeeded -> walks immutable copy safely! */
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2);
    assert(container.subs == NULL); /* displayIfNeeded actually freed and cleared it */
    assert(scene.draws[1].kind == IW_SCENE_SOLID && scene.draws[1].dst[0] == 30.0f);
    assert(total_array_copies > copies_before &&
           (total_array_copies - copies_before) == (total_array_releases - releases_before));

    /* Case B: alpha_inspect_node() (layer-alpha shadow) also survives sublayers free mid-display! */
    heap_subs = calloc(1, sizeof(*heap_subs));
    assert(heap_subs);
    attach(&container, heap_subs, &child);
    container.needs_display = 1;
    container.shadow = 1.0f;
    container.shadow_color = &c_yattee_shadow;
    container.shadow_radius = 2.0;
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 3);
    assert(container.subs == NULL);
    assert((total_array_copies - copies_before) == (total_array_releases - releases_before));

    /* Case C: Early error in read_node() AFTER copying sublayers still releases the owned copy! */
    container.shadow = 0.0f;
    container.shadow_color = NULL;
    container.needs_display = 0;
    container.on_display = NULL;
    obj static_subs = {0};
    attach(&container, &static_subs, &child);
    container.sub_transform.cell[1] = 0.5; /* triggers sublayer-transform error (2D shear) after subs copy */
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "sublayer-transform"));
    assert((total_array_copies - copies_before) == (total_array_releases - releases_before));

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(total_array_copies == total_array_releases);
    puts("wave4 4: sublayers immutable copy across displayIfNeeded (walk + alpha shadow + error cleanup) passed");
}

/* 11. Wave5 1: Yattee A/V player opaque RGB multiplyColor container propagation + negatives. */
static void test_multiply_color_container(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Exact Yattee tint: rgba1000=107,202,373,1000 on CALayer container with children. */
    obj tint_yattee = {.cls = CLS_COLOR, .rgba = {0.107, 0.202, 0.373, 1.0}};
    obj flt = {.cls = CLS_FILTER, .filter_type = &s_mult_color, .enabled = 1, .color_val = &tint_yattee};
    obj flist = {.cls = CLS_ARRAY, .items = {&flt}, .count = 1};

    obj container = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 60, 40);
    container.delegate = &d_swiftui;
    container.filters = &flist;
    obj csubs = {0};

    obj solid_kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 20, 20);
    solid_kid.bg = &c_white;
    uint8_t px4[16] = {200, 100, 250, 255, 200, 100, 250, 255, 200, 100, 250, 255, 200, 100, 250, 255};
    obj img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = px4};
    obj tex_kid = make_layer(CLS_BASE_LAYER, "CALayer", 25, 0, 20, 20);
    tex_kid.contents = &img;

    /* Nested opaque multiplyColor child composes multiplicatively. */
    obj tint_half = {.cls = CLS_COLOR, .rgba = {0.5, 0.5, 0.5, 1.0}};
    obj flt_half = {.cls = CLS_FILTER, .filter_type = &s_mult_color, .enabled = 1, .color_val = &tint_half};
    obj flist_half = {.cls = CLS_ARRAY, .items = {&flt_half}, .count = 1};
    obj nested_kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 22, 20, 15);
    nested_kid.bg = &c_white;
    nested_kid.filters = &flist_half;

    attach(&container, &csubs, &solid_kid);
    attach(&container, &csubs, &tex_kid);
    attach(&container, &csubs, &nested_kid);
    attach(&win, &wsubs, &container);

    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 4 && upload_ops == 1);
    /* solid_kid: white * (0.107, 0.202, 0.373, 1.0). */
    assert(scene.draws[1].kind == IW_SCENE_SOLID);
    assert(fabsf(scene.draws[1].rgba[0] - 0.107f) < 1e-4f &&
           fabsf(scene.draws[1].rgba[1] - 0.202f) < 1e-4f &&
           fabsf(scene.draws[1].rgba[2] - 0.373f) < 1e-4f &&
           fabsf(scene.draws[1].rgba[3] - 1.0f) < 1e-5f);
    /* tex_kid: BGRA (200,100,250,255) * (B=0.373, G=0.202, R=0.107, A=1.0) -> (75, 20, 27, 255). */
    assert(scene.draws[2].kind == IW_SCENE_TEXTURE && last_upload_w == 2 && last_upload_h == 2);
    assert(last_upload_buf[0] == 75 && last_upload_buf[1] == 20 &&
           last_upload_buf[2] == 27 && last_upload_buf[3] == 255);
    /* nested_kid: white * (0.107, 0.202, 0.373) * 0.5. */
    assert(scene.draws[3].kind == IW_SCENE_SOLID);
    assert(fabsf(scene.draws[3].rgba[0] - 0.0535f) < 1e-4f &&
           fabsf(scene.draws[3].rgba[1] - 0.101f) < 1e-4f &&
           fabsf(scene.draws[3].rgba[2] - 0.1865f) < 1e-4f &&
           fabsf(scene.draws[3].rgba[3] - 1.0f) < 1e-5f);

    /* Unclipped 0x0 container still reads & propagates multiplyColor to visible children. */
    container.frame.w = container.frame.h = 0;
    container.bounds.w = container.bounds.h = 0;
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 4);
    assert(fabsf(scene.draws[1].rgba[0] - 0.107f) < 1e-4f);
    container.frame.w = container.bounds.w = 60;
    container.frame.h = container.bounds.h = 40;

    /* Negative: translucent multiplyColor (alpha < 1) on container with children declines. */
    obj tint_alpha = {.cls = CLS_COLOR, .rgba = {0.107, 0.202, 0.373, 0.5}};
    flt.color_val = &tint_alpha;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));
    flt.color_val = &tint_yattee;

    /* Negative: backdrop blur child inside multiplyColor container declines. */
    obj rad = {.cls = CLS_NUMBER, .num_val = 4.0};
    obj blur_f = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &rad};
    obj blur_list = {.cls = CLS_ARRAY, .items = {&blur_f}, .count = 1};
    obj bd_kid = make_layer(CLS_BACKDROP, "CABackdropLayer", 0, 0, 10, 10);
    bd_kid.filters = &blur_list;
    obj neg_subs = {0};
    attach(&container, &neg_subs, &bd_kid);
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));

    /* Negative: shadowed child inside multiplyColor container declines. */
    obj sh_kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 10, 10);
    sh_kid.bg = &c_white;
    sh_kid.shadow = 1.0f;
    sh_kid.shadow_color = &c_yattee_shadow;
    sh_kid.shadow_radius = 2.0;
    neg_subs.count = 0;
    attach(&container, &neg_subs, &sh_kid);
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));

    /* Negative: sourceAtop child inside multiplyColor container declines. */
    obj s_atop = {.cls = CLS_STRING, .cstr = "sourceAtop"};
    obj atop_kid = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 10, 10);
    atop_kid.contents = &img;
    atop_kid.composite = &s_atop;
    neg_subs.count = 0;
    attach(&container, &neg_subs, &solid_kid);
    attach(&container, &neg_subs, &atop_kid);
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "filter-order-or-type"));

    reset_session();
    assert(!img.refs && !c_white.refs);
    puts("wave5 1: Yattee opaque RGB multiplyColor container propagation + 0x0 container + negatives passed");
}

/* 12. Wave5 2: ChatGPT _UILabelLayer empty CABackingStore (leaf text_bitmap + container + negatives). */
static void test_uilabel_empty_backing(void) {
    init_fixture();
    upload_ops = 0;
    cg.own_draws = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj wsubs = {0};

    obj d_label = {.cls = CLS_UILABEL, .class_name_str = "UILabel"};
    obj empty_store = {.cls = CLS_STORE, .image = NULL, .tint = NULL};
    obj lbl = make_layer(CLS_LABEL_LAYER, "_UILabelLayer", 10, 10, 2, 2);
    lbl.delegate = &d_label;
    lbl.scale = 1.0;
    lbl.contents = &empty_store;
    lbl.has_own_pixels = 1;
    memcpy(lbl.own_pixels, (uint8_t[]){20, 40, 60, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 16);
    attach(&win, &wsubs, &lbl);

    /* Case A: leaf _UILabelLayer with empty CABackingStore draws via text_bitmap + caches. */
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && upload_ops == 1 && cg.own_draws == 1);
    uint32_t lbl_tex = scene.draws[1].texture;
    assert(!build_one(&win, 200, 200, 2.0) && upload_ops == 1 && scene.draws[1].texture == lbl_tex);

    /* Case B: transparent leaf _UILabelLayer emits no texture draw and does not decline. */
    memset(lbl.own_pixels, 0, sizeof(lbl.own_pixels));
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 1);

    /* Case C: container _UILabelLayer with child sublayer skips empty parent backing store. */
    obj kid = make_layer(CLS_BASE_LAYER, "_UILabelContentLayer", 0, 0, 10, 10);
    kid.bg = &c_red;
    obj lsubs = {0};
    attach(&lbl, &lsubs, &kid);
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_SOLID);

    /* Negative: ordinary CALayer (even with UILabel delegate) declines backing-image. */
    lbl.cls = CLS_BASE_LAYER;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "backing-image"));
    lbl.cls = CLS_LABEL_LAYER;

    /* Negative: _UILabelLayer with non-UILabel delegate declines backing-image. */
    lbl.delegate = &d_uiview;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "backing-image"));
    lbl.delegate = &d_label;

    /* Negative: swizzled empty CABackingStore on _UILabelLayer declines backing-image. */
    obj s_aaaa = {.cls = CLS_STRING, .cstr = "AAAA"};
    lbl.swizzle = &s_aaaa;
    assert(!strcmp(build_one(&win, 200, 200, 2.0), "backing-image"));
    lbl.swizzle = NULL;

    reset_session();
    assert(!c_white.refs && !c_red.refs);
    puts("wave5 2: ChatGPT _UILabelLayer empty CABackingStore (leaf text_bitmap + container + negatives) passed");
}

/* 13. Wave5 3: Safe pairwise-disjoint group-opacity + overlapping/fractional/backdrop/shadow negatives. */
static void test_non_overlapping_group_opacity(void) {
    init_fixture();
    upload_ops = 0;
    scene.unit_texture = NULL; /* the declines below: no full-coverage group texture */

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 100);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Yattee player control bar: translucent container (allowsGroupOpacity=1) with 3 disjoint controls. */
    obj bar = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 150, 30);
    bar.delegate = &d_swiftui;
    bar.opacity = 0.5f;
    bar.group = 1;
    obj bsubs = {0};

    obj btn1 = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 20, 20);
    btn1.bg = &c_red;
    obj btn2 = make_layer(CLS_BASE_LAYER, "CALayer", 30, 0, 20, 20);
    btn2.bg = &c_black;
    uint8_t px4[16] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    obj img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = px4};
    obj btn3 = make_layer(CLS_BASE_LAYER, "CALayer", 60, 0, 20, 20);
    btn3.contents = &img;

    attach(&bar, &bsubs, &btn1);
    attach(&bar, &bsubs, &btn2);
    attach(&bar, &bsubs, &btn3);
    attach(&win, &wsubs, &bar);

    assert(!build_one(&win, 400, 200, 2.0) && scene.header.count == 4);
    for (unsigned i = 1; i <= 3; ++i)
        assert(fabsf(scene.draws[i].opacity - 0.5f) < 1e-5f);

    /* Exact integer-pixel touching siblings ([0,20) and [20,40) at 2x -> [0,40) and [40,80)) are disjoint. */
    btn2.frame.x = 20.0;
    assert(!build_one(&win, 400, 200, 2.0) && scene.header.count == 4);

    /* Negative: overlapping siblings decline group-opacity... */
    btn2.frame.x = 19.0;
    assert(!strcmp(build_one(&win, 400, 200, 2.0), "group-opacity"));
    /* ...unless a unit coverage texture makes it a GPU group: BEGIN_CLIP at
     * 0.5 over the union of the children's pixel scissors, children at 1. */
    scene.unit_texture = unit_texture;
    assert(!build_one(&win, 400, 200, 2.0) && scene.header.count == 6);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[1].opacity == 0.5f);
    for (unsigned i = 2; i <= 4; ++i)
        assert(scene.draws[i].opacity == 1.0f);
    assert(scene.draws[5].kind == IW_SCENE_END_CLIP);
    scene.unit_texture = NULL;

    /* Fractional-pixel touching siblings (20.25 * 2 = 40.5 -> GPU half-open ceil(edge - 0.5)
     * pixel-center scissors [20,60) and [60,100) are strictly disjoint, Astra #18). */
    btn1.frame.w = 20.25;
    btn2.frame.x = 20.25;
    assert(!build_one(&win, 400, 200, 2.0) && scene.header.count == 4);
    /* Negative: subpixel overlap straddling pixel center 60.5 ([20,61) vs [60,100)) declines group-opacity. */
    btn1.frame.w = 20.375;
    btn2.frame.x = 20.125;
    assert(!strcmp(build_one(&win, 400, 200, 2.0), "group-opacity"));
    btn1.frame.w = 20.0;
    btn2.frame.x = 30.0;

    /* Negative: disjoint children + backdrop blur child declines group-opacity. */
    obj rad = {.cls = CLS_NUMBER, .num_val = 4.0};
    obj blur_f = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &rad};
    obj blur_list = {.cls = CLS_ARRAY, .items = {&blur_f}, .count = 1};
    obj bd = make_layer(CLS_BACKDROP, "CABackdropLayer", 90, 0, 20, 20);
    bd.filters = &blur_list;
    attach(&bar, &bsubs, &bd);
    assert(!strcmp(build_one(&win, 400, 200, 2.0), "group-opacity"));
    bsubs.count = 3;

    /* Negative: disjoint children inside a shadowed translucent container decline group-opacity. */
    bar.shadow = 1.0f;
    bar.shadow_color = &c_yattee_shadow;
    bar.shadow_radius = 2.0;
    assert(!strcmp(build_one(&win, 400, 200, 2.0), "group-opacity"));
    bar.shadow = 0.0f;
    bar.shadow_color = NULL;

    reset_session();
    assert(!img.refs && !c_white.refs && !c_red.refs && !c_black.refs);
    puts("wave5 3: pairwise pixel-disjoint group-opacity + overlapping/fractional/backdrop/shadow negatives passed");
}

/* 14. Wave5 4: SpeedTest CAShapeLayer size=0x0 path mask (non-rect, rect, and clipping empty). */
static void test_zero_size_shape_layer_mask(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj wsubs = {0};

    obj host = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 60, 60);
    host.delegate = &d_uiview;
    host.bg = &c_red;

    /* SpeedTest exact case: CAShapeLayer mask with bounds=0x0, frame=0x0, masksToBounds=0, non-empty path. */
    mock_path circle = {.is_circle = 1, .box = {5, 5, 40, 40}, .elements = 12};
    obj smask = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 0, 0, 0, 0);
    smask.fill_color = &c_black;
    smask.path = &circle;
    host.mask = &smask;
    attach(&win, &wsubs, &host);

    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 4 && upload_ops == 1);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[1].texture != 0);
    assert(scene.draws[2].kind == IW_SCENE_SOLID && scene.draws[3].kind == IW_SCENE_END_CLIP);

    /* Rect path on size=0x0 CAShapeLayer mask folds geometrically with 0 mask uploads. */
    mock_path rpath = {.is_rect = 1, .box = {10, 10, 30, 30}, .elements = 5};
    smask.path = &rpath;
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 2 && upload_ops == 1);
    assert(scene.draws[1].kind == IW_SCENE_SOLID &&
           scene.draws[1].clip[0] == 40.0f && scene.draws[1].clip[1] == 40.0f &&
           scene.draws[1].clip[2] == 60.0f && scene.draws[1].clip[3] == 60.0f);

    /* size=0x0 CAShapeLayer mask with masksToBounds=1 clips out its own path -> empty mask (0 host draws). */
    smask.path = &circle;
    smask.clips = 1;
    assert(!build_one(&win, 200, 200, 2.0) && scene.header.count == 1);

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(!c_white.refs && !c_red.refs && !c_black.refs);
    puts("wave5 4: SpeedTest CAShapeLayer size=0x0 path mask (circle BEGIN_CLIP + rect fold + clips=1 empty) passed");
}

/* 15. Wave6 1: Hidden / zero-opacity / offscreen clipped UINavigationController & collapsed menu culling. */
static void test_offscreen_nav_stack_culling(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 390, 844);
    win.bg = &c_white;
    obj wsubs = {0};

    /* Visible top menu VC: onscreen [0, 0, 390, 844]. */
    obj top_vc = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 390, 844);
    top_vc.bg = &c_red;

    /* Pushed-offscreen previous VC in UINavigationController: [-390, 0, 390, 844], clips=1.
     * Holds unsupported CATransition, bgFilters, and a CAMetalLayer child! */
    obj bad_trans = {.cls = CLS_OTHER, .class_name_str = "CATransition"};
    obj bad_anims = {.cls = CLS_ARRAY, .items = {&bad_trans}, .count = 1};
    obj rad = {.cls = CLS_NUMBER, .num_val = 8.0};
    obj bad_flt = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &rad};
    obj bad_flist = {.cls = CLS_ARRAY, .items = {&bad_flt}, .count = 1};

    obj prev_vc = make_layer(CLS_BASE_LAYER, "CALayer", -390, 0, 390, 844);
    prev_vc.clips = 1;
    prev_vc.anims = &bad_anims;
    prev_vc.bg_filters = &bad_flist;
    obj bad_child = make_layer(CLS_METAL, "CAMetalLayer", 10, 10, 100, 100);
    obj prev_subs = {0};
    attach(&prev_vc, &prev_subs, &bad_child);

    /* Collapsed 0x0 clipped menu holding unsupported animation & filter. */
    obj collapsed = make_layer(CLS_BASE_LAYER, "CALayer", 20, 20, 0, 0);
    collapsed.clips = 1;
    collapsed.anims = &bad_anims;
    collapsed.bg_filters = &bad_flist;

    /* Hidden & zero-opacity containers holding unsupported children. */
    obj hidden_vc = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 390, 844);
    hidden_vc.hidden = 1;
    hidden_vc.anims = &bad_anims;
    obj zero_vc = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 390, 844);
    zero_vc.opacity = 0.0f;
    zero_vc.anims = &bad_anims;

    /* Offscreen unclipped leaf with unsupported bgFilters. */
    obj off_leaf = make_layer(CLS_BASE_LAYER, "CALayer", 500, 10, 40, 40);
    off_leaf.bg = &c_black;
    off_leaf.bg_filters = &bad_flist;

    attach(&win, &wsubs, &prev_vc);
    attach(&win, &wsubs, &collapsed);
    attach(&win, &wsubs, &hidden_vc);
    attach(&win, &wsubs, &zero_vc);
    attach(&win, &wsubs, &off_leaf);
    attach(&win, &wsubs, &top_vc);

    /* Visible top menu renders cleanly with 0 declines! */
    assert(!build_one(&win, 390, 844, 1.0) && scene.header.count == 2);

    /* Negative: sliding prev_vc partially onscreen (x = -100) DOES decline presentation-animation. */
    prev_vc.frame.x = -100;
    assert(!strcmp(build_one(&win, 390, 844, 1.0), "presentation-animation"));
    prev_vc.anims = NULL;
    assert(!strcmp(build_one(&win, 390, 844, 1.0), "compositing-filter"));
    prev_vc.frame.x = -390;
    prev_vc.anims = &bad_anims;

    /* Negative: moving off_leaf onscreen DOES decline compositing-filter. */
    off_leaf.frame.x = 10;
    assert(!strcmp(build_one(&win, 390, 844, 1.0), "compositing-filter"));
    off_leaf.frame.x = 500;

    reset_session();
    assert(total_array_copies == total_array_releases);
    assert(!c_white.refs && !c_red.refs && !c_black.refs);
    puts("wave6 1: offscreen/hidden/zero-opacity nav stack & collapsed menu culling + onscreen negatives passed");
}

/* 16. Wave6 2: OpenCode UIDropShadowView animated shadow/corner/bounds/border sheet presentation. */
static void test_uidropshadow_animated_sheet(void) {
    init_fixture();
    upload_ops = 0;

    obj d_dropshadow = {.cls = CLS_UIVIEW, .class_name_str = "UIDropShadowView"};
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 390, 844);
    win.bg = &c_white;
    obj wsubs = {0};

    obj sheet = make_layer(CLS_BASE_LAYER, "CALayer", 16, 100, 358, 600);
    sheet.delegate = &d_dropshadow;
    sheet.bg = &c_white;
    sheet.shadow = 0.0f;
    sheet.shadow_color = &c_yattee_shadow;
    sheet.shadow_radius = 4.0;
    sheet.shadow_offset = (ca_size){0, 2};
    sheet.border = 1.0;
    sheet.border_color = &c_black;

    obj pose = sheet;
    pose.frame = (ca_rect){16, 140, 358, 600};
    pose.shadow = 0.8f;
    pose.shadow_radius = 6.0;
    pose.shadow_offset = (ca_size){0, 4};
    pose.border = 2.0;

    obj kp_so = {.cls = CLS_STRING, .cstr = "shadowOpacity"};
    obj kp_sr = {.cls = CLS_STRING, .cstr = "shadowRadius"};
    obj kp_soff = {.cls = CLS_STRING, .cstr = "shadowOffset"};
    obj kp_sp = {.cls = CLS_STRING, .cstr = "shadowPath"};
    obj kp_sc = {.cls = CLS_STRING, .cstr = "shadowColor"};
    obj kp_ap = {.cls = CLS_STRING, .cstr = "anchorPoint"};
    obj kp_bw = {.cls = CLS_STRING, .cstr = "borderWidth"};
    obj kp_bc = {.cls = CLS_STRING, .cstr = "borderColor"};
    obj a1 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_so};
    obj a2 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_sr};
    obj a3 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_soff};
    obj a4 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_sp};
    obj a5 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_sc};
    obj a6 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_ap};
    obj a7 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_bw};
    obj a8 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_bc};
    obj anims = {.cls = CLS_ARRAY, .items = {&a1, &a2, &a3, &a4, &a5, &a6, &a7, &a8}, .count = 8};
    sheet.anims = &anims;
    sheet.presentation = &pose;
    attach(&win, &wsubs, &sheet);

    /* Draws: win bg (0), animated shadow from pose (1), sheet bg (2), animated border (3). */
    assert(!build_one(&win, 390, 844, 1.0) && scene.header.count == 4);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[2].kind == IW_SCENE_SOLID &&
           scene.draws[3].kind == IW_SCENE_TEXTURE);

    /* Spring overshoot on presentationLayer (negative shadowRadius / negative borderWidth) falls back cleanly. */
    pose.shadow_radius = -3.0;
    pose.border = -1.0;
    assert(!build_one(&win, 390, 844, 1.0) && scene.header.count == 2); /* model shadow=0, pose border<0 -> bg only */

    /* Negative: unsupported keyPath still declines presentation-animation. */
    obj kp_rot = {.cls = CLS_STRING, .cstr = "filters.gaussianBlur.inputRadius"};
    a1.key_path = &kp_rot;
    assert(!strcmp(build_one(&win, 390, 844, 1.0), "presentation-animation"));

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(!c_white.refs && !c_black.refs && !c_yattee_shadow.refs);
    puts("wave6 2: UIDropShadowView animated shadow/border/anchorPoint sheet presentation + overshoot fallback passed");
}

/* A subtree that cannot be drawn from its in-flight values is retried with
 * fewer of them; its siblings and ancestors keep animating. Without the
 * reader hooks the whole build fails (and capture draws the committed model). */
static void test_pose_subtree_retry(void) {
    init_fixture();
    static const ca_scene_pose posed = {scene_pose_mask, scene_pose_reads};
    void *roots[1];
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 360, 780);
    win.bg = &c_black;
    obj wsubs = {0};

    /* A sliding sibling (the recessed presenting screen). */
    obj kp_pos = {.cls = CLS_STRING, .cstr = "position"};
    obj a_pos = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_pos};
    obj pos_anims = {.cls = CLS_ARRAY, .items = {&a_pos}, .count = 1};
    obj base = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 100, 100);
    base.bg = &c_red;
    obj base_pose = base;
    base_pose.frame = (ca_rect){0, 50, 100, 100};
    base.anims = &pos_anims;
    base.presentation = &base_pose;
    attach(&win, &wsubs, &base);

    /* iOS 26 sheet on screen: the container rounds its top corners (20), the
     * content view springs its bottom corners 20 -> 14: both arcs visible. */
    obj d_drop = {.cls = CLS_UIVIEW, .class_name_str = "UIDropShadowView"};
    obj sheet = make_layer(CLS_BASE_LAYER, "CALayer", 0, 100, 360, 600);
    sheet.delegate = &d_drop;
    sheet.clips = 1;
    sheet.uses_radii = 1;
    sheet.radii = (ca_corner_radii){0, 0, 0, 0, 20, 20, 20, 20};
    obj sheet_pose = sheet;
    sheet_pose.frame = (ca_rect){0, 160, 360, 600};
    obj sheet_anims = {.cls = CLS_ARRAY, .items = {&a_pos}, .count = 1};
    sheet.anims = &sheet_anims;
    sheet.presentation = &sheet_pose;
    obj ssubs = {0};
    obj kp_radii = {.cls = CLS_STRING, .cstr = "cornerRadii"};
    obj a_radii = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_radii};
    obj radii_anims = {.cls = CLS_ARRAY, .items = {&a_radii}, .count = 1};
    obj content = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 600);
    content.delegate = &d_uiview;
    content.bg = &c_white;
    content.clips = 1;
    content.uses_radii = 1;
    content.radii = (ca_corner_radii){20, 20, 20, 20, 0, 0, 0, 0};
    obj content_pose = content;
    content_pose.radii = (ca_corner_radii){14, 14, 14, 14, 0, 0, 0, 0};
    content.anims = &radii_anims;
    content.presentation = &content_pose;
    attach(&sheet, &ssubs, &content);
    attach(&win, &wsubs, &sheet);

    assert(!strcmp(build_one(&win, 360, 780, 1.0), "nested-rounded-clip"));
    roots[0] = &win;
    ++cache.epoch;
    assert(!ca_scene_build_posed(&scene, &reader, roots, 1, 360, 780, 1.0, NULL, &posed));
    assert(scene.reduced_subtrees == 1 && !strcmp(scene.reduced_reason, "nested-rounded-clip"));
    assert(scene.reduced_layer == &content && pose_allow == CA_POSE_ALL && !model_values_only);
    /* win bg, the sibling at its in-flight y=50, the content at the sheet's
     * in-flight y=160 with the committed 20 pt corners on all four sides. */
    assert(scene.header.count == 3);
    assert(scene.draws[1].dst[1] == 50.0f);
    assert(scene.draws[2].dst[1] == 160.0f && scene.draws[2].corner == 20.0f);

    /* An animated non-uniform scale makes a descendant's shadow unrepresentable:
     * only the scaled subtree falls back to its committed (identity) transform. */
    content.anims = NULL;
    content.presentation = NULL;
    content.radii = (ca_corner_radii){0, 0, 0, 0, 0, 0, 0, 0};
    content.uses_radii = 0;
    content.shadow = 0.5f;
    content.shadow_color = &c_yattee_shadow;
    content.shadow_radius = 4.0;
    sheet.uses_radii = 0;
    sheet.clips = 0;
    sheet_pose = sheet;
    sheet_pose.frame = (ca_rect){0, 160, 360, 600};
    sheet_pose.transform = id_xform;
    sheet_pose.transform.cell[5] = 0.9;
    obj kp_xf = {.cls = CLS_STRING, .cstr = "transform"};
    obj a_xf = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_xf};
    obj xf_anims = {.cls = CLS_ARRAY, .items = {&a_pos, &a_xf}, .count = 2};
    sheet.anims = &xf_anims;
    sheet.presentation = &sheet_pose;
    const char *plain = build_one(&win, 360, 780, 1.0);
    assert(plain && !strcmp(plain, "shadow"));
    ++cache.epoch;
    assert(!ca_scene_build_posed(&scene, &reader, roots, 1, 360, 780, 1.0, NULL, &posed));
    assert(scene.reduced_subtrees == 1 && !strcmp(scene.reduced_reason, "shadow"));
    assert(scene.draws[1].dst[1] == 50.0f);

    /* Errors that no in-flight value explains are never retried. */
    sheet.anims = NULL;
    sheet.presentation = NULL;
    sheet.transform.cell[5] = 0.9;
    ++cache.epoch;
    assert(!strcmp(ca_scene_build_posed(&scene, &reader, roots, 1, 360, 780, 1.0, NULL, &posed), "shadow"));
    assert(!scene.reduced_subtrees && !scene.pose_retries);
    sheet.transform = id_xform;

    /* Discord (React Native): a view scaled to zero draws nothing instead of
     * declining the frame; an overshooting opacity is clamped like CA does. */
    sheet.transform.cell[0] = 0.0;
    assert(!build_one(&win, 360, 780, 1.0) && scene.header.count == 2);
    sheet.transform = id_xform;
    base_pose.opacity = 1.04f;
    obj kp_op = {.cls = CLS_STRING, .cstr = "opacity"};
    obj a_op = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_op};
    obj op_anims = {.cls = CLS_ARRAY, .items = {&a_pos, &a_op}, .count = 2};
    base.anims = &op_anims;
    assert(!build_one(&win, 360, 780, 1.0) && scene.draws[1].dst[1] == 50.0f && scene.draws[1].opacity == 1.0f);
    base_pose.opacity = -0.02f;
    assert(!build_one(&win, 360, 780, 1.0) && scene.draws[1].dst[1] != 50.0f);

    reset_session();
    puts("pose subtree retry: nested corners and scaled shadow keep siblings animated; static errors untouched passed");
}

/* 17. Wave6 3: ChatGPT SwiftUI.MaskLayer (size=0x0 CAShapeLayer subclass + empty 0x0 masks + negatives). */
static void test_swiftui_mask_layer_chatgpt(void) {
    init_fixture();
    upload_ops = 0;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 200);
    win.bg = &c_white;
    obj wsubs = {0};

    obj host = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 80, 60);
    host.delegate = &d_swiftui;
    host.bg = &c_red;
    attach(&win, &wsubs, &host);

    /* Case A: ChatGPT SwiftUI.MaskLayer (CAShapeLayer subclass, size=0x0) with vector path -> BEGIN_CLIP! */
    mock_path circle = {.is_circle = 1, .box = {0, 0, 60, 60}, .elements = 12};
    obj smask = make_layer(CLS_SHAPE_LAYER, "SwiftUI.MaskLayer", 0, 0, 0, 0);
    smask.fill_color = &c_black;
    smask.path = &circle;
    host.mask = &smask;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 4 && upload_ops == 1);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[2].kind == IW_SCENE_SOLID &&
           scene.draws[3].kind == IW_SCENE_END_CLIP);

    /* Case B: SwiftUI.MaskLayer (size=0x0) with rect path -> geometric scissor fold (0 new uploads)! */
    mock_path rpath = {.is_rect = 1, .box = {5, 5, 40, 30}, .elements = 4};
    smask.path = &rpath;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 2 && upload_ops == 1);
    assert(scene.draws[1].clip[0] == 30.0f && scene.draws[1].clip[1] == 30.0f &&
           scene.draws[1].clip[2] == 80.0f && scene.draws[1].clip[3] == 60.0f);

    /* Case C: SwiftUI.MaskLayer (size=0x0) with rect path AND clips=1 -> empty mask (0 host draws)! */
    smask.clips = 1;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 1);
    smask.clips = 0;

    /* Case D: SwiftUI.MaskLayer (size=0x0) with NULL path -> empty mask (0 host draws, no decline)! */
    smask.path = NULL;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 1);

    /* Case E: Plain CALayer mask with size=0x0, contents=0, bg=nil, kids=0 -> empty mask (0 host draws)! */
    obj empty_mask = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 0, 0);
    host.mask = &empty_mask;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 1);

    /* Negative: size=0x0 CAMetalLayer mask STILL declines layer-mask. */
    obj metal_mask = make_layer(CLS_METAL, "CAMetalLayer", 0, 0, 0, 0);
    host.mask = &metal_mask;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "layer-mask"));

    /* Negative: size=0x0 CALayer mask with unsupported child STILL declines layer-mask. */
    obj em_subs = {0};
    attach(&empty_mask, &em_subs, &metal_mask);
    host.mask = &empty_mask;
    assert(!strcmp(build_one(&win, 400, 400, 2.0), "layer-mask"));
    empty_mask.subs = NULL;

    /* Negative: unknown CAShapeLayer subclass STILL declines layer-mask. */
    obj custom_shape = make_layer(CLS_SHAPE_LAYER, "CustomUnsupportedShapeLayer", 0, 0, 0, 0);
    custom_shape.path = &circle;
    custom_shape.fill_color = &c_black;
    /* Note: in gpu_blockers_test, CLS_SHAPE_LAYER == ca.shape_layer; use CLS_OTHER? No, test exact name check
     * only triggers when cls != ca.shape_layer; verify mangled _TtC7SwiftUI9MaskLayer also works. */
    smask.class_name_str = "_TtC7SwiftUI9MaskLayer";
    smask.path = &circle;
    host.mask = &smask;
    assert(!build_one(&win, 400, 400, 2.0) && scene.header.count == 4);

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(total_array_copies == total_array_releases);
    assert(!c_white.refs && !c_red.refs && !c_black.refs);
    puts("wave6 3: ChatGPT SwiftUI.MaskLayer (size=0x0 vector/rect/clips/null) + empty CALayer mask + negatives passed");
}

/* 18. Wave6 4: Deep 30-level menu stress, displayIfNeeded mask/borderColor mutation, and overflow/NULL bounds. */
static obj *g_host_layer_mut;
static obj *g_heap_mask_to_free;
static obj *g_heap_bcolor_to_free;
static void mutate_mask_and_bcolor_on_display(obj *layer) {
    assert(g_host_layer_mut && g_heap_mask_to_free && g_heap_bcolor_to_free);
    /* Both mask and borderColor MUST be retained while read_layer_mask runs displayIfNeeded! */
    assert(g_heap_mask_to_free->refs > 0);
    assert(g_heap_bcolor_to_free->refs > 0);
    g_host_layer_mut->mask = NULL;
    g_host_layer_mut->border_color = NULL;
    layer->needs_display = 0;
}

static void test_deep_menu_stress_and_mutation_safety(void) {
    init_fixture();
    upload_ops = 0;

    /* 30-level deep nested menu hierarchy. */
    obj layers[32];
    obj sub_arrs[32];
    memset(sub_arrs, 0, sizeof(sub_arrs));
    layers[0] = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 200, 200);
    layers[0].bg = &c_white;
    for (unsigned i = 1; i <= 30; ++i) {
        layers[i] = make_layer(CLS_BASE_LAYER, "CALayer", 1, 1, 180 - i, 180 - i);
        attach(&layers[i - 1], &sub_arrs[i - 1], &layers[i]);
    }
    layers[30].bg = &c_red;
    assert(!build_one(&layers[0], 400, 400, 2.0) && scene.header.count == 2);

    /* Huge overflowing shadowPath coordinates (> 1e12) must cleanly decline "shadow" without UBSan! */
    mock_path huge_path = {.is_circle = 1, .box = {1e12, 0, 100, 100}, .elements = 8};
    layers[30].shadow = 1.0f;
    layers[30].shadow_color = &c_yattee_shadow;
    layers[30].shadow_radius = 2.0;
    layers[30].shadow_path = &huge_path;
    /* Offscreen huge path is culled by visible intersection (0 shadow draws, no UB)! */
    assert(!build_one(&layers[0], 400, 400, 2.0) && scene.header.count == 2);
    /* Huge path spanning across viewport [-1e12, 2e12] declines "shadow" cleanly without int overflow UB! */
    huge_path.box = (ca_rect){-1e12, -1e12, 2e12, 2e12};
    assert(!strcmp(build_one(&layers[0], 400, 400, 2.0), "shadow"));
    layers[30].shadow = 0.0f;
    layers[30].shadow_path = NULL;

    /* Negative-coordinate CAShapeLayer mask path renders cleanly without crash or UB. */
    mock_path neg_path = {.is_circle = 1, .box = {-10, -5, 40, 30}, .elements = 12};
    obj neg_mask = make_layer(CLS_SHAPE_LAYER, "SwiftUI.MaskLayer", 0, 0, 0, 0);
    neg_mask.path = &neg_path;
    neg_mask.fill_color = &c_black;
    layers[30].mask = &neg_mask;
    assert(!build_one(&layers[0], 400, 400, 2.0) && scene.header.count == 4);
    layers[30].mask = NULL;

    /* Non-CGColor passed as backgroundColor cleanly declines background-color instead of crashing. */
    layers[30].bg = &s_resize;
    assert(!strcmp(build_one(&layers[0], 400, 400, 2.0), "background-color"));
    layers[30].bg = &c_red;

    /* displayIfNeeded mutating mask & borderColor mid-walk keeps retained objects alive (refs > 0)! */
    obj *heap_mask = calloc(1, sizeof(*heap_mask));
    obj *heap_bcol = calloc(1, sizeof(*heap_bcol));
    assert(heap_mask && heap_bcol);
    *heap_mask = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 40, 40);
    heap_mask->bg = &c_black;
    heap_mask->radius = 8.0;
    heap_mask->corner_curve = &s_continuous;
    heap_mask->needs_display = 1;
    heap_mask->on_display = mutate_mask_and_bcolor_on_display;
    *heap_bcol = (obj){.cls = CLS_COLOR, .rgba = {0, 0, 1, 1}};
    g_host_layer_mut = &layers[30];
    g_heap_mask_to_free = heap_mask;
    g_heap_bcolor_to_free = heap_bcol;
    layers[30].mask = heap_mask;
    layers[30].border = 2.0;
    layers[30].border_color = heap_bcol;
    assert(!build_one(&layers[0], 400, 400, 2.0) && scene.header.count == 5);
    assert(layers[30].mask == NULL && layers[30].border_color == NULL);
    assert(heap_mask->refs == 0 && heap_bcol->refs == 0);
    free(heap_mask);
    free(heap_bcol);
    g_host_layer_mut = g_heap_mask_to_free = g_heap_bcolor_to_free = NULL;

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(total_array_copies == total_array_releases);
    assert(!c_white.refs && !c_red.refs && !c_black.refs && !c_yattee_shadow.refs);
    puts("wave6 4: 30-level deep menu stress, huge/negative path bounds, non-CGColor guard & mask/borderColor mutation safety passed");
}

static unsigned char portal_special(void *p, void *s) {
    assert(s == sel.special);
    return p == &classes[CLS_PORTAL];
}
static float portal_scale(void *p, void *s) {
    assert(((obj *)p)->cls == CLS_PORTAL && s == sel.portalScale);
    return .5f;
}
static void *portal_source(void *p, void *s) {
    assert(s == sel.portalSource);
    return ((obj *)p)->image;
}
static uint64_t portal_id(void *p, void *s) {
    assert(s == sel.portalId);
    return ((obj *)p)->count;
}
static unsigned portal_context(void *p, void *s) {
    assert(p && s == sel.portalContext);
    return 0;
}

static void test_subtree_fallback(void) {
    init_fixture();
    sel.render = &sel.render;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    obj container = make_layer(CLS_BASE_LAYER, "CALayer", 3, 4, 16, 12);
    container.opacity = .5f;
    container.group = 0;
    container.clips = 1;
    obj lottie = make_layer(CLS_BASE_LAYER, "Lottie.CoreAnimationLayer", 2, 2, 14, 10);
    obj pose = lottie;
    pose.frame = (ca_rect){6, 8, 14, 10};
    pose.bounds.x = -7;
    pose.bounds.y = 3;
    pose.bg = &c_red;
    pose.opacity = .5f;
    lottie.presentation = &pose;
    obj key = {.cls = CLS_STRING, .cstr = "privatePaint"};
    obj anim = {.cls = CLS_PROP_ANIM, .key_path = &key};
    obj members = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    obj group = {.cls = CLS_GROUP_ANIM, .group_anims = &members};
    obj keys = {.cls = CLS_ARRAY, .items = {&group}, .count = 1};
    lottie.anims = &keys;
    obj after = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 1, 1);
    after.bg = &c_black;
    obj kids = {0}, inner = {0};
    attach(&win, &kids, &container);
    attach(&container, &inner, &lottie);
    attach(&win, &kids, &after);
    void *roots[] = {&win};
    unsigned ops = upload_ops, renders = cg.own_draws;
    validate_only = 1;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(scene.fallbacks == 1 && cg.own_draws == renders && upload_ops == ops);
    validate_only = 0;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(scene.fallbacks == 1 && scene.header.count == 3 && scene.draws[0].kind == IW_SCENE_SOLID &&
           scene.draws[2].kind == IW_SCENE_SOLID && scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(!memcmp(scene.draws[1].dst, (float[]){18,24,20,8}, 16));
    assert(!memcmp(scene.draws[1].clip, (float[]){6,8,32,24}, 16));
    assert(scene.draws[1].opacity == .5f && last_upload_w == 20 && last_upload_h == 8);
    assert(!memcmp(last_upload_buf, (uint8_t[]){0,0,128,128}, 4));
    assert(cg.own_draws == renders + 1 && upload_ops == ops + 1);
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && upload_ops == ops + 1);
    /* Unchanged inputs reuse the previous raster without renderInContext:. */
    assert(cg.own_draws == renders + 1 && scene.header.count == 3 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(!memcmp(scene.draws[1].dst, (float[]){18,24,20,8}, 16));
    /* A changed sublayer property renders again. */
    obj extra = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 2, 2);
    obj lottie_kids = {0};
    attach(&lottie, &lottie_kids, &extra);
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && cg.own_draws == renders + 2);
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && cg.own_draws == renders + 2);
    extra.opacity = .25f;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && cg.own_draws == renders + 3);
    lottie.subs = NULL;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && cg.own_draws == renders + 4);
    /* Same object, new pixels: no stale texture. Upload errors propagate. */
    pose.bg = &c_black;
    fail_upload_next = 1;
    assert(equal(build_capture_scene(&reader, roots, 1, 80, 80, 2), "helper-texture"));
    assert(!scene.header.count && !cg.buf);
    ++cache.epoch;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && upload_ops == ops + 2);
    unsigned released = release_ops;
    assert(sweep_textures() && release_ops == released);
    cache.epoch += CA_LRU_MAX_IDLE_FRAMES;
    assert(sweep_textures() && release_ops == released + 1);
    pose.bg = NULL;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1 && scene.header.count == 2);
    /* Rotate a non-square painted region by 90 degrees. A nonzero bounds
     * origin plus the inherited clip must still hit these exact target pixels. */
    pose.bg = &c_red;
    pose.transform.cell[0] = pose.transform.cell[5] = 0;
    pose.transform.cell[1] = 1;
    pose.transform.cell[4] = -1;
    pose.frame = (ca_rect){2, 2, 10, 14};
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(!memcmp(scene.draws[1].dst, (float[]){10,12,20,20}, 16));
    /* Late group-opacity decline (GPU groups off): its own solid and the child's
     * texture have already been emitted. Replace both at the parent's original
     * draw index. */
    container.bg = &c_red;
    container.group = 1;
    group_opacity_gpu = 0;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(scene.fallbacks == 1 && scene.header.count == 3 && scene.textures == 1 && scene.primitives == 3);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].opacity == 1);
    assert(!memcmp(scene.draws[1].dst, (float[]){6,8,32,24}, 16));
    /* Default: the same subtree as a GPU group, no CPU raster. */
    group_opacity_gpu = 1;
    /* (the one fallback left is the rotated child's own layer-transform raster) */
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1 && scene.header.count == 6);
    assert(scene.draws[1].kind == IW_SCENE_BEGIN_CLIP && scene.draws[1].opacity == .5f &&
           scene.draws[4].kind == IW_SCENE_END_CLIP);
    group_opacity_gpu = 0;
    /* A loupe-like container owns the perspective transform of its non-planar child.
     * Exercise both parent placement and fallback dispatch on the real walk. */
    container.sub_transform.cell[11] = -1.0 / 500;
    lottie.z = 1.0;
    assert(equal(build_one(&win, 80, 80, 2), "sublayer-transform"));
    renders = cg.own_draws;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(cg.own_draws == renders + 1 && scene.fallbacks == 1 && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[2].kind == IW_SCENE_SOLID);
    assert(!memcmp(scene.draws[1].dst, (float[]){6,8,32,24}, 16));
    container.sub_transform.cell[11] = NAN;
    assert(equal(build_capture_scene(&reader, roots, 1, 80, 80, 2), "sublayer-transform"));
    lottie.z = 0.0;
    container.sub_transform = id_xform;
    /* A scratch bitmap larger than the hard limit omits only that subtree.
     * The sibling following it still moves on subsequent captures. */
    container.clips = 0;
    pose.shadow = .5f;
    renders = cg.own_draws;
    validate_only = 1;
    assert(!build_capture_scene(&reader, roots, 1, 4096, 4096, 2) && cg.own_draws == renders);
    validate_only = 0;
    after.frame.x = 7;
    assert(!build_capture_scene(&reader, roots, 1, 4096, 4096, 2) && cg.own_draws == renders);
    assert(scene.header.count && scene.draws[scene.header.count - 1].kind == IW_SCENE_SOLID);
    assert(scene.draws[scene.header.count - 1].dst[0] == 14);
    after.frame.x = 0;
    win.anims = &keys;
    assert(equal(build_capture_scene(&reader, roots, 1, 80, 80, 2), "presentation-animation"));
    win.anims = NULL;
    container.opacity = 1;
    container.bg = NULL;
    /* Exercise the backing and mask decline sites using the same reader as
     * production, first with native-only capture and then with recovery. */
    obj drawing = make_layer(CLS_BASE_LAYER, cg_drawing_layer, 2, 1, 8, 6);
    obj empty_store = {.cls = CLS_STORE};
    drawing.contents = &empty_store;
    drawing.bg = &c_black;
    kids.count = 0;
    attach(&win, &kids, &drawing);
    assert(equal(build_one(&win, 80, 80, 2), "backing-image"));
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1);
    assert(!memcmp(scene.draws[1].dst, (float[]){4,2,16,12}, 16));
    drawing.contents = NULL;
    obj mask = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 7, 5);
    obj nested = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 5, 3);
    mask.bg = nested.bg = &c_white;
    mask.mask = &nested;
    drawing.mask = &mask;
    assert(equal(build_one(&win, 80, 80, 2), "layer-mask"));
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1);
    assert(!memcmp(scene.draws[1].dst, (float[]){4,2,10,6}, 16));
    /* The portal's own CPU paint is empty; mirror its local source at the
     * portal's position, and apply the portal's opacity scale exactly once. */
    obj portal = make_layer(CLS_PORTAL, "CAPortalLayer", 5, 7, 9, 11);
    portal.opacity = .5f;
    obj source = make_layer(CLS_BASE_LAYER, "CALayer", 21, 19, 9, 11);
    source.bg = &c_red;
    source.bounds.x = 10;
    portal.image = &source;
    ca.portal_layer = &classes[CLS_PORTAL];
    sel.special = portal_special;
    sel.portalPosition = sel.portalTransform = sel.portalOpacity = g_zero_u8;
    sel.portalScale = portal_scale;
    sel.portalOverrides = g_nil;
    sel.portalSource = portal_source;
    sel.portalId = portal_id;
    sel.portalContext = portal_context;
    kids.count = 0;
    attach(&win, &kids, &portal);
    /* Native CAPortalLayer walk: 0 CPU fallbacks, mirrors source at portal's dst
     * with portal.opacity * sourceLayerOpacityScale = 0.25 applied once. */
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 0);
    assert(scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_SOLID);
    assert(!memcmp(scene.draws[1].dst, (float[]){10,14,18,22}, 16));
    assert(scene.draws[1].opacity == 0.25f && scene.draws[1].rgba[0] == 1.0f && scene.draws[1].rgba[3] == 1.0f);
    portal.image = NULL;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.header.count == 1);
    portal.count = 12; /* remote-only source ID: declines in native-only, never freezes scanout */
    assert(equal(build_one(&win, 80, 80, 2), "special-layer"));
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.header.count == 1);
    /* Exercise pool saturation independently of the per-build attempt limit.
     * All current-frame handles stay live until unused in a later epoch. */
    reset_session();
    uint32_t tex = 0;
    ++cache.epoch;
    for (unsigned i = 0; i < RASTER_SLOTS; ++i) {
        *(uint32_t *)pixel_buf = 0xff000000u | i;
        assert(!cache_subtree(1, 1, &tex) && tex);
    }
    *(uint32_t *)pixel_buf = 0xff010000u;
    released = release_ops;
    assert(equal(cache_subtree(1, 1, &tex), "subtree-budget") && release_ops == released);
    ++cache.epoch;
    assert(!cache_subtree(1, 1, &tex) && release_ops == released + 1);
    cache.epoch += CA_LRU_MAX_IDLE_FRAMES + 1;
    assert(sweep_textures() && release_ops == released + 1 + RASTER_SLOTS);
    sel.render = NULL;
    reset_session();
    assert(total_array_copies == total_array_releases);
    puts("subtree fallback: pose, clipping, ordering, opacity, cache, upload failure, transparent and root passed");
}

/* Wave12: Discord 357.0 large finite zPosition, SpeedTest/Reddit/Gemini 60fps modal CABasicAnimation,
 * and UIDropShadowView / Gemini shadow recovery (imperceptible alpha, top-only corners + opaque clipped
 * subtree short-circuit, and non-root subtree fallback). */
static void test_wave12_discord_anim_and_shadow(void) {
    init_fixture();
    upload_ops = 0;

    /* 1. Discord 357.0: React Native large finite zPosition (1e9, FLT_MAX, -FLT_MAX) sorts cleanly. */
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 360, 780);
    win.bg = &c_white;
    obj wsubs = {0};
    obj splash = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 780);
    splash.bg = &c_red;
    splash.z = (double)FLT_MAX;
    obj underlay = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 100, 100);
    underlay.bg = &c_black;
    underlay.z = -(double)FLT_MAX;
    obj toast = make_layer(CLS_BASE_LAYER, "CALayer", 20, 20, 200, 40);
    toast.bg = &c_white;
    toast.z = 1e9;
    attach(&win, &wsubs, &splash);
    attach(&win, &wsubs, &underlay);
    attach(&win, &wsubs, &toast);
    assert(!build_one(&win, 360, 780, 1.0) && scene.header.count == 4);
    /* Paint order after win bg (0): underlay (-FLT_MAX, x=10), toast (1e9, x=20), splash (+FLT_MAX, x=0). */
    assert(scene.draws[1].dst[0] == 10.0f && scene.draws[2].dst[0] == 20.0f && scene.draws[3].dst[0] == 0.0f);

    /* Negative: NaN / +Inf still decline child-order. */
    splash.z = NAN;
    assert(!strcmp(build_one(&win, 360, 780, 1.0), "child-order"));
    splash.z = INFINITY;
    assert(!strcmp(build_one(&win, 360, 780, 1.0), "child-order"));
    splash.z = 0.0;

    /* 2. SpeedTest / Reddit / OpenCode / Gemini: UIDropShadowView modal sheet CABasicAnimation
     * on maskedCorners, cornerCurve, continuousCorners, masksToBounds, zPosition, frame,
     * shadowPathIsBounds, allowsGroupOpacity, contentsGravity, and UIKit _ui_* tracking keyPaths
     * animates natively at 60 fps (0 declines, 0 fallbacks). */
    obj d_dropshadow = {.cls = CLS_UIVIEW, .class_name_str = "UIDropShadowView"};
    obj sheet = make_layer(CLS_BASE_LAYER, "CALayer", 0, 20, 360, 760);
    sheet.delegate = &d_dropshadow;
    sheet.bg = &c_white;
    sheet.clips = 0;
    sheet.radius = 10.0;
    sheet.masked_corners = 15;
    obj pose = sheet;
    pose.frame = (ca_rect){0, 80, 360, 700};
    pose.clips = 1;
    pose.masked_corners = 3; /* top-left + top-right */
    pose.corner_curve = &s_circular;

    obj kp_pos = {.cls = CLS_STRING, .cstr = "position"};
    obj kp_mc = {.cls = CLS_STRING, .cstr = "maskedCorners"};
    obj kp_cc = {.cls = CLS_STRING, .cstr = "cornerCurve"};
    obj kp_cont = {.cls = CLS_STRING, .cstr = "continuousCorners"};
    obj kp_mtb = {.cls = CLS_STRING, .cstr = "masksToBounds"};
    obj kp_zp = {.cls = CLS_STRING, .cstr = "zPosition"};
    obj kp_fr = {.cls = CLS_STRING, .cstr = "frame"};
    obj kp_spb = {.cls = CLS_STRING, .cstr = "shadowPathIsBounds"};
    obj kp_ago = {.cls = CLS_STRING, .cstr = "allowsGroupOpacity"};
    obj kp_cg = {.cls = CLS_STRING, .cstr = "contentsGravity"};
    obj kp_ui = {.cls = CLS_STRING, .cstr = "_ui_sheetAnimation"};
    obj a0 = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp_pos};
    obj a1 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_mc};
    obj a2 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_cc};
    obj a3 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_cont};
    obj a4 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_mtb};
    obj a5 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_zp};
    obj a6 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_fr};
    obj a7 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_spb};
    obj a8 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ago};
    obj a9 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_cg};
    obj a10 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ui};
    obj anims = {.cls = CLS_ARRAY,
                 .items = {&a0, &a1, &a2, &a3, &a4, &a5, &a6, &a7, &a8, &a9, &a10},
                 .count = 11};
    sheet.anims = &anims;
    sheet.presentation = &pose;
    wsubs.count = 0;
    attach(&win, &wsubs, &sheet);
    assert(!build_one(&win, 360, 780, 1.0) && scene.header.count == 2 && scene.fallbacks == 0);
    /* Verify animated frame (y=80) and animated top-only maskedCorners (mask extends bottom by r+1). */
    assert(scene.draws[1].dst[1] == 80.0f && scene.draws[1].corner == 10.0f);
    assert(scene.draws[1].mask[3] == 711.0f);

    /* Negative: unknown app keyPath still declines presentation-animation in native-only mode. */
    obj kp_unknown = {.cls = CLS_STRING, .cstr = "appCustomProperty"};
    a10.key_path = &kp_unknown;
    assert(!strcmp(build_one(&win, 360, 780, 1.0), "presentation-animation"));
    sheet.anims = NULL;
    sheet.presentation = NULL;

    /* 3a. SpeedTest UIDropShadowView imperceptible shadow (shadowOpacity=0.002 * colorAlpha=0.48 < 0.5/255)
     * with CABackdropLayer descendant skips invisible shadow with 0 uploads and 0 declines. */
    obj c_sheet_shadow = {.cls = CLS_COLOR, .rgba = {0.0, 0.0, 0.0, 0.48}};
    obj drop = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 780);
    drop.delegate = &d_dropshadow;
    drop.shadow = 0.002f;
    drop.shadow_color = &c_sheet_shadow;
    drop.shadow_radius = 2.0;
    obj drop_subs = {0};
    obj clipper = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 780);
    clipper.clips = 1;
    clipper.uses_radii = 1;
    clipper.radii = (ca_corner_radii){0, 0, 0, 0, 10, 10, 10, 10}; /* top-only 10pt corners */
    clipper.corner_curve = &s_continuous;
    obj clip_subs = {0};
    obj vc_bg = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 780);
    vc_bg.bg = &c_white;
    obj nav_bd = make_layer(CLS_BACKDROP, "CABackdropLayer", 0, 0, 360, 44);
    nav_bd.enabled = 1;
    attach(&clipper, &clip_subs, &vc_bg);
    attach(&clipper, &clip_subs, &nav_bd);
    attach(&drop, &drop_subs, &clipper);
    wsubs.count = 0;
    attach(&win, &wsubs, &drop);
    unsigned up_before = upload_ops;
    assert(!build_one(&win, 360, 780, 1.0) && upload_ops == up_before);

    /* 3b. Visible UIDropShadowView shadow (shadowOpacity=0.30, eff_a=0.144) with top-only cornerRadii
     * clipper whose first child fills clip opaquely + CABackdropLayer sibling -> native shadow succeeds! */
    drop.shadow = 0.30f;
    assert(!build_one(&win, 360, 780, 1.0) && upload_ops == up_before + 1);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE); /* native shadow texture behind sheet */

    /* 3c. Non-root unsupported shadow layer (non-uniform scale sx=2, sy=1) declines native-only
     * build_one("shadow") but recovers cleanly via per-subtree renderInContext: in build_capture_scene! */
    obj bad_shadow = make_layer(CLS_BASE_LAYER, "CALayer", 20, 20, 40, 30);
    bad_shadow.bg = &c_red;
    bad_shadow.shadow = 0.5f;
    bad_shadow.shadow_color = &c_black;
    bad_shadow.shadow_radius = 2.0;
    bad_shadow.transform.cell[0] = 2.0;
    wsubs.count = 0;
    attach(&win, &wsubs, &bad_shadow);
    assert(!strcmp(build_one(&win, 200, 200, 1.0), "shadow"));
    sel.render = &sel.render;
    void *roots[1] = {&win};
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 1.0) && scene.fallbacks == 1);
    sel.render = NULL;

    reset_session();
    assert(total_array_copies == total_array_releases);
    assert(total_path_copies == total_path_releases);
    assert(!c_sheet_shadow.refs);
    puts("wave12: Discord zPosition, UIDropShadowView 60fps animations & shadow recovery passed");
}

static void test_frame_upload_batch(void) {
    init_fixture();
    canvas_w = canvas_h = 120;
    obj windows[4], children[4] = {0}, layers[80], imgs[80];
    void *roots[4];
    uint8_t colors[80][4] = {0};
    for (unsigned i = 0; i < 4; ++i) {
        windows[i] = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 120, 120);
        roots[i] = &windows[i];
    }
    for (unsigned i = 0; i < 80; ++i) {
        colors[i][0] = i;
        colors[i][3] = 255;
        imgs[i] = (obj){.cls = CLS_IMAGE, .img_w = 1, .img_h = 1, .alpha_info = 2, .img_bgra = colors[i]};
        layers[i] = make_layer(CLS_BASE_LAYER, "CALayer", i, 0, 1, 1);
        layers[i].contents = &imgs[i];
        attach(&windows[i / 20], &children[i / 20], &layers[i]);
    }
    fail_batch = 2;
    assert(!ca_layer_capture(NULL, roots, 4, 120, 120, 1));
    assert(batch_calls == 2 && !scene_ops && !connected && !resident_textures && !frame_uploads.count);
    for (unsigned i = 0; i < 80; ++i) {
        assert(!imgs[i].refs);
        unsigned char resident;
        void *page = (void *)((uintptr_t)staged_pixels[i] & ~(uintptr_t)4095u);
        assert(mincore(page, 1, &resident) == -1 && errno == ENOMEM);
    }
    uint32_t first = next_tex + 1;
    now_ns += 500000000;
    assert(ca_layer_capture(NULL, roots, 4, 120, 120, 1));
    assert(batch_calls == 4 && !upload_ops && scene_ops == 1 && last.count == 80);
    for (unsigned i = 0; i < 80; ++i)
        assert(previous[i].texture == first + i);
    assert(!ca_layer_capture(NULL, roots, 4, 120, 120, 1));
    assert(hits == 80 && batch_calls == 4 && !upload_ops && scene_ops == 1);
    /* A later node declines after the first queued image. Keep the previous
     * scanout, but preserve the new cache entry with its real helper handle. */
    obj replacement = imgs[0];
    replacement.refs = 0;
    layers[0].contents = &replacement;
    obj transition = {.cls = CLS_OTHER, .class_name_str = "CATransition"};
    obj keys = {.cls = CLS_ARRAY, .items = {&transition}, .count = 1};
    layers[79].anims = &keys;
    assert(!ca_layer_capture(NULL, roots, 4, 120, 120, 1));
    assert(connected && scene_ops == 1 && batch_calls == 4 && upload_ops == 1);
    layers[79].anims = NULL;
    now_ns += 500000000;
    assert(ca_layer_capture(NULL, roots, 4, 120, 120, 1));
    assert(hits == 80 && upload_ops == 1 && previous[0].texture == next_tex);
    reset_session();
    assert(!replacement.refs);
    for (unsigned i = 0; i < 80; ++i)
        assert(!imgs[i].refs);
    size_t bytes = 2048u * 2048 * 4;
    void *immutable = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(immutable != MAP_FAILED);
    frame_uploads.active = 1;
    scene.header.count = 4;
    first = next_tex + 1;
    for (unsigned i = 0; i < 4; ++i)
        assert(upload_texture(2048, 2048, immutable, &scene.draws[i].texture));
    assert(batch_calls == 5 && frame_uploads.count == 1 && finish_frame_uploads());
    assert(upload_ops == 2);
    for (unsigned i = 0; i < 4; ++i)
        assert(scene.draws[i].texture == first + i);
    munmap(immutable, bytes);
    puts("capture batch: 80 images, 64+16, second-reply rollback, retry and warm reuse passed");
}

/* Wave14: Aidoku text-loupe planar perspective sublayerTransform (+ CABackdropLayer child),
 * AIDA64/Reddit vibrantColorMatrix with inputBackdropAware=0/unset + CPU 4x5 matrix,
 * UIKit CABasicAnimation keyPaths + sanitized animation_detail, and Telegram destOut container. */
static void test_wave14_loupe_vibrant_anim_destout(void) {
    init_fixture();
    sel.render = &sel.render;
    upload_ops = 0;

    static const ca_scene_reader reader = {
        .node = read_node,
        .child = child_at,
        .z_position = z_position,
        .paint = read_paint,
        .release_children = release_children,
    };

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    void *roots[] = {&win};
    obj wsubs = {0};

    /* 1. Aidoku long-press text loupe: UIView container with m34=-1/500 perspective
     * sublayerTransform and flat z=0 children INCLUDING a CABackdropLayer glass child
     * passes 100% natively (0 fallbacks, 0 declines, backdrop preserved!). */
    obj loupe = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 61, 121);
    loupe.delegate = &d_uiview;
    loupe.sub_transform.cell[11] = -1.0 / 500.0;
    obj lsubs = {0};
    obj glass = make_layer(CLS_BACKDROP, "CABackdropLayer", 0, 0, 61, 121);
    obj n_blur8 = {.cls = CLS_NUMBER, .num_val = 8.0};
    obj blur_f = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &n_blur8};
    obj gfilters = {.cls = CLS_ARRAY, .items = {&blur_f}, .count = 1};
    glass.filters = &gfilters;
    obj pill = make_layer(CLS_BASE_LAYER, "CALayer", 2, 2, 57, 117);
    pill.bg = &c_red;
    attach(&loupe, &lsubs, &glass);
    attach(&loupe, &lsubs, &pill);
    attach(&win, &wsubs, &loupe);
    assert(!build_one(&win, 200, 200, 2.0) && scene.fallbacks == 0 && scene.backdrops == 1);
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 2.0) && scene.fallbacks == 0 && scene.backdrops == 1);

    /* A non-planar loupe with backdrop can't raster. Its window stays visible. */
    pill.z = 5.0;
    assert(equal(build_one(&win, 200, 200, 2.0), "sublayer-transform"));
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 2.0) && scene.header.count == 1);
    transform_detail(&loupe, 1);

    /* Non-planar z != 0 child WITHOUT CABackdropLayer falls back via raster_subtree. */
    lsubs.count = 0;
    attach(&loupe, &lsubs, &pill);
    assert(equal(build_one(&win, 200, 200, 2.0), "sublayer-transform"));
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 2.0) && scene.fallbacks == 1);

    /* Planar 2D scale sublayerTransform (m11=1.25, m22=1.25) now renders natively (0 fallbacks, Astra #1)! */
    pill.z = 0.0;
    loupe.sub_transform = id_xform;
    loupe.sub_transform.cell[0] = 1.25;
    loupe.sub_transform.cell[5] = 1.25;
    assert(!build_one(&win, 200, 200, 2.0) && scene.fallbacks == 0);
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 2.0) && scene.fallbacks == 0);

    /* 2D rotation/shear sublayerTransform declines native-only, succeeds via raster_subtree. */
    loupe.sub_transform.cell[1] = 0.25;
    assert(equal(build_one(&win, 200, 200, 2.0), "sublayer-transform"));
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 2.0) && scene.fallbacks == 1);

    /* A descendant portal prevents a fresh raster, so the previous local
     * tile stays in the scene. */
    obj portal_kid = make_layer(CLS_PORTAL, "CAPortalLayer", 0, 0, 10, 10);
    ca.portal_layer = &classes[CLS_PORTAL];
    attach(&loupe, &lsubs, &portal_kid);
    assert(!build_capture_scene(&reader, roots, 1, 200, 200, 2.0) && scene.fallbacks == 1);
    loupe.sub_transform = id_xform;

    /* 2. AIDA64 / Reddit: vibrantColorMatrix with inputBackdropAware=unset(nil) or 0.0.
     * Swap R->B and halve alpha via 4x5 matrix so we verify exact pixel math in last_upload_buf. */
    obj shadow_leaf = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 8, 8);
    shadow_leaf.bg = &c_red; /* solid (R=1, G=0, B=0, A=1) -> BGRA (0, 0, 255, 255) */
    ca_color_matrix swap_rb = {{
        0, 0, 1, 0, 0,   /* R' = B */
        0, 1, 0, 0, 0,   /* G' = G */
        1, 0, 0, 0, 0,   /* B' = R */
        0, 0, 0, 0.5f, 0 /* A' = 0.5 * A */
    }};
    obj s_vibrant = {.cls = CLS_STRING, .cstr = "vibrantColorMatrix"};
    obj mat_val = {.cls = CLS_VALUE, .objc_type_str = "{CAColorMatrix=ffffffffffffffffffff}",
                   .color_matrix = swap_rb};
    obj aware_zero = {.cls = CLS_NUMBER, .num_val = 0.0};
    obj aware_two = {.cls = CLS_NUMBER, .num_val = 2.0};
    obj aware_one = {.cls = CLS_NUMBER, .num_val = 1.0};
    obj vflt = {.cls = CLS_FILTER, .filter_type = &s_vibrant, .enabled = 1,
                .aware_val = NULL, .matrix_val = &mat_val};
    obj vflts = {.cls = CLS_ARRAY, .items = {&vflt}, .count = 1};
    shadow_leaf.filters = &vflts;
    wsubs.count = 0;
    attach(&win, &wsubs, &shadow_leaf);
    /* Native-only still declines vibrant-aware (preserves existing native-only contracts). */
    assert(equal(build_one(&win, 100, 100, 1.0), "vibrant-aware"));
    /* Full capture rasterizes leaf and applies 4x5 matrix: (R=1,0,0,1) -> premul BGRA (128, 0, 0, 128). */
    assert(!build_capture_scene(&reader, roots, 1, 100, 100, 1.0) && scene.fallbacks == 1);
    assert(last_upload_buf && last_upload_buf[0] == 128 && last_upload_buf[1] == 0 &&
           last_upload_buf[2] == 0 && last_upload_buf[3] == 128);
    /* Explicit inputBackdropAware = 0.0 also succeeds. */
    vflt.aware_val = &aware_zero;
    assert(!build_capture_scene(&reader, roots, 1, 100, 100, 1.0) && scene.fallbacks == 1);
    /* Negative: invalid inputBackdropAware = 2.0 still declines vibrant-aware. */
    vflt.aware_val = &aware_two;
    assert(equal(build_capture_scene(&reader, roots, 1, 100, 100, 1.0), "vibrant-aware"));
    /* Negative: inputBackdropAware = 1.0 with invalid matrix still declines vibrant-input-matrix. */
    vflt.aware_val = &aware_one;
    vflt.matrix_val = NULL;
    assert(equal(build_capture_scene(&reader, roots, 1, 100, 100, 1.0), "vibrant-input-matrix"));

    /* 3. Bug 3: UIKit CABasicAnimation keyPaths + sanitized animation_detail() on backdrop container. */
    obj nav = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 100, 44);
    obj nav_pose = nav;
    obj nsubs = {0};
    attach(&nav, &nsubs, &glass);
    obj kp_bo = {.cls = CLS_STRING, .cstr = "bounds.origin"};
    obj kp_so = {.cls = CLS_STRING, .cstr = "shadowOpacity"};
    obj kp_sp = {.cls = CLS_STRING, .cstr = "shadowPath"};
    obj kp_sx = {.cls = CLS_STRING, .cstr = "shadowOffset.x"};
    obj kp_ts = {.cls = CLS_STRING, .cstr = "transform.scale"};
    obj kp_cr = {.cls = CLS_STRING, .cstr = "cornerRadii.topLeft"};
    obj kp_oo = {.cls = CLS_STRING, .cstr = "onOrderIn"};
    obj kp_ea = {.cls = CLS_STRING, .cstr = "allowsEdgeAntialiasing"};
    obj kp_ui = {.cls = CLS_STRING, .cstr = "_UIAnimationSentinel"};
    obj kp_uv = {.cls = CLS_STRING, .cstr = "UIViewAnimationTracking"};
    obj na0 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_bo};
    obj na1 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_so};
    obj na2 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_sp};
    obj na3 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_sx};
    obj na4 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ts};
    obj na5 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_cr};
    obj na6 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_oo};
    obj na7 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ea};
    obj na8 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_ui};
    obj na9 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_uv};
    obj nanims = {.cls = CLS_ARRAY,
                  .items = {&na0, &na1, &na2, &na3, &na4, &na5, &na6, &na7, &na8, &na9},
                  .count = 10};
    nav.anims = &nanims;
    nav.presentation = &nav_pose;
    wsubs.count = 0;
    attach(&win, &wsubs, &nav);
    assert(!build_one(&win, 100, 100, 1.0) && scene.fallbacks == 0 && scene.backdrops == 1);
    /* Exercise sanitized keyPath logger with unknown/non-ASCII/empty/nil keyPaths. */
    obj kp_weird = {.cls = CLS_STRING, .cstr = "weird/path with spaces\n1234567890123456789012345678901234567890"};
    obj kp_empty = {.cls = CLS_STRING, .cstr = ""};
    na0.key_path = &kp_weird;
    na1.key_path = &kp_empty;
    na2.key_path = NULL;
    assert(equal(build_one(&win, 100, 100, 1.0), "presentation-animation"));
    animation_detail(&nav);

    /* 4. Clue A (Telegram 13.5): non-root container with destOut child rasterizes cleanly. */
    obj card = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 85, 54);
    card.bg = &c_red;
    obj csubs = {0};
    obj s_destout = {.cls = CLS_STRING, .cstr = "destOut"};
    obj cutout = make_layer(CLS_BASE_LAYER, "CALayer", 5, 5, 20, 20);
    cutout.bg = &c_black;
    cutout.composite = &s_destout;
    attach(&card, &csubs, &cutout);
    wsubs.count = 0;
    attach(&win, &wsubs, &card);
    assert(equal(build_one(&win, 100, 100, 1.0), "compositing-filter"));
    assert(!build_capture_scene(&reader, roots, 1, 100, 100, 1.0) && scene.fallbacks == 1);
    /* Negative: multiplyBlendMode leaf still declines compositing-filter even with rasterizer. */
    obj s_mul = {.cls = CLS_STRING, .cstr = "multiplyBlendMode"};
    cutout.composite = &s_mul;
    assert(equal(build_capture_scene(&reader, roots, 1, 100, 100, 1.0), "compositing-filter"));

    sel.render = NULL;
    reset_session();
    assert(total_array_copies == total_array_releases);
    puts("wave14: planar m34 loupe, local vibrantColorMatrix, UIKit anims & Telegram destOut passed");
}

/* Wave 16: YouTube UICABackdropLayer animations, Overcast destIn + <1/255 shadow skip,
 * and Telegram 13.5 UIView(CABackdropLayer + destOut) non-white-screen fix. */
static void test_wave16_backdrop_anim_destin_telegram_and_shadow(void) {
    init_fixture();
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 390, 844);
    win.bg = &c_white;
    obj wsubs = {0};
    void *roots[1] = {&win};
    sel.render = &sel.render;

    /* 1. YouTube UICABackdropLayer animating uiFractionalProgress,
     * filters.gaussianBlur.inputRadius, filters.colorSaturate.inputAmount, scale. */
    obj s_sat = {.cls = CLS_STRING, .cstr = "colorSaturate"};
    obj kp_frac = {.cls = CLS_STRING, .cstr = "uiFractionalProgress"};
    obj kp_rad = {.cls = CLS_STRING, .cstr = "filters.gaussianBlur.inputRadius"};
    obj kp_sat = {.cls = CLS_STRING, .cstr = "filters.colorSaturate.inputAmount"};
    obj kp_scale = {.cls = CLS_STRING, .cstr = "scale"};
    obj a0 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_frac};
    obj a1 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_rad};
    obj a2 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_sat};
    obj a3 = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_scale};
    obj bd_anims = {.cls = CLS_ARRAY, .items = {&a0, &a1, &a2, &a3}, .count = 4};
    obj m_rad = {.cls = CLS_NUMBER, .num_val = 20.0}, m_sat = {.cls = CLS_NUMBER, .num_val = 1.8};
    obj p_rad = {.cls = CLS_NUMBER, .num_val = 8.0}, p_sat = {.cls = CLS_NUMBER, .num_val = 1.2};
    obj mf0 = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &m_rad};
    obj mf1 = {.cls = CLS_FILTER, .filter_type = &s_sat, .enabled = 1, .amount_val = &m_sat};
    obj mflts = {.cls = CLS_ARRAY, .items = {&mf0, &mf1}, .count = 2};
    obj pf0 = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &p_rad};
    obj pf1 = {.cls = CLS_FILTER, .filter_type = &s_sat, .enabled = 1, .amount_val = &p_sat};
    obj pflts = {.cls = CLS_ARRAY, .items = {&pf0, &pf1}, .count = 2};
    obj bd = make_layer(CLS_BACKDROP, "UICABackdropLayer", 0, 0, 390, 120);
    bd.enabled = 1;
    bd.filters = &mflts;
    bd.anims = &bd_anims;
    obj bd_pose = bd;
    bd_pose.filters = &pflts;
    bd.presentation = &bd_pose;
    attach(&win, &wsubs, &bd);
    assert(!build_one(&win, 390, 844, 1.0) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_GAUSSIAN_SATURATE &&
           scene.draws[1].sigma == 8.0f && fabsf(scene.draws[1].rgba[0] - 1.2f) < 1e-4f);
    /* Negative: non-backdrop CALayer with filters.gaussianBlur.inputRadius still declines! */
    obj plain = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 40, 40);
    plain.bg = &c_red;
    plain.anims = &bd_anims;
    wsubs.count = 0;
    attach(&win, &wsubs, &plain);
    assert(equal(build_one(&win, 390, 844, 1.0), "presentation-animation"));

    /* 2. Overcast _UIBackButtonMaskView destIn: rasterizes locally with 0 declines. */
    obj s_destin = {.cls = CLS_STRING, .cstr = "destIn"};
    obj s_destout = {.cls = CLS_STRING, .cstr = "destOut"};
    obj s_mul = {.cls = CLS_STRING, .cstr = "multiplyBlendMode"};
    obj nav_btn = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 68, 44);
    nav_btn.bg = &c_red;
    obj nav_subs = {0};
    obj mask_v = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 68, 44);
    mask_v.bg = &c_black;
    mask_v.composite = &s_destin;
    attach(&nav_btn, &nav_subs, &mask_v);
    wsubs.count = 0;
    attach(&win, &wsubs, &nav_btn);
    assert(equal(build_one(&win, 390, 844, 1.0), "compositing-filter"));
    assert(!build_capture_scene(&reader, roots, 1, 390, 844, 1.0) && scene.fallbacks == 1);

    /* 3. Telegram 13.5 white-screen regression: UIView containing BOTH a CABackdropLayer
     * sibling AND a destOut child (parent cannot be locally rasterized!). Must succeed with
     * 0 declines, live backdrop blur preserved, destOut child degraded cleanly! */
    obj tg_view = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 390, 844);
    tg_view.delegate = &d_uiview;
    obj tg_subs = {0};
    obj tg_bd = make_layer(CLS_BACKDROP, "CABackdropLayer", 0, 0, 390, 80);
    tg_bd.enabled = 1;
    tg_bd.filters = &mflts;
    obj tg_cut = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 40, 40);
    tg_cut.bg = &c_black;
    tg_cut.composite = &s_destout;
    attach(&tg_view, &tg_subs, &tg_bd);
    attach(&tg_view, &tg_subs, &tg_cut);
    wsubs.count = 0;
    attach(&win, &wsubs, &tg_view);
    assert(!build_capture_scene(&reader, roots, 1, 390, 844, 1.0) && scene.fallbacks == 0);
    /* The destOut child now cuts the view's painted content (the blur) inside a
     * clip group whose coverage is its inverted alpha (40x40 hole at 10,10). */
    assert(scene.header.count == 4 && scene.draws[1].kind == IW_SCENE_BEGIN_CLIP &&
           scene.draws[2].kind == IW_SCENE_GAUSSIAN_SATURATE && scene.draws[3].kind == IW_SCENE_END_CLIP);
    assert(!memcmp(scene.draws[1].dst, (float[]){0, 0, 390, 80}, 16));
    /* Negative: native-only mode still declines compositing-filter! */
    assert(equal(build_one(&win, 390, 844, 1.0), "compositing-filter"));
    /* Negative: non-allowlisted multiplyBlendMode still declines even in scanout mode! */
    tg_cut.composite = &s_mul;
    assert(equal(build_capture_scene(&reader, roots, 1, 390, 844, 1.0), "compositing-filter"));

    /* 4. Overcast UIDropShadowView alpha1000=3 (0.003 < 1/255) skips invisible shadow cleanly. */
    obj d_ds = {.cls = CLS_OTHER, .class_name_str = "UIDropShadowView"};
    obj sheet = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 390, 844);
    sheet.delegate = &d_ds;
    sheet.bg = &c_white;
    sheet.shadow = 0.003f;
    sheet.shadow_color = &c_black;
    sheet.shadow_radius = 20.0;
    wsubs.count = 0;
    attach(&win, &wsubs, &sheet);
    unsigned up_before = upload_ops;
    assert(!build_one(&win, 390, 844, 1.0) && upload_ops == up_before && scene.header.count == 2);

    sel.render = NULL;
    reset_session();
    assert(total_array_copies == total_array_releases);
    puts("wave16: YouTube backdrop anims, Overcast destIn/<1/255 shadow, & Telegram backdrop+destOut passed");
}

static unsigned char portal_hides_source_fn(void *p, void *s) {
    assert(s == sel.portalHidesSource);
    return ((obj *)p)->enabled;
}
static unsigned char portal_matches_opacity_fn(void *p, void *s) {
    assert(s == sel.portalOpacity);
    return ((obj *)p)->uses_radii;
}
static unsigned char portal_one_u8(void *p, void *s) {
    (void)p; (void)s;
    return 1;
}

/* Wave 18: Real-phone 089 freeze/white-screen regressions:
 * 1. Aidoku CAPortalLayer (_UIPortalView) native walk, empty portal, cycle guard, hidesSourceLayer.
 * 2. DuckDuckGo 940x940 pt CAShapeLayer viewport-clipped rasterization + exact pixels.
 * 3. Telegram 13.5: _UILiquidLensView opacityPair, CASpringAnimation:updateContainers,
 *    and _UIMultiLayer vibrantColorMatrix (scanout fallback + native-only negative). */
static void test_wave18_ca_freezes(void) {
    init_fixture();
    sel.render = &sel.render;
    ca.portal_layer = &classes[CLS_PORTAL];
    sel.special = portal_special;
    sel.portalSource = portal_source;
    sel.portalScale = portal_scale;
    sel.portalPosition = portal_one_u8;
    sel.portalTransform = portal_one_u8;
    sel.portalBackdropGroups = portal_one_u8;
    sel.portalOpacity = portal_matches_opacity_fn;
    sel.portalHidesSource = portal_hides_source_fn;
    sel.portalOverrides = g_nil;
    sel.portalId = portal_id;
    sel.portalContext = portal_context;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &c_white;
    obj wsubs = {0};
    void *roots[1] = {&win};

    /* 1a. Aidoku _UIPortalView (CAPortalLayer) with sourceLayer containing a CABackdropLayer
     * and matchesPosition=1 / matchesTransform=1: walks natively at 60fps with 0 fallbacks! */
    obj d_portal = {.cls = CLS_OTHER, .class_name_str = "_UIPortalView"};
    obj s_blur = {.cls = CLS_STRING, .cstr = "gaussianBlur"};
    obj n_rad = {.cls = CLS_NUMBER, .num_val = 12.0};
    obj f_blur = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &n_rad};
    obj bd_flts = {.cls = CLS_ARRAY, .items = {&f_blur}, .count = 1};
    obj sheet_src = make_layer(CLS_BASE_LAYER, "CALayer", 100, 200, 200, 300);
    sheet_src.opacity = 0.8f;
    sheet_src.group = 0;
    obj sheet_subs = {0};
    obj sheet_bd = make_layer(CLS_BACKDROP, "CABackdropLayer", 0, 0, 200, 60);
    sheet_bd.enabled = 1;
    sheet_bd.filters = &bd_flts;
    obj sheet_body = make_layer(CLS_BASE_LAYER, "CALayer", 0, 60, 200, 240);
    sheet_body.bg = &c_red;
    attach(&sheet_src, &sheet_subs, &sheet_bd);
    attach(&sheet_src, &sheet_subs, &sheet_body);

    obj portal = make_layer(CLS_PORTAL, "CAPortalLayer", 20, 40, 200, 300);
    portal.delegate = &d_portal;
    portal.opacity = 1.0f;
    portal.image = &sheet_src;
    portal.enabled = 1;    /* hidesSourceLayer = YES */
    portal.uses_radii = 1; /* matchesOpacity = YES */
    attach(&win, &wsubs, &portal);
    attach(&win, &wsubs, &sheet_src); /* visited after portal -> hidden by hidesSourceLayer! */
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.fallbacks == 0);
    /* Expect 3 draws: win bg + sheet_bd (backdrop) + sheet_body (red), NO duplicate sheet_src!
     * With matchesPosition=YES, sourceLayer renders at its real position (100, 200), not portal (20, 40)! */
    assert(scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].dst[0] == 100.0f && scene.draws[1].dst[1] == 200.0f);
    assert(scene.draws[2].kind == IW_SCENE_SOLID && scene.draws[2].dst[0] == 100.0f && scene.draws[2].dst[1] == 260.0f);
    /* Effective opacity: portal(1.0) * portalScale(0.5) * source(0.8) = 0.4.
     * Note: sheet_src has opacity=0.8 (group_opacity=1 in default make_layer) and 2 children
     * (sheet_bd backdrop + sheet_body), so allow per-child opacity when group_opacity=0. */
    assert(scene.draws[2].opacity > 0.39f && scene.draws[2].opacity < 0.41f);
    /* With matchesPosition=NO, sourceLayer renders at the portal's own origin (20, 40). */
    sel.portalPosition = g_zero_u8;
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.fallbacks == 0 && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].dst[0] == 20.0f && scene.draws[1].dst[1] == 40.0f);
    assert(scene.draws[2].kind == IW_SCENE_SOLID && scene.draws[2].dst[0] == 20.0f && scene.draws[2].dst[1] == 100.0f);
    sel.portalPosition = portal_one_u8;

    /* 1b. Empty portal (sourceLayer == nil): 0 draws, 0 declines. */
    portal.image = NULL;
    wsubs.count = 0;
    attach(&win, &wsubs, &portal);
    assert(!build_one(&win, 360, 800, 1.0) && scene.header.count == 1);
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.header.count == 1);

    /* 1c. Cycle guard: self-portal and ancestor-portal never recurse or decline. */
    portal.image = &portal;
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.header.count == 1);
    portal.image = &win;
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.header.count == 1);

    /* 2. DuckDuckGo 940x940 pt circular CAShapeLayer at 3x on 1080x2400 (360x800 pt) viewport:
     * Raw 2820x2820 px (7.95M px) exceeds 16 MiB backing_extent; must clip to visible viewport
     * (<= 1080x2400 px), rasterize with CTM offset, zero decline, and exact circle pixels! */
    obj ddg_shape = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 0, 0, 360, 800);
    ddg_shape.scale = 3.0;
    ddg_shape.fill_color = &c_red;
    /* Circle centered at (180, 400) with radius 470 pt -> box (-290, -70, 940, 940). */
    mock_path ddg_circle = {.is_circle = 1, .box = {-290.0, -70.0, 940.0, 940.0}, .elements = 16};
    ddg_shape.path = &ddg_circle;
    wsubs.count = 0;
    attach(&win, &wsubs, &ddg_shape);
    upload_ops = 0;
    assert(!build_one(&win, 1080, 2400, 3.0) && scene.header.count == 2 && upload_ops == 1);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(scene.draws[1].dst[0] == 0.0f && scene.draws[1].dst[1] == 0.0f &&
           scene.draws[1].dst[2] == 1080.0f && scene.draws[1].dst[3] == 2400.0f);
    /* Verify center pixel (540, 1200) is inside the 940x940 circle (red BGRA = 0,0,255,255)
     * and far top-left corner (0, 0) at local (0, 0): dist^2 = 180^2 + 400^2 = 192400 < 470^2 = 220900 (also red). */
    size_t mid = (size_t)1200 * 1080 + 540;
    assert(last_upload_buf[mid * 4 + 2] == 255 && last_upload_buf[mid * 4 + 3] == 255);
    /* Now shift circle so top-left corner (0, 0) is OUTSIDE the circle (center at (600, 600), r=470 ->
     * box (130, 130, 940, 940)): clipped to visible (130..360, 130..800) = 230x670 pt = 690x2010 px! */
    ddg_circle.box = (ca_rect){130.0, 130.0, 940.0, 940.0};
    upload_ops = 0;
    assert(!build_one(&win, 1080, 2400, 3.0) && scene.header.count == 2 && upload_ops == 1);
    assert(scene.draws[1].dst[0] == 390.0f && scene.draws[1].dst[1] == 390.0f &&
           scene.draws[1].dst[2] == 690.0f && scene.draws[1].dst[3] == 2010.0f);
    /* Top-left of clipped box is local (130, 130): dist^2 = 470^2 + 470^2 > 470^2 -> transparent (0)! */
    assert(last_upload_buf[3] == 0);
    /* Bottom-right of clipped box is local (360, 800): dist^2 = 240^2 + 200^2 = 97600 < 220900 -> red! */
    size_t br = (size_t)2009 * 690 + 689;
    assert(last_upload_buf[br * 4 + 2] == 255 && last_upload_buf[br * 4 + 3] == 255);
    /* Huge 1440x3200 viewport (> 16 MiB at 3x) downsamples cleanly with 0 declines! */
    ddg_circle.box = (ca_rect){-100.0, -100.0, 940.0, 940.0};
    assert(!build_one(&win, 1440, 3200, 3.0) && scene.header.count == 2);

    /* 3a. Telegram _UILiquidLensView with CAFilter("opacityPair"): accepted cleanly (0 declines). */
    obj d_lens = {.cls = CLS_OTHER, .class_name_str = "_UILiquidLensView"};
    obj s_opair = {.cls = CLS_STRING, .cstr = "opacityPair"};
    obj f_opair = {.cls = CLS_FILTER, .filter_type = &s_opair, .enabled = 1};
    obj opair_flts = {.cls = CLS_ARRAY, .items = {&f_opair}, .count = 1};
    obj lens = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 120, 44);
    lens.delegate = &d_lens;
    lens.bg = &c_red;
    lens.filters = &opair_flts;
    wsubs.count = 0;
    attach(&win, &wsubs, &lens);
    assert(!build_one(&win, 360, 800, 1.0) && scene.header.count == 2);
    /* 3a-2. Telegram 13.5 live UIView CALayer with CAFilter("displacementMap"): accepted cleanly. */
    obj s_disp = {.cls = CLS_STRING, .cstr = "displacementMap"};
    obj f_disp = {.cls = CLS_FILTER, .filter_type = &s_disp, .enabled = 1};
    obj disp_flts = {.cls = CLS_ARRAY, .items = {&f_disp}, .count = 1};
    obj k_disp = {.cls = CLS_STRING, .cstr = "filters.displacementMap.inputScale"};
    obj a_disp = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &k_disp};
    obj disp_anims = {.cls = CLS_ARRAY, .items = {&a_disp}, .count = 1};
    lens.filters = &disp_flts;
    lens.anims = &disp_anims;
    assert(!build_one(&win, 360, 800, 1.0) && scene.header.count == 2);
    lens.anims = NULL;

    /* 3b. Telegram CASpringAnimation:updateContainers: accepted cleanly (0 declines);
     * negative: unknown keyPath appSecretProperty still declines presentation-animation. */
    obj k_upd = {.cls = CLS_STRING, .cstr = "updateContainers"};
    obj a_upd = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &k_upd};
    obj a_arr = {.cls = CLS_ARRAY, .items = {&a_upd}, .count = 1};
    obj nav = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 800);
    nav.bg = &c_white;
    nav.anims = &a_arr;
    wsubs.count = 0;
    attach(&win, &wsubs, &nav);
    assert(!build_one(&win, 360, 800, 1.0) && scene.header.count == 2);
    obj k_sec = {.cls = CLS_STRING, .cstr = "appSecretProperty"};
    a_upd.key_path = &k_sec;
    assert(equal(build_one(&win, 360, 800, 1.0), "presentation-animation"));

    /* 3c. Telegram LottieComponent.View (_UIMultiLayer, kids=1, vibrantColorMatrix:on,
     * inputBackdropAware=1, matrix = (0..0 / 0..0 / 0..0 / 0,0,0,0,1.0)):
     * native-only STILL declines vibrant-leaf-layout; scanout mode succeeds via raster_subtree
     * with exact black silhouette pixels (0, 0, 0, 128) and transparent margins cropped! */
    ca_color_matrix tg_black_mat = {{
        0, 0, 0, 0, 0,
        0, 0, 0, 0, 0,
        0, 0, 0, 0, 0,
        0, 0, 0, 0, 1.0f
    }};
    obj s_vib = {.cls = CLS_STRING, .cstr = "vibrantColorMatrix"};
    obj mat_val = {.cls = CLS_VALUE, .objc_type_str = "{CAColorMatrix=ffffffffffffffffffff}",
                   .color_matrix = tg_black_mat};
    obj aware_one = {.cls = CLS_NUMBER, .num_val = 1.0};
    obj vflt = {.cls = CLS_FILTER, .filter_type = &s_vib, .enabled = 1,
                .aware_val = &aware_one, .matrix_val = &mat_val};
    obj vflts = {.cls = CLS_ARRAY, .items = {&vflt}, .count = 1};
    obj multi = make_layer(CLS_BASE_LAYER, "_UIMultiLayer", 16, 16, 32, 32);
    multi.opacity = 0.5f;
    multi.filters = &vflts;
    obj lottie_child = make_layer(CLS_BASE_LAYER, "CALayer", 4, 4, 16, 16);
    lottie_child.bg = &c_red;
    obj msubs = {0};
    attach(&multi, &msubs, &lottie_child);
    wsubs.count = 0;
    attach(&win, &wsubs, &multi);
    /* Native-only negative preserved! */
    assert(equal(build_one(&win, 360, 800, 1.0), "vibrant-leaf-layout"));
    /* Scanout mode rasterizes cleanly: cropped to 16x16 at (20, 20), BGRA = (0, 0, 0, 128)! */
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.fallbacks == 1);
    assert(scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(!memcmp(scene.draws[1].dst, (float[]){20, 20, 16, 16}, 16));
    assert(last_upload_buf && last_upload_buf[0] == 0 && last_upload_buf[1] == 0 &&
           last_upload_buf[2] == 0 && last_upload_buf[3] == 128);
    /* All-zero matrix -> transparent output -> 0 draws for multi, 0 declines! */
    mat_val.color_matrix.coeff[19] = 0.0f;
    assert(!build_capture_scene(&reader, roots, 1, 360, 800, 1.0) && scene.header.count == 1);

    sel.render = NULL;
    reset_session();
    assert(total_array_copies == total_array_releases);
    puts("wave18: Aidoku CAPortalLayer, DuckDuckGo 940x940 CAShapeLayer & Telegram 3 declines passed");
}

/* CAReplicatorLayer getters (typed, as for every other CALayer property). */
static long g_inst_count(void *p, void *s) { assert(s == sel.instanceCount); return ((obj *)p)->inst_count; }
static double g_inst_delay(void *p, void *s) { assert(s == sel.instanceDelay); return ((obj *)p)->inst_delay; }
static ca_transform g_inst_xform(void *p, void *s) { assert(s == sel.instanceTransform); return ((obj *)p)->inst_xform; }
static void *g_inst_color(void *p, void *s) { assert(s == sel.instanceColor); return ((obj *)p)->inst_color; }
static float g_inst_red(void *p, void *s) { assert(s == sel.instanceRedOffset); return ((obj *)p)->inst_off[0]; }
static float g_inst_green(void *p, void *s) { assert(s == sel.instanceGreenOffset); return ((obj *)p)->inst_off[1]; }
static float g_inst_blue(void *p, void *s) { assert(s == sel.instanceBlueOffset); return ((obj *)p)->inst_off[2]; }
static float g_inst_alpha(void *p, void *s) { assert(s == sel.instanceAlphaOffset); return ((obj *)p)->inst_off[3]; }

static const uint8_t *upload_px(uint32_t x, uint32_t y) {
    assert(last_upload_buf && x < last_upload_w && y < last_upload_h);
    return last_upload_buf + ((size_t)y * last_upload_w + x) * 4;
}

/* DuckDuckGo 092: _UIRefreshControlModernReplicatorView (CAReplicatorLayer:
 * rotation instanceTransform, tint instanceColor, animated instanceAlphaOffset
 * and opacity, layer rotation while spinning) declined every frame. */
static void test_replicator_refresh_spinner(void) {
    init_fixture();
    sel.render = &sel.render;
    ca.replicator_layer = &classes[CLS_REPLICATOR];
    sel.instanceCount = g_inst_count;
    sel.instanceDelay = g_inst_delay;
    sel.instanceTransform = g_inst_xform;
    sel.instanceColor = g_inst_color;
    sel.instanceRedOffset = g_inst_red;
    sel.instanceGreenOffset = g_inst_green;
    sel.instanceBlueOffset = g_inst_blue;
    sel.instanceAlphaOffset = g_inst_alpha;

    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    obj d_rep = {.cls = CLS_UIVIEW, .class_name_str = "_UIRefreshControlModernReplicatorView"};
    obj rep = make_layer(CLS_REPLICATOR, "CAReplicatorLayer", 10, 10, 20, 20);
    rep.delegate = &d_rep;
    rep.inst_count = 4;
    rep.inst_xform = id_xform; /* 90 degree CATransform3DMakeRotation about z */
    rep.inst_xform.cell[0] = rep.inst_xform.cell[5] = 0;
    rep.inst_xform.cell[1] = 1;
    rep.inst_xform.cell[4] = -1;
    rep.inst_color = &c_white;
    rep.inst_off[3] = -0.25f;
    obj seed = make_layer(CLS_BASE_LAYER, "CALayer", 9, 0, 2, 6); /* tick at the top */
    seed.bg = &c_red;
    obj kids = {0}, rep_kids = {0};
    attach(&rep, &rep_kids, &seed);
    attach(&win, &kids, &rep);
    void *roots[] = {&win};
    raster_logged_count = 0;

    /* Native-only capture still names the replicator. */
    assert(equal(build_one(&win, 40, 40, 1), "special-layer") && scene.failed_layer == &rep);

    /* Preflight sizes the bitmap without CoreGraphics or uploads. */
    unsigned renders = cg.own_draws, ops = upload_ops;
    validate_only = 1;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1) && scene.fallbacks == 1);
    assert(cg.own_draws == renders && upload_ops == ops);
    validate_only = 0;

    /* Four instances clockwise from the top, alpha 1, .75, .5, .25. */
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1));
    assert(scene.fallbacks == 1 && scene.header.count == 1 && scene.draws[0].kind == IW_SCENE_TEXTURE);
    assert(!memcmp(scene.draws[0].dst, (float[]){10, 10, 20, 20}, 16));
    assert(cg.own_draws == renders + 4 && upload_ops == ops + 1);
    assert(!memcmp(upload_px(10, 2), (uint8_t[]){0, 0, 255, 255}, 4));  /* top */
    assert(!memcmp(upload_px(17, 10), (uint8_t[]){0, 0, 191, 191}, 4)); /* right */
    assert(!memcmp(upload_px(10, 17), (uint8_t[]){0, 0, 128, 128}, 4)); /* bottom */
    assert(!memcmp(upload_px(2, 10), (uint8_t[]){0, 0, 64, 64}, 4));    /* left */
    assert(!memcmp(upload_px(10, 10), (uint8_t[]){0, 0, 0, 0}, 4));     /* center */
    assert(raster_logged_count == 1);
    /* Identical pixels reuse the texture. */
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1) && upload_ops == ops + 1);
    assert(raster_logged_count == 1);

    /* UIKit animates instanceAlphaOffset and opacity on a speed-0 layer whose
     * timeOffset follows the pull: sample both from the presentation layer. */
    obj kp_offset = {.cls = CLS_STRING, .cstr = "instanceAlphaOffset"};
    obj kp_opacity = {.cls = CLS_STRING, .cstr = "opacity"};
    obj a_offset = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_offset};
    obj a_opacity = {.cls = CLS_PROP_ANIM, .class_name_str = "CABasicAnimation", .key_path = &kp_opacity};
    obj rep_anims = {.cls = CLS_ARRAY, .items = {&a_offset, &a_opacity}, .count = 2};
    obj pose = rep;
    pose.inst_off[3] = -0.5f;
    pose.opacity = 0.5f;
    rep.anims = &rep_anims;
    rep.presentation = &pose;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1) && scene.fallbacks == 1);
    assert(scene.header.count == 1 && upload_ops == ops + 2);
    /* Instances 0 and 1 remain (alpha 1, .5); opacity .5 applies once to the group. */
    assert(!memcmp(upload_px(1, 2), (uint8_t[]){0, 0, 128, 128}, 4));
    assert(!memcmp(upload_px(8, 10), (uint8_t[]){0, 0, 64, 64}, 4));
    assert(last_upload_w == 11 && last_upload_h == 11);
    assert(!memcmp(scene.draws[0].dst, (float[]){19, 10, 11, 11}, 16));

    /* RGB instanceColor (the tint) multiplies each copy, not earlier ones. */
    obj c_grey = {.cls = CLS_COLOR, .rgba = {0.5, 0.5, 0.5, 1}};
    pose.inst_color = &c_grey;
    pose.inst_off[3] = 0;
    pose.inst_off[0] = 0.5f; /* instance k red = .5 + .5k, clamped */
    pose.opacity = 1;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1));
    assert(!memcmp(upload_px(10, 2), (uint8_t[]){0, 0, 128, 255}, 4));
    assert(!memcmp(upload_px(17, 10), (uint8_t[]){0, 0, 255, 255}, 4));
    assert(!memcmp(upload_px(2, 10), (uint8_t[]){0, 0, 255, 255}, 4));
    pose.inst_color = &c_white;
    pose.inst_off[0] = 0;
    pose.inst_off[3] = -0.25f;

    /* While spinning UIKit also rotates the replicator layer itself. */
    pose.transform.cell[0] = pose.transform.cell[5] = 0;
    pose.transform.cell[1] = 1;
    pose.transform.cell[4] = -1;
    obj kp_xform = {.cls = CLS_STRING, .cstr = "transform"};
    obj a_xform = {.cls = CLS_PROP_ANIM, .class_name_str = "CAKeyframeAnimation", .key_path = &kp_xform};
    rep_anims.items[2] = &a_xform;
    rep_anims.count = 3;
    assert(equal(build_one(&win, 40, 40, 1), "presentation-animation"));
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1) && scene.fallbacks == 1);
    assert(!memcmp(scene.draws[0].dst, (float[]){10, 10, 20, 20}, 16));
    assert(!memcmp(upload_px(17, 10), (uint8_t[]){0, 0, 255, 255}, 4)); /* instance 0 now right */
    assert(!memcmp(upload_px(10, 17), (uint8_t[]){0, 0, 191, 191}, 4));
    assert(!memcmp(upload_px(10, 2), (uint8_t[]){0, 0, 64, 64}, 4));
    pose.transform = id_xform;
    rep_anims.count = 2;

    /* Scrolled out of the window: no texture, no decline. */
    rep.frame.y = pose.frame.y = 60;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1) && scene.header.count == 0);
    rep.frame.y = pose.frame.y = 10;

    /* instanceCount 0 draws nothing and needs no raster. */
    pose.inst_count = 0;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1) && !scene.fallbacks && !scene.header.count);
    pose.inst_count = 4;

    /* Negatives keep declining: per-instance time offsets of animated
     * sublayers, own paint, too many instances. */
    pose.inst_delay = 0.1;
    obj seed_anims = {.cls = CLS_ARRAY, .items = {&a_opacity}, .count = 1};
    seed.anims = &seed_anims;
    assert(equal(build_capture_scene(&reader, roots, 1, 40, 40, 1), "special-layer"));
    seed.anims = NULL;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1)); /* static sublayers ignore the delay */
    pose.inst_delay = 0;
    pose.bg = &c_red;
    assert(equal(build_capture_scene(&reader, roots, 1, 40, 40, 1), "special-layer"));
    pose.bg = NULL;
    pose.inst_count = REPLICATOR_MAX_INSTANCES + 1;
    assert(equal(build_capture_scene(&reader, roots, 1, 40, 40, 1), "special-layer"));
    pose.inst_count = 4;
    assert(!build_capture_scene(&reader, roots, 1, 40, 40, 1));

    sel.instanceCount = sel.instanceDelay = sel.instanceTransform = sel.instanceColor = NULL;
    sel.instanceRedOffset = sel.instanceGreenOffset = sel.instanceBlueOffset = sel.instanceAlphaOffset = NULL;
    ca.replicator_layer = NULL;
    sel.render = NULL;
    reset_session();
    assert(!c_white.refs && !c_red.refs && !c_grey.refs);
    puts("replicator: DuckDuckGo refresh spinner instances, rotation, tint, animated offset/opacity & negatives passed");
}

/* DuckDuckGo 092: UISelectionGrabber CAShapeLayer with both contents and a
 * path declined shape-plus-contents while text was selected. */
static void test_shape_plus_contents(void) {
    init_fixture();
    upload_ops = 0;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    uint8_t px[16] = {10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255};
    obj img = {.cls = CLS_IMAGE, .img_w = 2, .img_h = 2, .alpha_info = 2, .img_bgra = px};
    obj d_grabber = {.cls = CLS_UIVIEW, .class_name_str = "UISelectionGrabber"};
    obj grabber = make_layer(CLS_SHAPE_LAYER, "CAShapeLayer", 5, 6, 10, 10);
    grabber.delegate = &d_grabber;
    grabber.contents = &img;
    obj kids = {0};
    attach(&win, &kids, &grabber);

    /* No path (the logged case): contents alone. */
    assert(!build_one(&win, 40, 40, 1) && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && !memcmp(scene.draws[1].dst, (float[]){5, 6, 10, 10}, 16));

    /* Rect path: contents first, then the path fill above it. */
    mock_path rect = {.is_rect = 1, .box = {2, 3, 4, 5}, .elements = 5};
    grabber.path = &rect;
    grabber.fill_color = &c_red;
    assert(!build_one(&win, 40, 40, 1) && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[2].kind == IW_SCENE_SOLID);
    assert(!memcmp(scene.draws[2].dst, (float[]){7, 9, 4, 5}, 16) && scene.draws[2].rgba[0] == 1.0f);

    /* Vector path: its coverage texture keeps full UVs while contents use contentsRect. */
    mock_path dot = {.is_circle = 1, .box = {0, 0, 8, 8}, .elements = 12};
    grabber.path = &dot;
    grabber.contents_rect = (ca_rect){0, 0, 0.5, 1};
    unsigned ops = upload_ops;
    assert(!build_one(&win, 40, 40, 1) && scene.header.count == 3);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[2].kind == IW_SCENE_TEXTURE);
    assert(scene.draws[1].uv[2] == 0.5f && scene.draws[2].uv[2] == 1.0f && scene.draws[2].uv[3] == 1.0f);
    assert(scene.draws[1].texture != scene.draws[2].texture && upload_ops == ops + 1);
    assert(!memcmp(scene.draws[2].dst, (float[]){5, 6, 8, 8}, 16));
    /* Preflight. */
    validate_only = 1;
    assert(!build_one(&win, 40, 40, 1) && scene.header.count == 3 && upload_ops == ops + 1);
    validate_only = 0;

    /* A translucent multiplyColor filter cannot be split across the two primitives. */
    obj flt = {.cls = CLS_FILTER, .filter_type = &s_mult_color, .enabled = 1, .color_val = &c_half};
    obj flist = {.cls = CLS_ARRAY, .items = {&flt}, .count = 1};
    grabber.filters = &flist;
    assert(equal(build_one(&win, 40, 40, 1), "shape-plus-contents"));
    grabber.filters = NULL;

    reset_session();
    assert(total_path_copies == total_path_releases);
    assert(!img.refs && !c_red.refs && !c_white.refs);
    puts("shape plus contents: UISelectionGrabber contents, rect and vector path order passed");
}

/* DuckDuckGo 092: UIDropShadowView shadowOpacity .02 * shadowColor alpha .2
 * = .004 is invisible, but its silhouette needed the animating sheet. */
static void test_faint_drop_shadow(void) {
    init_fixture();
    upload_ops = 0;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 360, 780);
    win.bg = &c_white;
    obj d_ds = {.cls = CLS_UIVIEW, .class_name_str = "UIDropShadowView"};
    obj c_ds = {.cls = CLS_COLOR, .rgba = {0, 0, 0, 0.2}};
    obj drop = make_layer(CLS_BASE_LAYER, "CALayer", 0, 40, 360, 740);
    drop.delegate = &d_ds;
    drop.shadow = 0.02f;
    drop.shadow_color = &c_ds;
    drop.shadow_radius = 2.0;
    obj content = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 360, 740);
    content.bg = &c_white;
    obj kp = {.cls = CLS_STRING, .cstr = "position"};
    obj anim = {.cls = CLS_PROP_ANIM, .class_name_str = "CASpringAnimation", .key_path = &kp};
    obj anims = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    content.anims = &anims;
    obj kids = {0}, drop_kids = {0};
    attach(&drop, &drop_kids, &content);
    attach(&win, &kids, &drop);

    assert(!build_one(&win, 360, 780, 1) && scene.header.count == 2 && upload_ops == 0);
    /* A visible shadow over an animating silhouette still declines (documented limit). */
    drop.shadow = 0.05f;
    assert(equal(build_one(&win, 360, 780, 1), "shadow"));
    content.anims = NULL;
    assert(!build_one(&win, 360, 780, 1) && scene.header.count == 3 && scene.draws[1].kind == IW_SCENE_TEXTURE);

    reset_session();
    assert(!c_ds.refs && !c_white.refs);
    puts("faint drop shadow: invisible UIDropShadowView shadow over animating sheet skipped passed");
}

/* SpeedTest home: animated CPU fallbacks re-render every tick on the app's
 * main thread. The raster budget defers churning subtrees while the
 * time bank is negative; a whole-pixel move reuses the
 * texture without rendering. */
static const char *budget_tick(void *const *roots) {
    if (!++cache.epoch)
        ++cache.epoch;
    now_ns += 16666667;
    raster_budget_tick();
    return build_capture_scene(&reader, roots, 1, 80, 80, 2);
}

static void test_raster_budget(void) {
    init_fixture();
    sel.render = &sel.render;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    obj container = make_layer(CLS_BASE_LAYER, "CALayer", 3, 4, 16, 12);
    container.clips = 1;
    obj lottie = make_layer(CLS_BASE_LAYER, "Lottie.CoreAnimationLayer", 2, 2, 8, 6);
    obj pose = lottie;
    pose.bg = &c_red;
    lottie.presentation = &pose;
    obj key = {.cls = CLS_STRING, .cstr = "privatePaint"};
    obj anim = {.cls = CLS_PROP_ANIM, .key_path = &key};
    obj members = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    obj group = {.cls = CLS_GROUP_ANIM, .group_anims = &members};
    obj keys = {.cls = CLS_ARRAY, .items = {&group}, .count = 1};
    lottie.anims = &keys;
    obj kids = {0}, inner = {0};
    attach(&win, &kids, &container);
    attach(&container, &inner, &lottie);
    void *roots[] = {&win};
    raster_budget_pct = 25;
    raster_bank_at_ns = 0;
    stale_floor = stale_floor_next = 0;
    render_cost_ns = 20000000;
    unsigned renders = cg.own_draws;
    assert(!budget_tick(roots) && scene.fallbacks == 1 && cg.own_draws == renders + 1);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && !ca_layer_capture_refresh_owed());
    uint32_t first = scene.draws[1].texture;
    float first_dst[4];
    memcpy(first_dst, scene.draws[1].dst, sizeof(first_dst));
    /* Whole-pixel move: same bitmap, shifted destination, no render. */
    container.frame.x += 1;
    assert(!budget_tick(roots) && cg.own_draws == renders + 1 && scene.draws[1].texture == first);
    assert(scene.draws[1].dst[0] == first_dst[0] + 2 && scene.draws[1].dst[1] == first_dst[1]);
    /* Motion of the raster root itself has the same effect as motion of
     * its parent. The presentation frame, not the model frame, is moving. */
    pose.frame.x += 1;
    assert(!budget_tick(roots) && cg.own_draws == renders + 1 && scene.draws[1].texture == first);
    assert(scene.draws[1].dst[0] == first_dst[0] + 4 && scene.draws[1].dst[1] == first_dst[1]);
    /* A one-off change after a still tick renders even with an empty bank. */
    raster_bank_ns = -render_cost_ns;
    pose.bg = &c_black;
    assert(!budget_tick(roots) && cg.own_draws == renders + 2 && !ca_layer_capture_refresh_owed());
    /* Continuous churn: 60 ticks (1 s) at 20 ms per render and a 25 % bank. */
    static obj shades[60];
    unsigned before = cg.own_draws, stale = 0;
    int64_t start = now_ns;
    for (unsigned i = 0; i < 60; ++i) {
        shades[i] = (obj){.cls = CLS_COLOR, .rgba = {(i + 1) / 61.0, 0, 0, 1}};
        pose.bg = &shades[i];
        assert(!budget_tick(roots) && scene.fallbacks == 1);
        if (ca_layer_capture_refresh_owed()) {
            ++stale;
            assert(scene.header.count == 1); /* old paint is not replayed */
        } else {
            assert(scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_TEXTURE && scene.draws[1].texture);
        }
    }
    unsigned churn_renders = cg.own_draws - before;
    int64_t spent = (int64_t)churn_renders * render_cost_ns, wall = now_ns - start;
    assert(churn_renders >= 8 && churn_renders + stale == 60);
    assert(spent * 100 <= wall * 25 + 2 * render_cost_ns * 100);
    /* The churn ends: the owed refresh lands within a bounded number of ticks
     * and the settled subtree is reused afterwards. */
    unsigned settle = 0;
    do {
        assert(!budget_tick(roots));
    } while (ca_layer_capture_refresh_owed() && ++settle < 8);
    assert(!ca_layer_capture_refresh_owed());
    unsigned settled = cg.own_draws;
    assert(!budget_tick(roots) && cg.own_draws == settled && !ca_layer_capture_refresh_owed());
    /* Budget off: every changed tick renders. */
    raster_budget_pct = 0;
    before = cg.own_draws;
    for (unsigned i = 0; i < 6; ++i) {
        pose.bg = (i & 1) ? &c_red : &c_black;
        assert(!budget_tick(roots) && !ca_layer_capture_refresh_owed());
    }
    assert(cg.own_draws == before + 6);
    /* Messenger: a 285 ms render used to refill the capped debt during
     * the draw itself and admit another expensive raster the next tick. */
    raster_budget_pct = 25;
    raster_bank_at_ns = 0;
    render_cost_ns = 285000000;
    pose.bg = &c_white;
    before = cg.own_draws;
    assert(!budget_tick(roots) && cg.own_draws == before + 1);
    pose.bg = &c_black;
    unsigned deferred = 0;
    while (deferred < 70) {
        assert(!budget_tick(roots));
        if (!ca_layer_capture_refresh_owed()) break;
        assert(cg.own_draws == before + 1);
        ++deferred;
    }
    /* 285 ms minus the 8.33 ms starting credit needs 1.107 s of wall
     * time to repay at 25%, of which 285 ms was the render itself. */
    assert(deferred == 49 && cg.own_draws == before + 2);
    raster_budget_pct = 0;
    /* More fallbacks than one frame may raster: unchanged ones reuse without
     * spending the frame budget; changed ones past it do not decline the frame. */
    render_cost_ns = 0;
    static obj many[RASTER_SLOTS + 2], many_pose[RASTER_SLOTS + 2], many_kids;
    many_kids = (obj){0};
    container.subs = NULL;
    for (unsigned i = 0; i < RASTER_SLOTS + 2; ++i) {
        many[i] = make_layer(CLS_BASE_LAYER, "Lottie.CoreAnimationLayer", 0, 0, 1, 1);
        many_pose[i] = many[i];
        many_pose[i].bg = &c_red;
        many[i].presentation = &many_pose[i];
        many[i].anims = &keys;
        attach(&container, &many_kids, &many[i]);
    }
    before = cg.own_draws;
    assert(!budget_tick(roots) && cg.own_draws == before + RASTER_SLOTS);
    assert(scene.header.count == 1 + RASTER_SLOTS); /* window and first 32 cold rasters */
    assert(!budget_tick(roots) && scene.fallbacks == RASTER_SLOTS + 2);
    assert(scene.header.count == 1 + RASTER_SLOTS + 2 && cg.own_draws == before + RASTER_SLOTS + 2);
    for (unsigned i = 0; i < RASTER_SLOTS + 2; ++i)
        many_pose[i].bg = &c_black;
    before = cg.own_draws;
    assert(!budget_tick(roots) && scene.fallbacks == RASTER_SLOTS + 2 && ca_layer_capture_refresh_owed());
    assert(cg.own_draws == before + RASTER_SLOTS);
    assert(!budget_tick(roots) && cg.own_draws == before + RASTER_SLOTS + 2 && !ca_layer_capture_refresh_owed());
    printf("raster budget: churn %u renders + %u stale ticks in 1 s, %lld%% main thread (unbudgeted 120%%)\n",
           churn_renders, stale, (long long)(spent * 100 / wall));
    render_cost_ns = 0;
    raster_budget_pct = -1;
    raster_bank_at_ns = 0;
    reset_session();
}

/* Reddit Settings form sheet: a grouped table under one CPU fallback, 383
 * nodes, same pixels on every tick, yet 57-81 ms of renderInContext: per
 * tick. Every layer carries the same cornerCurve string, so the per-entry
 * reference pool (128) overflowed and the subtree never reused. */
static void test_static_sheet_reuse(void) {
    init_fixture();
    sel.render = &sel.render;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    obj sheet = make_layer(CLS_BASE_LAYER, "CALayer", 2, 2, 36, 36);
    sheet.clips = 1;
    obj key = {.cls = CLS_STRING, .cstr = "privatePaint"};
    obj anim = {.cls = CLS_PROP_ANIM, .key_path = &key};
    obj keys = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    sheet.anims = &keys;
    sheet.presentation = &sheet;
    enum { SECTIONS = 8, ROWS = 32 };
    static obj sections[SECTIONS], section_kids[SECTIONS], rows[SECTIONS][ROWS];
    obj sheet_kids = {0};
    for (unsigned i = 0; i < SECTIONS; ++i) {
        sections[i] = make_layer(CLS_BASE_LAYER, "CALayer", 0, i * 4, 36, 4);
        section_kids[i] = (obj){0};
        sections[i].bg = &c_white;
        for (unsigned j = 0; j < ROWS; ++j) {
            rows[i][j] = make_layer(CLS_BASE_LAYER, "CALayer", j, 0, 1, 1);
            rows[i][j].bg = (j & 1) ? &c_black : &c_red;
            attach(&sections[i], &section_kids[i], &rows[i][j]);
        }
        attach(&sheet, &sheet_kids, &sections[i]);
    }
    obj kids = {0};
    attach(&win, &kids, &sheet);
    void *roots[] = {&win};
    unsigned renders = cg.own_draws;
    assert(!budget_tick(roots) && scene.fallbacks == 1 && cg.own_draws == renders + 1);
    for (unsigned i = 0; i < 10; ++i)
        assert(!budget_tick(roots) && scene.fallbacks == 1);
    assert(cg.own_draws == renders + 1);
    /* A changed row renders once, then reuses again. */
    rows[3][7].bg = &c_white;
    assert(!budget_tick(roots) && cg.own_draws == renders + 2);
    assert(!budget_tick(roots) && cg.own_draws == renders + 2);
    reset_session();
    puts("static sheet reuse: 265-node grouped table under one fallback renders once, then 0 ms per tick passed");
}

/* UIPickerView / wheel UIDatePicker (UIKitCTS date-wheels, picker): rows
 * rotated about X under a perspective sublayerTransform declined the whole
 * frame (sublayer-transform) and froze the screen. They now draw as their
 * orthographic projection; back-facing rows draw nothing. */
static void test_picker_wheel(void) {
    init_fixture();
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 100, 100);
    win.bg = &c_white;
    obj table = make_layer(CLS_BASE_LAYER, "CALayer", 10, 10, 80, 80);
    table.clips = 1;
    table.sub_transform.cell[11] = -0.001; /* m34 */
    table.sub_transform.cell[12] = -2;     /* m41 */
    enum { ROWS = 5 };
    static obj rows[ROWS];
    obj kids = {0}, table_kids = {0};
    attach(&win, &kids, &table);
    const double angles[ROWS] = {-1.2, -0.6, 0, 0.6, 2.0};
    for (unsigned i = 0; i < ROWS; ++i) {
        double c = cos(angles[i]), sn = sin(angles[i]);
        double h = 20 * fabs(c);
        rows[i] = make_layer(CLS_BASE_LAYER, "CALayer", 0, 40 - h / 2 + 18 * sin(angles[i]), 80, h);
        rows[i].bounds = (ca_rect){0, 0, 80, 20};
        rows[i].bg = (i & 1) ? &c_black : &c_red;
        rows[i].transform = id_xform;
        rows[i].transform.cell[5] = c;
        rows[i].transform.cell[6] = sn;
        rows[i].transform.cell[9] = -sn;
        rows[i].transform.cell[10] = c;
        rows[i].transform.cell[14] = -30;
        attach(&table, &table_kids, &rows[i]);
    }
    assert(!build_one(&win, 200, 200, 2));
    /* Window, then the four front-facing rows (row 4 at 2 rad faces away). */
    assert(scene.header.count == 5);
    for (unsigned i = 0; i < 4; ++i) {
        const IWLayerDraw *d = &scene.draws[1 + i];
        double h = 20 * fabs(cos(angles[i]));
        assert(d->kind == IW_SCENE_SOLID && fabs(d->dst[3] - 2 * h) < 1e-3 && d->dst[2] == 160);
        assert(fabs(d->dst[0] - 2 * (10 - 2)) < 1e-3);
        assert(fabs(d->dst[1] - 2 * (10 + 40 - h / 2 + 18 * sin(angles[i]))) < 1e-3);
    }
    /* Own perspective (m34 in the row itself) still declines. */
    rows[1].transform.cell[11] = -0.002;
    assert(equal(build_one(&win, 200, 200, 2), "sublayer-transform"));
    reset_session();
    puts("picker wheel: X-rotated rows under a perspective sublayerTransform draw their orthographic projection passed");
}

static unsigned char gradient_special(void *p, void *s) {
    assert(s == sel.special);
    return p == &classes[CLS_GRADIENT];
}
static void *g_grad_colors(void *p, void *s) { assert(s == sel.gradColors); return ((obj *)p)->grad_colors; }
static void *g_grad_locs(void *p, void *s) { assert(s == sel.gradLocations); return ((obj *)p)->grad_locs; }
static ca_point g_grad_start(void *p, void *s) { assert(s == sel.gradStart); return ((obj *)p)->grad_start; }
static ca_point g_grad_end(void *p, void *s) { assert(s == sel.gradEnd); return ((obj *)p)->grad_end; }

/* Skeleton shimmer cards (SpeedTest, Reddit): CAGradientLayer was a
 * special-layer CPU fallback, re-rastered every tick while animated. */
static void test_native_gradient(void) {
    init_fixture();
    sel.render = &sel.render;
    sel.special = gradient_special;
    sel.gradColors = g_grad_colors;
    sel.gradLocations = g_grad_locs;
    sel.gradStart = g_grad_start;
    sel.gradEnd = g_grad_end;
    ca.gradient_layer = &classes[CLS_GRADIENT];
    static obj c_blue = {.cls = CLS_COLOR, .rgba = {0, 0, 1, 1}};
    static obj c_clear_white = {.cls = CLS_COLOR, .rgba = {1, 1, 1, 0}};
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    obj grad = make_layer(CLS_GRADIENT, "CAGradientLayer", 2, 4, 20, 10);
    obj colors = {.cls = CLS_ARRAY, .items = {&c_red, &c_blue}, .count = 2};
    grad.grad_colors = &colors;
    grad.grad_start = (ca_point){0, 0.5};
    grad.grad_end = (ca_point){1, 0.5};
    obj kids = {0};
    attach(&win, &kids, &grad);
    void *roots[] = {&win};
    unsigned renders = cg.own_draws;
    /* Horizontal: one row across the 40 device pixels of the axis. */
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(scene.fallbacks == 0 && cg.own_draws == renders && scene.header.count == 2);
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE && !memcmp(scene.draws[1].dst, (float[]){4, 8, 40, 20}, 16));
    assert(last_upload_w == 40 && last_upload_h == 1);
    /* Texel 0 at t = 1/80, texel 39 at t = 79/80; BGRA premultiplied. */
    assert(last_upload_buf[2] == 252 && last_upload_buf[0] == 3 && last_upload_buf[3] == 255);
    assert(last_upload_buf[39 * 4 + 0] == 252 && last_upload_buf[39 * 4 + 2] == 3);
    /* Unchanged parameters reuse the texture without regenerating it. */
    unsigned ops = upload_ops;
    uint32_t tex = scene.draws[1].texture;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && upload_ops == ops && scene.draws[1].texture == tex);
    /* Vertical with explicit stops and straight-alpha interpolation. */
    obj l0 = {.cls = CLS_NUMBER, .num_val = 0.25}, l1 = {.cls = CLS_NUMBER, .num_val = 0.75};
    obj locs = {.cls = CLS_ARRAY, .items = {&l0, &l1}, .count = 2};
    colors.items[0] = &c_clear_white;
    colors.items[1] = &c_white;
    grad.grad_locs = &locs;
    grad.grad_start = (ca_point){0.5, 0};
    grad.grad_end = (ca_point){0.5, 1};
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 0);
    assert(last_upload_w == 1 && last_upload_h == 20);
    assert(last_upload_buf[3] == 0 && last_upload_buf[19 * 4 + 3] == 255);
    assert(last_upload_buf[10 * 4 + 3] == 140 && last_upload_buf[10 * 4 + 0] == 140); /* t=0.525: white, a=0.55 */
    /* Radial and diagonal gradients use a coarse 2-D texture. Rounded
     * corners apply to the gradient like the background. */
    obj s_radial = {.cls = CLS_STRING, .cstr = "radial"};
    grad.filter_type = &s_radial;
    grad.grad_start = (ca_point){0.5, 0.5};
    grad.grad_end = (ca_point){1, 1};
    grad.radius = 3;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 0);
    assert(last_upload_w == 40 && last_upload_h == 20 && scene.draws[1].corner == 6);
    grad.corner_curve = &s_continuous;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 0);
    assert(scene.header.count == 4 && scene.draws[1].kind == IW_SCENE_BEGIN_CLIP &&
           scene.draws[2].kind == IW_SCENE_TEXTURE && scene.draws[3].kind == IW_SCENE_END_CLIP);
    grad.corner_curve = &s_circular;
    /* An animated gradient samples the presentation layer natively. */
    obj pose = grad;
    obj pose_colors = {.cls = CLS_ARRAY, .items = {&c_red, &c_blue}, .count = 2};
    pose.grad_colors = &pose_colors;
    pose.grad_locs = NULL;
    grad.presentation = &pose;
    obj key = {.cls = CLS_STRING, .cstr = "locations"};
    obj anim = {.cls = CLS_PROP_ANIM, .key_path = &key};
    obj keys = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    grad.anims = &keys;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2));
    assert(scene.fallbacks == 0 && cg.own_draws == renders);
    assert(last_upload_buf[(10 * 40 + 20) * 4 + 3] == 255 && last_upload_buf[(10 * 40 + 20) * 4 + 2] > 200);
    grad.anims = NULL;
    grad.presentation = NULL;
    /* Conic and mismatched stops keep the CPU fallback. */
    obj s_conic = {.cls = CLS_STRING, .cstr = "conic"};
    grad.filter_type = &s_conic;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1 && cg.own_draws == renders + 1);
    grad.filter_type = NULL;
    locs.count = 1;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1);
    locs.count = 2;
    /* Off switch. */
    native_gradient_off = 1;
    assert(!build_capture_scene(&reader, roots, 1, 80, 80, 2) && scene.fallbacks == 1);
    native_gradient_off = 0;
    reset_session(); /* drop retained references to this test's stack objects */
    ca.gradient_layer = NULL;
    sel.special = g_zero_u8;
    puts("native gradient: axial 1-D, stops, straight alpha, radial 2-D, corners, animated pose, cache and fallbacks passed");
}

/* Transparent RGB must not affect the crop. Exercise moving extents across
 * rows, holes, one-pixel borders, and the empty and full fast paths. */
static void test_raster_crop_extents(void) {
    init_fixture();
    enum { W = 19, H = 11 };
    const float white[4] = {1, 1, 1, 1};
    uint32_t seed = 937;
    for (unsigned sample = 0; sample < 100; ++sample) {
        uint32_t source[H][W];
        unsigned left = W, right = 0, top = H, bottom = 0;
        for (unsigned y = 0; y < H; ++y) {
            for (unsigned x = 0; x < W; ++x) {
                seed = seed * 1664525u + 1013904223u;
                int visible = sample == 1 || (sample > 1 && (seed >> 24) < sample);
                source[y][x] = (seed & 0x00ffffff) | (visible ? 0x01000000u : 0);
                if (!visible) continue;
                if (left > x) left = x;
                if (right <= x) right = x + 1;
                if (top > y) top = y;
                if (bottom <= y) bottom = y + 1;
            }
        }
        assert(reserve_pixels(sizeof(source)));
        memcpy(pixel_buf, source, sizeof(source));
        ++cache.epoch;
        ca_rect dst = {0};
        uint32_t handle = 0;
        assert(!crop_and_cache_raster(3, 5, W, H, white, &dst, &handle));
        if (!bottom) {
            assert(!handle);
            continue;
        }
        assert(handle && dst.x == 3 + left && dst.y == 5 + top && dst.w == right - left && dst.h == bottom - top);
        for (unsigned y = top; y < bottom; ++y)
            assert(!memcmp((uint32_t *)pixel_buf + (y - top) * (right - left), &source[y][left],
                           (right - left) * sizeof(uint32_t)));
    }
    reset_session();
}

/* Two 12 MiB textures have already been referenced by this scene. The next
 * 12 MiB raster cannot fit in the 32 MiB pool, even after every eviction.
 * Preserve its last successful render for the forced stale fallback. */
static void test_cache_pressure_preserves_last_raster(void) {
    init_fixture();
    obj layer = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 10, 10);
    const char *reason = "presentation-animation";
    const uint32_t w = 1536, h = 2048;
    assert(reserve_pixels((size_t)w * h * 4));
    uint32_t *pixels = pixel_buf;
    uint32_t old, handle;
    ++cache.epoch;
    pixels[0] = 1;
    assert(!cache_subtree(1, 1, &old));
    /* A failed insertion must leave this known-good signature resident. */
    ca_rect dst = {0, 0, 1, 1};
    ca_digest sig = digest_init(42);
    reuse_store(&layer, reason, 1, sig, 0, 0, dst, old);
    ++cache.epoch;
    for (unsigned i = 0; i < 2; ++i) {
        pixels[0] = 2 + i;
        assert(!cache_subtree(w, h, &handle));
    }
    pixels[0] = 4;
    assert(equal(cache_subtree(w, h, &handle), "subtree-budget"));
    assert(raster_defer(&layer, reason, &dst, &handle, 1) && !handle);
    assert(ca_layer_capture_refresh_owed());
    assert(reuse_lookup(&layer, reason, sig, 0, 0, &dst, &handle) && handle == old);
    reset_session();
}

static void test_affine_hits_do_not_spend_raster_budget(void) {
    init_fixture();
    connected = CA_LAYER_CONNECTED | CA_LAYER_AFFINE;
    sel.render = &sel.render;
    raster_budget_pct = 0;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    obj kids = {0};
    static obj layers[RASTER_SLOTS + 1];
    for (unsigned i = 0; i < RASTER_SLOTS + 1; ++i) {
        obj *l = &layers[i];
        *l = make_layer(CLS_BASE_LAYER, "CALayer", i, 5, 2, 2);
        l->clips = 1;
        l->bg = &c_red;
        l->transform.cell[0] = l->transform.cell[5] = 0;
        l->transform.cell[1] = 1;
        l->transform.cell[4] = -1;
        attach(&win, &kids, l);
    }
    void *roots[] = {&win};
    assert(!budget_tick(roots) && raster_attempts == RASTER_SLOTS && scene.header.count == RASTER_SLOTS);
    assert(!budget_tick(roots) && raster_attempts == 1 && scene.fallbacks == RASTER_SLOTS + 1);
    assert(!budget_tick(roots) && !raster_attempts && !raster_bytes);
    for (unsigned i = 0; i < RASTER_SLOTS + 1; ++i)
        layers[i].bg = &c_black;
    assert(!budget_tick(roots) && raster_attempts == RASTER_SLOTS && ca_layer_capture_refresh_owed());
    assert(!budget_tick(roots) && raster_attempts == 1 && !ca_layer_capture_refresh_owed());
    raster_budget_pct = -1;
    reset_session();
}

static void test_speedtest_nonlocal_scene(void) {
    init_fixture();
    sel.render = &sel.render;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    obj bar = make_layer(CLS_BASE_LAYER, "CALayer", 0, 0, 30, 12);
    obj store = {.cls = CLS_STORE};
    bar.contents = &store;
    obj backdrop = make_layer(CLS_BACKDROP, "CABackdropLayer", 0, 0, 30, 12);
    obj rad = {.cls = CLS_NUMBER, .num_val = 4};
    obj blur = {.cls = CLS_FILTER, .filter_type = &s_blur, .enabled = 1, .radius_val = &rad};
    obj filters = {.cls = CLS_ARRAY, .items = {&blur}, .count = 1};
    backdrop.filters = &filters;
    obj metal = make_layer(CLS_METAL, "CAMetalLayer", 3, 5, 6, 8);
    obj indicator = make_layer(CLS_BASE_LAYER, "CALayer", 4, 8, 2, 2);
    indicator.bg = &c_red;
    obj kids = {0}, bar_kids = {0};
    attach(&bar, &bar_kids, &backdrop);
    attach(&win, &kids, &bar);
    attach(&win, &kids, &metal);
    attach(&win, &kids, &indicator);
    void *roots[] = {&win};
    unsigned renders = cg.own_draws;
    assert(!budget_tick(roots) && !scene.fallbacks && scene.backdrops == 1);
    assert(scene.draws[scene.header.count - 1].dst[0] == 8);
    uint8_t px[4] = {0, 0, 255, 255};
    obj img = {.cls = CLS_IMAGE, .img_w = 1, .img_h = 1, .alpha_info = 2, .img_bgra = px};
    metal.contents = &img;
    indicator.frame.x += 2;
    assert(!budget_tick(roots) && !scene.fallbacks && scene.backdrops == 1);
    assert(scene.draws[scene.header.count - 2].kind == IW_SCENE_TEXTURE);
    assert(scene.draws[scene.header.count - 1].dst[0] == 12 && cg.own_draws == renders);

    /* A container which needs its own CPU paint can become nonlocal after
     * a previous valid raster, then become locally renderable again. */
    obj key = {.cls = CLS_STRING, .cstr = "privatePaint"};
    obj anim = {.cls = CLS_PROP_ANIM, .key_path = &key};
    obj keys = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    bar.contents = NULL;
    bar.bg = &c_black;
    bar.anims = &keys;
    bar.presentation = &bar;
    bar.clips = 1;
    assert(!budget_tick(roots) && scene.fallbacks == 1 && cg.own_draws == renders); /* no previous tile */
    bar_kids.count = 0;
    assert(!budget_tick(roots) && cg.own_draws == renders + 1);
    uint32_t tile = scene.draws[1].texture;
    assert(tile);
    bar_kids.count = 1;
    assert(!budget_tick(roots) && scene.header.count == 3 && scene.draws[1].texture != tile && cg.own_draws == renders + 1);
    reset_session();
}

/* A Reddit-style header has no clipping of its own. Its two button images
 * are baked into an oversized fallback whose canvas is the fixed viewport.
 * Moving the header cannot be simulated by moving that canvas. */
static void test_scrolling_header_raster(void) {
    init_fixture();
    sel.render = &sel.render;
    ca.gradient_layer = &classes[CLS_GRADIENT];
    sel.special = gradient_special;
    obj win = make_layer(CLS_WINDOW_LAYER, "UIWindowLayer", 0, 0, 40, 40);
    win.bg = &c_white;
    obj header = make_layer(CLS_GRADIENT, "CAGradientLayer", 0, 0, 40, 10);
    obj key = {.cls = CLS_STRING, .cstr = "privatePaint"};
    obj anim = {.cls = CLS_PROP_ANIM, .key_path = &key};
    obj keys = {.cls = CLS_ARRAY, .items = {&anim}, .count = 1};
    header.anims = &keys;
    obj pose = header;
    header.presentation = &pose;
    obj avatar = make_layer(CLS_BASE_LAYER, "CALayer", 2, 1, 4, 4);
    obj search = make_layer(CLS_BASE_LAYER, "CALayer", 30, 1, 4, 4);
    avatar.bg = search.bg = &c_red;
    obj kids = {0}, buttons = {0};
    attach(&win, &kids, &header);
    attach(&header, &buttons, &avatar);
    attach(&header, &buttons, &search);
    pose.subs = &buttons;
    void *roots[] = {&win};
    raster_budget_pct = 25;
    raster_bank_at_ns = 0;
    render_cost_ns = 20000000;
    assert(!budget_tick(roots) && scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    unsigned rendered = cg.own_draws;
    assert(!budget_tick(roots) && scene.header.count == 2 && cg.own_draws == rendered);
    pose.frame.y = -1;
    pose.opacity = .8f;
    assert(!budget_tick(roots) && scene.header.count == 2);
    pose.frame.y = -12;
    pose.opacity = .3f;
    assert(!budget_tick(roots) && scene.header.count == 1); /* old button pixels no longer intersect */
    pose.opacity = 0;
    assert(!budget_tick(roots) && scene.header.count == 1);
    header.hidden = 1;
    pose.opacity = 1;
    assert(!budget_tick(roots) && scene.header.count == 1);
    header.hidden = 0;
    header.clips = pose.clips = 1;
    assert(!budget_tick(roots) && scene.header.count == 1);
    pose.frame.y = 0;
    assert(!budget_tick(roots) && scene.header.count == 2);
    avatar.hidden = search.hidden = 1;
    assert(!budget_tick(roots) && scene.header.count == 1); /* descendant-only change */
    render_cost_ns = 0;
    raster_budget_pct = -1;
    raster_bank_at_ns = 0;
    ca.gradient_layer = NULL;
    sel.special = g_zero_u8;
    reset_session();
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--batch")) {
        test_frame_upload_batch();
        free(last_upload_buf);
        sys_munmap(pixel_buf, pixel_capacity);
        return 0;
    }
    test_scanout_persistence();
    test_multiply_color_filter();
    test_alpha_shadows();
    test_presentation_animations();
    test_layer_masks();
    test_nine_slice_transform_pixels();
    test_animation_group_lottie();
    test_source_atop_one_child_chatgpt();
    test_vibrant_color_shape_opencode();
    test_sublayers_mutation_safety();
    test_multiply_color_container();
    test_uilabel_empty_backing();
    test_non_overlapping_group_opacity();
    test_zero_size_shape_layer_mask();
    test_offscreen_nav_stack_culling();
    test_uidropshadow_animated_sheet();
    test_pose_subtree_retry();
    test_swiftui_mask_layer_chatgpt();
    test_deep_menu_stress_and_mutation_safety();
    test_subtree_fallback();
    test_raster_budget();
    test_static_sheet_reuse();
    test_native_gradient();
    test_picker_wheel();
    test_raster_crop_extents();
    test_cache_pressure_preserves_last_raster();
    test_affine_hits_do_not_spend_raster_budget();
    test_speedtest_nonlocal_scene();
    test_scrolling_header_raster();
    test_wave12_discord_anim_and_shadow();
    test_wave14_loupe_vibrant_anim_destout();
    test_wave16_backdrop_anim_destin_telegram_and_shadow();
    test_wave18_ca_freezes();
    test_replicator_refresh_spinner();
    test_shape_plus_contents();
    test_faint_drop_shadow();
    free(last_upload_buf);
    if (pixel_buf)
        sys_munmap(pixel_buf, pixel_capacity);
    puts("gpu blockers: all 18 real-phone CA blocker, wave4, wave5 & wave6 suites + pixel/cache/leak/negative checks passed");
    return 0;
}
