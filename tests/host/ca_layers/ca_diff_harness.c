/* SPDX-License-Identifier: MIT
 * CoreAnimation Differential Correctness Harness & Bug-Proof Suite.
 *
 * Compares ioswine's REAL capture + scene + GPU compositor pipeline
 * (ca_layer_capture.c + ca_layer_scene.c + bit-exact software mirror of
 * gpu/metal-helper/src/gpu/scene.rs & gpu/backdrop/shaders/) against an
 * independent Reference CoreAnimation Oracle grounded in 23G90 QuartzCore
 * semantics.
 *
 * Part A: Targeted proofs of concrete silent rendering bugs where ioswine
 *         ACCEPTS the frame (does NOT decline) but renders wrong pixels.
 * Part B: Randomized layer-tree differential fuzzer (500+ trees) that
 *         attributes pixel divergences back to the triggering CA feature.
 */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------
 * 1. Minimal ObjC / CF / CG object model with real pixel buffers
 * ------------------------------------------------------------------------- */
enum {
    C_BASE = 0,
    C_WINDOW,
    C_SHAPE,
    C_BACKDROP,
    C_PORTAL,
    C_TINTED,
    C_LABEL,
    C_LABEL_LAYER,
    C_LABEL_CONTENT,
    C_UIVIEW,
    C_FILTER,
    C_STRING,
    C_NUMBER,
    C_VALUE,
    C_ARRAY,
    C_PROP_ANIM,
    C_GROUP_ANIM,
    C_IMAGE,
    C_COLOR,
    C_DATA,
    C_COLORSPACE,
    C_PATH,
    C_CG_DRAWING,
    C_COUNT
};
static int cls_tags[C_COUNT];

typedef struct {
    int refs;
    int heap;
} cf_hdr;

typedef struct mock_path {
    cf_hdr hdr;
    int empty;
    int is_rect;
    int is_rounded;
    int is_continuous;
    ca_rect box;
    double rx, ry;
    size_t elements;
} mock_path;

typedef struct mock_obj mock_obj;
typedef void (*mock_draw_fn)(mock_obj *layer, void *ctx);

struct mock_obj {
    cf_hdr hdr;
    void *cls;
    const char *cname;
    const char *utf8;
    size_t tid;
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
    unsigned char literal_center;
    unsigned char portal_pos, portal_xform, portal_opacity, portal_hides, portal_backdrop;
    float portal_scale;
    mock_obj *parent, *delegate, *bg, *contents, *mult, *swizzle, *composite;
    mock_obj *filters, *bg_filters, *mask, *border_color, *shadow_color;
    mock_obj *corner_curve, *gravity_str, *scaling_str, *anims, *presentation, *portal_source;
    mock_obj *subs;
    mock_path *shadow_path, *path;
    mock_obj *fill_color, *stroke_color, *fill_rule;
    double line_width, stroke_start, stroke_end, miter_limit;
    mock_draw_fn draw_fn;
    float draw_rgba[4];
    /* label / delegate */
    mock_obj *text_val;
    /* filter / anim / value / number */
    mock_obj *filter_type, *radius_val, *amount_val, *values_val, *matrix_val, *aware_val, *color_val;
    mock_obj *key_path, *group_anims;
    double num;
    ca_color_matrix mat;
    const char *objc_type;
    /* color */
    double rgba[4];
    /* image / data / colorspace */
    size_t iw, ih, bpc, bpp, bpr;
    size_t crop_x, crop_y; /* for CGImageCreateWithImageInRect sub-images */
    size_t backing_w, backing_h;
    uint32_t bitmap_info, alpha_info;
    unsigned char is_mask;
    mock_obj *cs;
    mock_obj *data;
    uint8_t *bytes; /* premul BGRA8 */
    ptrdiff_t byte_len;
    /* array */
    mock_obj *items[64];
    size_t count;
};

static const ca_transform ID_XFORM = {.cell = {[0] = 1, [5] = 1, [10] = 1, [15] = 1}};
static const ca_affine ID_AFFINE = {1, 0, 0, 1, 0, 0};

/* Interned strings & colorspace */
static mock_obj s_circular = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "circular"};
static mock_obj s_continuous = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "continuous"};
static mock_obj s_resize = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "resize"};
static mock_obj s_aspect_fill = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "resizeAspectFill"};
static mock_obj s_center = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "center"};
static mock_obj s_top = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "top"};
static mock_obj s_bottom = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "bottom"};
static mock_obj s_top_left = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "topLeft"};
static mock_obj s_top_right = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "topRight"};
static mock_obj s_bottom_left = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "bottomLeft"};
static mock_obj s_bottom_right = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "bottomRight"};
static mock_obj s_stretch = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "stretch"};
static mock_obj s_nonzero = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "non-zero"};
static mock_obj s_srgb_name = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "kCGColorSpaceSRGB"};
static mock_obj s_blur = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "gaussianBlur"};
static mock_obj s_luma = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "luminanceCurveMap"};
static mock_obj s_cmat = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "colorMatrix"};
static mock_obj s_dest_out = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "destOut"};
static mock_obj s_dest_in = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "destIn"};
static mock_obj s_key_zpos = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "zPosition"};
static mock_obj cs_srgb = {.cls = &cls_tags[C_COLORSPACE], .cname = "CGColorSpace"};

enum { TID_IMAGE = 10, TID_BACKING = 11, TID_SURFACE = 12, TID_CA_SURFACE = 13, TID_COLOR = 14 };

/* -------------------------------------------------------------------------
 * 2. Real Mini-CoreGraphics Bitmap Context
 * ------------------------------------------------------------------------- */
typedef struct {
    ca_affine ctm;
    ca_rect clip;
    int has_clip;
    mock_path clip_path;
    int has_clip_path;
    double fill[4];
    double stroke[4];
    double line_width;
    double alpha;
    mock_obj *mask_img;
    ca_rect mask_rect;
} cg_state;

typedef struct {
    uint8_t *buf;
    size_t w, h, bpr;
    int alpha_only;
    cg_state stack[16];
    int top;
    mock_path cur_path;
    int has_path;
} cg_ctx;

static float clampf01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
static double clampd01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

/* SDF for circular rounded rect or continuous superellipse (squircle, p=4.5). */
static double rrect_sdf(double px, double py, ca_rect r, double rad, int continuous) {
    double hw = r.w * 0.5, hh = r.h * 0.5;
    double cx = r.x + hw, cy = r.y + hh;
    double maxr = hw < hh ? hw : hh;
    if (rad > maxr) rad = maxr;
    if (rad < 0.0) rad = 0.0;
    double dx = fabs(px - cx) - (hw - rad);
    double dy = fabs(py - cy) - (hh - rad);
    if (rad <= 0.0) {
        double ox = dx > 0.0 ? dx : 0.0, oy = dy > 0.0 ? dy : 0.0;
        double outside = sqrt(ox * ox + oy * oy);
        double inside = dx > dy ? dx : dy;
        return outside + (inside < 0.0 ? inside : 0.0);
    }
    if (!continuous) {
        double ox = dx > 0.0 ? dx : 0.0, oy = dy > 0.0 ? dy : 0.0;
        double outside = sqrt(ox * ox + oy * oy);
        double inside = dx > dy ? dx : dy;
        return outside + (inside < 0.0 ? inside : 0.0) - rad;
    }
    /* Continuous iOS squircle approximation: superellipse exponent p=4.5 on corner
     * zone of radius 1.528*rad, visibly distinct from circular quarter-arc at 45 deg. */
    double sr = rad * 1.528;
    if (sr > maxr) sr = maxr;
    double sx = fabs(px - cx) - (hw - sr);
    double sy = fabs(py - cy) - (hh - sr);
    if (sx > 0.0 && sy > 0.0 && sr > 0.0) {
        double nx = sx / sr, ny = sy / sr;
        double lp = pow(pow(nx, 4.5) + pow(ny, 4.5), 1.0 / 4.5);
        return (lp - 1.0) * sr;
    }
    double ox = sx > 0.0 ? sx : 0.0, oy = sy > 0.0 ? sy : 0.0;
    double outside = sqrt(ox * ox + oy * oy);
    double inside = sx > sy ? sx : sy;
    return outside + (inside < 0.0 ? inside : 0.0) - sr;
}

static int invert_affine(ca_affine m, ca_affine *inv) {
    double det = m.a * m.d - m.b * m.c;
    if (fabs(det) < 1e-12) return 0;
    double id = 1.0 / det;
    inv->a = m.d * id;
    inv->b = -m.b * id;
    inv->c = -m.c * id;
    inv->d = m.a * id;
    inv->tx = (m.c * m.ty - m.d * m.tx) * id;
    inv->ty = (m.b * m.tx - m.a * m.ty) * id;
    return 1;
}

static void blend_premul_bgra(uint8_t *dst, float sr, float sg, float sb, float sa) {
    if (sa <= 0.0f) return;
    float da = dst[3] / 255.0f;
    float dr = dst[2] / 255.0f, dg = dst[1] / 255.0f, db = dst[0] / 255.0f;
    float inv = 1.0f - sa;
    float oa = clampf01(sa + da * inv);
    float or_ = clampf01(sr + dr * inv);
    float og = clampf01(sg + dg * inv);
    float ob = clampf01(sb + db * inv);
    dst[0] = (uint8_t)(ob * 255.0f + 0.5f);
    dst[1] = (uint8_t)(og * 255.0f + 0.5f);
    dst[2] = (uint8_t)(or_ * 255.0f + 0.5f);
    dst[3] = (uint8_t)(oa * 255.0f + 0.5f);
}

static void blend_alpha_only(uint8_t *dst, float sa) {
    if (sa <= 0.0f) return;
    float da = *dst / 255.0f;
    float oa = clampf01(sa + da * (1.0f - sa));
    *dst = (uint8_t)(oa * 255.0f + 0.5f);
}

/* Map CG device pixel (px+0.5, h - (py+0.5)) back to current user space. */
static double cg_clip_cov(const cg_state *st, double ux, double uy) {
    double cov = 1.0;
    if (st->has_clip) {
        if (ux < st->clip.x || ux > st->clip.x + st->clip.w ||
            uy < st->clip.y || uy > st->clip.y + st->clip.h)
            return 0.0;
    }
    if (st->has_clip_path) {
        double d = rrect_sdf(ux, uy, st->clip_path.box, st->clip_path.rx, st->clip_path.is_continuous);
        cov *= clampd01(0.5 - d);
    }
    return cov;
}

static void sample_bgra_bilinear(const uint8_t *px, size_t w, size_t h, size_t bpr,
                                 size_t crop_x, size_t crop_y, size_t cw, size_t ch,
                                 double u, double v, float out[4], int clamp_to_crop) {
    double fx, fy;
    if (clamp_to_crop) {
        fx = u * (double)cw - 0.5;
        fy = v * (double)ch - 0.5;
        if (fx < 0.0) fx = 0.0;
        if (fx > (double)cw - 1.0) fx = (double)cw - 1.0;
        if (fy < 0.0) fy = 0.0;
        if (fy > (double)ch - 1.0) fy = (double)ch - 1.0;
        fx += (double)crop_x;
        fy += (double)crop_y;
    } else {
        fx = u * (double)w - 0.5;
        fy = v * (double)h - 0.5;
        if (fx < 0.0) fx = 0.0;
        if (fx > (double)w - 1.0) fx = (double)w - 1.0;
        if (fy < 0.0) fy = 0.0;
        if (fy > (double)h - 1.0) fy = (double)h - 1.0;
    }
    int x0 = (int)floor(fx), y0 = (int)floor(fy);
    int x1 = x0 + 1 < (int)w ? x0 + 1 : (int)w - 1;
    int y1 = y0 + 1 < (int)h ? y0 + 1 : (int)h - 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    double tx = fx - floor(fx), ty = fy - floor(fy);
    const uint8_t *p00 = px + (size_t)y0 * bpr + (size_t)x0 * 4;
    const uint8_t *p10 = px + (size_t)y0 * bpr + (size_t)x1 * 4;
    const uint8_t *p01 = px + (size_t)y1 * bpr + (size_t)x0 * 4;
    const uint8_t *p11 = px + (size_t)y1 * bpr + (size_t)x1 * 4;
    for (int c = 0; c < 4; ++c) {
        double top = p00[c] * (1.0 - tx) + p10[c] * tx;
        double bot = p01[c] * (1.0 - tx) + p11[c] * tx;
        out[c] = (float)((top * (1.0 - ty) + bot * ty) / 255.0);
    }
}

static void *h_bitmap(void *buf, size_t w, size_t h, size_t bpc, size_t bpr, void *cs, uint32_t flags) {
    (void)bpc; (void)cs;
    cg_ctx *c = calloc(1, sizeof(*c));
    c->buf = buf;
    c->w = w;
    c->h = h;
    c->bpr = bpr;
    c->alpha_only = (flags == 7);
    c->stack[0].ctm = ID_AFFINE;
    c->stack[0].alpha = 1.0;
    return c;
}
static void h_ctx_release(void *p) { free(p); }
static void h_clear(void *p, ca_rect r) {
    (void)r;
    cg_ctx *c = p;
    memset(c->buf, 0, c->h * c->bpr);
}
static void h_save(void *p) {
    cg_ctx *c = p;
    assert(c->top + 1 < 16);
    c->stack[c->top + 1] = c->stack[c->top];
    ++c->top;
}
static void h_restore(void *p) {
    cg_ctx *c = p;
    assert(c->top > 0);
    --c->top;
}
static void h_concat(void *p, ca_affine m) {
    cg_ctx *c = p;
    c->stack[c->top].ctm = affine_then(m, c->stack[c->top].ctm);
}
static void h_translate(void *p, double x, double y) {
    h_concat(p, (ca_affine){1, 0, 0, 1, x, y});
}
static void h_scale(void *p, double sx, double sy) {
    h_concat(p, (ca_affine){sx, 0, 0, sy, 0, 0});
}
static void h_set_alpha(void *p, double a) { ((cg_ctx *)p)->stack[((cg_ctx *)p)->top].alpha = a; }
static void h_fill_color(void *p, double r, double g, double b, double a) {
    cg_ctx *c = p;
    cg_state *s = &c->stack[c->top];
    s->fill[0] = r; s->fill[1] = g; s->fill[2] = b; s->fill[3] = a;
}
static void h_stroke_color(void *p, double r, double g, double b, double a) {
    cg_ctx *c = p;
    cg_state *s = &c->stack[c->top];
    s->stroke[0] = r; s->stroke[1] = g; s->stroke[2] = b; s->stroke[3] = a;
}
static void h_line_width(void *p, double w) { ((cg_ctx *)p)->stack[((cg_ctx *)p)->top].line_width = w; }
static void h_clip_rect(void *p, ca_rect r) {
    cg_ctx *c = p;
    cg_state *s = &c->stack[c->top];
    if (!s->has_clip) {
        s->clip = r;
        s->has_clip = 1;
    } else {
        ca_rect out;
        if (!alpha_rect_intersect(s->clip, r, &out))
            out = (ca_rect){0, 0, 0, 0};
        s->clip = out;
    }
}
static void h_clip_mask(void *p, ca_rect r, void *img) {
    cg_ctx *c = p;
    cg_state *s = &c->stack[c->top];
    s->mask_img = img;
    s->mask_rect = r;
}
static void h_add_path(void *p, void *path) {
    cg_ctx *c = p;
    c->cur_path = *(mock_path *)path;
    c->has_path = 1;
}
static void h_clip(void *p) {
    cg_ctx *c = p;
    if (c->has_path) {
        c->stack[c->top].clip_path = c->cur_path;
        c->stack[c->top].has_clip_path = 1;
        c->has_path = 0;
    }
}
static void h_fill(void *p, ca_rect r) {
    cg_ctx *c = p;
    cg_state *s = &c->stack[c->top];
    ca_affine inv;
    if (!invert_affine(s->ctm, &inv)) return;
    double fa = s->fill[3] * s->alpha;
    for (size_t py = 0; py < c->h; ++py) {
        double by = (double)c->h - ((double)py + 0.5);
        for (size_t px = 0; px < c->w; ++px) {
            double bx = (double)px + 0.5;
            double ux = inv.a * bx + inv.c * by + inv.tx;
            double uy = inv.b * bx + inv.d * by + inv.ty;
            if (ux < r.x || ux > r.x + r.w || uy < r.y || uy > r.y + r.h) continue;
            double cov = cg_clip_cov(s, ux, uy);
            if (s->mask_img) {
                mock_obj *m = s->mask_img;
                double u = (ux - s->mask_rect.x) / s->mask_rect.w;
                double v = 1.0 - (uy - s->mask_rect.y) / s->mask_rect.h;
                if (u < 0 || u > 1 || v < 0 || v > 1) cov = 0.0;
                else {
                    float smp[4];
                    sample_bgra_bilinear(m->bytes, m->backing_w, m->backing_h, m->bpr,
                                         m->crop_x, m->crop_y, m->iw, m->ih, u, v, smp, 1);
                    cov *= smp[3];
                }
            }
            if (cov <= 0.0) continue;
            float a = (float)(fa * cov);
            if (c->alpha_only)
                blend_alpha_only(c->buf + py * c->bpr + px, a);
            else
                blend_premul_bgra(c->buf + py * c->bpr + px * 4,
                                  (float)s->fill[0] * a, (float)s->fill[1] * a, (float)s->fill[2] * a, a);
        }
    }
}
static void h_draw_image(void *p, ca_rect r, void *img_p) {
    cg_ctx *c = p;
    mock_obj *img = img_p;
    cg_state *s = &c->stack[c->top];
    ca_affine inv;
    if (!invert_affine(s->ctm, &inv) || !(r.w > 0 && r.h > 0)) return;
    for (size_t py = 0; py < c->h; ++py) {
        double by = (double)c->h - ((double)py + 0.5);
        for (size_t px = 0; px < c->w; ++px) {
            double bx = (double)px + 0.5;
            double ux = inv.a * bx + inv.c * by + inv.tx;
            double uy = inv.b * bx + inv.d * by + inv.ty;
            if (ux < r.x || ux > r.x + r.w || uy < r.y || uy > r.y + r.h) continue;
            double cov = cg_clip_cov(s, ux, uy);
            if (cov <= 0.0) continue;
            /* CGContextDrawImage draws top of image at maxY of r in bottom-up CG space. */
            double u = (ux - r.x) / r.w;
            double v = 1.0 - (uy - r.y) / r.h;
            float smp[4]; /* BGRA premul */
            sample_bgra_bilinear(img->bytes, img->backing_w, img->backing_h, img->bpr,
                                 img->crop_x, img->crop_y, img->iw, img->ih, u, v, smp, 1);
            float scale_a = (float)(s->alpha * cov);
            if (c->alpha_only)
                blend_alpha_only(c->buf + py * c->bpr + px, smp[3] * scale_a);
            else
                blend_premul_bgra(c->buf + py * c->bpr + px * 4,
                                  smp[2] * scale_a, smp[1] * scale_a, smp[0] * scale_a, smp[3] * scale_a);
        }
    }
}
static void h_draw_path(void *p, int mode) {
    cg_ctx *c = p;
    if (!c->has_path) return;
    cg_state *s = &c->stack[c->top];
    ca_affine inv;
    if (!invert_affine(s->ctm, &inv)) return;
    double scale = sqrt(fabs(s->ctm.a * s->ctm.d - s->ctm.b * s->ctm.c));
    if (scale <= 0.0) scale = 1.0;
    for (size_t py = 0; py < c->h; ++py) {
        double by = (double)c->h - ((double)py + 0.5);
        for (size_t px = 0; px < c->w; ++px) {
            double bx = (double)px + 0.5;
            double ux = inv.a * bx + inv.c * by + inv.tx;
            double uy = inv.b * bx + inv.d * by + inv.ty;
            double cov = cg_clip_cov(s, ux, uy);
            if (cov <= 0.0) continue;
            double dist = rrect_sdf(ux, uy, c->cur_path.box, c->cur_path.rx, c->cur_path.is_continuous);
            double shape_cov = 0.0;
            double col[4];
            if (mode == 2) { /* stroke */
                double sd = fabs(dist) - s->line_width * 0.5;
                shape_cov = clampd01(0.5 - sd * scale);
                memcpy(col, s->stroke, sizeof(col));
            } else { /* fill */
                shape_cov = clampd01(0.5 - dist * scale);
                memcpy(col, s->fill, sizeof(col));
            }
            if (shape_cov <= 0.0) continue;
            float a = (float)(col[3] * s->alpha * cov * shape_cov);
            if (c->alpha_only)
                blend_alpha_only(c->buf + py * c->bpr + px, a);
            else
                blend_premul_bgra(c->buf + py * c->bpr + px * 4,
                                  (float)col[0] * a, (float)col[1] * a, (float)col[2] * a, a);
        }
    }
    c->has_path = 0;
}

/* -------------------------------------------------------------------------
 * 3. Mock IWM GPU Store & Bit-Exact Mirror of metal-helper / backdrop shaders
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t id;
    uint32_t w, h;
    uint8_t *bgra;
} gpu_tex;

static gpu_tex g_tex[1024];
static unsigned g_tex_count;
static uint32_t g_next_tex_id = 1;
static ca_color_matrix g_gpu_matrices[IW_SCENE_MAX_MATRICES + 1];
static uint32_t g_next_mat_id = 1;
static IWBackdropMaterial g_gpu_materials[IW_SCENE_MAX_MATERIALS + 1];
static uint32_t g_next_matl_id = 1;

static IWLayerScene g_last_scene_hdr;
static IWLayerDraw g_last_scene_draws[IW_SCENE_MAX_DRAWS];
static int g_have_submitted_scene;
static uint32_t g_vp_w = 128, g_vp_h = 128;

static void gpu_store_reset(void) {
    for (unsigned i = 0; i < g_tex_count; ++i)
        free(g_tex[i].bgra);
    g_tex_count = 0;
    g_next_tex_id = 1;
    g_next_mat_id = 1;
    g_next_matl_id = 1;
    g_have_submitted_scene = 0;
    memset(&g_last_scene_hdr, 0, sizeof(g_last_scene_hdr));
}

static const gpu_tex *gpu_find_tex(uint32_t id) {
    for (unsigned i = 0; i < g_tex_count; ++i)
        if (g_tex[i].id == id) return &g_tex[i];
    return NULL;
}

/* Stubs required by ca_layer_capture.c */
const char *lsk_getenv(const char *k) {
    if (equal(k, "FEATUREFLAGS_DISABLED")) return "SwiftUI/Solarium";
    if (equal(k, "IOSWINE_CA_ASYNC_SUBMIT")) return "0";
    return NULL;
}
int present_connected(void) { return 1; }
int present_init_timeout(uint32_t w, uint32_t h, int ms) { (void)w; (void)h; (void)ms; return 0; }
int present_pump(void) { return 0; }
int present_get_visibility(isws_visibility_t *v) { (void)v; return 0; }
uint64_t present_info_revision(void) { return 0; }
uint32_t present_stride(void) { return g_vp_w * 4; }
uint32_t present_height(void) { return g_vp_h; }
int64_t present_now_ns(void) { return 1000000000LL; }
void present_shutdown(void) {}
static int g_connect_flags;
int ca_layer_connect(const char *s) { (void)s; return 1 | g_connect_flags; }
void ca_layer_disconnect(void) {}
int ca_layer_configure_scanout(uint32_t w, uint32_t h) { (void)w; (void)h; return 1; }
int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *out) {
    if (g_tex_count >= 1024) return 0;
    size_t n = (size_t)w * h * 4;
    uint8_t *copy = malloc(n);
    memcpy(copy, pixels, n);
    uint32_t id = g_next_tex_id++;
    g_tex[g_tex_count++] = (gpu_tex){.id = id, .w = w, .h = h, .bgra = copy};
    *out = id;
    return 1;
}
int ca_layer_upload_batch(const ca_layer_upload_entry *entries, size_t count, uint32_t *out) {
    for (size_t i = 0; i < count; ++i)
        if (!ca_layer_upload(entries[i].width, entries[i].height, entries[i].pixels, &out[i]))
            return 0;
    return 1;
}
int ca_layer_release(uint32_t id) { (void)id; return 1; }
int ca_layer_release_many(const uint32_t *ids, size_t count) { (void)ids; (void)count; return 1; }
int ca_layer_register_matrix(const float m[20], uint32_t *out) {
    if (g_next_mat_id > IW_SCENE_MAX_MATRICES) return 0;
    uint32_t id = g_next_mat_id++;
    memcpy(g_gpu_matrices[id].coeff, m, 20 * sizeof(float));
    *out = id;
    return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *m, uint32_t *out) {
    if (g_next_matl_id > IW_SCENE_MAX_MATERIALS) return 0;
    uint32_t id = g_next_matl_id++;
    g_gpu_materials[id] = *m;
    *out = id;
    return 1;
}
int ca_layer_presenter_busy(int64_t now_ns) { (void)now_ns; return 0; }
int ca_layer_submit(const void *packet, size_t bytes, void *reply, size_t reply_bytes) {
    assert(bytes >= sizeof(IWLayerScene));
    memcpy(&g_last_scene_hdr, packet, sizeof(IWLayerScene));
    size_t draw_bytes = bytes - sizeof(IWLayerScene);
    assert(draw_bytes == g_last_scene_hdr.count * sizeof(IWLayerDraw));
    if (draw_bytes)
        memcpy(g_last_scene_draws, (const uint8_t *)packet + sizeof(IWLayerScene), draw_bytes);
    g_have_submitted_scene = 1;
    if (reply && reply_bytes == sizeof(uint32_t)) {
        uint32_t ok = 0;
        memcpy(reply, &ok, sizeof(ok));
    }
    return 1;
}

/* Exact mirror of gpu/metal-helper/src/gpu/scene.rs:30-41 scissor() */
typedef struct { int x0, y0, x1, y1; } iscissor;
static int gpu_scissor(const float dst[4], const float clip[4], uint32_t W, uint32_t H, iscissor *out) {
    float l = fmaxf(dst[0], clip[0]);
    float t = fmaxf(dst[1], clip[1]);
    float r = fminf(dst[0] + dst[2], clip[0] + clip[2]);
    float b = fminf(dst[1] + dst[3], clip[1] + clip[3]);
    l = fmaxf(l, 0.0f); t = fmaxf(t, 0.0f);
    r = fminf(r, (float)W); b = fminf(b, (float)H);
    int il = (int)ceilf(l - 0.5f);
    int it = (int)ceilf(t - 0.5f);
    int ir = (int)ceilf(r - 0.5f);
    int ib = (int)ceilf(b - 0.5f);
    if (ir <= il || ib <= it) return 0;
    *out = (iscissor){il, it, ir, ib};
    return 1;
}

/* Exact mirror of gpu/backdrop/shaders/quad.glsl weight() */
static float quad_weight(float fx, float fy, const float mask[4], float opacity, float radius) {
    if (radius == 0.0f) return opacity;
    float hx = mask[2] * 0.5f, hy = mask[3] * 0.5f;
    float r = fminf(radius, fminf(hx, hy));
    float dx = fabsf(fx - (mask[0] + hx)) - hx + r;
    float dy = fabsf(fy - (mask[1] + hy)) - hy + r;
    float ox = fmaxf(dx, 0.0f), oy = fmaxf(dy, 0.0f);
    float sdf = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(dx, dy), 0.0f) - r;
    return opacity * clampf01(0.5f - sdf);
}

/* Exact mirror of gpu/backdrop/shaders/down_material.comp apply_material() */
static void shader_apply_material(float c[4], const IWBackdropMaterial *m) {
    if ((m->flags & IW_MAT_LUMA_CURVE) && m->luma_amount > 0.0f) {
        double v0 = m->luma_values[0], v1 = m->luma_values[1], v2 = m->luma_values[2], v3 = m->luma_values[3];
        float p0 = (float)(3.0 * (v1 - v2) + (v3 - v0));
        float p1 = (float)(3.0 * (v0 - 2.0 * v1 + v2));
        float p2 = (float)(3.0 * (v1 - v0));
        float p3 = (float)v0;
        float rgb[3];
        for (int k = 0; k < 3; ++k)
            rgb[k] = c[3] > 0.0f ? clampf01(c[k] / c[3]) : 0.0f;
        float x = rgb[0] * 0.2125f + rgb[1] * 0.7154f + rgb[2] * 0.0721f;
        x = clampf01((((p0 * x) + p1) * x + p2) * x + p3);
        for (int k = 0; k < 3; ++k)
            c[k] = (rgb[k] * (1.0f - m->luma_amount) + x * m->luma_amount) * c[3];
    }
    int color_op = 0;
    if ((m->flags & IW_MAT_SATURATE) && m->saturation != 1.0f) {
        float s = m->saturation;
        float lr = 0.2126f, lg = 0.7152f, lb = 0.0722f;
        float or_ = (1.0f - s) * lr, og = (1.0f - s) * lg, ob = (1.0f - s) * lb;
        float dr = lr + s * 0.7873f, dg = lg + s * 0.2848f, db = lb + s * 0.9278f;
        float nr = c[0] * dr + c[1] * og + c[2] * ob;
        float ng = c[0] * or_ + c[1] * dg + c[2] * ob;
        float nb = c[0] * or_ + c[1] * og + c[2] * db;
        c[0] = nr; c[1] = ng; c[2] = nb;
        color_op = 1;
    }
    if ((m->flags & IW_MAT_BRIGHTNESS) && m->brightness != 0.0f) {
        for (int k = 0; k < 3; ++k) c[k] += m->brightness * c[3];
        color_op = 1;
    }
    if (color_op) {
        for (int k = 0; k < 3; ++k)
            c[k] = c[k] < 0.0f ? 0.0f : (c[k] > c[3] ? c[3] : c[k]);
    }
}

static void render_gpu_scene(const IWLayerScene *hdr, const IWLayerDraw *draws, uint8_t *out_bgra) {
    uint32_t W = hdr->width, H = hdr->height;
    size_t nbytes = (size_t)W * H * 4;
    memset(out_bgra, 0, nbytes);
    uint8_t *clip_saved[IW_SCENE_MAX_CLIP_DEPTH] = {0};
    IWLayerDraw clip_draws[IW_SCENE_MAX_CLIP_DEPTH];
    iscissor clip_sc[IW_SCENE_MAX_CLIP_DEPTH];
    int clip_depth = 0;

    for (uint32_t i = 0; i < hdr->count; ++i) {
        const IWLayerDraw *d = &draws[i];
        if (d->kind == IW_SCENE_END_CLIP) {
            assert(clip_depth > 0);
            --clip_depth;
            const IWLayerDraw *cd = &clip_draws[clip_depth];
            iscissor sc = clip_sc[clip_depth];
            const gpu_tex *cov = gpu_find_tex(cd->texture);
            assert(cov);
            uint8_t *orig = clip_saved[clip_depth];
            for (int y = sc.y0; y < sc.y1; ++y) {
                for (int x = sc.x0; x < sc.x1; ++x) {
                    float u = ((x + 0.5f) - cd->dst[0]) / cd->dst[2];
                    float v = ((y + 0.5f) - cd->dst[1]) / cd->dst[3];
                    float smp[4];
                    sample_bgra_bilinear(cov->bgra, cov->w, cov->h, cov->w * 4, 0, 0, cov->w, cov->h, u, v, smp, 0);
                    float k = clampf01(smp[3] * cd->opacity);
                    uint8_t *o = orig + ((size_t)y * W + x) * 4;
                    uint8_t *p = out_bgra + ((size_t)y * W + x) * 4;
                    for (int c = 0; c < 4; ++c)
                        p[c] = (uint8_t)(o[c] * (1.0f - k) + p[c] * k + 0.5f);
                }
            }
            free(orig);
            clip_saved[clip_depth] = NULL;
            continue;
        }
        iscissor sc;
        if (!gpu_scissor(d->dst, d->clip, W, H, &sc)) {
            if (d->kind == IW_SCENE_BEGIN_CLIP) {
                clip_draws[clip_depth] = *d;
                clip_sc[clip_depth] = (iscissor){0, 0, 0, 0};
                clip_saved[clip_depth] = calloc(1, nbytes);
                ++clip_depth;
            }
            continue;
        }
        if (d->kind == IW_SCENE_BEGIN_CLIP) {
            assert(clip_depth < (int)IW_SCENE_MAX_CLIP_DEPTH);
            clip_draws[clip_depth] = *d;
            clip_sc[clip_depth] = sc;
            clip_saved[clip_depth] = malloc(nbytes);
            memcpy(clip_saved[clip_depth], out_bgra, nbytes);
            ++clip_depth;
            continue;
        }
        if (d->kind == IW_SCENE_SOLID) {
            for (int y = sc.y0; y < sc.y1; ++y) {
                for (int x = sc.x0; x < sc.x1; ++x) {
                    float w = quad_weight(x + 0.5f, y + 0.5f, d->mask, d->opacity, d->corner);
                    float a = d->rgba[3] * w;
                    blend_premul_bgra(out_bgra + ((size_t)y * W + x) * 4,
                                      d->rgba[0] * a, d->rgba[1] * a, d->rgba[2] * a, a);
                }
            }
        } else if (d->kind == IW_SCENE_TEXTURE) {
            const gpu_tex *t = gpu_find_tex(d->texture);
            assert(t);
            for (int y = sc.y0; y < sc.y1; ++y) {
                for (int x = sc.x0; x < sc.x1; ++x) {
                    float w = quad_weight(x + 0.5f, y + 0.5f, d->mask, d->opacity, d->corner);
                    float u = d->uv[0] + (((x + 0.5f) - d->dst[0]) / d->dst[2]) * d->uv[2];
                    float v = d->uv[1] + (((y + 0.5f) - d->dst[1]) / d->dst[3]) * d->uv[3];
                    /* image.frag: clamp to the draw's uv rectangle inset by half a texel. */
                    float hu = 0.5f / (float)t->w, hv = 0.5f / (float)t->h;
                    float um = d->uv[0] + 0.5f * d->uv[2], vm = d->uv[1] + 0.5f * d->uv[3];
                    float ur = fmaxf(0.5f * fabsf(d->uv[2]) - hu, 0.0f);
                    float vr = fmaxf(0.5f * fabsf(d->uv[3]) - hv, 0.0f);
                    u = fminf(fmaxf(u, um - ur), um + ur);
                    v = fminf(fmaxf(v, vm - vr), vm + vr);
                    float smp[4];
                    sample_bgra_bilinear(t->bgra, t->w, t->h, t->w * 4, 0, 0, t->w, t->h, u, v, smp, 0);
                    blend_premul_bgra(out_bgra + ((size_t)y * W + x) * 4,
                                      smp[2] * w, smp[1] * w, smp[0] * w, smp[3] * w);
                }
            }
        } else if (d->kind == IW_SCENE_TEXTURE_AFFINE) {
            /* image.frag, q.radius < 0 branch */
            const gpu_tex *t = gpu_find_tex(d->texture);
            assert(t);
            float e1x = d->rgba[0], e1y = d->rgba[1], e2x = d->rgba[2], e2y = d->rgba[3];
            float det = e1x * e2y - e1y * e2x;
            float span_s = fabsf(det) / sqrtf(e2x * e2x + e2y * e2y);
            float span_t = fabsf(det) / sqrtf(e1x * e1x + e1y * e1y);
            for (int y = sc.y0; y < sc.y1; ++y) {
                for (int x = sc.x0; x < sc.x1; ++x) {
                    float dx = x + 0.5f - d->mask[0], dy = y + 0.5f - d->mask[1];
                    float st_s = (dx * e2y - dy * e2x) / det, st_t = (e1x * dy - e1y * dx) / det;
                    float cs = clampf01(fminf(st_s, 1.0f - st_s) * span_s + 0.5f);
                    float ct = clampf01(fminf(st_t, 1.0f - st_t) * span_t + 0.5f);
                    float w = d->opacity * cs * ct;
                    if (w <= 0.0f) continue;
                    float u = d->uv[0] + st_s * d->uv[2], v = d->uv[1] + st_t * d->uv[3];
                    float hu = 0.5f / (float)t->w, hv = 0.5f / (float)t->h;
                    float mu = d->uv[0] + 0.5f * d->uv[2], mv = d->uv[1] + 0.5f * d->uv[3];
                    float ru = fmaxf(0.5f * fabsf(d->uv[2]) - hu, 0.0f), rv = fmaxf(0.5f * fabsf(d->uv[3]) - hv, 0.0f);
                    u = fminf(fmaxf(u, mu - ru), mu + ru);
                    v = fminf(fmaxf(v, mv - rv), mv + rv);
                    float smp[4];
                    sample_bgra_bilinear(t->bgra, t->w, t->h, t->w * 4, 0, 0, t->w, t->h, u, v, smp, 0);
                    blend_premul_bgra(out_bgra + ((size_t)y * W + x) * 4,
                                      smp[2] * w, smp[1] * w, smp[0] * w, smp[3] * w);
                }
            }
        } else if (d->kind == IW_SCENE_VIBRANT_MASK) {
            const gpu_tex *t = gpu_find_tex(d->texture);
            uint32_t mid = (uint32_t)d->rgba[0];
            assert(t && mid >= 1 && mid < g_next_mat_id);
            const float *m = g_gpu_matrices[mid].coeff;
            uint8_t *base = malloc(nbytes);
            memcpy(base, out_bgra, nbytes);
            for (int y = sc.y0; y < sc.y1; ++y) {
                for (int x = sc.x0; x < sc.x1; ++x) {
                    float w = quad_weight(x + 0.5f, y + 0.5f, d->mask, d->opacity, d->corner);
                    float u = d->uv[0] + (((x + 0.5f) - d->dst[0]) / d->dst[2]) * d->uv[2];
                    float v = d->uv[1] + (((y + 0.5f) - d->dst[1]) / d->dst[3]) * d->uv[3];
                    float smp[4];
                    sample_bgra_bilinear(t->bgra, t->w, t->h, t->w * 4, 0, 0, t->w, t->h, u, v, smp, 0);
                    float k = clampf01(smp[3] * w);
                    if (k == 0.0f) continue;
                    uint8_t *bp = base + ((size_t)y * W + x) * 4;
                    float ba = bp[3] / 255.0f;
                    float br = bp[2] / 255.0f, bg = bp[1] / 255.0f, bb = bp[0] / 255.0f;
                    float sr = ba > 0 ? fminf(br / ba, 1.0f) : 0.0f;
                    float sg = ba > 0 ? fminf(bg / ba, 1.0f) : 0.0f;
                    float sb = ba > 0 ? fminf(bb / ba, 1.0f) : 0.0f;
                    float nr = clampf01(m[0]*sr + m[1]*sg + m[2]*sb + m[3]*ba + m[4]);
                    float ng = clampf01(m[5]*sr + m[6]*sg + m[7]*sb + m[8]*ba + m[9]);
                    float nb = clampf01(m[10]*sr + m[11]*sg + m[12]*sb + m[13]*ba + m[14]);
                    float na = clampf01(m[15]*sr + m[16]*sg + m[17]*sb + m[18]*ba + m[19]);
                    float tr = nr * na, tg = ng * na, tb = nb * na;
                    uint8_t *dp = out_bgra + ((size_t)y * W + x) * 4;
                    /* vibrant.frag: mode 2 is source-over, mode 1 a mix. */
                    float keep = d->rgba[1] == 2.0f ? 1.0f - k * na : 1.0f - k;
                    dp[0] = (uint8_t)((bb * keep + tb * k) * 255.0f + 0.5f);
                    dp[1] = (uint8_t)((bg * keep + tg * k) * 255.0f + 0.5f);
                    dp[2] = (uint8_t)((br * keep + tr * k) * 255.0f + 0.5f);
                    dp[3] = (uint8_t)((ba * keep + na * k) * 255.0f + 0.5f);
                }
            }
            free(base);
        } else if (d->kind == IW_SCENE_BACKDROP || d->kind == IW_SCENE_GAUSSIAN_SATURATE ||
                   d->kind == IW_SCENE_BACKDROP_MATERIAL) {
            /* Mirror down_material.comp + separable Gaussian + material.frag. */
            float *src_f = calloc((size_t)W * H * 4, sizeof(float));
            const IWBackdropMaterial *mat = NULL;
            if (d->kind == IW_SCENE_BACKDROP_MATERIAL) {
                uint32_t mid = (uint32_t)d->rgba[0];
                assert(mid >= 1 && mid < g_next_matl_id);
                mat = &g_gpu_materials[mid];
            }
            for (size_t idx = 0; idx < (size_t)W * H; ++idx) {
                float c[4] = {out_bgra[idx*4+2]/255.0f, out_bgra[idx*4+1]/255.0f,
                              out_bgra[idx*4+0]/255.0f, out_bgra[idx*4+3]/255.0f};
                if (mat) shader_apply_material(c, mat);
                for (int k = 0; k < 4; ++k) src_f[idx*4+k] = c[k];
            }
            /* Simple separable Gaussian if sigma > 0 */
            float *blurred = src_f;
            float *tmp = NULL;
            if (d->sigma > 0.0f) {
                int rad = (int)ceilf(3.0f * d->sigma);
                if (rad > 24) rad = 24;
                float wts[49];
                double sum = 0.0;
                for (int k = -rad; k <= rad; ++k) {
                    wts[k + rad] = (float)exp(-(double)(k * k) / (2.0 * d->sigma * d->sigma));
                    sum += wts[k + rad];
                }
                for (int k = 0; k <= 2 * rad; ++k) wts[k] /= (float)sum;
                tmp = calloc((size_t)W * H * 4, sizeof(float));
                for (int y = 0; y < (int)H; ++y)
                    for (int x = 0; x < (int)W; ++x)
                        for (int k = -rad; k <= rad; ++k) {
                            int sx = x + k < 0 ? 0 : (x + k >= (int)W ? (int)W - 1 : x + k);
                            for (int c = 0; c < 4; ++c)
                                tmp[((size_t)y * W + x) * 4 + c] += src_f[((size_t)y * W + sx) * 4 + c] * wts[k + rad];
                        }
                blurred = calloc((size_t)W * H * 4, sizeof(float));
                for (int y = 0; y < (int)H; ++y)
                    for (int x = 0; x < (int)W; ++x)
                        for (int k = -rad; k <= rad; ++k) {
                            int sy = y + k < 0 ? 0 : (y + k >= (int)H ? (int)H - 1 : y + k);
                            for (int c = 0; c < 4; ++c)
                                blurred[((size_t)y * W + x) * 4 + c] += tmp[((size_t)sy * W + x) * 4 + c] * wts[k + rad];
                        }
                free(tmp);
                free(src_f);
            }
            const float *mrect = d->corner > 0.0f ? d->mask : d->dst;
            for (int y = sc.y0; y < sc.y1; ++y) {
                for (int x = sc.x0; x < sc.x1; ++x) {
                    float cov = quad_weight(x + 0.5f, y + 0.5f, mrect, d->opacity, d->corner);
                    float *bp = blurred + ((size_t)y * W + x) * 4;
                    float r = bp[0], g = bp[1], b = bp[2], a = bp[3];
                    if (d->kind == IW_SCENE_GAUSSIAN_SATURATE && d->rgba[0] != 1.0f) {
                        float s = d->rgba[0];
                        float lr = 0.2126f, lg = 0.7152f, lb = 0.0722f;
                        float or_ = (1.0f - s) * lr, og = (1.0f - s) * lg, ob = (1.0f - s) * lb;
                        float dr = lr + s * 0.7873f, dg = lg + s * 0.2848f, db = lb + s * 0.9278f;
                        float nr = r * dr + g * og + b * ob;
                        float ng = r * or_ + g * dg + b * ob;
                        float nb = r * or_ + g * og + b * db;
                        r = nr < 0 ? 0 : (nr > a ? a : nr);
                        g = ng < 0 ? 0 : (ng > a ? a : ng);
                        b = nb < 0 ? 0 : (nb > a ? a : nb);
                    }
                    uint8_t *dp = out_bgra + ((size_t)y * W + x) * 4;
                    float dr = dp[2]/255.0f, dg = dp[1]/255.0f, db = dp[0]/255.0f, da = dp[3]/255.0f;
                    dp[2] = (uint8_t)(clampf01(dr * (1.0f - cov) + r * cov) * 255.0f + 0.5f);
                    dp[1] = (uint8_t)(clampf01(dg * (1.0f - cov) + g * cov) * 255.0f + 0.5f);
                    dp[0] = (uint8_t)(clampf01(db * (1.0f - cov) + b * cov) * 255.0f + 0.5f);
                    dp[3] = (uint8_t)(clampf01(da * (1.0f - cov) + a * cov) * 255.0f + 0.5f);
                }
            }
            free(blurred);
        }
    }
}

/* -------------------------------------------------------------------------
 * 4. Independent Reference CoreAnimation Oracle (23G90 Semantics)
 * ------------------------------------------------------------------------- */
typedef struct {
    double x, y, sx, sy;
    ca_rect clip;
    ca_rect rclip;
    double rclip_rad;
    unsigned rclip_mask;
    int rclip_cont;
    int has_rclip;
} ref_space;

static double ref_corner_cov(double fx, double fy, ca_rect box, double rad, unsigned cmask, int cont) {
    if (rad <= 0.0 || !cmask) return 1.0;
    if (fx < box.x || fx > box.x + box.w || fy < box.y || fy > box.y + box.h) return 0.0;
    ca_rect ext = box;
    double e = rad + 2.0;
    if (!(cmask & 5u))  { ext.x -= e; ext.w += e; }
    if (!(cmask & 10u)) { ext.w += e; }
    if (!(cmask & 3u))  { ext.y -= e; ext.h += e; }
    if (!(cmask & 12u)) { ext.h += e; }
    double d = rrect_sdf(fx, fy, ext, rad, cont);
    return clampd01(0.5 - d);
}

/* 23G90 QuartzCore compute_gravity_transform (0x183ef2700) in iOS top-down coords:
 * top/topLeft/topRight -> maxY (y=1); bottom/bottomLeft/bottomRight -> minY (y=0)! */
static ca_rect ref_place_image(const char *g, double rw, double rh) {
    if (!g || equal(g, "resize")) return (ca_rect){0, 0, 1, 1};
    double x = 0.5, y = 0.5;
    if (equal(g, "resizeAspect") || equal(g, "resizeAspectFill")) {
        double fit = equal(g, "resizeAspect") ? (rw > rh ? rw : rh) : (rw < rh ? rw : rh);
        rw /= fit; rh /= fit;
    } else if (equal(g, "left")) x = 0.0;
    else if (equal(g, "right")) x = 1.0;
    else if (equal(g, "top")) y = 1.0;
    else if (equal(g, "bottom")) y = 0.0;
    else if (equal(g, "topLeft")) { x = 0.0; y = 1.0; }
    else if (equal(g, "topRight")) { x = 1.0; y = 1.0; }
    else if (equal(g, "bottomLeft")) { x = 0.0; y = 0.0; }
    else if (equal(g, "bottomRight")) { x = 1.0; y = 0.0; }
    return (ca_rect){(1.0 - rw) * x, (1.0 - rh) * y, rw, rh};
}

static void ref_collect_hidden_portals(mock_obj *l, mock_obj **hidden, unsigned *nhidden) {
    if (!l || l->hidden || l->opacity <= 0.0f) return;
    if (l->cls == &cls_tags[C_PORTAL] && l->portal_source && l->portal_hides && *nhidden < 32)
        hidden[(*nhidden)++] = l->portal_source;
    if (l->subs) {
        for (size_t i = 0; i < l->subs->count; ++i)
            ref_collect_hidden_portals(l->subs->items[i], hidden, nhidden);
    }
}

static void ref_blend_px(uint8_t *dst, float sr, float sg, float sb, float sa, const char *comp) {
    float dr = dst[2]/255.0f, dg = dst[1]/255.0f, db = dst[0]/255.0f, da = dst[3]/255.0f;
    float or_, og, ob, oa;
    if (comp && equal(comp, "destOut")) {
        float f = 1.0f - sa;
        or_ = dr * f; og = dg * f; ob = db * f; oa = da * f;
    } else if (comp && equal(comp, "destIn")) {
        or_ = dr * sa; og = dg * sa; ob = db * sa; oa = da * sa;
    } else if (comp && equal(comp, "plusL")) {
        or_ = clampf01(sr + dr); og = clampf01(sg + dg); ob = clampf01(sb + db); oa = clampf01(sa + da);
    } else if (comp && equal(comp, "sourceAtop")) {
        float inv = 1.0f - sa;
        or_ = sr * da + dr * inv; og = sg * da + dg * inv; ob = sb * da + db * inv; oa = da;
    } else {
        float inv = 1.0f - sa;
        or_ = sr + dr * inv; og = sg + dg * inv; ob = sb + db * inv; oa = sa + da * inv;
    }
    dst[2] = (uint8_t)(clampf01(or_) * 255.0f + 0.5f);
    dst[1] = (uint8_t)(clampf01(og) * 255.0f + 0.5f);
    dst[0] = (uint8_t)(clampf01(ob) * 255.0f + 0.5f);
    dst[3] = (uint8_t)(clampf01(oa) * 255.0f + 0.5f);
}

static ca_rect ref_intersect(ca_rect a, ca_rect b) {
    ca_rect out = {0, 0, 0, 0};
    alpha_rect_intersect(a, b, &out);
    return out;
}

static void ref_walk(mock_obj *l, ref_space sp, uint8_t *fb, uint32_t W, uint32_t H,
                     mock_obj *const *hidden_srcs, unsigned nhidden, int is_portal_walk, float parent_op) {
    if (!l || l->hidden) return;
    if (!is_portal_walk) {
        for (unsigned h = 0; h < nhidden; ++h)
            if (hidden_srcs[h] == l) return;
    }
    mock_obj *pose = l->presentation ? l->presentation : l;
    float op = pose->opacity;
    if (op <= 0.0f) return;

    ca_rect frame = pose->frame, bounds = pose->bounds;
    double sx = pose->xform.cell[0], sy = pose->xform.cell[5];
    ca_rect dst = {sp.x + frame.x * sp.sx, sp.y + frame.y * sp.sy, frame.w * sp.sx, frame.h * sp.sy};
    double new_sx = sp.sx * sx, new_sy = sp.sy * sy;
    double new_x = dst.x - bounds.x * new_sx, new_y = dst.y - bounds.y * new_sy;

    const char *comp = l->composite ? l->composite->utf8 : NULL;
    int need_group = (l->group && op < 1.0f) || (comp && !equal(comp, "sourceOver"));
    /* A destOut/destIn sublayer cuts its parent's content, not the window
     * behind it: the parent is isolated, as renderInContext: of the parent
     * (ioswine's local raster path) composites it. */
    for (size_t i = 0; l->subs && i < l->subs->count; ++i) {
        mock_obj *ch = l->subs->items[i];
        const char *cc = ch && ch->composite ? ch->composite->utf8 : NULL;
        if (cc && (equal(cc, "destOut") || equal(cc, "destIn")))
            need_group = 1;
    }
    uint8_t *target = fb;
    uint8_t *group_buf = NULL;
    float eff_op = parent_op;
    if (need_group) {
        group_buf = calloc((size_t)W * H * 4, 1);
        target = group_buf;
        eff_op = 1.0f;
    } else {
        eff_op *= op;
    }

    int is_cont = l->corner_curve && equal(l->corner_curve->utf8, "continuous");
    unsigned cmask = l->masked_corners ? (unsigned)l->masked_corners : 15u;
    double rad_px = l->radius * new_sx;

    /* 1. Backdrop filters (straight-space luminanceCurveMap + single-pass blur+colorMatrix!) */
    if (l->cls == &cls_tags[C_BACKDROP] && l->filters && l->filters->count > 0 && !need_group) {
        float *work = calloc((size_t)W * H * 4, sizeof(float));
        for (size_t idx = 0; idx < (size_t)W * H; ++idx) {
            work[idx*4+0] = fb[idx*4+2]/255.0f; work[idx*4+1] = fb[idx*4+1]/255.0f;
            work[idx*4+2] = fb[idx*4+0]/255.0f; work[idx*4+3] = fb[idx*4+3]/255.0f;
        }
        for (size_t fi = 0; fi < l->filters->count; ++fi) {
            mock_obj *f = l->filters->items[fi];
            if (!f->enabled) continue;
            const char *ft = f->filter_type ? f->filter_type->utf8 : "";
            if (equal(ft, "luminanceCurveMap")) {
                float amt = f->amount_val ? (float)f->amount_val->num : 1.0f;
                double v0 = f->values_val->items[0]->num, v1 = f->values_val->items[1]->num;
                double v2 = f->values_val->items[2]->num, v3 = f->values_val->items[3]->num;
                double p0 = 3*(v1-v2)+(v3-v0), p1 = 3*(v0-2*v1+v2), p2 = 3*(v1-v0), p3 = v0;
                for (size_t idx = 0; idx < (size_t)W * H; ++idx) {
                    float a = work[idx*4+3];
                    if (a <= 0.0f) continue; /* transparent pixel stays transparent! */
                    float sr = clampf01(work[idx*4+0] / a), sg = clampf01(work[idx*4+1] / a), sb = clampf01(work[idx*4+2] / a);
                    double x = sr * 0.2125 + sg * 0.7154 + sb * 0.0721;
                    float yv = clampf01((float)((((p0 * x) + p1) * x + p2) * x + p3));
                    work[idx*4+0] = (sr * (1.0f - amt) + yv * amt) * a;
                    work[idx*4+1] = (sg * (1.0f - amt) + yv * amt) * a;
                    work[idx*4+2] = (sb * (1.0f - amt) + yv * amt) * a;
                }
            } else if (equal(ft, "gaussianBlur") && f->radius_val && f->radius_val->num > 0) {
                float sig = (float)(f->radius_val->num * new_sx);
                int rad = (int)ceilf(3.0f * sig);
                if (rad > 24) rad = 24;
                float wts[49]; double sum = 0;
                for (int k = -rad; k <= rad; ++k) { wts[k+rad] = (float)exp(-(double)(k*k)/(2*sig*sig)); sum += wts[k+rad]; }
                for (int k = 0; k <= 2*rad; ++k) wts[k] /= (float)sum;
                float *tmp = calloc((size_t)W * H * 4, sizeof(float));
                for (int y = 0; y < (int)H; ++y)
                    for (int x = 0; x < (int)W; ++x)
                        for (int k = -rad; k <= rad; ++k) {
                            int sx2 = x+k < 0 ? 0 : (x+k >= (int)W ? (int)W-1 : x+k);
                            for (int c = 0; c < 4; ++c) tmp[((size_t)y*W+x)*4+c] += work[((size_t)y*W+sx2)*4+c]*wts[k+rad];
                        }
                memset(work, 0, (size_t)W * H * 4 * sizeof(float));
                for (int y = 0; y < (int)H; ++y)
                    for (int x = 0; x < (int)W; ++x)
                        for (int k = -rad; k <= rad; ++k) {
                            int sy2 = y+k < 0 ? 0 : (y+k >= (int)H ? (int)H-1 : y+k);
                            for (int c = 0; c < 4; ++c) work[((size_t)y*W+x)*4+c] += tmp[((size_t)sy2*W+x)*4+c]*wts[k+rad];
                        }
                free(tmp);
            } else if (equal(ft, "colorMatrix") && f->matrix_val) {
                const float *m = f->matrix_val->mat.coeff;
                for (size_t idx = 0; idx < (size_t)W * H; ++idx) {
                    float a = work[idx*4+3];
                    float sr = a > 0 ? clampf01(work[idx*4+0]/a) : 0, sg = a > 0 ? clampf01(work[idx*4+1]/a) : 0, sb = a > 0 ? clampf01(work[idx*4+2]/a) : 0;
                    float nr = clampf01(m[0]*sr + m[1]*sg + m[2]*sb + m[3]*a + m[4]);
                    float ng = clampf01(m[5]*sr + m[6]*sg + m[7]*sb + m[8]*a + m[9]);
                    float nb = clampf01(m[10]*sr + m[11]*sg + m[12]*sb + m[13]*a + m[14]);
                    float na = clampf01(m[15]*sr + m[16]*sg + m[17]*sb + m[18]*a + m[19]);
                    work[idx*4+0] = nr*na; work[idx*4+1] = ng*na; work[idx*4+2] = nb*na; work[idx*4+3] = na;
                }
            }
        }
        for (int y = 0; y < (int)H; ++y) {
            for (int x = 0; x < (int)W; ++x) {
                double fx = x + 0.5, fy = y + 0.5;
                if (fx < dst.x || fx > dst.x + dst.w || fy < dst.y || fy > dst.y + dst.h) continue;
                if (fx < sp.clip.x || fx > sp.clip.x + sp.clip.w || fy < sp.clip.y || fy > sp.clip.y + sp.clip.h) continue;
                double cov = eff_op;
                if (rad_px > 0) cov *= ref_corner_cov(fx, fy, dst, rad_px, cmask, is_cont);
                if (sp.has_rclip) cov *= ref_corner_cov(fx, fy, sp.rclip, sp.rclip_rad, sp.rclip_mask, sp.rclip_cont);
                if (cov <= 0.0) continue;
                uint8_t *dp = target + ((size_t)y * W + x) * 4;
                float *wp = work + ((size_t)y * W + x) * 4;
                dp[2] = (uint8_t)(clampf01((dp[2]/255.0f)*(1.0f-(float)cov) + wp[0]*(float)cov)*255.0f + 0.5f);
                dp[1] = (uint8_t)(clampf01((dp[1]/255.0f)*(1.0f-(float)cov) + wp[1]*(float)cov)*255.0f + 0.5f);
                dp[0] = (uint8_t)(clampf01((dp[0]/255.0f)*(1.0f-(float)cov) + wp[2]*(float)cov)*255.0f + 0.5f);
                dp[3] = (uint8_t)(clampf01((dp[3]/255.0f)*(1.0f-(float)cov) + wp[3]*(float)cov)*255.0f + 0.5f);
            }
        }
        free(work);
    }

    /* 2. Background color */
    if (l->bg && l->bg->rgba[3] > 0.0) {
        for (int y = 0; y < (int)H; ++y) {
            for (int x = 0; x < (int)W; ++x) {
                double fx = x + 0.5, fy = y + 0.5;
                if (fx < dst.x || fx > dst.x + dst.w || fy < dst.y || fy > dst.y + dst.h) continue;
                if (fx < sp.clip.x || fx > sp.clip.x + sp.clip.w || fy < sp.clip.y || fy > sp.clip.y + sp.clip.h) continue;
                double cov = eff_op;
                if (rad_px > 0) cov *= ref_corner_cov(fx, fy, dst, rad_px, cmask, is_cont);
                if (sp.has_rclip) cov *= ref_corner_cov(fx, fy, sp.rclip, sp.rclip_rad, sp.rclip_mask, sp.rclip_cont);
                if (cov <= 0.0) continue;
                float a = (float)(l->bg->rgba[3] * cov);
                blend_premul_bgra(target + ((size_t)y * W + x) * 4,
                                  (float)l->bg->rgba[0]*a, (float)l->bg->rgba[1]*a, (float)l->bg->rgba[2]*a, a);
            }
        }
    }

    /* 3. Contents (CGImage or CGDrawingLayer draw_fn) */
    if (l->contents && l->contents->tid == TID_IMAGE) {
        mock_obj *img = l->contents;
        ca_rect uv = l->crect;
        double cscale = l->scale > 0 ? l->scale : 1.0;
        const char *gstr = l->gravity_str ? l->gravity_str->utf8 : "resize";
        double rw = (double)img->iw * uv.w / cscale / (bounds.w > 0 ? bounds.w : 1.0);
        double rh = (double)img->ih * uv.h / cscale / (bounds.h > 0 ? bounds.h : 1.0);
        ca_rect ibox = ref_place_image(gstr, rw, rh);
        ca_rect box = {dst.x + dst.w * ibox.x, dst.y + dst.h * ibox.y, dst.w * ibox.w, dst.h * ibox.h};

        /* If CGDrawingLayer with mask + no multiply: draw_fn produces true layer pixels! */
        uint8_t *drawn_buf = NULL;
        size_t draw_w = img->iw, draw_h = img->ih;
        if (img->is_mask && l->draw_fn && !l->mult) {
            drawn_buf = calloc(draw_w * draw_h * 4, 1);
            void *ctx = h_bitmap(drawn_buf, draw_w, draw_h, 8, draw_w * 4, &cs_srgb, 0x2002);
            h_translate(ctx, 0, (double)draw_h);
            h_scale(ctx, cscale, -cscale);
            h_translate(ctx, -bounds.x, -bounds.y);
            l->draw_fn(l, ctx);
            h_ctx_release(ctx);
        }

        ca_rect cclip = sp.clip;
        if (l->clips) cclip = ref_intersect(cclip, dst);

        ca_rect cc = l->ccenter;
        int is_nine = (cc.x != 0 || cc.y != 0 || cc.w != 1 || cc.h != 1);
        double src_w = (double)img->iw * uv.w / cscale * new_sx;
        double src_h = (double)img->ih * uv.h / cscale * new_sy;
        double cx0 = cc.x, cx1 = cc.x + cc.w, cy0 = cc.y, cy1 = cc.y + cc.h;
        if (is_nine && !l->literal_center) {
            if (cx1 <= cx0) { double hx = 0.5 / (img->iw * uv.w); cx0 = fmax(0.0, cx0 - hx); cx1 = fmin(1.0, cx1 + hx); }
            if (cy1 <= cy0) { double hy = 0.5 / (img->ih * uv.h); cy0 = fmax(0.0, cy0 - hy); cy1 = fmin(1.0, cy1 + hy); }
        }
        ca_cap_slice xs[3], ys[3];
        unsigned nx = 1, ny = 1;
        if (is_nine) {
            nx = cap_nine_axis(box.x, box.x + box.w, src_w, uv.x, uv.x + uv.w, cx0, cx1, xs);
            ny = cap_nine_axis(box.y, box.y + box.h, src_h, uv.y, uv.y + uv.h, cy0, cy1, ys);
        } else {
            xs[0] = (ca_cap_slice){box.x, box.x + box.w, uv.x, uv.x + uv.w};
            ys[0] = (ca_cap_slice){box.y, box.y + box.h, uv.y, uv.y + uv.h};
        }
        for (int y = 0; y < (int)H; ++y) {
            for (int x = 0; x < (int)W; ++x) {
                double fx = x + 0.5, fy = y + 0.5;
                if (fx < cclip.x || fx > cclip.x + cclip.w || fy < cclip.y || fy > cclip.y + cclip.h) continue;
                if (fx < box.x || fx > box.x + box.w || fy < box.y || fy > box.y + box.h) continue;
                /* Locate exact slice in float64 (zero seam!) */
                unsigned sx_i = nx, sy_i = ny;
                for (unsigned k = 0; k < nx; ++k) if (fx >= xs[k].p0 && fx <= xs[k].p1) { sx_i = k; break; }
                for (unsigned k = 0; k < ny; ++k) if (fy >= ys[k].p0 && fy <= ys[k].p1) { sy_i = k; break; }
                if (sx_i == nx || sy_i == ny) continue;
                double u = xs[sx_i].u0 + ((fx - xs[sx_i].p0) / (xs[sx_i].p1 - xs[sx_i].p0)) * (xs[sx_i].u1 - xs[sx_i].u0);
                double v = ys[sy_i].u0 + ((fy - ys[sy_i].p0) / (ys[sy_i].p1 - ys[sy_i].p0)) * (ys[sy_i].u1 - ys[sy_i].u0);
                /* Clamp UV to half-texel inset of THIS slice so 1-texel center never bleeds cap borders! */
                double hu = 0.5 / (double)img->iw, hv = 0.5 / (double)img->ih;
                double umin = xs[sx_i].u0 + hu, umax = xs[sx_i].u1 - hu;
                double vmin = ys[sy_i].u0 + hv, vmax = ys[sy_i].u1 - hv;
                if (umin > umax) u = 0.5 * (xs[sx_i].u0 + xs[sx_i].u1);
                else u = u < umin ? umin : (u > umax ? umax : u);
                if (vmin > vmax) v = 0.5 * (ys[sy_i].u0 + ys[sy_i].u1);
                else v = v < vmin ? vmin : (v > vmax ? vmax : v);

                float smp[4];
                if (drawn_buf) {
                    sample_bgra_bilinear(drawn_buf, draw_w, draw_h, draw_w * 4, 0, 0, draw_w, draw_h, u, v, smp, 1);
                } else {
                    sample_bgra_bilinear(img->bytes, img->backing_w, img->backing_h, img->bpr,
                                         img->crop_x, img->crop_y, img->iw, img->ih, u, v, smp, 1);
                }
                double cov = eff_op;
                if (l->clips && rad_px > 0) cov *= ref_corner_cov(fx, fy, dst, rad_px, cmask, is_cont);
                if (sp.has_rclip) cov *= ref_corner_cov(fx, fy, sp.rclip, sp.rclip_rad, sp.rclip_mask, sp.rclip_cont);
                if (cov <= 0.0) continue;
                blend_premul_bgra(target + ((size_t)y * W + x) * 4,
                                  smp[2]*(float)cov, smp[1]*(float)cov, smp[0]*(float)cov, smp[3]*(float)cov);
            }
        }
        free(drawn_buf);
    }

    /* 4. Child space & sublayers sorted by PRESENTATION zPosition */
    ref_space csp = sp;
    csp.x = new_x; csp.y = new_y; csp.sx = new_sx; csp.sy = new_sy;
    if (l->clips) {
        csp.clip = ref_intersect(csp.clip, dst);
        if (rad_px > 0) {
            csp.rclip = dst; csp.rclip_rad = rad_px; csp.rclip_mask = cmask; csp.rclip_cont = is_cont;
            csp.has_rclip = 1;
        }
    }
    if (l->cls == &cls_tags[C_PORTAL] && l->portal_source) {
        /* Without matchesPosition the source's bounds origin sits at the
         * portal's bounds origin (its own position is ignored). */
        ref_space psp = csp;
        if (!l->portal_pos) {
            mock_obj *ps = l->portal_source->presentation ? l->portal_source->presentation : l->portal_source;
            psp.x += (l->bounds.x - ps->frame.x) * csp.sx;
            psp.y += (l->bounds.y - ps->frame.y) * csp.sy;
        }
        ref_walk(l->portal_source, psp, target, W, H, hidden_srcs, nhidden, 1, eff_op);
    }
    if (l->subs && l->subs->count > 0) {
        mock_obj *sorted[64];
        double zs[64];
        size_t n = l->subs->count;
        for (size_t i = 0; i < n; ++i) {
            mock_obj *ch = l->subs->items[i];
            double cz = ch->presentation ? ch->presentation->z : ch->z;
            size_t j = i;
            while (j > 0 && zs[j - 1] > cz) {
                sorted[j] = sorted[j - 1]; zs[j] = zs[j - 1]; --j;
            }
            sorted[j] = ch; zs[j] = cz;
        }
        for (size_t i = 0; i < n; ++i)
            ref_walk(sorted[i], csp, target, W, H, hidden_srcs, nhidden, is_portal_walk, eff_op);
    }

    /* 5. Border (drawn above contents & sublayers, matching layer's true cornerCurve!) */
    if (l->border > 0 && l->border_color && l->border_color->rgba[3] > 0) {
        double bw_px = l->border * new_sx;
        ca_rect br = {dst.x + bw_px * 0.5, dst.y + bw_px * 0.5, dst.w - bw_px, dst.h - bw_px};
        double brad = rad_px > bw_px * 0.5 ? rad_px - bw_px * 0.5 : 0.0;
        for (int y = 0; y < (int)H; ++y) {
            for (int x = 0; x < (int)W; ++x) {
                double fx = x + 0.5, fy = y + 0.5;
                if (fx < sp.clip.x || fx > sp.clip.x + sp.clip.w || fy < sp.clip.y || fy > sp.clip.y + sp.clip.h) continue;
                double sd = fabs(rrect_sdf(fx, fy, br, brad, is_cont)) - bw_px * 0.5;
                double cov = clampd01(0.5 - sd) * eff_op;
                if (sp.has_rclip) cov *= ref_corner_cov(fx, fy, sp.rclip, sp.rclip_rad, sp.rclip_mask, sp.rclip_cont);
                if (cov <= 0.0) continue;
                float a = (float)(l->border_color->rgba[3] * cov);
                blend_premul_bgra(target + ((size_t)y * W + x) * 4,
                                  (float)l->border_color->rgba[0]*a, (float)l->border_color->rgba[1]*a,
                                  (float)l->border_color->rgba[2]*a, a);
            }
        }
    }

    if (group_buf) {
        float gop = op * parent_op;
        for (size_t idx = 0; idx < (size_t)W * H; ++idx) {
            uint8_t *sp_px = group_buf + idx * 4;
            if (!sp_px[3] && !(comp && equal(comp, "destIn"))) continue;
            ref_blend_px(fb + idx * 4,
                         (sp_px[2]/255.0f)*gop, (sp_px[1]/255.0f)*gop,
                         (sp_px[0]/255.0f)*gop, (sp_px[3]/255.0f)*gop, comp);
        }
        free(group_buf);
    }
}

static void render_reference_ca(mock_obj *root, uint32_t W, uint32_t H, double scale, uint8_t *out_bgra) {
    memset(out_bgra, 0, (size_t)W * H * 4);
    mock_obj *hidden[32];
    unsigned nhidden = 0;
    ref_collect_hidden_portals(root, hidden, &nhidden);
    ref_space sp = {.x = 0, .y = 0, .sx = scale, .sy = scale, .clip = {0, 0, (double)W, (double)H}};
    ref_walk(root, sp, out_bgra, W, H, hidden, nhidden, 0, 1.0f);
}

/* -------------------------------------------------------------------------
 * 5. ObjC/CF/CG shims wiring ca_layer_capture.c to our mock_obj world
 * ------------------------------------------------------------------------- */
static void *m_get_class(const char *name) {
    if (equal(name, "CALayer")) return &cls_tags[C_BASE];
    if (equal(name, "UIWindowLayer")) return &cls_tags[C_WINDOW];
    if (equal(name, "CAWindowLayer")) return &cls_tags[C_WINDOW];
    if (equal(name, "CAShapeLayer")) return &cls_tags[C_SHAPE];
    if (equal(name, "CABackdropLayer")) return &cls_tags[C_BACKDROP];
    if (equal(name, "CAPortalLayer")) return &cls_tags[C_PORTAL];
    if (equal(name, "CATintedImage")) return &cls_tags[C_TINTED];
    if (equal(name, "UILabel")) return &cls_tags[C_LABEL];
    if (equal(name, "_UILabelLayer")) return &cls_tags[C_LABEL_LAYER];
    if (equal(name, "_UILabelContentLayer")) return &cls_tags[C_LABEL_CONTENT];
    if (equal(name, "CAFilter")) return &cls_tags[C_FILTER];
    if (equal(name, "NSString")) return &cls_tags[C_STRING];
    if (equal(name, "NSNumber")) return &cls_tags[C_NUMBER];
    if (equal(name, "NSValue")) return &cls_tags[C_VALUE];
    if (equal(name, "NSArray")) return &cls_tags[C_ARRAY];
    if (equal(name, "CAPropertyAnimation")) return &cls_tags[C_PROP_ANIM];
    if (equal(name, "CAAnimationGroup")) return &cls_tags[C_GROUP_ANIM];
    if (equal(name, cg_drawing_layer)) return &cls_tags[C_CG_DRAWING];
    return NULL;
}
static const char *m_class_name(void *p) { return p ? ((mock_obj *)p)->cname : "nil"; }
static size_t m_type_id(void *p) { return p ? ((mock_obj *)p)->tid : 0; }
static void *m_retain(void *p) { if (p) ++((cf_hdr *)p)->refs; return p; }
static void m_release(void *p) {
    if (!p) return;
    cf_hdr *h = p;
    if (h->refs > 0) --h->refs;
    if (h->heap && h->refs == 0) free(p);
}
static void *m_string(void *alloc, const char *s, uint32_t enc) {
    (void)alloc; (void)enc;
    mock_obj *o = calloc(1, sizeof(*o));
    o->hdr.refs = 1; o->hdr.heap = 1;
    o->cls = &cls_tags[C_STRING]; o->cname = "NSString"; o->utf8 = s;
    return o;
}
static void *m_atom_string(uint32_t a) { (void)a; return NULL; }
static size_t m_cg_tid(void) { return TID_IMAGE; }
static size_t m_back_tid(void) { return TID_BACKING; }
static size_t m_surf_tid(void) { return TID_SURFACE; }
static size_t m_casurf_tid(void) { return TID_CA_SURFACE; }
static size_t m_color_tid(void) { return TID_COLOR; }
static void *m_back_img(void *p) { (void)p; return NULL; }
static void *m_back_tint(void *p) { (void)p; return NULL; }
static void *m_ca_surf(void *p) { (void)p; return NULL; }
static size_t m_iw(void *p) { return ((mock_obj *)p)->iw; }
static size_t m_ih(void *p) { return ((mock_obj *)p)->ih; }
static unsigned char m_is_mask(void *p) { return ((mock_obj *)p)->is_mask; }
static uint32_t m_alpha_info(void *p) { return ((mock_obj *)p)->alpha_info; }
static size_t m_bpc(void *p) { return ((mock_obj *)p)->bpc ? ((mock_obj *)p)->bpc : 8; }
static size_t m_bpp(void *p) { return ((mock_obj *)p)->bpp ? ((mock_obj *)p)->bpp : 32; }
static uint32_t m_binfo(void *p) { return ((mock_obj *)p)->bitmap_info; }
static size_t m_bpr(void *p) { return ((mock_obj *)p)->bpr; }
static void *m_img_cs(void *p) { return ((mock_obj *)p)->cs ? ((mock_obj *)p)->cs : &cs_srgb; }
static void *m_cs_name(void *p) { (void)p; return &s_srgb_name; }
static void *m_data_prov(void *p) { return ((mock_obj *)p)->data; }
static void *m_prov_copy(void *p) { return m_retain(p); }
static const uint8_t *m_data_ptr(void *p) { return ((mock_obj *)p)->bytes; }
static ptrdiff_t m_data_len(void *p) { return ((mock_obj *)p)->byte_len; }
static const double *m_decode(void *p) { (void)p; return NULL; }
static unsigned char m_is_subimage(void *p, void **parent, ca_rect *rect) {
    (void)parent; (void)rect;
    mock_obj *m = p;
    return m->crop_x || m->crop_y || (m->backing_w && m->iw != m->backing_w) ||
           (m->backing_h && m->ih != m->backing_h);
}
static void *m_rgb_create(void) { return &cs_srgb; }
static void *m_color_space(void *p) { (void)p; return &cs_srgb; }
static void *m_match_color(void *cs, uint32_t intent, void *col, void *opts) {
    (void)cs; (void)intent; (void)opts; return m_retain(col);
}
static size_t m_components(void *p) { (void)p; return 4; }
static const double *m_values(void *p) { return ((mock_obj *)p)->rgba; }
static int m_lock(void *p, uint32_t f, uint32_t *s) { (void)p; (void)f; (void)s; return -1; }
static int m_unlock(void *p, uint32_t f, uint32_t *s) { (void)p; (void)f; (void)s; return 0; }
static uint32_t m_fmt(void *p) { (void)p; return 0; }
static uint32_t m_comp(void *p, size_t i) { (void)p; (void)i; return 0; }
static size_t m_planes(void *p) { (void)p; return 0; }
static size_t m_sw(void *p, size_t i) { (void)p; (void)i; return 0; }
static size_t m_sh(void *p, size_t i) { (void)p; (void)i; return 0; }
static size_t m_stride(void *p, size_t i) { (void)p; (void)i; return 0; }
static size_t m_bpe(void *p, size_t i) { (void)p; (void)i; return 0; }
static size_t m_off(void *p, size_t i) { (void)p; (void)i; return 0; }
static size_t m_alloc(void *p) { (void)p; return 0; }
static void *m_plane(void *p, size_t i) { (void)p; (void)i; return NULL; }
static unsigned char m_path_empty(void *p) { return p ? (unsigned char)((mock_path *)p)->empty : 1; }
static unsigned char m_path_rect(void *p, ca_rect *r) {
    mock_path *mp = p;
    if (!mp || !mp->is_rect) return 0;
    if (r) *r = mp->box;
    return 1;
}
static ca_rect m_path_bounds(void *p) { return ((mock_path *)p)->box; }
static size_t m_path_elems(void *p) { return ((mock_path *)p)->elements ? ((mock_path *)p)->elements : 4; }
static void *m_copy_path(void *p) {
    mock_path *c = malloc(sizeof(*c));
    *c = *(mock_path *)p;
    c->hdr.refs = 1; c->hdr.heap = 1;
    return c;
}
static unsigned char m_paths_eq(void *a, void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    mock_path *pa = a, *pb = b;
    return pa->is_rect == pb->is_rect && pa->is_continuous == pb->is_continuous &&
           pa->rx == pb->rx && pa->ry == pb->ry && !memcmp(&pa->box, &pb->box, sizeof(pa->box));
}
static void *m_cont_path(ca_rect r, double rx, double ry, const void *t) {
    (void)t;
    mock_path *p = calloc(1, sizeof(*p));
    p->hdr.refs = 1; p->hdr.heap = 1;
    p->box = r; p->rx = rx; p->ry = ry; p->is_rounded = 1; p->is_continuous = 1; p->elements = 8;
    return p;
}
static void *m_round_path(ca_rect r, double rx, double ry, const void *t) {
    (void)t;
    mock_path *p = calloc(1, sizeof(*p));
    p->hdr.refs = 1; p->hdr.heap = 1;
    p->box = r; p->rx = rx; p->ry = ry; p->is_rounded = 1; p->is_continuous = 0; p->elements = 8;
    return p;
}
static void *m_superclass(void *cls) { (void)cls; return &cls_tags[C_BASE]; }
static void *m_inst_method(void *cls, void *s) { (void)cls; (void)s; return &cls_tags[C_BASE]; }
static const char *m_mtypes(void *m) { (void)m; return "v@:{CGRect={CGPoint=dd}{CGSize=dd}}"; }
static unsigned char m_add_method(void *cls, void *s, ca_damage_imp imp, const char *types) {
    (void)cls; (void)s; (void)imp; (void)types; return 1;
}
static void m_msg_super(void *sup, void *cmd, ca_rect r) { (void)sup; (void)cmd; (void)r; }

/* Typed getters for CA_LAYER_TYPED_GETTERS */
static ca_rect g_bounds(void *p, void *s) { (void)s; return ((mock_obj *)p)->bounds; }
static ca_rect g_frame(void *p, void *s) { (void)s; return ((mock_obj *)p)->frame; }
static void *g_subs(void *p, void *s) { (void)s; return ((mock_obj *)p)->subs; }
static double g_z(void *p, void *s) { (void)s; return ((mock_obj *)p)->z; }
static unsigned char g_hidden(void *p, void *s) { (void)s; return ((mock_obj *)p)->hidden; }
static float g_opacity(void *p, void *s) { (void)s; return ((mock_obj *)p)->opacity; }
static unsigned char g_clips(void *p, void *s) { (void)s; return ((mock_obj *)p)->clips; }
static unsigned char g_group(void *p, void *s) { (void)s; return ((mock_obj *)p)->group; }
static ca_transform g_xform(void *p, void *s) { (void)s; return ((mock_obj *)p)->xform; }
static ca_transform g_sub_xform(void *p, void *s) { (void)s; return ((mock_obj *)p)->sub_xform; }
static unsigned char g_flipped(void *p, void *s) { (void)s; return ((mock_obj *)p)->flipped; }
static double g_radius(void *p, void *s) { (void)s; return ((mock_obj *)p)->radius; }
static size_t g_corners(void *p, void *s) { (void)s; return ((mock_obj *)p)->masked_corners ? ((mock_obj *)p)->masked_corners : 15u; }
static void *g_curve(void *p, void *s) { (void)s; return ((mock_obj *)p)->corner_curve ? ((mock_obj *)p)->corner_curve : &s_circular; }
static unsigned char g_uses_radii(void *p, void *s) { (void)s; return ((mock_obj *)p)->uses_radii; }
static ca_corner_radii g_corner_radii(void *p, void *s) { (void)p; (void)s; return (ca_corner_radii){0}; }
static void *g_corner_contents(void *p, void *s) { (void)p; (void)s; return NULL; }
static void *g_mask(void *p, void *s) { (void)s; return ((mock_obj *)p)->mask; }
static double g_border(void *p, void *s) { (void)s; return ((mock_obj *)p)->border; }
static void *g_border_color(void *p, void *s) { (void)s; return ((mock_obj *)p)->border_color; }
static double g_border_offset(void *p, void *s) { (void)s; return ((mock_obj *)p)->border_offset; }
static unsigned g_edge_aa(void *p, void *s) { (void)s; return ((mock_obj *)p)->edge_aa ? ((mock_obj *)p)->edge_aa : 15u; }
static float g_shadow(void *p, void *s) { (void)s; return ((mock_obj *)p)->shadow; }
static void *g_bg(void *p, void *s) { (void)s; return ((mock_obj *)p)->bg; }
static void *g_contents(void *p, void *s) { (void)s; return ((mock_obj *)p)->contents; }
static void *g_shadow_color(void *p, void *s) { (void)s; return ((mock_obj *)p)->shadow_color; }
static double g_shadow_radius(void *p, void *s) { (void)s; return ((mock_obj *)p)->shadow_radius; }
static ca_size g_shadow_offset(void *p, void *s) { (void)s; return ((mock_obj *)p)->shadow_offset; }
static void *g_shadow_path(void *p, void *s) { (void)s; return ((mock_obj *)p)->shadow_path; }
static ca_rect g_rect(void *p, void *s) { (void)s; return ((mock_obj *)p)->crect; }
static ca_rect g_center(void *p, void *s) { (void)s; return ((mock_obj *)p)->ccenter; }
static void *g_gravity(void *p, void *s) { (void)s; return ((mock_obj *)p)->gravity_str ? ((mock_obj *)p)->gravity_str : &s_resize; }
static double g_scale(void *p, void *s) { (void)s; return ((mock_obj *)p)->scale > 0 ? ((mock_obj *)p)->scale : 1.0; }
static ca_affine g_cxform(void *p, void *s) { (void)s; return ((mock_obj *)p)->cxform; }
static void *g_swizzle(void *p, void *s) { (void)s; return ((mock_obj *)p)->swizzle; }
static void *g_scaling(void *p, void *s) { (void)s; return ((mock_obj *)p)->scaling_str ? ((mock_obj *)p)->scaling_str : &s_stretch; }
static unsigned char g_literal(void *p, void *s) { (void)s; return ((mock_obj *)p)->literal_center; }
static void g_display(void *p, void *s) { (void)p; (void)s; }
static void *g_anims(void *p, void *s) { (void)s; return ((mock_obj *)p)->anims; }
static void *g_pres(void *p, void *s) { (void)s; return ((mock_obj *)p)->presentation; }
static void *g_group_anims(void *p, void *s) { (void)s; return ((mock_obj *)p)->group_anims; }
static void *g_copy(void *p, void *s) { (void)s; return m_retain(p); }
static void *g_keypath(void *p, void *s) { (void)s; return ((mock_obj *)p)->key_path; }
static void *g_mult(void *p, void *s) { (void)s; return ((mock_obj *)p)->mult; }
static void *g_filters(void *p, void *s) { (void)s; return ((mock_obj *)p)->filters; }
static void *g_bg_filters(void *p, void *s) { (void)s; return ((mock_obj *)p)->bg_filters; }
static void *g_composite(void *p, void *s) { (void)s; return ((mock_obj *)p)->composite; }
static size_t g_count(void *p, void *s) { (void)s; return p ? ((mock_obj *)p)->count : 0; }
static const char *g_utf8(void *p, void *s) { (void)s; return p ? ((mock_obj *)p)->utf8 : NULL; }
static void *g_type(void *p, void *s) { (void)s; return ((mock_obj *)p)->filter_type; }
static void *g_name(void *p, void *s) { (void)p; (void)s; return NULL; }
static unsigned char g_enabled(void *p, void *s) { (void)s; return ((mock_obj *)p)->enabled; }
static double g_num(void *p, void *s) { (void)s; return ((mock_obj *)p)->num; }
static unsigned char g_needs_display(void *p, void *s) { (void)s; return ((mock_obj *)p)->needs_display; }
static void *g_portal_src(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_source; }
static unsigned char g_portal_pos(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_pos; }
static unsigned char g_portal_xform(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_xform; }
static unsigned char g_portal_op(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_opacity; }
static float g_portal_scale(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_scale > 0 ? ((mock_obj *)p)->portal_scale : 1.0f; }
static unsigned char g_portal_hides(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_hides; }
static unsigned char g_portal_bd(void *p, void *s) { (void)s; return ((mock_obj *)p)->portal_backdrop; }
static uint64_t g_portal_id(void *p, void *s) { (void)p; (void)s; return 0; }
static unsigned g_portal_ctx(void *p, void *s) { (void)p; (void)s; return 0; }
static const char *g_objc_type(void *p, void *s) { (void)s; return ((mock_obj *)p)->objc_type; }
static ca_color_matrix g_mat_val(void *p, void *s) { (void)s; return ((mock_obj *)p)->mat; }
static void *g_parent(void *p, void *s) { (void)s; return ((mock_obj *)p)->parent; }
static unsigned char g_cap_only(void *p, void *s) { (void)s; return ((mock_obj *)p)->capture_only; }
static double g_zoom(void *p, void *s) { (void)s; return ((mock_obj *)p)->zoom; }
static void *g_cls(void *p, void *s) { (void)s; return ((mock_obj *)p)->cls; }
static unsigned char g_special(void *p, void *s) { (void)p; (void)s; return 0; }
static void *g_delegate(void *p, void *s) { (void)s; return ((mock_obj *)p)->delegate; }
static void *g_text(void *p, void *s) { (void)s; return ((mock_obj *)p)->text_val; }
static void *g_path(void *p, void *s) { (void)s; return ((mock_obj *)p)->path; }
static void *g_fill_color(void *p, void *s) { (void)s; return ((mock_obj *)p)->fill_color; }
static void *g_stroke_color(void *p, void *s) { (void)s; return ((mock_obj *)p)->stroke_color; }
static void *g_fill_rule(void *p, void *s) { (void)s; return ((mock_obj *)p)->fill_rule ? ((mock_obj *)p)->fill_rule : &s_nonzero; }
static double g_line_width(void *p, void *s) { (void)s; return ((mock_obj *)p)->line_width; }
static double g_stroke_start(void *p, void *s) { (void)s; return ((mock_obj *)p)->stroke_start; }
static double g_stroke_end(void *p, void *s) { (void)s; return ((mock_obj *)p)->stroke_end; }
static double g_miter_limit(void *p, void *s) { (void)s; return ((mock_obj *)p)->miter_limit ? ((mock_obj *)p)->miter_limit : 10.0; }
static ca_point g_anchor(void *p, void *s) { (void)s; return ((mock_obj *)p)->anchor; }

/* Mock renderInContext: backgrounds of the layer and (when enabled) its
 * untransformed sublayers, placed by frame origin. */
static int g_mock_render_tree;
static void mock_render(cg_ctx *c, mock_obj *o, unsigned depth) {
    if (o->bg) {
        h_fill_color(c, o->bg->rgba[0], o->bg->rgba[1], o->bg->rgba[2], o->bg->rgba[3]);
        h_fill(c, o->bounds);
    }
    if (!g_mock_render_tree || !o->subs || depth > 8)
        return;
    for (size_t i = 0; i < o->subs->count; ++i) {
        mock_obj *ch = o->subs->items[i];
        h_save(c);
        h_translate(c, ch->frame.x - ch->bounds.x, ch->frame.y - ch->bounds.y);
        mock_render(c, ch, depth + 1);
        h_restore(c);
    }
}

static uintptr_t m_msg(void *obj, void *s, void *arg) {
    if (!obj) return 0;
    mock_obj *o = obj;
    if (s == sel.isKind) return o->cls == arg || (arg == &cls_tags[C_BASE] && (o->cls == &cls_tags[C_BASE] || o->cls == &cls_tags[C_WINDOW] || o->cls == &cls_tags[C_BACKDROP] || o->cls == &cls_tags[C_PORTAL] || o->cls == &cls_tags[C_SHAPE] || o->cls == &cls_tags[C_CG_DRAWING] || o->cls == &cls_tags[C_LABEL_LAYER]));
    if (s == sel.at) return (uintptr_t)o->items[(size_t)arg];
    if (s == sel.animForKey) return (uintptr_t)arg; /* keys array stores the animation objs directly */
    if (s == sel.value) {
        if (arg == ca.radius_key) return (uintptr_t)o->radius_val;
        if (arg == ca.amount_key) return (uintptr_t)o->amount_val;
        if (arg == ca.values_key) return (uintptr_t)o->values_val;
        if (arg == ca.matrix_key) return (uintptr_t)o->matrix_val;
        if (arg == ca.aware_key) return (uintptr_t)o->aware_val;
        if (arg == ca.color_key) return (uintptr_t)o->color_val;
        return 0;
    }
    if (s == sel.drawSelf) {
        if (o->draw_fn) o->draw_fn(o, arg);
        return 0;
    }
    if (s == sel.render) {
        /* Fallback raster_subtree renderInContext: — render this subtree using ref_walk */
        cg_ctx *c = arg;
        ref_space sp = {.x = 0, .y = 0, .sx = 1.0, .sy = 1.0, .clip = {0, 0, (double)c->w, (double)c->h}};
        (void)sp;
        if (!o->subs || g_mock_render_tree)
            mock_render(c, o, 0);
        return 0;
    }
    return 0;
}

static void *m_sel_reg(const char *name) {
#define MAP(n, fn) if (equal(name, n)) return (void *)(uintptr_t)(fn)
    MAP("bounds", g_bounds); MAP("frame", g_frame); MAP("sublayers", g_subs); MAP("zPosition", g_z);
    MAP("isHidden", g_hidden); MAP("opacity", g_opacity); MAP("masksToBounds", g_clips);
    MAP("allowsGroupOpacity", g_group); MAP("transform", g_xform); MAP("sublayerTransform", g_sub_xform);
    MAP("isGeometryFlipped", g_flipped); MAP("cornerRadius", g_radius); MAP("maskedCorners", g_corners);
    MAP("cornerCurve", g_curve); MAP("_usesCornerRadii", g_uses_radii); MAP("cornerRadii", g_corner_radii);
    MAP("cornerContents", g_corner_contents); MAP("mask", g_mask); MAP("borderWidth", g_border);
    MAP("borderColor", g_border_color); MAP("borderOffset", g_border_offset); MAP("edgeAntialiasingMask", g_edge_aa);
    MAP("shadowOpacity", g_shadow); MAP("backgroundColor", g_bg); MAP("contents", g_contents);
    MAP("shadowColor", g_shadow_color); MAP("shadowRadius", g_shadow_radius); MAP("shadowOffset", g_shadow_offset);
    MAP("shadowPath", g_shadow_path); MAP("contentsRect", g_rect); MAP("contentsCenter", g_center);
    MAP("contentsGravity", g_gravity); MAP("contentsScale", g_scale); MAP("contentsTransform", g_cxform);
    MAP("contentsSwizzle", g_swizzle); MAP("contentsScaling", g_scaling); MAP("literalContentsCenter", g_literal);
    MAP("displayIfNeeded", g_display); MAP("animationKeys", g_anims); MAP("presentationLayer", g_pres);
    MAP("animations", g_group_anims); MAP("copy", g_copy); MAP("keyPath", g_keypath);
    MAP("contentsMultiplyColor", g_mult); MAP("filters", g_filters); MAP("backgroundFilters", g_bg_filters);
    MAP("compositingFilter", g_composite); MAP("count", g_count); MAP("UTF8String", g_utf8);
    MAP("type", g_type); MAP("name", g_name); MAP("isEnabled", g_enabled); MAP("doubleValue", g_num);
    MAP("needsDisplay", g_needs_display); MAP("sourceLayer", g_portal_src); MAP("matchesPosition", g_portal_pos);
    MAP("matchesTransform", g_portal_xform); MAP("matchesOpacity", g_portal_op);
    MAP("sourceLayerOpacityScale", g_portal_scale); MAP("hidesSourceLayer", g_portal_hides);
    MAP("allowsBackdropGroups", g_portal_bd); MAP("sourceLayerRenderId", g_portal_id);
    MAP("sourceContextId", g_portal_ctx); MAP("objCType", g_objc_type); MAP("CAColorMatrixValue", g_mat_val);
    MAP("superlayer", g_parent); MAP("captureOnly", g_cap_only); MAP("zoom", g_zoom); MAP("class", g_cls);
    MAP("_hasRenderLayerSubclass", g_special); MAP("delegate", g_delegate); MAP("text", g_text);
    MAP("attributedText", g_text); MAP("path", g_path); MAP("fillColor", g_fill_color);
    MAP("strokeColor", g_stroke_color); MAP("fillRule", g_fill_rule); MAP("lineWidth", g_line_width);
    MAP("strokeStart", g_stroke_start); MAP("strokeEnd", g_stroke_end); MAP("miterLimit", g_miter_limit);
    MAP("anchorPoint", g_anchor);
#undef MAP
    return (void *)(uintptr_t)name;
}

static void *s_gravity_resize_ptr = &s_resize;
static void *s_curve_circ_ptr = &s_circular;
static void *s_curve_cont_ptr = &s_continuous;
static void *s_srgb_ptr = &s_srgb_name;

static void *m_resolve(const char *name) {
#define SYM(n, fn) if (equal(name, n)) return (void *)(uintptr_t)(fn)
    SYM("objc_msgSend", m_msg); SYM("objc_getClass", m_get_class); SYM("object_getClassName", m_class_name);
    SYM("CFGetTypeID", m_type_id); SYM("CFRetain", m_retain); SYM("CFRelease", m_release);
    SYM("CFStringCreateWithCString", m_string); SYM("CAAtomGetString", m_atom_string);
    SYM("CGImageGetTypeID", m_cg_tid); SYM("CABackingStoreGetTypeID", m_back_tid);
    SYM("IOSurfaceGetTypeID", m_surf_tid); SYM("CAIOSurfaceGetTypeID", m_casurf_tid);
    SYM("CGColorGetTypeID", m_color_tid); SYM("CABackingStoreCopyCGImage", m_back_img);
    SYM("CABackingStoreCopyTintColor", m_back_tint); SYM("CAIOSurfaceGetIOSurface", m_ca_surf);
    SYM("CGImageGetWidth", m_iw); SYM("CGImageGetHeight", m_ih); SYM("CGImageIsMask", m_is_mask);
    SYM("CGImageGetAlphaInfo", m_alpha_info); SYM("CGImageGetBitsPerComponent", m_bpc);
    SYM("CGImageGetBitsPerPixel", m_bpp); SYM("CGImageGetBitmapInfo", m_binfo);
    SYM("CGImageGetBytesPerRow", m_bpr); SYM("CGImageGetColorSpace", m_img_cs);
    SYM("CGColorSpaceGetName", m_cs_name); SYM("CGImageGetDataProvider", m_data_prov);
    SYM("CGDataProviderCopyData", m_prov_copy); SYM("CFDataGetBytePtr", m_data_ptr);
    SYM("CFDataGetLength", m_data_len); SYM("CGImageGetDecode", m_decode);
    SYM("CGImageIsSubimage", m_is_subimage);
    SYM("class_getSuperclass", m_superclass); SYM("class_getInstanceMethod", m_inst_method);
    SYM("method_getTypeEncoding", m_mtypes); SYM("class_addMethod", m_add_method);
    SYM("objc_msgSendSuper", m_msg_super);
    SYM("CGColorSpaceCreateDeviceRGB", m_rgb_create); SYM("CGColorGetColorSpace", m_color_space);
    SYM("CGColorCreateCopyByMatchingToColorSpace", m_match_color);
    SYM("CGColorGetNumberOfComponents", m_components); SYM("CGColorGetComponents", m_values);
    SYM("CGBitmapContextCreate", h_bitmap); SYM("CGContextRelease", h_ctx_release);
    SYM("CGContextDrawImage", h_draw_image); SYM("CGContextClearRect", h_clear);
    SYM("CGContextClipToMask", h_clip_mask); SYM("CGContextSetRGBFillColor", h_fill_color);
    SYM("CGContextFillRect", h_fill); SYM("CGContextSaveGState", h_save);
    SYM("CGContextRestoreGState", h_restore); SYM("CGContextClip", h_clip);
    SYM("CGContextClipToRect", h_clip_rect); SYM("CGContextSetAlpha", h_set_alpha);
    SYM("CGContextConcatCTM", h_concat);
    SYM("IOSurfaceLock", m_lock); SYM("IOSurfaceUnlock", m_unlock);
    SYM("IOSurfaceGetPixelFormat", m_fmt); SYM("IOSurfaceGetCompressionTypeOfPlane", m_comp);
    SYM("IOSurfaceGetPlaneCount", m_planes); SYM("IOSurfaceGetWidthOfPlane", m_sw);
    SYM("IOSurfaceGetHeightOfPlane", m_sh); SYM("IOSurfaceGetBytesPerRowOfPlane", m_stride);
    SYM("IOSurfaceGetBytesPerElementOfPlane", m_bpe); SYM("IOSurfaceGetOffsetOfPlane", m_off);
    SYM("IOSurfaceGetAllocSize", m_alloc); SYM("IOSurfaceGetBaseAddressOfPlane", m_plane);
    SYM("CGPathIsEmpty", m_path_empty); SYM("CGPathIsRect", m_path_rect);
    SYM("CGPathGetPathBoundingBox", m_path_bounds); SYM("CGPathGetNumberOfElements", m_path_elems);
    SYM("CGPathCreateCopy", m_copy_path); SYM("CGPathEqualToPath", m_paths_eq);
    SYM("CGPathCreateWithContinuousRoundedRect", m_cont_path);
    SYM("CGPathCreateWithRoundedRect", m_round_path);
    SYM("CGContextSetRGBStrokeColor", h_stroke_color); SYM("CGContextSetLineWidth", h_line_width);
    SYM("CGContextTranslateCTM", h_translate); SYM("CGContextScaleCTM", h_scale);
    SYM("CGContextAddPath", h_add_path); SYM("CGContextDrawPath", h_draw_path);
    SYM("sel_registerName", m_sel_reg);
#undef SYM
    if (equal(name, "kCAGravityResize")) return &s_gravity_resize_ptr;
    if (equal(name, "kCACornerCurveCircular")) return &s_curve_circ_ptr;
    if (equal(name, "kCACornerCurveContinuous")) return &s_curve_cont_ptr;
    if (equal(name, "kCGColorSpaceSRGB")) return &s_srgb_ptr;
    return NULL;
}

/* -------------------------------------------------------------------------
 * 6. Helpers: layer builders, pixel comparison, PPM dump
 * ------------------------------------------------------------------------- */
static void init_layer(mock_obj *l, double x, double y, double w, double h) {
    memset(l, 0, sizeof(*l));
    l->cls = &cls_tags[C_BASE];
    l->cname = "CALayer";
    l->frame = (ca_rect){x, y, w, h};
    l->bounds = (ca_rect){0, 0, w, h};
    l->anchor = (ca_point){0.5, 0.5};
    l->xform = ID_XFORM;
    l->sub_xform = ID_XFORM;
    l->cxform = ID_AFFINE;
    l->crect = (ca_rect){0, 0, 1, 1};
    l->ccenter = (ca_rect){0, 0, 1, 1};
    l->opacity = 1.0f;
    l->scale = 1.0;
    l->enabled = 1;
}

static void init_color(mock_obj *c, double r, double g, double b, double a) {
    memset(c, 0, sizeof(*c));
    c->cls = &cls_tags[C_COLOR];
    c->cname = "CGColor";
    c->tid = TID_COLOR;
    c->rgba[0] = r; c->rgba[1] = g; c->rgba[2] = b; c->rgba[3] = a;
}

static void init_array(mock_obj *a) {
    memset(a, 0, sizeof(*a));
    a->cls = &cls_tags[C_ARRAY];
    a->cname = "NSArray";
}

static void add_child(mock_obj *parent, mock_obj *arr, mock_obj *child) {
    parent->subs = arr;
    arr->items[arr->count++] = child;
    child->parent = parent;
}

typedef struct {
    int max_diff;
    unsigned bad_pixels; /* pixels with channel diff > tol */
    double mean_abs;
} diff_stats;

static diff_stats compare_buffers(const uint8_t *a, const uint8_t *b, uint32_t W, uint32_t H, int tol) {
    diff_stats st = {0};
    double sum = 0.0;
    size_t np = (size_t)W * H;
    for (size_t i = 0; i < np; ++i) {
        int pm = 0;
        for (int c = 0; c < 4; ++c) {
            int d = abs((int)a[i*4+c] - (int)b[i*4+c]);
            if (d > pm) pm = d;
            sum += d;
        }
        if (pm > st.max_diff) st.max_diff = pm;
        if (pm > tol) ++st.bad_pixels;
    }
    st.mean_abs = sum / (double)(np * 4);
    return st;
}

static int run_dut(mock_obj *root, uint32_t W, uint32_t H, double scale, uint8_t *dut_bgra, int fresh_session) {
    g_vp_w = W; g_vp_h = H;
    if (fresh_session) {
        ca_layer_capture_shutdown();
        gpu_store_reset();
    }
    g_have_submitted_scene = 0;
    void *roots[1] = {root};
    int rc = ca_layer_capture(m_resolve, roots, 1, W, H, scale);
    int ok = (rc >= 0 && g_have_submitted_scene);
    if (ok)
        render_gpu_scene(&g_last_scene_hdr, g_last_scene_draws, dut_bgra);
    if (fresh_session) {
        ca_layer_capture_shutdown();
        gpu_store_reset();
    }
    return ok;
}

/* -------------------------------------------------------------------------
 * 7. PART A: Concrete Targeted Proofs of Silent CoreAnimation Bugs
 * ------------------------------------------------------------------------- */
static unsigned g_bugs_proved = 0, g_bugs_open = 0;

/* Bugs B1..B13 that are fixed: their proof turns into a regression test that
 * requires DUT == reference (or an explicit decline). Open bugs still assert
 * that the known divergence is present, so an accidental fix is noticed. */
static int bug_fixed(unsigned n) {
    static const unsigned char fixed[14] = {[1] = 1, [2] = 1, [3] = 1, [4] = 1, [5] = 1, [6] = 1, [7] = 1, [8] = 1, [9] = 1, [10] = 1, [11] = 1, [12] = 1, [13] = 1};
    return n < 14 && fixed[n];
}

static void report_proof(const char *id, const char *title, int accepted, diff_stats st, const char *detail) {
    unsigned n = (unsigned)atoi(id + 1);
    if (bug_fixed(n)) {
        printf("[FIXED %s] %-42s | accepted=%d | bad_px=%5u | max_diff=%3d | mean=%.2f\n",
               id, title, accepted, st.bad_pixels, st.max_diff, st.mean_abs);
        assert(!accepted || st.bad_pixels == 0);
        return;
    }
    ++g_bugs_open;
    printf("[PROOF %s] %-42s | accepted=%d | bad_px=%5u | max_diff=%3d | mean=%.2f | %s\n",
           id, title, accepted, st.bad_pixels, st.max_diff, st.mean_abs, detail);
    if (accepted && st.max_diff > 10 && st.bad_pixels > 0)
        ++g_bugs_proved;
}

/* BUG 1: place_image() inverts top/bottom for all 6 vertical contentsGravity modes. */
static void prove_bug1_gravity_vertical_inversion(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, img_layer, subs, img, data, bg;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 0.1, 0.1, 0.1, 1.0); root.bg = &bg;
    init_layer(&img_layer, 0, 0, 64, 64);
    img_layer.gravity_str = &s_bottom_left; /* UIViewContentModeTopLeft -> kCAGravityBottomLeft -> visual TOP-LEFT! */
    init_array(&subs); add_child(&root, &subs, &img_layer);

    /* 16x16 bright green icon */
    uint8_t px[16 * 16 * 4];
    for (int i = 0; i < 256; ++i) { px[i*4+0] = 0; px[i*4+1] = 255; px[i*4+2] = 0; px[i*4+3] = 255; }
    memset(&data, 0, sizeof(data)); data.bytes = px; data.byte_len = sizeof(px);
    memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
    img.iw = img.backing_w = 16; img.ih = img.backing_h = 16; img.bpr = 64;
    img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = px; img.data = &data;
    img_layer.contents = &img;

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Verify top-left pixel (4,4) is green in ref, dark in dut; bottom-left (4,60) is green in dut! */
    assert(acc == 1 && ref[(4*W+4)*4+1] == 255);
    if (!bug_fixed(1))
        assert(dut[(4*W+4)*4+1] < 40 && dut[(60*W+4)*4+1] == 255);
    report_proof("B1", "contentsGravity bottomLeft/topLeft Y-flip", acc, st,
                 "ref=(0,0) top-left, dut=(0,48) bottom-left!");
}

/* BUG 2: destOut cutout child silently hidden when parent has CABackdropLayer sibling
 * (UIContextMenu _UICutoutShadowView huge black blob!). */
static void prove_bug2_destout_cutout_black_blob(void) {
    const uint32_t W = 80, H = 80;
    mock_obj root, platter, shadow_rect, cutout, backdrop, blur_flt, blur_rad, f_arr;
    mock_obj r_subs, p_subs, c_white, c_black, c_opaque;
    init_layer(&root, 0, 0, 80, 80); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_white, 1.0, 1.0, 1.0, 1.0); root.bg = &c_white;

    init_layer(&platter, 10, 10, 60, 60);
    init_array(&r_subs); add_child(&root, &r_subs, &platter);

    /* 1. Shadow dark box covering platter */
    init_layer(&shadow_rect, 0, 0, 60, 60);
    init_color(&c_black, 0.0, 0.0, 0.0, 0.85); shadow_rect.bg = &c_black;
    /* 2. destOut cutout punching hole in the center [8..52, 8..52] */
    init_layer(&cutout, 8, 8, 44, 44);
    init_color(&c_opaque, 0.0, 0.0, 0.0, 1.0); cutout.bg = &c_opaque;
    cutout.composite = &s_dest_out;
    /* 3. CABackdropLayer sibling inside platter prevents local_raster_tree(platter)! */
    init_layer(&backdrop, 8, 8, 44, 44); backdrop.cls = &cls_tags[C_BACKDROP]; backdrop.cname = "CABackdropLayer";
    memset(&blur_rad, 0, sizeof(blur_rad)); blur_rad.cls = &cls_tags[C_NUMBER]; blur_rad.num = 2.0;
    memset(&blur_flt, 0, sizeof(blur_flt)); blur_flt.cls = &cls_tags[C_FILTER]; blur_flt.enabled = 1;
    blur_flt.filter_type = &s_blur; blur_flt.radius_val = &blur_rad;
    init_array(&f_arr); f_arr.items[0] = &blur_flt; f_arr.count = 1;
    backdrop.filters = &f_arr;

    init_array(&p_subs);
    add_child(&platter, &p_subs, &shadow_rect);
    add_child(&platter, &p_subs, &cutout);
    add_child(&platter, &p_subs, &backdrop);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Center pixel (40,40): ref punched out shadow (transparent->white or clear), dut has solid black blob! */
    assert(acc == 1);
    if (!bug_fixed(2))
        assert(dut[(40*W+40)*4+0] < 60 && st.max_diff > 150);
    report_proof("B2", "destOut cutout hidden -> huge black blob", acc, st,
                 "platter center black in DUT (cutout dropped)");
}

/* BUG 3: 9-slice 1-texel center bleeds cap border texels across 100% of stretched interior. */
static void prove_bug3_nineslice_cap_bleed(void) {
    const uint32_t W = 128, H = 64;
    mock_obj root, l, subs, img, data, bg;
    init_layer(&root, 0, 0, 128, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 1.0, 1.0, 1.0, 1.0); root.bg = &bg;
    init_layer(&l, 0, 0, 128, 64);
    /* 11x11 image: outer 5px caps are pure RED, center 1px (x=5,y=5) is pure WHITE!
     * contentsCenter = (0.5, 0.5, 0, 0) with literalContentsCenter=0 -> expanded to 1-texel [5/11, 6/11]. */
    l.ccenter = (ca_rect){0.5, 0.5, 0.0, 0.0};
    init_array(&subs); add_child(&root, &subs, &l);

    uint8_t px[11 * 11 * 4];
    for (int y = 0; y < 11; ++y) {
        for (int x = 0; x < 11; ++x) {
            uint8_t *p = px + (y * 11 + x) * 4;
            int center = (x == 5 && y == 5);
            p[0] = center ? 255 : 0;   /* B */
            p[1] = center ? 255 : 0;   /* G */
            p[2] = 255;                /* R */
            p[3] = 255;                /* A */
        }
    }
    memset(&data, 0, sizeof(data)); data.bytes = px; data.byte_len = sizeof(px);
    memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
    img.iw = img.backing_w = 11; img.ih = img.backing_h = 11; img.bpr = 44;
    img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = px; img.data = &data;
    l.contents = &img;

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Pixel (8, 32) is inside the stretched center: ref is pure white (255,255,255),
     * DUT samples u=5.02/11 -> blends 48% RED cap texel 4 into white interior! */
    assert(acc == 1 && ref[(32*W+8)*4+0] == 255);
    if (!bug_fixed(3))
        assert(dut[(32*W+8)*4+0] < 160);
    report_proof("B3", "9-slice 1-texel center bleeds cap border", acc, st,
                 "center interior smeared pink across 118px!");
}

/* BUG 4: 9-slice f32 width rounding across .5 pixel center causes 1-px gap / dark seam line! */
static void prove_bug4_nineslice_1px_seam(void) {
    /* Exact float32 ULP pair proved on real Vulkan metal-helper-host:
     * p0 = 1.56f, p1 = nextafterf(10.5f, 100.f) = 10.500001f:
     * f32(p1 - p0) = 8.9400005f, f32(p0 + w0) = 10.5f -> ceil(10.5 - 0.5) = 10!
     * Meanwhile slice 1 starts at p1 = 10.500001f -> ceil(10.500001 - 0.5) = 11!
     * PIXEL COLUMN x=10 IS SKIPPED ACROSS THE ENTIRE HEIGHT -> 1-PX GAP LINE! */
    float p0 = 1.56f;
    float p1 = nextafterf(10.5f, 100.0f);
    float w0 = p1 - p0;
    float r0 = p0 + w0;
    int sc0_r = (int)ceilf(r0 - 0.5f);
    int sc1_l = (int)ceilf(p1 - 0.5f);
    assert(sc0_r == 10 && sc1_l == 11);

    /* Now drive it through REAL ca_scene_build + render_gpu_scene! */
    const uint32_t W = 128, H = 64;
    mock_obj root, l, subs, img, data, bg;
    init_layer(&root, 0, 0, 128, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 0.0, 0.0, 0.0, 1.0); root.bg = &bg;
    init_layer(&l, (double)p0, 0, 118.0, 64.0);
    /* Pick c0 so p0 + 100 * c0 == p1 (exact nextafterf(10.5f, 100.0f)) */
    double c0 = ((double)p1 - (double)p0) / 100.0;
    l.ccenter = (ca_rect){c0, 0.0, 0.1, 1.0};
    init_array(&subs); add_child(&root, &subs, &l);

    uint8_t px[100 * 8 * 4];
    memset(px, 255, sizeof(px)); /* solid opaque white 9-slice image */
    memset(&data, 0, sizeof(data)); data.bytes = px; data.byte_len = sizeof(px);
    memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
    img.iw = img.backing_w = 100; img.ih = img.backing_h = 8; img.bpr = 400;
    img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = px; img.data = &data;
    l.contents = &img;

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Entire column x=10 is BLACK (0) in DUT instead of WHITE (255)! */
    assert(acc == 1 && ref[(32*W+10)*4+0] == 255);
    if (!bug_fixed(4))
        assert(dut[(32*W+10)*4+0] == 0);
    report_proof("B4", "9-slice f32 ULP rounding -> 1-px gap seam", acc, st,
                 "full-height black 1px crack at x=10 (64px)!");
}

/* BUG 5: ca_layer_scene.c:571 clips contents to dst even when masksToBounds == NO! */
static void prove_bug5_unclipped_contents_cropped(void) {
    const uint32_t W = 96, H = 96;
    mock_obj root, l, subs, img, data, bg;
    init_layer(&root, 0, 0, 96, 96); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 0.0, 0.0, 0.0, 1.0); root.bg = &bg;
    /* Layer bounds 32x32 centered at (32,32), clips=0, 64x64 blue image with gravity=center! */
    init_layer(&l, 32, 32, 32, 32);
    l.clips = 0;
    l.gravity_str = &s_center;
    init_array(&subs); add_child(&root, &subs, &l);

    uint8_t px[64 * 64 * 4];
    for (int i = 0; i < 64 * 64; ++i) { px[i*4+0] = 255; px[i*4+1] = 80; px[i*4+2] = 0; px[i*4+3] = 255; }
    memset(&data, 0, sizeof(data)); data.bytes = px; data.byte_len = sizeof(px);
    memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
    img.iw = img.backing_w = 64; img.ih = img.backing_h = 64; img.bpr = 256;
    img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = px; img.data = &data;
    l.contents = &img;

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Pixel (20, 48) is outside 32x32 bounds [32..64] but inside 64x64 image [16..80]! */
    assert(acc == 1 && ref[(48*W+20)*4+0] == 255);
    if (!bug_fixed(5))
        assert(dut[(48*W+20)*4+0] == 0);
    report_proof("B5", "masksToBounds=NO silently clips contents", acc, st,
                 "3072 overflow px cropped (breaks aspectFill)");
}

/* BUG 6: image_pixels() fast-copy corrupts CGImageCreateWithImageInRect sub-images! */
static void prove_bug6_subimage_fastcopy_corruption(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, l, subs, img, data, bg;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 0.0, 0.0, 0.0, 1.0); root.bg = &bg;
    init_layer(&l, 0, 0, 64, 64);
    init_array(&subs); add_child(&root, &subs, &l);

    /* Parent 64x40 atlas: top 8 rows are RED, bottom 32 rows are CYAN.
     * Sub-image crops rect (0, 8, 64, 32): bpr=256 == row, parent_len=10240 <= 32*256+4096=12288!
     * Passes image_pixels() fast-copy guard and copies rows 0..31 (RED top!) instead of 8..39 (CYAN)! */
    uint8_t atlas[64 * 40 * 4];
    for (int y = 0; y < 40; ++y) {
        for (int x = 0; x < 64; ++x) {
            uint8_t *p = atlas + (y * 64 + x) * 4;
            if (y < 8) { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; } /* RED */
            else       { p[0] = 255; p[1] = 255; p[2] = 0; p[3] = 255; } /* CYAN */
        }
    }
    memset(&data, 0, sizeof(data)); data.bytes = atlas; data.byte_len = sizeof(atlas);
    memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
    img.iw = 64; img.ih = 32; img.backing_w = 64; img.backing_h = 40;
    img.crop_x = 0; img.crop_y = 8; img.bpr = 64 * 4;
    img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = atlas; img.data = &data;
    l.contents = &img;

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Top row of output must be CYAN (R=0,B=255), but DUT copied RED (R=255,B=0)! */
    assert(acc == 1 && ref[0] == 255 && ref[2] == 0);
    if (!bug_fixed(6))
        assert(dut[0] == 0 && dut[2] == 255);
    report_proof("B6", "image_pixels() corrupts cropped sub-image", acc, st,
                 "top strip copied row 0 RED instead of row 8 CYAN");
}

/* BUG 7: CAPortalLayer hidesSourceLayer=YES fails when source precedes portal in tree order! */
static void prove_bug7_portal_hides_source_too_late(void) {
    const uint32_t W = 80, H = 64;
    mock_obj root, src, portal, subs, c_bg, c_red;
    init_layer(&root, 0, 0, 80, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_bg, 0.0, 0.0, 0.0, 1.0); root.bg = &c_bg;

    /* Source layer at x=0..30 (earlier in tree), Portal at x=40..70 (later in tree) with hidesSourceLayer=YES! */
    init_layer(&src, 0, 16, 30, 30);
    init_color(&c_red, 1.0, 0.0, 0.0, 1.0); src.bg = &c_red;

    init_layer(&portal, 40, 16, 30, 30);
    portal.cls = &cls_tags[C_PORTAL]; portal.cname = "CAPortalLayer";
    portal.portal_source = &src;
    portal.portal_hides = 1;

    init_array(&subs);
    add_child(&root, &subs, &src);
    add_child(&root, &subs, &portal);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Original source rect (15, 30) must be hidden (BLACK), but DUT drew it RED (duplicate ghost)! */
    assert(acc == 1 && ref[(30*W+15)*4+2] == 0);
    if (!bug_fixed(7))
        assert(dut[(30*W+15)*4+2] == 255);
    report_proof("B7", "CAPortalLayer hidesSourceLayer draws 2x", acc, st,
                 "source painted before portal -> ghost duplicate!");
}

/* BUG 8: z_position() ignores presentationLayer during animated zPosition! */
static void prove_bug8_animated_zposition_ignored(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, a, b, a_pres, anim, anim_arr, subs, c_red, c_blue;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_layer(&a, 8, 8, 48, 48); init_color(&c_red, 1.0, 0.0, 0.0, 1.0); a.bg = &c_red; a.z = 0.0;
    init_layer(&b, 8, 8, 48, 48); init_color(&c_blue, 0.0, 0.0, 1.0, 1.0); b.bg = &c_blue; b.z = 5.0;

    /* Layer A is animating zPosition to 10.0 (> B's 5.0) on its presentationLayer! */
    a_pres = a; a_pres.z = 10.0;
    a.presentation = &a_pres;
    memset(&anim, 0, sizeof(anim)); anim.cls = &cls_tags[C_PROP_ANIM]; anim.cname = "CABasicAnimation";
    anim.key_path = &s_key_zpos;
    init_array(&anim_arr); anim_arr.items[0] = &anim; anim_arr.count = 1;
    a.anims = &anim_arr;

    init_array(&subs); add_child(&root, &subs, &a); add_child(&root, &subs, &b);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Center pixel (32,32): ref is RED (z=10 > z=5), DUT is BLUE (read model z=0 < 5)! */
    assert(acc == 1 && ref[(32*W+32)*4+2] == 255);
    if (!bug_fixed(8))
        assert(dut[(32*W+32)*4+0] == 255);
    report_proof("B8", "animated zPosition sorted by model layer", acc, st,
                 "RED (pres z=10) buried behind BLUE (z=5)!");
}

/* BUG 9: down_material.comp luminanceCurveMap runs on premul RGB -> glows on transparent pixels! */
static void prove_bug9_luminance_curve_transparent_glow(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, bd, flt, amt, vals, v0, v1, v2, v3, f_arr, subs;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    /* Transparent canvas (0,0,0,0) behind a luminanceCurveMap backdrop with Yattee curve [0.8,0.9,1.1,0.825]! */
    init_layer(&bd, 8, 8, 48, 48); bd.cls = &cls_tags[C_BACKDROP]; bd.cname = "CABackdropLayer";
    memset(&amt, 0, sizeof(amt)); amt.cls = &cls_tags[C_NUMBER]; amt.num = 0.75;
    memset(&v0, 0, sizeof(v0)); v0.cls = &cls_tags[C_NUMBER]; v0.num = 0.80;
    memset(&v1, 0, sizeof(v1)); v1.cls = &cls_tags[C_NUMBER]; v1.num = 0.90;
    memset(&v2, 0, sizeof(v2)); v2.cls = &cls_tags[C_NUMBER]; v2.num = 1.10;
    memset(&v3, 0, sizeof(v3)); v3.cls = &cls_tags[C_NUMBER]; v3.num = 0.825;
    init_array(&vals); vals.items[0]=&v0; vals.items[1]=&v1; vals.items[2]=&v2; vals.items[3]=&v3; vals.count=4;
    memset(&flt, 0, sizeof(flt)); flt.cls = &cls_tags[C_FILTER]; flt.enabled = 1;
    flt.filter_type = &s_luma; flt.amount_val = &amt; flt.values_val = &vals;
    init_array(&f_arr); f_arr.items[0] = &flt; f_arr.count = 1;
    bd.filters = &f_arr;

    init_array(&subs); add_child(&root, &subs, &bd);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Center pixel (32,32): ref=(0,0,0,0), DUT=(153,153,153,0) -> RGB=153 with A=0 (illegal premul glow)! */
    assert(acc == 1 && ref[(32*W+32)*4+2] == 0);
    if (!bug_fixed(9))
        assert(dut[(32*W+32)*4+2] >= 140 && dut[(32*W+32)*4+3] == 0);
    report_proof("B9", "luminanceCurveMap glows on alpha=0 px", acc, st,
                 "DUT outputs RGB=153, A=0 (unpremul bug)!");
}

/* BUG 10: Backdrop gaussianBlur + colorMatrix applies opacity TWICE when opacity < 1! */
static void prove_bug10_backdrop_matrix_double_opacity(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, bd, f_blur, f_mat, r_val, m_val, f_arr, subs, bg;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 0.2, 0.2, 0.2, 1.0); root.bg = &bg;

    init_layer(&bd, 8, 8, 48, 48); bd.cls = &cls_tags[C_BACKDROP]; bd.cname = "CABackdropLayer";
    bd.opacity = 0.5f;
    memset(&r_val, 0, sizeof(r_val)); r_val.cls = &cls_tags[C_NUMBER]; r_val.num = 2.0;
    memset(&f_blur, 0, sizeof(f_blur)); f_blur.cls = &cls_tags[C_FILTER]; f_blur.enabled = 1;
    f_blur.filter_type = &s_blur; f_blur.radius_val = &r_val;
    /* Color matrix shifting RGB by +0.6 (typical light material brightening!) */
    memset(&m_val, 0, sizeof(m_val)); m_val.cls = &cls_tags[C_VALUE];
    m_val.objc_type = "{CAColorMatrix=ffffffffffffffffffff}";
    m_val.mat = (ca_color_matrix){.coeff = {
        1, 0, 0, 0, 0.6f,
        0, 1, 0, 0, 0.6f,
        0, 0, 1, 0, 0.6f,
        0, 0, 0, 1, 0.0f
    }};
    memset(&f_mat, 0, sizeof(f_mat)); f_mat.cls = &cls_tags[C_FILTER]; f_mat.enabled = 1;
    f_mat.filter_type = &s_cmat; f_mat.matrix_val = &m_val;
    init_array(&f_arr); f_arr.items[0] = &f_blur; f_arr.items[1] = &f_mat; f_arr.count = 2;
    bd.filters = &f_arr;

    /* Put a contrasting stripe behind bd so blur(B) != B */
    mock_obj stripe; init_layer(&stripe, 8, 8, 24, 48);
    mock_obj c_hi; init_color(&c_hi, 1.0, 0.0, 0.0, 1.0); stripe.bg = &c_hi;
    init_array(&subs); add_child(&root, &subs, &stripe); add_child(&root, &subs, &bd);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    ca_layer_capture_shutdown(); gpu_store_reset();
    int acc = run_dut(&root, W, H, 1.0, dut, 0);
    ca_layer_capture_shutdown(); gpu_store_reset();
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Near stripe edge (31,32), blur(B) != B -> double-opacity blend mixes 0.5*M(0.5*blur+0.5*B)+0.5*(0.5*blur+0.5*B)! */
    assert(acc == 1);
    if (!bug_fixed(10))
        assert(st.max_diff >= 20);
    report_proof("B10", "backdrop+colorMatrix double-opacity", acc, st,
                 "2 separate draws apply opacity twice at edge");
}

/* BUG 11: Continuous clip downgraded to circular (>4 squircles or large card) while border stays continuous! */
static void prove_bug11_continuous_clip_border_mismatch(void) {
    /* Trigger the >262144 px (or path_clips >= 4) downgrade with a bordered squircle card! */
    const uint32_t W = 128, H = 128;
    mock_obj root, cards[5], subs, c_bg, c_fill, c_border;
    init_layer(&root, 0, 0, 128, 128); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_bg, 0.0, 0.0, 0.0, 1.0); root.bg = &c_bg;
    init_color(&c_fill, 0.0, 1.0, 0.0, 1.0);
    init_color(&c_border, 1.0, 1.0, 1.0, 1.0);
    init_array(&subs);

    /* First 4 tiny squircle clip containers consume s->path_clips == 4.
     * 5th large squircle card (0, 20, 100, 100, radius=32, clips=1, borderWidth=4)
     * gets its CLIP silently downgraded to circular while its BORDER stays continuous! */
    mock_obj tiny_kid[4], tiny_subs[4];
    for (int i = 0; i < 4; ++i) {
        init_layer(&cards[i], i * 16, 0, 14, 14);
        cards[i].clips = 1; cards[i].radius = 4; cards[i].corner_curve = &s_continuous;
        init_layer(&tiny_kid[i], 0, 0, 14, 14); tiny_kid[i].bg = &c_fill;
        init_array(&tiny_subs[i]); add_child(&cards[i], &tiny_subs[i], &tiny_kid[i]);
        add_child(&root, &subs, &cards[i]);
    }
    init_layer(&cards[4], 14, 20, 100, 100);
    cards[4].clips = 1; cards[4].radius = 32; cards[4].corner_curve = &s_continuous;
    cards[4].bg = &c_fill; cards[4].border = 3.0; cards[4].border_color = &c_border;
    mock_obj big_kid, big_subs;
    init_layer(&big_kid, 0, 0, 100, 100); big_kid.bg = &c_fill;
    init_array(&big_subs); add_child(&cards[4], &big_subs, &big_kid);
    add_child(&root, &subs, &cards[4]);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    /* Fixed: exact squircle clip + squircle border. What remains is edge AA
     * between the mock CG continuous path and the reference SDF (<= 35). */
    diff_stats st = compare_buffers(ref, dut, W, H, bug_fixed(11) ? 40 : 10);
    /* In DUT, card[4] was downgraded to circular corner=32 while border stayed continuous squircle! */
    assert(acc == 1);
    if (!bug_fixed(11))
        assert(st.max_diff >= 80 && st.bad_pixels >= 100);
    report_proof("B11", "squircle clip downgraded vs cont border", acc, st,
                 "5th squircle gets circular fill + squircle stroke");
}

/* BUG 12: drawing_mask() cache collision (missing b->layer == layer check at line 3679)! */
static void draw_solid_layer(mock_obj *layer, void *ctx) {
    h_fill_color(ctx, layer->draw_rgba[0], layer->draw_rgba[1], layer->draw_rgba[2], layer->draw_rgba[3]);
    h_fill(ctx, layer->bounds);
}

static void prove_bug12_drawing_mask_cache_collision(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, subs, bg, shared_mask, data;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&bg, 0.0, 0.0, 0.0, 1.0); root.bg = &bg;

    /* Shared immutable 16x16 CGImage mask (e.g. an SF Symbol shared across SwiftUI views!) */
    uint8_t mpx[16 * 16 * 4];
    memset(mpx, 255, sizeof(mpx));
    memset(&data, 0, sizeof(data)); data.bytes = mpx; data.byte_len = sizeof(mpx);
    memset(&shared_mask, 0, sizeof(shared_mask));
    shared_mask.cls = &cls_tags[C_IMAGE]; shared_mask.tid = TID_IMAGE;
    shared_mask.iw = shared_mask.backing_w = 16; shared_mask.ih = shared_mask.backing_h = 16;
    shared_mask.bpr = 64; shared_mask.is_mask = 1; shared_mask.bytes = mpx; shared_mask.data = &data;

    /* Frame 1: Fill all 96 MASK_BITMAPS slots with RED CGDrawingLayers sharing shared_mask. */
    static mock_obj fillers[96];
    static mock_obj filler_subs;
    /* Use 2 frames of 48 layers each so all 96 slots become occupied and unseen on frame 3! */
    ca_layer_capture_shutdown();
    gpu_store_reset();
    for (int batch = 0; batch < 2; ++batch) {
        init_array(&filler_subs);
        root.subs = &filler_subs;
        for (int i = 0; i < 48; ++i) {
            mock_obj *fl = &fillers[batch * 48 + i];
            init_layer(fl, 0, 0, 16, 16);
            fl->cls = &cls_tags[C_CG_DRAWING]; fl->cname = cg_drawing_layer;
            fl->contents = &shared_mask; fl->draw_fn = draw_solid_layer;
            fl->draw_rgba[0] = 1.0f; fl->draw_rgba[1] = 0.0f; fl->draw_rgba[2] = 0.0f; fl->draw_rgba[3] = 1.0f;
            add_child(&root, &filler_subs, fl);
        }
        uint8_t dummy[W * H * 4];
        assert(run_dut(&root, W, H, 1.0, dummy, 0) == 1);
    }

    /* Frame 3: Brand new GREEN CGDrawingLayer sharing the same mask!
     * All 96 MASK_BITMAPS slots are full with RED layers -> bitmap_slot() returns a victim slot
     * whose b->mask == shared_mask & b->generation == 0 -> line 3679 omits b->layer == layer
     * and returns the RED texture for our GREEN layer! */
    mock_obj green;
    init_layer(&green, 0, 0, 16, 16);
    green.cls = &cls_tags[C_CG_DRAWING]; green.cname = cg_drawing_layer;
    green.contents = &shared_mask; green.draw_fn = draw_solid_layer;
    green.draw_rgba[0] = 0.0f; green.draw_rgba[1] = 1.0f; green.draw_rgba[2] = 0.0f; green.draw_rgba[3] = 1.0f;
    init_array(&subs); add_child(&root, &subs, &green);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 0);
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    /* Pixel (8,8): ref is GREEN (G=255,R=0), DUT returned stale RED (R=255,G=0)! */
    assert(acc == 1 && ref[(8*W+8)*4+1] == 255);
    if (!bug_fixed(12))
        assert(dut[(8*W+8)*4+2] == 255 && dut[(8*W+8)*4+1] == 0);
    report_proof("B12", "drawing_mask() stale cross-layer hit", acc, st,
                 "GREEN layer drew evicted RED layer's texture!");
    ca_layer_capture_shutdown();
    gpu_store_reset();
}

/* BUG 13: Nested group_opacity inside non-group translucent parent breaks opacity isolation! */
static void prove_bug13_nested_group_opacity_bleed(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, p, c, a, b, r_subs, p_subs, c_subs, c_bg, c_red, c_blue;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_bg, 0.0, 0.0, 0.0, 1.0); root.bg = &c_bg;

    /* Parent P: opacity=0.5, allowsGroupOpacity=NO -> passes space.opacity=0.5 down! */
    init_layer(&p, 0, 0, 64, 64); p.opacity = 0.5f; p.group = 0;
    /* Child C: continuous_clip=1, opacity=0.8, allowsGroupOpacity=YES! */
    init_layer(&c, 8, 8, 48, 48); c.clips = 1; c.radius = 8; c.corner_curve = &s_continuous;
    c.opacity = 0.8f; c.group = 1;
    /* Overlapping opaque children A (RED) and B (BLUE) inside C! */
    init_layer(&a, 0, 0, 48, 48); init_color(&c_red, 1.0, 0.0, 0.0, 1.0); a.bg = &c_red;
    init_layer(&b, 0, 0, 48, 48); init_color(&c_blue, 0.0, 0.0, 1.0, 1.0); b.bg = &c_blue;

    init_array(&r_subs); add_child(&root, &r_subs, &p);
    init_array(&p_subs); add_child(&p, &p_subs, &c);
    init_array(&c_subs); add_child(&c, &c_subs, &a); add_child(&c, &c_subs, &b);

    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    /* Fixed: only squircle-corner edge AA (mock CG path vs reference SDF) remains. */
    diff_stats st = compare_buffers(ref, dut, W, H, bug_fixed(13) ? 30 : 2);
    /* Center pixel (32,32): ref has R=0 (opaque BLUE hides RED inside group C),
     * DUT leaks R=51 because space.opacity=0.5 was applied to A and B separately! */
    assert(acc == 1 && ref[(32*W+32)*4+2] == 0);
    if (!bug_fixed(13))
        assert(dut[(32*W+32)*4+2] >= 45);
    report_proof("B13", "clip_group groupOpacity leaks under P<1", acc, st,
                 "opaque BLUE leaks RED=51 behind it in DUT!");
}

/* -------------------------------------------------------------------------
 * 8. PART B: Randomized Layer-Tree Differential Fuzzer (Feature Attribution)
 * ------------------------------------------------------------------------- */
static uint64_t rng_state;
static uint32_t rng_u32(void) {
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(rng_state >> 32);
}
static double rng_f(double lo, double hi) {
    return lo + (hi - lo) * ((double)rng_u32() / 4294967296.0);
}

enum {
    FEAT_SOLID_BASIC = 0,
    FEAT_GRAVITY_VERT,
    FEAT_UNCLIPPED_IMG,
    FEAT_NINESLICE,
    FEAT_DESTOUT_BACKDROP,
    FEAT_PORTAL_HIDES,
    FEAT_ANIM_ZPOS,
    FEAT_LUMA_CURVE,
    FEAT_SQUIRCLE_BORDER,
    FEAT_SUBIMAGE_CROP,
    FEAT_COUNT
};
static const char *const feat_names[FEAT_COUNT] = {
    "solid+clip+rounded-clean",
    "contentsGravity-vertical",
    "unclipped-overflow-image",
    "nine-slice-1px-center",
    "destOut-plus-backdrop",
    "portal-hidesSourceLayer",
    "animated-zPosition",
    "backdrop-luminanceCurve",
    "squircle-cap+border",
    "subimage-CGDataProvider",
};

static void run_random_fuzz(unsigned trials) {
    const uint32_t W = 64, H = 64;
    unsigned tested[FEAT_COUNT] = {0}, accepted_c[FEAT_COUNT] = {0}, divergent[FEAT_COUNT] = {0};
    int worst_diff[FEAT_COUNT] = {0};
    uint64_t first_seed[FEAT_COUNT] = {0};

    uint8_t *ref = malloc(W * H * 4);
    uint8_t *dut = malloc(W * H * 4);
    uint8_t *tex_buf = malloc(64 * 64 * 4);

    for (unsigned t = 0; t < trials; ++t) {
        uint64_t seed = 0xC0A10000ULL + t;
        rng_state = seed;
        unsigned feat = t % FEAT_COUNT;
        ++tested[feat];

        mock_obj root, l1, l2, l3, bd, subs, subs2, c_bg, c1, c2, img, data;
        mock_obj anim, anim_arr, pres, flt, f_arr, amt, vals, vn[4];
        init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
        init_color(&c_bg, rng_f(0, 0.3), rng_f(0, 0.3), rng_f(0, 0.3), feat == FEAT_LUMA_CURVE ? 0.0 : 1.0);
        if (feat != FEAT_LUMA_CURVE) root.bg = &c_bg;
        init_array(&subs);

        if (feat == FEAT_SOLID_BASIC) {
            /* Clean baseline: integer-aligned solids + circular rounded clip + zPosition (static) */
            double x1 = (int)rng_f(2, 16), y1 = (int)rng_f(2, 16);
            init_layer(&l1, x1, y1, 36, 36);
            init_color(&c1, rng_f(0.2, 1), rng_f(0.2, 1), rng_f(0.2, 1), rng_f(0.5, 1));
            l1.bg = &c1; l1.clips = rng_u32() & 1; l1.radius = (int)rng_f(0, 10);
            l1.z = (int)rng_f(-5, 5);
            init_layer(&l2, x1 + 6, y1 + 6, 28, 28);
            init_color(&c2, rng_f(0.2, 1), rng_f(0.2, 1), rng_f(0.2, 1), 1.0);
            l2.bg = &c2; l2.z = (int)rng_f(-5, 5);
            add_child(&root, &subs, &l1); add_child(&root, &subs, &l2);
        } else if (feat == FEAT_GRAVITY_VERT) {
            mock_obj *gravs[] = {&s_top, &s_bottom, &s_top_left, &s_top_right, &s_bottom_left, &s_bottom_right};
            init_layer(&l1, 0, 0, 64, 64);
            l1.gravity_str = gravs[rng_u32() % 6];
            for (int i = 0; i < 16*16; ++i) { tex_buf[i*4]=40; tex_buf[i*4+1]=240; tex_buf[i*4+2]=220; tex_buf[i*4+3]=255; }
            memset(&data, 0, sizeof(data)); data.bytes = tex_buf; data.byte_len = 16*16*4;
            memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
            img.iw = img.backing_w = 16; img.ih = img.backing_h = 16; img.bpr = 64;
            img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = tex_buf; img.data = &data;
            l1.contents = &img;
            add_child(&root, &subs, &l1);
        } else if (feat == FEAT_UNCLIPPED_IMG) {
            init_layer(&l1, 20, 20, 24, 24); l1.clips = 0;
            l1.gravity_str = (rng_u32() & 1) ? &s_center : &s_aspect_fill;
            for (int i = 0; i < 48*32; ++i) { tex_buf[i*4]=250; tex_buf[i*4+1]=180; tex_buf[i*4+2]=20; tex_buf[i*4+3]=255; }
            memset(&data, 0, sizeof(data)); data.bytes = tex_buf; data.byte_len = 48*32*4;
            memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
            img.iw = img.backing_w = 48; img.ih = img.backing_h = 32; img.bpr = 48*4;
            img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = tex_buf; img.data = &data;
            l1.contents = &img;
            add_child(&root, &subs, &l1);
        } else if (feat == FEAT_NINESLICE) {
            init_layer(&l1, 0, 0, 64, 64);
            l1.ccenter = (ca_rect){0.5, 0.5, 0.0, 0.0};
            for (int y = 0; y < 9; ++y)
                for (int x = 0; x < 9; ++x) {
                    uint8_t *p = tex_buf + (y * 9 + x) * 4;
                    int mid = (x == 4 && y == 4);
                    p[0] = mid ? 255 : 0; p[1] = mid ? 255 : 0; p[2] = mid ? 255 : 255; p[3] = 255;
                }
            memset(&data, 0, sizeof(data)); data.bytes = tex_buf; data.byte_len = 9*9*4;
            memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
            img.iw = img.backing_w = 9; img.ih = img.backing_h = 9; img.bpr = 36;
            img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = tex_buf; img.data = &data;
            l1.contents = &img;
            add_child(&root, &subs, &l1);
        } else if (feat == FEAT_DESTOUT_BACKDROP) {
            init_layer(&l1, 4, 4, 56, 56);
            init_layer(&l2, 0, 0, 56, 56); init_color(&c1, 0, 0, 0, 0.9); l2.bg = &c1;
            init_layer(&l3, 10, 10, 36, 36); init_color(&c2, 0, 0, 0, 1.0); l3.bg = &c2; l3.composite = &s_dest_out;
            init_layer(&bd, 10, 10, 36, 36); bd.cls = &cls_tags[C_BACKDROP]; bd.cname = "CABackdropLayer";
            init_array(&subs2);
            add_child(&l1, &subs2, &l2); add_child(&l1, &subs2, &l3); add_child(&l1, &subs2, &bd);
            add_child(&root, &subs, &l1);
        } else if (feat == FEAT_PORTAL_HIDES) {
            init_layer(&l1, 2, 10, 24, 24); init_color(&c1, 1, 0.2, 0.1, 1); l1.bg = &c1;
            init_layer(&l2, 34, 10, 24, 24); l2.cls = &cls_tags[C_PORTAL]; l2.cname = "CAPortalLayer";
            l2.portal_source = &l1; l2.portal_hides = 1;
            add_child(&root, &subs, &l1); add_child(&root, &subs, &l2);
        } else if (feat == FEAT_ANIM_ZPOS) {
            init_layer(&l1, 8, 8, 48, 48); init_color(&c1, 1, 0, 0, 1); l1.bg = &c1; l1.z = 0;
            init_layer(&l2, 8, 8, 48, 48); init_color(&c2, 0, 1, 0, 1); l2.bg = &c2; l2.z = 2;
            pres = l1; pres.z = 10; l1.presentation = &pres;
            memset(&anim, 0, sizeof(anim)); anim.cls = &cls_tags[C_PROP_ANIM]; anim.cname = "CABasicAnimation";
            anim.key_path = &s_key_zpos;
            init_array(&anim_arr); anim_arr.items[0] = &anim; anim_arr.count = 1; l1.anims = &anim_arr;
            add_child(&root, &subs, &l1); add_child(&root, &subs, &l2);
        } else if (feat == FEAT_LUMA_CURVE) {
            init_layer(&l1, 8, 8, 48, 48); l1.cls = &cls_tags[C_BACKDROP]; l1.cname = "CABackdropLayer";
            memset(&amt, 0, sizeof(amt)); amt.cls = &cls_tags[C_NUMBER]; amt.num = rng_f(0.4, 1.0);
            double cv[4] = {rng_f(0.5, 0.9), 0.9, 1.0, 0.85};
            init_array(&vals);
            for (int k = 0; k < 4; ++k) {
                memset(&vn[k], 0, sizeof(vn[k])); vn[k].cls = &cls_tags[C_NUMBER]; vn[k].num = cv[k];
                vals.items[k] = &vn[k];
            }
            vals.count = 4;
            memset(&flt, 0, sizeof(flt)); flt.cls = &cls_tags[C_FILTER]; flt.enabled = 1;
            flt.filter_type = &s_luma; flt.amount_val = &amt; flt.values_val = &vals;
            init_array(&f_arr); f_arr.items[0] = &flt; f_arr.count = 1; l1.filters = &f_arr;
            add_child(&root, &subs, &l1);
        } else if (feat == FEAT_SQUIRCLE_BORDER) {
            /* 4 tiny squircles + 1 large bordered squircle */
            static mock_obj sq[5], sk[5], ss[5];
            init_color(&c1, 0, 0.9, 0.3, 1); init_color(&c2, 1, 1, 1, 1);
            for (int i = 0; i < 4; ++i) {
                init_layer(&sq[i], i*8, 0, 6, 6); sq[i].clips = 1; sq[i].radius = 2; sq[i].corner_curve = &s_continuous;
                init_layer(&sk[i], 0, 0, 6, 6); sk[i].bg = &c1;
                init_array(&ss[i]); add_child(&sq[i], &ss[i], &sk[i]);
                add_child(&root, &subs, &sq[i]);
            }
            init_layer(&sq[4], 4, 8, 56, 56); sq[4].clips = 1; sq[4].radius = 20; sq[4].corner_curve = &s_continuous;
            sq[4].bg = &c1; sq[4].border = 2.0; sq[4].border_color = &c2;
            init_layer(&sk[4], 0, 0, 56, 56); sk[4].bg = &c1;
            init_array(&ss[4]); add_child(&sq[4], &ss[4], &sk[4]);
            add_child(&root, &subs, &sq[4]);
        } else if (feat == FEAT_SUBIMAGE_CROP) {
            init_layer(&l1, 0, 0, 64, 64);
            size_t cy = 2 + (rng_u32() % 10);
            for (size_t y = 0; y < 40; ++y)
                for (size_t x = 0; x < 64; ++x) {
                    uint8_t *p = tex_buf + (y * 64 + x) * 4;
                    if (y < cy) { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; }
                    else        { p[0] = 255; p[1] = 200; p[2] = 0; p[3] = 255; }
                }
            memset(&data, 0, sizeof(data)); data.bytes = tex_buf; data.byte_len = 64 * 40 * 4;
            memset(&img, 0, sizeof(img)); img.cls = &cls_tags[C_IMAGE]; img.tid = TID_IMAGE;
            img.iw = 64; img.ih = 40 - cy; img.backing_w = 64; img.backing_h = 40;
            img.crop_x = 0; img.crop_y = cy; img.bpr = 64 * 4;
            img.bitmap_info = 0x2002; img.alpha_info = 2; img.bytes = tex_buf; img.data = &data;
            l1.contents = &img;
            add_child(&root, &subs, &l1);
        }

        render_reference_ca(&root, W, H, 1.0, ref);
        int acc = run_dut(&root, W, H, 1.0, dut, 1);
        if (acc) {
            ++accepted_c[feat];
            /* squircles: mock CG continuous path vs reference SDF edge AA (<= 40) */
            diff_stats st = compare_buffers(ref, dut, W, H, feat == FEAT_SQUIRCLE_BORDER ? 40 : 8);
            if (st.max_diff > worst_diff[feat]) worst_diff[feat] = st.max_diff;
            if (st.bad_pixels > 0) {
                if (!divergent[feat]) first_seed[feat] = seed;
                ++divergent[feat];
            }
        }
    }

    printf("\n=== Randomized Differential Fuzz Summary (%u trees) ===\n", trials);
    printf("%-28s | %6s | %8s | %9s | %8s | %s\n",
           "Feature Category", "Trials", "Accepted", "Divergent", "MaxDiff", "FirstSeed");
    printf("-----------------------------+--------+----------+-----------+----------+-----------\n");
    for (unsigned f = 0; f < FEAT_COUNT; ++f) {
        printf("%-28s | %6u | %8u | %9u | %8d | 0x%llx\n",
               feat_names[f], tested[f], accepted_c[f], divergent[f], worst_diff[f],
               (unsigned long long)first_seed[f]);
    }
    /* Baseline and every category whose bug is fixed must have 0 divergences. */
    static const unsigned feat_bug[FEAT_COUNT] = {
        [FEAT_GRAVITY_VERT] = 1, [FEAT_UNCLIPPED_IMG] = 5, [FEAT_NINESLICE] = 3,
        [FEAT_DESTOUT_BACKDROP] = 2, [FEAT_PORTAL_HIDES] = 7, [FEAT_ANIM_ZPOS] = 8,
        [FEAT_LUMA_CURVE] = 9, [FEAT_SQUIRCLE_BORDER] = 11, [FEAT_SUBIMAGE_CROP] = 6,
    };
    for (unsigned f = 0; f < FEAT_COUNT; ++f)
        if (f == FEAT_SOLID_BASIC || bug_fixed(feat_bug[f]))
            assert(divergent[f] == 0);

    free(ref); free(dut); free(tex_buf);
}

/* SpeedTest: a _UITableViewCellSeparatorView leaf with x/width out of range
 * (log: frame1000=other,50000,other,333) declined every frame ("geometry").
 * Such a leaf is skipped; the rest of the frame is still accepted. */
static void regress_invalid_geometry_leaf(void) {
    const uint32_t W = 32, H = 32;
    static const double bad[][2] = {{-1e30, 3e30}, {__builtin_inf(), 10}, {0, __builtin_inf()}, {-3e7, 6e7}};
    for (unsigned k = 0; k < sizeof(bad) / sizeof(*bad); ++k) {
        mock_obj root, cell, sep, subs, csubs, c_bg, c_cell, c_sep;
        init_layer(&root, 0, 0, 32, 32); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
        init_color(&c_bg, 0, 0, 0, 1); root.bg = &c_bg;
        init_layer(&cell, 0, 0, 32, 16); init_color(&c_cell, 0, 1, 0, 1); cell.bg = &c_cell;
        init_layer(&sep, bad[k][0], 15, bad[k][1], 1.0 / 3.0); init_color(&c_sep, 1, 0, 0, 1); sep.bg = &c_sep;
        sep.bounds.x = bad[k][0];
        init_array(&subs); add_child(&root, &subs, &cell);
        init_array(&csubs); add_child(&cell, &csubs, &sep);
        uint8_t dut[W * H * 4];
        assert(run_dut(&root, W, H, 1.0, dut, 1) == 1);
        assert(dut[(4*W+4)*4+1] == 255 && dut[(4*W+4)*4+2] == 0);
        assert(dut[(24*W+4)*4+1] == 0);
    }
    printf("[REGRESS] invalid-geometry leaf skipped, frame accepted\n");
}

/* SpeedTest card fades: allowsGroupOpacity over overlapping children used a
 * CPU subtree raster every frame. It is now a GPU full-coverage clip group. */
static void regress_group_opacity_gpu(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, p, a, b, subs, psubs, c_bg, c_a, c_b;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_bg, 1, 1, 1, 1); root.bg = &c_bg;
    init_layer(&p, 4, 6, 50, 40); p.opacity = 0.5f; p.group = 1;
    init_layer(&a, 0, 0, 30, 30); init_color(&c_a, 1, 0, 0, 1); a.bg = &c_a;
    init_layer(&b, 15, 10, 30, 30); init_color(&c_b, 0, 0, 1, 1); b.bg = &c_b;
    init_array(&subs); add_child(&root, &subs, &p);
    init_array(&psubs); add_child(&p, &psubs, &a); add_child(&p, &psubs, &b);
    uint8_t ref[W * H * 4], dut[W * H * 4];
    render_reference_ca(&root, W, H, 1.0, ref);
    ca_layer_capture_shutdown();
    gpu_store_reset();
    assert(run_dut(&root, W, H, 1.0, dut, 0) == 1); /* keep the submitted scene for inspection */
    unsigned groups = 0;
    for (unsigned i = 0; i < g_last_scene_hdr.count; ++i)
        groups += g_last_scene_draws[i].kind == IW_SCENE_BEGIN_CLIP && g_last_scene_draws[i].opacity == 0.5f;
    diff_stats st = compare_buffers(ref, dut, W, H, 2);
    printf("[REGRESS] group opacity as GPU clip group | groups=%u bad_px=%u max_diff=%d\n", groups, st.bad_pixels,
           st.max_diff);
    ca_layer_capture_shutdown();
    gpu_store_reset();
    assert(groups == 1 && st.bad_pixels == 0);
}

/* SpeedTest gauge / spinners: a rotated layer (reason layer-transform) is
 * rasterized once unrotated and drawn as an affine texture (kind 9); a new
 * angle reuses the texture instead of a CPU raster + upload per frame. */
static void regress_affine_raster(void) {
    const uint32_t W = 64, H = 64;
    static const double angles[3] = {0.5235987755982988, 0.7853981633974483, 1.2};
    unsigned tex_after_first = 0;
    g_connect_flags = CA_LAYER_AFFINE;
    ca_layer_capture_shutdown();
    gpu_store_reset();
    static mock_obj root, l, subs, c_bg, c_l; /* the raster reuse cache retains them across frames */
    for (unsigned k = 0; k < 3; ++k) {
        double c = cos(angles[k]), sn = sin(angles[k]), side = 24.0 * (c + sn);
        init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
        init_color(&c_bg, 0, 0, 0, 1); root.bg = &c_bg;
        init_layer(&l, 32 - side / 2, 32 - side / 2, side, side);
        l.bounds = (ca_rect){0, 0, 24, 24};
        l.xform.cell[0] = c; l.xform.cell[1] = sn; l.xform.cell[4] = -sn; l.xform.cell[5] = c;
        init_color(&c_l, 1, 0, 0, 1); l.bg = &c_l;
        init_array(&subs); add_child(&root, &subs, &l);
        uint8_t dut[W * H * 4];
        assert(run_dut(&root, W, H, 1.0, dut, 0) == 1);
        unsigned affine = 0;
        for (unsigned i = 0; i < g_last_scene_hdr.count; ++i)
            affine += g_last_scene_draws[i].kind == IW_SCENE_TEXTURE_AFFINE;
        unsigned bad = 0;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                double px = x + 0.5 - 32, py = y + 0.5 - 32;
                double lx = c * px + sn * py, ly = -sn * px + c * py; /* undo the rotation */
                double edge = fmax(fabs(lx), fabs(ly));
                const uint8_t *p = dut + ((size_t)y * W + x) * 4;
                if (edge < 11 && !(p[2] >= 250 && p[1] <= 5))
                    ++bad;
                if (edge > 13 && p[2] > 5)
                    ++bad;
            }
        if (!k)
            tex_after_first = g_tex_count;
        printf("[REGRESS] affine raster angle=%.2f | affine_draws=%u bad_px=%u textures=%u\n", angles[k], affine,
               bad, g_tex_count);
        assert(affine == 1 && bad == 0 && g_tex_count == tex_after_first);
    }
    /* An unclipped rotated parent whose child sticks out of its bounds (a
     * needle past its hub): the raster region grows to the child's frame. */
    {
        static mock_obj child, csubs, c_ch;
        double c = cos(0.6), sn = sin(0.6), side = 24.0 * (c + sn);
        init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
        init_color(&c_bg, 0, 0, 0, 1); root.bg = &c_bg;
        init_layer(&l, 32 - side / 2, 32 - side / 2, side, side);
        l.bounds = (ca_rect){0, 0, 24, 24};
        l.xform.cell[0] = c; l.xform.cell[1] = sn; l.xform.cell[4] = -sn; l.xform.cell[5] = c;
        init_color(&c_l, 1, 0, 0, 1); l.bg = &c_l;
        init_layer(&child, 20, 10, 16, 4); init_color(&c_ch, 0, 1, 0, 1); child.bg = &c_ch;
        init_array(&csubs); add_child(&l, &csubs, &child);
        init_array(&subs); add_child(&root, &subs, &l);
        g_mock_render_tree = 1;
        uint8_t dut[W * H * 4];
        assert(run_dut(&root, W, H, 1.0, dut, 0) == 1);
        g_mock_render_tree = 0;
        unsigned affine = 0, bad = 0;
        for (unsigned i = 0; i < g_last_scene_hdr.count; ++i)
            affine += g_last_scene_draws[i].kind == IW_SCENE_TEXTURE_AFFINE;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                double px = x + 0.5 - 32, py = y + 0.5 - 32;
                double lx = c * px + sn * py + 12, ly = -sn * px + c * py + 12; /* parent bounds coords */
                const uint8_t *p = dut + ((size_t)y * W + x) * 4;
                if (lx > 25 && lx < 35 && ly > 11 && ly < 13 && !(p[1] >= 250 && p[2] <= 5))
                    ++bad; /* the part of the child outside the parent's bounds is green */
            }
        printf("[REGRESS] affine raster overflowing child | affine_draws=%u bad_px=%u\n", affine, bad);
        assert(affine == 1 && bad == 0);
    }
    ca_layer_capture_shutdown();
    gpu_store_reset();
    g_connect_flags = 0;
}

/* B2 variants: destIn, and destOut inside a parent that is itself an open
 * continuous-clip group (the cutout group must nest inside it). */
static void regress_cutout_variants(void) {
    const uint32_t W = 80, H = 80;
    for (unsigned k = 0; k < 2; ++k) {
        mock_obj root, platter, fill, cut, backdrop, blur_flt, blur_rad, f_arr, r_subs, p_subs;
        mock_obj c_white, c_fill, c_cut;
        init_layer(&root, 0, 0, 80, 80); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
        init_color(&c_white, 1, 1, 1, 1); root.bg = &c_white;
        init_layer(&platter, 10, 10, 60, 60);
        if (k == 1) {
            platter.clips = 1; platter.radius = 12; platter.corner_curve = &s_continuous;
        }
        init_array(&r_subs); add_child(&root, &r_subs, &platter);
        init_layer(&fill, 0, 0, 60, 60); init_color(&c_fill, 0.2, 0.3, 0.9, 0.9); fill.bg = &c_fill;
        init_layer(&cut, 12, 16, 30, 20); init_color(&c_cut, 0, 0, 0, k ? 1.0 : 0.6); cut.bg = &c_cut;
        cut.composite = k ? &s_dest_out : &s_dest_in;
        init_layer(&backdrop, 4, 40, 20, 16); backdrop.cls = &cls_tags[C_BACKDROP]; backdrop.cname = "CABackdropLayer";
        memset(&blur_rad, 0, sizeof(blur_rad)); blur_rad.cls = &cls_tags[C_NUMBER]; blur_rad.num = 2.0;
        memset(&blur_flt, 0, sizeof(blur_flt)); blur_flt.cls = &cls_tags[C_FILTER]; blur_flt.enabled = 1;
        blur_flt.filter_type = &s_blur; blur_flt.radius_val = &blur_rad;
        init_array(&f_arr); f_arr.items[0] = &blur_flt; f_arr.count = 1;
        backdrop.filters = &f_arr;
        init_array(&p_subs);
        add_child(&platter, &p_subs, &fill); add_child(&platter, &p_subs, &cut); add_child(&platter, &p_subs, &backdrop);
        uint8_t ref[W * H * 4], dut[W * H * 4];
        render_reference_ca(&root, W, H, 1.0, ref);
        ca_layer_capture_shutdown();
        gpu_store_reset();
        assert(run_dut(&root, W, H, 1.0, dut, 0) == 1);
        unsigned groups = 0;
        for (unsigned i = 0; i < g_last_scene_hdr.count; ++i)
            groups += g_last_scene_draws[i].kind == IW_SCENE_BEGIN_CLIP;
        ca_layer_capture_shutdown();
        gpu_store_reset();
        diff_stats st = compare_buffers(ref, dut, W, H, k ? 30 : 2); /* k=1: squircle edge AA */
        printf("[REGRESS] cutout %s | groups=%u bad_px=%u max_diff=%d\n", k ? "destOut in squircle group" : "destIn",
               groups, st.bad_pixels, st.max_diff);
        assert(groups == (k ? 2u : 1u) && st.bad_pixels == 0);
    }
}

/* B7 across frames: the source hidden through the previous frame's portal
 * must reappear in the frame the portal is gone (no stale hide). */
static void regress_portal_hide_lifecycle(void) {
    const uint32_t W = 80, H = 64;
    static mock_obj root, src, portal, subs, c_bg, c_red;
    init_layer(&root, 0, 0, 80, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_bg, 0, 0, 0, 1); root.bg = &c_bg;
    init_layer(&src, 0, 16, 30, 30); init_color(&c_red, 1, 0, 0, 1); src.bg = &c_red;
    init_layer(&portal, 40, 16, 30, 30); portal.cls = &cls_tags[C_PORTAL]; portal.cname = "CAPortalLayer";
    portal.portal_source = &src; portal.portal_hides = 1;
    init_array(&subs); add_child(&root, &subs, &src); add_child(&root, &subs, &portal);
    uint8_t dut[W * H * 4];
    ca_layer_capture_shutdown();
    gpu_store_reset();
    assert(run_dut(&root, W, H, 1.0, dut, 0) == 1);
    assert(dut[(30*W+15)*4+2] == 0 && dut[(30*W+55)*4+2] == 255); /* hidden + mirrored */
    (void)run_dut(&root, W, H, 1.0, dut, 0); /* steady: identical scene, no resubmit */
    subs.count = 1; /* portal removed */
    assert(run_dut(&root, W, H, 1.0, dut, 0) == 1);
    assert(dut[(30*W+15)*4+2] == 255 && dut[(30*W+55)*4+2] == 0);
    ca_layer_capture_shutdown();
    gpu_store_reset();
    printf("[REGRESS] portal hidesSourceLayer lifecycle (hide, portal gone)\n");
}

/* B14: a 0.33 px separator neither vanishes (no pixel center inside) nor
 * pops to full strength: its center row gets its coverage at any offset. */
static void regress_subpixel_hairline(void) {
    const uint32_t W = 32, H = 64;
    static const double ys[4] = {20.1, 20.6, 40.4, 40.0};
    for (unsigned k = 0; k < 4; ++k) {
        mock_obj root, line, subs, c_bg, c_line;
        init_layer(&root, 0, 0, 32, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
        init_color(&c_bg, 1, 1, 1, 1); root.bg = &c_bg;
        init_layer(&line, 0, ys[k], 32, 1.0 / 3.0); init_color(&c_line, 0, 0, 0, 1); line.bg = &c_line;
        init_array(&subs); add_child(&root, &subs, &line);
        uint8_t dut[W * H * 4];
        assert(run_dut(&root, W, H, 1.0, dut, 1) == 1);
        unsigned row = (unsigned)(ys[k] + 1.0 / 6.0);
        int v = dut[(row * W + 16) * 4 + 1];
        printf("[REGRESS] hairline y=%.1f h=0.33 -> row %u = %d\n", ys[k], row, v);
        assert(v >= 165 && v <= 176 && dut[((row - 1) * W + 16) * 4 + 1] == 255 &&
               dut[((row + 1) * W + 16) * 4 + 1] == 255);
    }
}

/* UIKitCTS context menu: its blur backdrop magnifies by zoom 0.024 and the
 * decline froze the screen. Small zooms under a blur draw as the plain blur. */
static void context_menu_backdrop_zoom(void) {
    const uint32_t W = 64, H = 64;
    mock_obj root, backdrop, blur_flt, blur_rad, f_arr, r_subs, c_bg;
    init_layer(&root, 0, 0, 64, 64); root.cls = &cls_tags[C_WINDOW]; root.cname = "UIWindowLayer";
    init_color(&c_bg, 0.2, 0.6, 0.9, 1.0); root.bg = &c_bg;
    init_layer(&backdrop, 8, 8, 48, 48); backdrop.cls = &cls_tags[C_BACKDROP]; backdrop.cname = "CABackdropLayer";
    memset(&blur_rad, 0, sizeof(blur_rad)); blur_rad.cls = &cls_tags[C_NUMBER]; blur_rad.num = 10.0;
    memset(&blur_flt, 0, sizeof(blur_flt)); blur_flt.cls = &cls_tags[C_FILTER]; blur_flt.enabled = 1;
    blur_flt.filter_type = &s_blur; blur_flt.radius_val = &blur_rad;
    init_array(&f_arr); f_arr.items[0] = &blur_flt; f_arr.count = 1;
    backdrop.filters = &f_arr;
    init_array(&r_subs); add_child(&root, &r_subs, &backdrop);
    uint8_t dut[W * H * 4];
    backdrop.zoom = 0.024;
    int acc = run_dut(&root, W, H, 1.0, dut, 1);
    printf("[NATIVE] backdrop zoom 0.024 under blur | accepted=%d\n", acc);
    assert(acc);
    backdrop.zoom = 0.5;
    assert(!run_dut(&root, W, H, 1.0, dut, 1));
    blur_rad.num = 0.0;
    backdrop.zoom = 0.024;
    assert(!run_dut(&root, W, H, 1.0, dut, 1));
}

int main(void) {
    regress_invalid_geometry_leaf();
    regress_subpixel_hairline();
    regress_portal_hide_lifecycle();
    regress_cutout_variants();
    regress_affine_raster();
    regress_group_opacity_gpu();
    printf("=== Part A: Concrete Silent-Bug Proofs (DUT vs 23G90 CA Reference) ===\n");
    prove_bug1_gravity_vertical_inversion();
    prove_bug2_destout_cutout_black_blob();
    prove_bug3_nineslice_cap_bleed();
    prove_bug4_nineslice_1px_seam();
    prove_bug5_unclipped_contents_cropped();
    prove_bug6_subimage_fastcopy_corruption();
    prove_bug7_portal_hides_source_too_late();
    prove_bug8_animated_zposition_ignored();
    prove_bug9_luminance_curve_transparent_glow();
    prove_bug10_backdrop_matrix_double_opacity();
    prove_bug11_continuous_clip_border_mismatch();
    prove_bug12_drawing_mask_cache_collision();
    prove_bug13_nested_group_opacity_bleed();
    printf("\n=> %u / 13 fixed; proved %u / %u still-open silent rendering bugs\n",
           13 - g_bugs_open, g_bugs_proved, g_bugs_open);
    assert(g_bugs_proved == g_bugs_open);

    context_menu_backdrop_zoom();
    run_random_fuzz(1000);
    ca_layer_capture_shutdown();
    gpu_store_reset();
    return 0;
}
