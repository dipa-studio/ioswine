/* SPDX-License-Identifier: MIT
 * Wave 15 (089) host verification suite for ca_layer_capture.c fast paths:
 *   1. Persistent 8 MiB bump-allocated upload_arena + oversized fallback + shutdown unmap.
 *   2. Cross-frame LRU hysteresis (Tab A -> Tab B -> Tab A = 0 uploads) + inline LRU cap.
 *   3. CGDataProvider direct BGRA8 fast copy (max_diff == 0) + P3/tinted/truncated fallbacks.
 *   4. O(1)-radius 3-pass sliding box shadow blur + earlier ds=2/ds=4 downsampling.
 *   5. Post-decline single-walk (no validate_only double-walk) + lazy [subs copy].
 *   6. Option A async ca_submit_thread (2-slot SPSC + futex, op7+op20, disposition==2 ->
 *      g_need_reconfig, strict socket exclusivity before OP_UPLOAD_BATCH, clean shutdown).
 *   7. YouTube MDCLegacyInkLayerForegroundRipple (CAShapeLayer IMP check) + negatives.
 *   8. Reddit CATransition on UIWindowLayer/CAWindowLayer + non-window negatives.
 */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    C_BASE = 0,
    C_WINDOW,
    C_CA_WINDOW,
    C_SHAPE,
    C_RIPPLE_SHAPE,
    C_CUSTOM_DRAW_SHAPE,
    C_CUSTOM_DISP_SHAPE,
    C_BACKDROP,
    C_TINTED,
    C_FILTER,
    C_STRING,
    C_NUMBER,
    C_VALUE,
    C_ARRAY,
    C_PROP_ANIM,
    C_GROUP_ANIM,
    C_TRANSITION_ANIM,
    C_UNKNOWN_ANIM,
    C_IMAGE,
    C_COLOR,
    C_DATA,
    C_COLORSPACE,
    C_PATH,
    C_PORTAL,
    C_COUNT
};
static int cls_tags[C_COUNT];

typedef struct w15_obj {
    void *cls;
    const char *cname;
    const char *utf8;
    size_t tid;
    int refs;
    /* layer */
    ca_rect bounds, frame, crect, ccenter;
    ca_transform xform, sub_xform;
    ca_affine cxform;
    float opacity, shadow;
    double radius, scale, border, z, shadow_radius, line_width, stroke_start, stroke_end, miter_limit;
    ca_size shadow_offset;
    size_t masked_corners;
    unsigned char hidden, clips, group, flipped, uses_radii, needs_display;
    struct w15_obj *bg, *contents, *mult, *swizzle, *composite, *filters, *bg_filters, *mask, *delegate;
    struct w15_obj *corner_curve, *gravity_str, *anims, *presentation;
    struct w15_obj *shadow_color, *shadow_path, *path, *fill_color, *stroke_color, *fill_rule;
    struct w15_obj *subs;
    /* array */
    struct w15_obj *items[512];
    size_t count;
    int is_copy;
    /* color */
    double rgba[4];
    /* image / data / colorspace */
    size_t iw, ih, bpc, bpp, bpr;
    uint32_t bitmap_info;
    unsigned char is_mask;
    struct w15_obj *cs;
    struct w15_obj *data;
    const uint8_t *bytes;
    ptrdiff_t byte_len;
    /* anim */
    struct w15_obj *key_path;
    /* path */
    ca_rect path_box;
    int path_is_rect;
} w15_obj;

static const char *g_env_async = NULL;
static const char *g_env_output = NULL;
static int64_t g_now_ns = 1000000000LL;
static uint32_t g_next_tex = 1000;
static int g_in_socket; /* atomic guard: proves main thread & worker NEVER touch socket concurrently */
static unsigned g_upload_ops, g_batch_ops, g_release_ops, g_submit_ops, g_config_ops;
static unsigned g_bitmap_ctx_calls, g_copy_calls, g_copy_releases, g_node_frame_reads;
static size_t g_last_bitmap_w, g_last_bitmap_h;
static uint32_t g_next_disposition = 0;

const char *lsk_getenv(const char *k) {
    if (equal(k, "FEATUREFLAGS_DISABLED"))
        return "SwiftUI/Solarium";
    if (equal(k, "IOSWINE_CA_ASYNC_SUBMIT"))
        return g_env_async;
    if (equal(k, "IOSWINE_CA_LAYER_OUTPUT"))
        return g_env_output;
    return NULL;
}
int present_connected(void) { return 1; }
int present_init_timeout(uint32_t w, uint32_t h, int ms) { (void)w; (void)h; (void)ms; return 0; }
int present_pump(void) { return 0; }
int present_get_visibility(isws_visibility_t *v) { (void)v; return 0; }
uint64_t present_info_revision(void) { return 0; }
uint32_t present_stride(void) { return 400 * 4; }
uint32_t present_height(void) { return 400; }
int64_t present_now_ns(void) { return g_now_ns; }
void present_shutdown(void) {}

static void socket_enter(void) {
    int prev = __atomic_exchange_n(&g_in_socket, 1, __ATOMIC_ACQ_REL);
    assert(prev == 0); /* strict socket exclusivity! */
}
static void socket_leave(void) {
    int prev = __atomic_exchange_n(&g_in_socket, 0, __ATOMIC_ACQ_REL);
    assert(prev == 1);
}

int ca_layer_connect(const char *sock) {
    (void)sock;
    socket_enter();
    socket_leave();
    return 1;
}
void ca_layer_disconnect(void) {
    socket_enter();
    socket_leave();
}
int ca_layer_configure_scanout(uint32_t w, uint32_t h) {
    (void)w; (void)h;
    socket_enter();
    __atomic_add_fetch(&g_config_ops, 1u, __ATOMIC_RELAXED);
    socket_leave();
    return 1;
}
int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *out) {
    (void)w; (void)h; (void)pixels;
    socket_enter();
    __atomic_add_fetch(&g_upload_ops, 1u, __ATOMIC_RELAXED);
    *out = ++g_next_tex;
    socket_leave();
    return 1;
}
int ca_layer_upload_batch(const ca_layer_upload_entry *entries, size_t count, uint32_t *out) {
    (void)entries;
    socket_enter();
    __atomic_add_fetch(&g_batch_ops, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_upload_ops, (unsigned)count, __ATOMIC_RELAXED);
    for (size_t i = 0; i < count; ++i)
        out[i] = ++g_next_tex;
    socket_leave();
    return 1;
}
int ca_layer_release(uint32_t id) {
    (void)id;
    socket_enter();
    __atomic_add_fetch(&g_release_ops, 1u, __ATOMIC_RELAXED);
    socket_leave();
    return 1;
}
int ca_layer_release_many(const uint32_t *ids, size_t count) {
    (void)ids;
    if (!count)
        return 1;
    socket_enter();
    __atomic_add_fetch(&g_release_ops, (unsigned)count, __ATOMIC_RELAXED);
    socket_leave();
    return 1;
}
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) {
    (void)coeff; *out = 1; return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *m, uint32_t *out) {
    (void)m; *out = 1; return 1;
}
int ca_layer_presenter_busy(int64_t now_ns) { (void)now_ns; return 0; }
int ca_layer_submit(const void *packet, size_t bytes, void *reply, size_t reply_bytes) {
    (void)packet; (void)bytes;
    socket_enter();
    __atomic_add_fetch(&g_submit_ops, 1u, __ATOMIC_RELAXED);
    if (reply && reply_bytes == sizeof(uint32_t)) {
        uint32_t d = __atomic_exchange_n(&g_next_disposition, 0u, __ATOMIC_ACQ_REL);
        *(uint32_t *)reply = d;
    }
    socket_leave();
    return 1;
}

/* Mock ObjC / CG / CF runtime */
static w15_obj cs_device_rgb = {.cls = &cls_tags[C_COLORSPACE], .cname = "CGColorSpace"};
static w15_obj cs_srgb_name = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "kCGColorSpaceSRGB"};
static w15_obj cs_p3_name = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "kCGColorSpaceDisplayP3"};
static w15_obj cs_srgb = {.cls = &cls_tags[C_COLORSPACE], .cname = "CGColorSpace", .key_path = &cs_srgb_name};
static w15_obj cs_p3 = {.cls = &cls_tags[C_COLORSPACE], .cname = "CGColorSpace", .key_path = &cs_p3_name};
static w15_obj str_resize = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "resize"};
static w15_obj str_circular = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "circular"};
static w15_obj str_nonzero = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "non-zero"};
static w15_obj col_white = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {1, 1, 1, 1}};
static w15_obj col_red = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {1, 0, 0, 1}};
static w15_obj col_black_shadow = {.cls = &cls_tags[C_COLOR], .tid = 90, .rgba = {0, 0, 0, 0.5}};
static int imp_shape_draw_tag, imp_shape_disp_tag, imp_custom_draw_tag, imp_custom_disp_tag;

static const char *m_class_name(void *o) { return o ? ((w15_obj *)o)->cname : "nil"; }
static size_t m_type_id(void *o) { return o ? ((w15_obj *)o)->tid : 0; }
static void *m_retain(void *o) {
    if (o)
        ++((w15_obj *)o)->refs;
    return o;
}
static void m_release(void *o) {
    if (!o)
        return;
    w15_obj *obj = o;
    if (obj->is_copy) {
        ++g_copy_releases;
        free(obj);
        return;
    }
    --obj->refs;
}
static size_t m_cg_tid(void) { return 10; }
static size_t m_back_tid(void) { return 11; }
static size_t m_surf_tid(void) { return 12; }
static size_t m_casurf_tid(void) { return 13; }
static size_t m_color_tid(void) { return 90; }
static size_t m_iw(void *o) { return ((w15_obj *)o)->iw; }
static size_t m_ih(void *o) { return ((w15_obj *)o)->ih; }
static unsigned char m_is_mask(void *o) { return ((w15_obj *)o)->is_mask; }
static size_t m_bpc(void *o) { return ((w15_obj *)o)->bpc; }
static size_t m_bpp(void *o) { return ((w15_obj *)o)->bpp; }
static uint32_t m_bitmap_info(void *o) { return ((w15_obj *)o)->bitmap_info; }
static size_t m_bpr(void *o) { return ((w15_obj *)o)->bpr; }
static void *m_img_cs(void *o) { return ((w15_obj *)o)->cs; }
static void *m_cs_name(void *o) { return o ? ((w15_obj *)o)->key_path : NULL; }
static void *m_provider(void *o) { return ((w15_obj *)o)->data; }
static void *m_copy_data(void *prov) {
    if (!prov)
        return NULL;
    return m_retain(prov);
}
static const uint8_t *m_data_ptr(void *d) { return ((w15_obj *)d)->bytes; }
static ptrdiff_t m_data_len(void *d) { return ((w15_obj *)d)->byte_len; }
static int g_subimage;
static unsigned char m_is_subimage(void *img, void **parent, ca_rect *rect) {
    (void)img; (void)parent; (void)rect;
    return (unsigned char)g_subimage;
}
static void *m_color_space(void *o) { (void)o; return &cs_device_rgb; }
static size_t m_components(void *o) { (void)o; return 4; }
static const double *m_values(void *o) { return ((w15_obj *)o)->rgba; }
static void *m_method_imp(void *cls, void *s) {
    if (s == sel.drawSelf) {
        if (cls == &cls_tags[C_SHAPE] || cls == &cls_tags[C_RIPPLE_SHAPE] ||
            cls == &cls_tags[C_CUSTOM_DISP_SHAPE])
            return &imp_shape_draw_tag;
        if (cls == &cls_tags[C_CUSTOM_DRAW_SHAPE])
            return &imp_custom_draw_tag;
    }
    if (s == sel.displaySelf) {
        if (cls == &cls_tags[C_SHAPE] || cls == &cls_tags[C_RIPPLE_SHAPE] ||
            cls == &cls_tags[C_CUSTOM_DRAW_SHAPE])
            return &imp_shape_disp_tag;
        if (cls == &cls_tags[C_CUSTOM_DISP_SHAPE])
            return &imp_custom_disp_tag;
    }
    return NULL;
}

typedef struct {
    uint8_t *buf;
    size_t w, h, bpr;
    int is_alpha;
    double fill_a;
    double tx, ty, sx, sy;
} mock_ctx;
static mock_ctx g_ctx;

static void *m_bitmap(void *p, size_t w, size_t h, size_t bpc, size_t bpr, void *cs, uint32_t fmt) {
    (void)bpc; (void)cs;
    ++g_bitmap_ctx_calls;
    g_last_bitmap_w = w;
    g_last_bitmap_h = h;
    g_ctx = (mock_ctx){.buf = p, .w = w, .h = h, .bpr = bpr, .is_alpha = (fmt == 7),
                       .fill_a = 1.0, .sx = 1.0, .sy = 1.0};
    return &g_ctx;
}
static void m_ctx_release(void *ctx) { (void)ctx; }
static void m_clear(void *ctx, ca_rect r) {
    (void)r;
    mock_ctx *c = ctx;
    memset(c->buf, 0, c->h * c->bpr);
}
static void m_draw_image(void *ctx, ca_rect r, void *img) {
    (void)r;
    mock_ctx *c = ctx;
    w15_obj *im = img;
    if (!im->bytes)
        return;
    for (size_t y = 0; y < c->h && y < im->ih; ++y)
        memcpy(c->buf + y * c->bpr, im->bytes + y * im->bpr, im->iw * 4);
}
static void m_clip_mask(void *ctx, ca_rect r, void *img) { (void)ctx; (void)r; (void)img; }
static void m_fill_color(void *ctx, double r, double g, double b, double a) {
    (void)r; (void)g; (void)b;
    ((mock_ctx *)ctx)->fill_a = a;
}
static void m_fill(void *ctx, ca_rect r) {
    mock_ctx *c = ctx;
    if (!c->is_alpha)
        return;
    int x0 = (int)(r.x * c->sx + c->tx);
    int y0 = (int)(r.y * c->sy + c->ty);
    int x1 = (int)((r.x + r.w) * c->sx + c->tx);
    int y1 = (int)((r.y + r.h) * c->sy + c->ty);
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)c->w) x1 = (int)c->w;
    if (y1 > (int)c->h) y1 = (int)c->h;
    uint8_t a8 = (uint8_t)(c->fill_a * 255.0 + 0.5);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            c->buf[(size_t)y * c->bpr + (size_t)x] = a8;
}
static void m_save(void *ctx) { (void)ctx; }
static void m_restore(void *ctx) { (void)ctx; }
static void m_clip(void *ctx) { (void)ctx; }
static void m_clip_rect(void *ctx, ca_rect r) { (void)ctx; (void)r; }
static void m_set_alpha(void *ctx, double a) { ((mock_ctx *)ctx)->fill_a = a; }
static void m_translate(void *ctx, double x, double y) {
    mock_ctx *c = ctx;
    c->tx += x * c->sx;
    c->ty += y * c->sy;
}
static void m_scale_ctm(void *ctx, double sx, double sy) {
    mock_ctx *c = ctx;
    c->sx *= sx;
    c->sy *= sy;
}
static void m_concat_ctm(void *ctx, ca_affine a) { (void)ctx; (void)a; }
static unsigned char m_path_empty(void *p) { return !p; }
static unsigned char m_path_rect(void *p, ca_rect *r) {
    w15_obj *o = p;
    if (!o || !o->path_is_rect)
        return 0;
    if (r) *r = o->path_box;
    return 1;
}
static ca_rect m_path_bounds(void *p) { return ((w15_obj *)p)->path_box; }
static size_t m_path_elements(void *p) { (void)p; return 4; }
static void *m_copy_path(void *p) { return m_retain(p); }
static unsigned char m_paths_equal(void *a, void *b) { return a == b; }
static void m_add_path(void *ctx, void *p) { (void)ctx; (void)p; }
static void m_draw_path(void *ctx, int mode) { (void)ctx; (void)mode; }

static unsigned char g_hidden(void *o, void *s) { (void)s; return ((w15_obj *)o)->hidden; }
static void *g_cls(void *o, void *s) { (void)s; return ((w15_obj *)o)->cls; }
static void *g_anims(void *o, void *s) { (void)s; return ((w15_obj *)o)->anims; }
static float g_opacity(void *o, void *s) { (void)s; return ((w15_obj *)o)->opacity; }
static ca_transform g_xform(void *o, void *s) { (void)s; return ((w15_obj *)o)->xform; }
static ca_transform g_sub_xform(void *o, void *s) { (void)s; return ((w15_obj *)o)->sub_xform; }
static ca_rect g_bounds(void *o, void *s) { (void)s; return ((w15_obj *)o)->bounds; }
static ca_rect g_frame(void *o, void *s) {
    (void)s;
    ++g_node_frame_reads;
    return ((w15_obj *)o)->frame;
}
static unsigned char g_clips(void *o, void *s) { (void)s; return ((w15_obj *)o)->clips; }
static unsigned char g_flipped(void *o, void *s) { (void)s; return ((w15_obj *)o)->flipped; }
static void *g_subs(void *o, void *s) { (void)s; return ((w15_obj *)o)->subs; }
static size_t g_count(void *o, void *s) { (void)s; return o ? ((w15_obj *)o)->count : 0; }
static void *g_copy(void *o, void *s) {
    (void)s;
    ++g_copy_calls;
    w15_obj *c = calloc(1, sizeof(*c));
    assert(c);
    *c = *(w15_obj *)o;
    c->is_copy = 1;
    return c;
}
static unsigned char g_group(void *o, void *s) { (void)s; return ((w15_obj *)o)->group; }
static void *g_null(void *o, void *s) { (void)o; (void)s; return NULL; }
static unsigned char g_uses_radii(void *o, void *s) { (void)s; return ((w15_obj *)o)->uses_radii; }
static double g_radius(void *o, void *s) { (void)s; return ((w15_obj *)o)->radius; }
static size_t g_corners(void *o, void *s) { (void)s; return ((w15_obj *)o)->masked_corners; }
static void *g_corner_curve(void *o, void *s) { (void)s; return ((w15_obj *)o)->corner_curve; }
static void *g_mask(void *o, void *s) { (void)s; return ((w15_obj *)o)->mask; }
static void *g_composite(void *o, void *s) { (void)s; return ((w15_obj *)o)->composite; }
static void *g_bg_filters(void *o, void *s) { (void)s; return ((w15_obj *)o)->bg_filters; }
static void *g_filters(void *o, void *s) { (void)s; return ((w15_obj *)o)->filters; }
static float g_shadow(void *o, void *s) { (void)s; return ((w15_obj *)o)->shadow; }
static void *g_shadow_color(void *o, void *s) { (void)s; return ((w15_obj *)o)->shadow_color; }
static double g_shadow_radius(void *o, void *s) { (void)s; return ((w15_obj *)o)->shadow_radius; }
static ca_size g_shadow_offset(void *o, void *s) { (void)s; return ((w15_obj *)o)->shadow_offset; }
static void *g_shadow_path(void *o, void *s) { (void)s; return ((w15_obj *)o)->shadow_path; }
static double g_border(void *o, void *s) { (void)s; return ((w15_obj *)o)->border; }
static void *g_bg(void *o, void *s) { (void)s; return ((w15_obj *)o)->bg; }
static void *g_contents(void *o, void *s) { (void)s; return ((w15_obj *)o)->contents; }
static void *g_mult(void *o, void *s) { (void)s; return ((w15_obj *)o)->mult; }
static void *g_swizzle(void *o, void *s) { (void)s; return ((w15_obj *)o)->swizzle; }
static ca_rect g_crect(void *o, void *s) { (void)s; return ((w15_obj *)o)->crect; }
static ca_rect g_ccenter(void *o, void *s) { (void)s; return ((w15_obj *)o)->ccenter; }
static void *g_gravity(void *o, void *s) { (void)s; return ((w15_obj *)o)->gravity_str; }
static double g_scale(void *o, void *s) { (void)s; return ((w15_obj *)o)->scale; }
static ca_affine g_cxform(void *o, void *s) { (void)s; return ((w15_obj *)o)->cxform; }
static unsigned char g_needs_display(void *o, void *s) { (void)s; return ((w15_obj *)o)->needs_display; }
static void g_display(void *o, void *s) { (void)s; ((w15_obj *)o)->needs_display = 0; }
static void *g_delegate(void *o, void *s) { (void)s; return ((w15_obj *)o)->delegate; }
static double g_z(void *o, void *s) { (void)s; return ((w15_obj *)o)->z; }
static unsigned char g_special(void *o, void *s) {
    (void)s;
    return o == &cls_tags[C_SHAPE] || o == &cls_tags[C_RIPPLE_SHAPE] ||
           o == &cls_tags[C_CUSTOM_DRAW_SHAPE] || o == &cls_tags[C_CUSTOM_DISP_SHAPE];
}
static const char *g_utf8(void *o, void *s) { (void)s; return o ? ((w15_obj *)o)->utf8 : NULL; }
static void *g_key_path(void *o, void *s) { (void)s; return ((w15_obj *)o)->key_path; }
static void *g_presentation(void *o, void *s) { (void)s; return ((w15_obj *)o)->presentation; }
static void *g_path(void *o, void *s) { (void)s; return ((w15_obj *)o)->path; }
static void *g_fill_color(void *o, void *s) { (void)s; return ((w15_obj *)o)->fill_color; }
static void *g_stroke_color(void *o, void *s) { (void)s; return ((w15_obj *)o)->stroke_color; }
static void *g_fill_rule(void *o, void *s) { (void)s; return ((w15_obj *)o)->fill_rule; }
static double g_line_width(void *o, void *s) { (void)s; return ((w15_obj *)o)->line_width; }
static double g_stroke_start(void *o, void *s) { (void)s; return ((w15_obj *)o)->stroke_start; }
static double g_stroke_end(void *o, void *s) { (void)s; return ((w15_obj *)o)->stroke_end; }
static double g_miter_limit(void *o, void *s) { (void)s; return ((w15_obj *)o)->miter_limit; }

static uintptr_t m_msg(void *obj, void *cmd, uintptr_t arg) {
    w15_obj *m = obj;
    if (cmd == sel.at)
        return (uintptr_t)m->items[arg];
    if (cmd == sel.animForKey)
        return arg;
    if (cmd == sel.render) {
        mock_ctx *c = (mock_ctx *)arg;
        if (c && c->buf && c->w && c->h) {
            /* Paint a visible pixel in the center of the rasterized bitmap so crop succeeds. */
            size_t cx = c->w / 2, cy = c->h / 2;
            uint8_t *px = c->buf + cy * c->bpr + cx * 4;
            px[0] = 0x10; px[1] = 0x20; px[2] = 0xE0; px[3] = 0xFF;
        }
        return 0;
    }
    if (cmd == sel.isKind) {
        void *c = (void *)arg;
        if (!m)
            return 0;
        if (m->cls == c)
            return 1;
        if (c == &cls_tags[C_SHAPE] &&
            (m->cls == &cls_tags[C_RIPPLE_SHAPE] || m->cls == &cls_tags[C_CUSTOM_DRAW_SHAPE] ||
             m->cls == &cls_tags[C_CUSTOM_DISP_SHAPE]))
            return 1;
        if (c == &cls_tags[C_BASE] &&
            (m->cls == &cls_tags[C_SHAPE] || m->cls == &cls_tags[C_RIPPLE_SHAPE] ||
             m->cls == &cls_tags[C_CUSTOM_DRAW_SHAPE] || m->cls == &cls_tags[C_CUSTOM_DISP_SHAPE]))
            return 1;
        return 0;
    }
    return 0;
}

static void init_runtime(void) {
    ca_layer_capture_shutdown();
    memset(&ca, 0, sizeof(ca));
    memset(&sel, 0, sizeof(sel));
    g_upload_ops = g_batch_ops = g_release_ops = g_submit_ops = g_config_ops = 0;
    g_bitmap_ctx_calls = g_copy_calls = g_copy_releases = g_node_frame_reads = 0;
    g_next_disposition = 0;
    g_env_async = NULL;
    g_env_output = NULL;

    ca.msg = (void *)m_msg;
    ca.class_name = m_class_name;
    ca.type_id = m_type_id;
    ca.retain = m_retain;
    ca.release = m_release;
    ca.cg_type = m_cg_tid;
    ca.back_type = m_back_tid;
    ca.surface_type = m_surf_tid;
    ca.ca_surface_type = m_casurf_tid;
    ca.cg_color_type = m_color_tid;
    ca.iw = m_iw;
    ca.ih = m_ih;
    ca.is_mask = m_is_mask;
    ca.bits_per_component = m_bpc;
    ca.bits_per_pixel = m_bpp;
    ca.bitmap_info = m_bitmap_info;
    ca.bytes_per_row = m_bpr;
    ca.image_color_space = m_img_cs;
    ca.color_space_name = m_cs_name;
    ca.data_provider = m_provider;
    ca.provider_copy_data = m_copy_data;
    ca.data_byte_ptr = m_data_ptr;
    ca.data_length = m_data_len;
    ca.is_subimage = m_is_subimage;
    ca.color_space = m_color_space;
    ca.components = m_components;
    ca.values = m_values;
    ca.method_imp = m_method_imp;
    ca.bitmap = m_bitmap;
    ca.ctx_release = m_ctx_release;
    ca.clear = m_clear;
    ca.draw_image = m_draw_image;
    ca.clip_mask = m_clip_mask;
    ca.fill_color = m_fill_color;
    ca.fill = m_fill;
    ca.save_gstate = m_save;
    ca.restore_gstate = m_restore;
    ca.clip = m_clip;
    ca.clip_rect = m_clip_rect;
    ca.set_alpha = m_set_alpha;
    ca.concat_ctm = m_concat_ctm;
    ca.translate = m_translate;
    ca.scale_ctm = m_scale_ctm;
    ca.path_empty = m_path_empty;
    ca.path_rect = m_path_rect;
    ca.path_bounds = m_path_bounds;
    ca.path_elements = m_path_elements;
    ca.copy_path = m_copy_path;
    cache.paths_equal = m_paths_equal;
    ca.add_path = m_add_path;
    ca.draw_path = m_draw_path;

    ca.rgb = &cs_device_rgb;
    ca.srgb_name = &cs_srgb_name;
    ca.base_layer = &cls_tags[C_BASE];
    ca.window_layer = &cls_tags[C_WINDOW];
    ca.ca_window_layer = &cls_tags[C_CA_WINDOW];
    ca.shape_layer = &cls_tags[C_SHAPE];
    ca.backdrop = &cls_tags[C_BACKDROP];
    ca.tinted = &cls_tags[C_TINTED];
    ca.filter_class = &cls_tags[C_FILTER];
    ca.string_class = &cls_tags[C_STRING];
    ca.number_class = &cls_tags[C_NUMBER];
    ca.value_class = &cls_tags[C_VALUE];
    ca.array_class = &cls_tags[C_ARRAY];
    ca.property_animation = &cls_tags[C_PROP_ANIM];
    ca.animation_group = &cls_tags[C_GROUP_ANIM];
    ca.transition_animation = &cls_tags[C_TRANSITION_ANIM];
    ca.gravity_resize = &str_resize;
    ca.curve_circular = &str_circular;
    ca.cg_tid = 10;
    ca.back_tid = 11;
    ca.surface_tid = 12;
    ca.ca_surface_tid = 13;
    ca.cg_color_tid = 90;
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
    sel.copy = (void *)g_copy;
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
    sel.shadowColor = (void *)g_shadow_color;
    sel.shadowRadius = (void *)g_shadow_radius;
    sel.shadowOffset = (void *)g_shadow_offset;
    sel.shadowPath = (void *)g_shadow_path;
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
    sel.display = (void *)g_display;
    sel.delegate = (void *)g_delegate;
    sel.z = (void *)g_z;
    sel.special = (void *)g_special;
    sel.utf8 = (void *)g_utf8;
    sel.keyPath = (void *)g_key_path;
    sel.presentation = (void *)g_presentation;
    sel.path = (void *)g_path;
    sel.fillColor = (void *)g_fill_color;
    sel.strokeColor = (void *)g_stroke_color;
    sel.fillRule = (void *)g_fill_rule;
    sel.lineWidth = (void *)g_line_width;
    sel.strokeStart = (void *)g_stroke_start;
    sel.strokeEnd = (void *)g_stroke_end;
    sel.miterLimit = (void *)g_miter_limit;
    sel.at = (void *)0x101;
    sel.isKind = (void *)0x102;
    sel.animForKey = (void *)0x103;
    sel.drawSelf = (void *)0x104;
    sel.displaySelf = (void *)0x105;
    ca.portal_layer = &cls_tags[C_PORTAL];
}

static w15_obj make_layer(void *cls, const char *name, double x, double y, double w, double h) {
    w15_obj l = {0};
    l.cls = cls;
    l.cname = name;
    l.bounds = (ca_rect){0, 0, w, h};
    l.frame = (ca_rect){x, y, w, h};
    l.xform.cell[0] = l.xform.cell[5] = l.xform.cell[10] = l.xform.cell[15] = 1.0;
    l.sub_xform = l.xform;
    l.cxform = (ca_affine){1, 0, 0, 1, 0, 0};
    l.opacity = 1.0f;
    l.scale = 1.0;
    l.crect = (ca_rect){0, 0, 1, 1};
    l.ccenter = (ca_rect){0, 0, 1, 1};
    l.gravity_str = &str_resize;
    l.corner_curve = &str_circular;
    l.fill_rule = &str_nonzero;
    l.stroke_start = 0.0;
    l.stroke_end = 1.0;
    l.miter_limit = 10.0;
    return l;
}

/* 1. Persistent upload_arena + oversized fallback + shutdown unmap. */
static void test_upload_arena(void) {
    init_runtime();
    assert(!upload_arena && !upload_arena_used);
    assert(reserve_pixels(64 * 64 * 4));
    frame_uploads.active = 1;
    frame_uploads.payload = sizeof(uint32_t);
    uint32_t h1 = 0, h2 = 0;
    assert(upload_texture(64, 64, pixel_buf, &h1));
    uint8_t *arena_ptr = upload_arena;
    assert(arena_ptr != NULL && upload_arena_used == 64 * 64 * 4);
    assert(frame_uploads.copies[0] == NULL);
    assert(upload_texture(64, 64, pixel_buf, &h2));
    assert(upload_arena == arena_ptr && upload_arena_used == 2 * 64 * 64 * 4);
    assert(finish_frame_uploads());
    /* Arena stays mapped across frames, reset via upload_arena_used = 0! */
    assert(upload_arena == arena_ptr && upload_arena_used == 0);

    /* Oversized (> 8 MiB) single texture falls back safely to standalone sys_mmap. */
    size_t big = (size_t)2048 * 1025 * 4; /* ~8.004 MiB > 8 MiB */
    assert(reserve_pixels(big));
    frame_uploads.active = 1;
    frame_uploads.payload = sizeof(uint32_t);
    uint32_t h3 = 0;
    assert(upload_texture(2048, 1025, pixel_buf, &h3));
    assert(frame_uploads.copies[0] != NULL && upload_arena_used == 0);
    assert(finish_frame_uploads());
    assert(upload_arena == arena_ptr);

    ca_layer_capture_shutdown();
    assert(upload_arena == NULL && upload_arena_used == 0);
    puts("w15 1: persistent 8 MiB bump-allocated upload_arena + oversized fallback + shutdown passed");
}

/* 2. Cross-frame LRU hysteresis: Tab A -> Tab B -> Tab A = 0 uploads, plus inline LRU cap. */
static void test_lru_tab_switch_and_cap(void) {
    init_runtime();
    static uint8_t px[16] = {10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255};
    static w15_obj imgs_a[20], imgs_b[20], data_a[20], data_b[20];
    static w15_obj layers_a[20], layers_b[20];
    static w15_obj subs_a = {.cls = &cls_tags[C_ARRAY], .count = 20};
    static w15_obj subs_b = {.cls = &cls_tags[C_ARRAY], .count = 20};

    for (int i = 0; i < 20; ++i) {
        data_a[i] = (w15_obj){.cls = &cls_tags[C_DATA], .bytes = px, .byte_len = 16};
        data_b[i] = (w15_obj){.cls = &cls_tags[C_DATA], .bytes = px, .byte_len = 16};
        imgs_a[i] = (w15_obj){.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 2, .ih = 2,
                              .bpc = 8, .bpp = 32, .bpr = 8, .bitmap_info = 0x2002,
                              .cs = &cs_device_rgb, .data = &data_a[i], .bytes = px};
        imgs_b[i] = (w15_obj){.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 2, .ih = 2,
                              .bpc = 8, .bpp = 32, .bpr = 8, .bitmap_info = 0x2002,
                              .cs = &cs_device_rgb, .data = &data_b[i], .bytes = px};
        layers_a[i] = make_layer(&cls_tags[C_BASE], "CALayer", i * 4, 0, 4, 4);
        layers_a[i].contents = &imgs_a[i];
        layers_b[i] = make_layer(&cls_tags[C_BASE], "CALayer", i * 4, 10, 4, 4);
        layers_b[i].contents = &imgs_b[i];
        subs_a.items[i] = &layers_a[i];
        subs_b.items[i] = &layers_b[i];
    }

    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 400, 400);
    win.bg = &col_white;
    void *roots[1] = {&win};

    /* Tab A: 20 uploads */
    win.subs = &subs_a;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(uploads == 20 && hits == 0 && g_release_ops == 0);

    /* Switch to Tab B: 20 uploads, Tab A retained in LRU (0 releases) */
    win.subs = &subs_b;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(uploads == 20 && hits == 0 && g_release_ops == 0 && resident_textures == 40);

    /* Switch back to Tab A: 0 uploads, 20 hits! */
    win.subs = &subs_a;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(uploads == 0 && hits == 20 && g_release_ops == 0 && resident_textures == 40);

    /* Inline LRU cap stress: 210 new textures on Tab C + 210 on Tab D (> 384 cap!)
     * must NEVER hit "texture-limit" and must keep resident_textures <= CA_LRU_MAX_TEXTURES! */
    static w15_obj cap_imgs[420], cap_data[420], cap_layers[420];
    static w15_obj subs_c = {.cls = &cls_tags[C_ARRAY], .count = 210};
    static w15_obj subs_d = {.cls = &cls_tags[C_ARRAY], .count = 210};
    for (int i = 0; i < 420; ++i) {
        cap_data[i] = (w15_obj){.cls = &cls_tags[C_DATA], .bytes = px, .byte_len = 16};
        cap_imgs[i] = (w15_obj){.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 2, .ih = 2,
                                .bpc = 8, .bpp = 32, .bpr = 8, .bitmap_info = 0x2002,
                                .cs = &cs_device_rgb, .data = &cap_data[i], .bytes = px};
        cap_layers[i] = make_layer(&cls_tags[C_BASE], "CALayer", (i % 50) * 4, (i / 50) * 4, 4, 4);
        cap_layers[i].contents = &cap_imgs[i];
        if (i < 210)
            subs_c.items[i] = &cap_layers[i];
        else
            subs_d.items[i - 210] = &cap_layers[i];
    }
    win.subs = &subs_c;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(resident_textures <= CA_LRU_MAX_TEXTURES);
    win.subs = &subs_d;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(resident_textures <= CA_LRU_MAX_TEXTURES && g_release_ops > 0);

    ca_layer_capture_shutdown();
    puts("w15 2: cross-frame LRU hysteresis (Tab A->B->A = 0 uploads) + 384-handle inline eviction passed");
}

/* 3. CGDataProvider direct BGRA8 fast copy (max_diff == 0) + fallbacks. */
static void test_direct_bgra_fast_copy(void) {
    init_runtime();
    const uint32_t w = 5, h = 4;
    const size_t pad_bpr = w * 4 + 12; /* padded row stride */
    uint8_t src[4 * (5 * 4 + 12)];
    for (size_t i = 0; i < sizeof(src); ++i)
        src[i] = (uint8_t)((i * 37 + 13) & 0xff);
    w15_obj data_ok = {.cls = &cls_tags[C_DATA], .bytes = src, .byte_len = (ptrdiff_t)sizeof(src)};
    w15_obj img_srgb = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = w, .ih = h,
                        .bpc = 8, .bpp = 32, .bpr = pad_bpr, .bitmap_info = 0x2002,
                        .cs = &cs_srgb, .data = &data_ok, .bytes = src};

    ca_texture_key key = {.image = &img_srgb, .multiply = {1, 1, 1, 1}};
    g_bitmap_ctx_calls = 0;
    assert(image_pixels(key, 0, w, h));
    assert(g_bitmap_ctx_calls == 0); /* 0 CGBitmapContextCreate calls! */
    assert(data_ok.refs == 0);       /* CFData released cleanly */
    uint8_t fast_out[5 * 4 * 4];
    memcpy(fast_out, pixel_buf, sizeof(fast_out));

    /* Compare against CGBitmapContext fallback -> max_diff == 0! */
    img_srgb.cs = &cs_p3; /* Display P3 forces CGBitmapContext fallback */
    assert(image_pixels(key, 0, w, h));
    assert(g_bitmap_ctx_calls == 1);
    int max_diff = 0;
    for (size_t i = 0; i < sizeof(fast_out); ++i) {
        int d = (int)fast_out[i] - (int)((uint8_t *)pixel_buf)[i];
        if (d < 0) d = -d;
        if (d > max_diff) max_diff = d;
    }
    assert(max_diff == 0);

    /* 0x2006 opaque BGRX8 (kCGImageAlphaNoneSkipFirst | ByteOrder32Little) fast path:
     * copies B, G, R and forces alpha = 0xFF with 0 CGBitmapContextCreate calls! */
    img_srgb.cs = &cs_srgb;
    img_srgb.bitmap_info = 0x2006;
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 1);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t *sp = src + (size_t)y * pad_bpr + (size_t)x * 4;
            const uint8_t *dp = (const uint8_t *)pixel_buf + ((size_t)y * w + x) * 4;
            assert(dp[0] == sp[0] && dp[1] == sp[1] && dp[2] == sp[2] && dp[3] == 0xFFu);
        }
    }

    /* Non-premul, tinted, swizzle_aaaa, non-identity multiply, and truncated CFData all fall back. */
    img_srgb.cs = &cs_srgb;
    img_srgb.bitmap_info = 0x2004; /* non-premul */
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 2);
    img_srgb.bitmap_info = 0x2002;
    assert(image_pixels(key, 1, w, h) && g_bitmap_ctx_calls == 3); /* tinted */
    key.swizzle_aaaa = 1;
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 4);
    key.swizzle_aaaa = 0;
    key.multiply[0] = 0.5f;
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 5);
    key.multiply[0] = 1.0f;
    data_ok.byte_len = (ptrdiff_t)((h - 1) * pad_bpr + w * 4 - 1); /* 1 byte too short! */
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 6);
    assert(data_ok.refs == 0);
    /* A CGImageCreateWithImageInRect sub-image shares the parent's bytes: draw it. */
    data_ok.byte_len = (ptrdiff_t)sizeof(src);
    g_subimage = 1;
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 7);
    g_subimage = 0;
    assert(image_pixels(key, 0, w, h) && g_bitmap_ctx_calls == 7);

    ca_layer_capture_shutdown();
    puts("w15 3: CGDataProvider direct BGRA8 fast copy (max_diff==0, padded stride & fallbacks) passed");
}

/* 4. O(1)-radius 3-pass sliding box shadow blur + earlier ds=2/ds=4 downsampling. */
static void test_box_blur_and_downsampling(void) {
    init_runtime();
    const uint32_t w = 160, h = 160;
    size_t n = (size_t)w * h;
    uint8_t *alpha = calloc(n, 1);
    float *buf_a = calloc(n, sizeof(float));
    float *buf_b = calloc(n, sizeof(float));
    uint8_t *bgra = calloc(n * 4, 1);
    assert(alpha && buf_a && buf_b && bgra);
    for (uint32_t y = 50; y < 110; ++y)
        for (uint32_t x = 50; x < 110; ++x)
            alpha[y * w + x] = 255;

    const float srgba[4] = {0.2f, 0.4f, 0.8f, 0.5f};
    blur_and_tint_shadow(alpha, buf_a, buf_b, bgra, w, h, 16.0, srgba);
    uint8_t a_center = bgra[(80 * w + 80) * 4 + 3];
    uint8_t a_mid = bgra[(80 * w + 45) * 4 + 3];
    uint8_t a_edge = bgra[(0 * w + 0) * 4 + 3];
    assert(a_center > a_mid && a_mid > a_edge && a_center >= 80 && a_center <= 128 && a_edge <= 2);
    for (size_t i = 0; i < n; ++i) {
        uint8_t a = bgra[4 * i + 3];
        assert(bgra[4 * i + 0] <= a && bgra[4 * i + 1] <= a && bgra[4 * i + 2] <= a);
    }
    /* Small sigma <= 1.0 path also preserves premul & profile. */
    blur_and_tint_shadow(alpha, buf_a, buf_b, bgra, w, h, 0.8, srgba);
    assert(bgra[(80 * w + 80) * 4 + 3] >= 120 && bgra[(0 * w + 0) * 4 + 3] == 0);
    free(alpha); free(buf_a); free(buf_b); free(bgra);

    /* Earlier downsampling in read_shadow(): 600x600 (> 262144 px) gets ds=2 at sigma=6, ds=4 at sigma=12. */
    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 800, 800);
    win.bg = &col_white;
    w15_obj sheet = make_layer(&cls_tags[C_BASE], "CALayer", 100, 100, 600, 600);
    sheet.bg = &col_white;
    sheet.shadow = 1.0f;
    sheet.shadow_color = &col_black_shadow;
    sheet.shadow_radius = 6.0; /* sigma_px = 6 -> ds = 2 */
    w15_obj wsubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&sheet}};
    win.subs = &wsubs;
    ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};
    void *roots[1] = {&win};
    connected = 1;
    cache.epoch = 1;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 800, 800, 1.0));
    /* alpha_cache[0] width should be ~ (600 + 36) / 2 = 318 (ds=2) */
    assert(alpha_cache[0].handle && alpha_cache[0].width <= 330 && alpha_cache[0].width >= 310);

    sheet.shadow_radius = 12.0; /* sigma_px = 12 -> ds = 4 */
    cache.epoch = 2;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 800, 800, 1.0));
    /* alpha_cache[1] width should be ~ (600 + 72) / 4 = 168 (ds=4) */
    assert(alpha_cache[1].handle && alpha_cache[1].width <= 180 && alpha_cache[1].width >= 160);

    ca_layer_capture_shutdown();
    puts("w15 4: O(1)-radius 3-pass sliding box shadow blur + ds=2/ds=4 earlier downsampling passed");
}

/* 5. Post-decline single-walk + lazy [subs copy] + Option A async ca_submit_thread. */
static void test_single_walk_lazy_copy_and_async_submit(void) {
    init_runtime();
    g_env_async = "1"; /* exercise real Option A worker thread + SPSC ring + futex! */

    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 400, 400);
    win.bg = &col_white;
    w15_obj child = make_layer(&cls_tags[C_BASE], "CALayer", 10, 10, 40, 40);
    child.bg = &col_red;
    w15_obj wsubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&child}};
    win.subs = &wsubs;
    void *roots[1] = {&win};

    /* Frame 1: clean container (needsDisplay == 0) -> 0 [subs copy] calls! */
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(g_copy_calls == 0 && g_copy_releases == 0 && g_submit.started == 1);
    ca_submit_sync();
    assert(__atomic_load_n(&g_submit_ops, __ATOMIC_ACQUIRE) == 1);

    /* Dirty container (needsDisplay == 1) -> copies subs and releases cleanly! */
    win.needs_display = 1;
    child.frame.x = 12;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(g_copy_calls == 1 && g_copy_releases == 1);
    win.needs_display = 0;

    /* Transient decline on non-window CATransition sets hold_until_ns; recovery walks ONCE! */
    w15_obj trans = {.cls = &cls_tags[C_TRANSITION_ANIM], .cname = "CATransition"};
    w15_obj anims = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&trans}};
    child.anims = &anims;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(connected && hold_until_ns > 0);
    child.anims = NULL;
    child.frame.x = 14;
    g_now_ns += 500000000LL;
    g_node_frame_reads = 0;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    /* Only 2 layers (win + child) walked ONCE (2 frame reads, NOT 4 from double-walk!). */
    assert(g_node_frame_reads == 2);

    /* Async disposition == 2 -> sets atomic g_submit.need_reconfig -> next frame reconfigures! */
    ca_submit_sync();
    unsigned cfg_before = __atomic_load_n(&g_config_ops, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_next_disposition, 2u, __ATOMIC_RELEASE);
    child.frame.x = 16;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    ca_submit_sync();
    assert(__atomic_load_n(&g_submit.need_reconfig, __ATOMIC_ACQUIRE) == 1u);
    child.frame.x = 18;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(__atomic_load_n(&g_config_ops, __ATOMIC_ACQUIRE) == cfg_before + 1);
    assert(connected);

    /* Mix async submit with OP_UPLOAD_BATCH (image upload syncs before touching socket!). */
    static uint8_t px[16] = {1, 2, 3, 255, 1, 2, 3, 255, 1, 2, 3, 255, 1, 2, 3, 255};
    w15_obj d0 = {.cls = &cls_tags[C_DATA], .bytes = px, .byte_len = 16};
    w15_obj im0 = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 2, .ih = 2,
                   .bpc = 8, .bpp = 32, .bpr = 8, .bitmap_info = 0x2002,
                   .cs = &cs_device_rgb, .data = &d0, .bytes = px};
    child.contents = &im0;
    for (int f = 0; f < 8; ++f) {
        child.frame.x = 20 + f;
        assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    }
    ca_submit_sync();
    assert(__atomic_load_n(&g_submit_ops, __ATOMIC_ACQUIRE) >= 12);

    /* Clean shutdown joins worker thread cleanly. */
    ca_layer_capture_shutdown();
    assert(g_submit.started == 0 && d0.refs == 0);
    puts("w15 5: post-decline single-walk + lazy [subs copy] + Option A async ca_submit_thread passed");
}

/* 6. YouTube MDCLegacyInkLayerForegroundRipple + Reddit CATransition on UIWindowLayer. */
static void test_youtube_ripple_and_reddit_transition(void) {
    init_runtime();
    ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};

    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 400, 400);
    win.bg = &col_white;
    w15_obj rect_path = {.cls = &cls_tags[C_PATH], .path_is_rect = 1, .path_box = {0, 0, 30, 30}};
    w15_obj ripple = make_layer(&cls_tags[C_RIPPLE_SHAPE], "MDCLegacyInkLayerForegroundRipple", 10, 10, 30, 30);
    ripple.path = &rect_path;
    ripple.fill_color = &col_red;
    w15_obj wsubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&ripple}};
    win.subs = &wsubs;
    void *roots[1] = {&win};

    /* YouTube MDCLegacyInkLayerForegroundRipple accepted natively! */
    assert(!ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0));
    assert(scene.header.count == 2 && scene.draws[1].kind == IW_SCENE_SOLID);

    /* Negative: CAShapeLayer subclass overriding drawInContext: or display STILL declines special-layer! */
    ripple.cls = &cls_tags[C_CUSTOM_DRAW_SHAPE];
    ripple.cname = "CustomDrawShapeLayer";
    assert(equal(ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0), "special-layer"));
    ripple.cls = &cls_tags[C_CUSTOM_DISP_SHAPE];
    ripple.cname = "CustomDisplayShapeLayer";
    assert(equal(ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0), "special-layer"));
    ripple.cls = &cls_tags[C_RIPPLE_SHAPE];
    ripple.cname = "MDCLegacyInkLayerForegroundRipple";

    /* Reddit CATransition on UIWindowLayer & CAWindowLayer accepted via committed-model pose! */
    w15_obj trans = {.cls = &cls_tags[C_TRANSITION_ANIM], .cname = "CATransition"};
    w15_obj anims = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&trans}};
    win.anims = &anims;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0));
    assert(scene.header.count == 2);
    win.cls = &cls_tags[C_CA_WINDOW];
    win.cname = "CAWindowLayer";
    assert(!ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0));
    win.cls = &cls_tags[C_WINDOW];
    win.cname = "UIWindowLayer";

    /* Negative: unknown non-transition CAAnimation on UIWindowLayer still declines! */
    w15_obj unk = {.cls = &cls_tags[C_UNKNOWN_ANIM], .cname = "CustomMysteryAnimation"};
    w15_obj unk_anims = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&unk}};
    win.anims = &unk_anims;
    assert(equal(ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0), "presentation-animation"));
    win.anims = NULL;

    /* Negative: CATransition on non-window CALayer still declines! */
    w15_obj plain = make_layer(&cls_tags[C_BASE], "CALayer", 0, 0, 20, 20);
    plain.bg = &col_red;
    plain.anims = &anims;
    wsubs.items[0] = &plain;
    assert(equal(ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0), "presentation-animation"));

    /* Telegram 13.5 ShimmerEffectForegroundView (overlayBlendMode) & blend modes container rasterization
     * + transform.rotation{,.x,.y,.z} ANIM_GEOMETRY classification! */
    static const char *const rot_kps[] = {
        "transform.rotation", "transform.rotation.x", "transform.rotation.y", "transform.rotation.z"
    };
    for (unsigned i = 0; i < 4; ++i) {
        w15_obj kp = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = rot_kps[i]};
        w15_obj pa = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CABasicAnimation", .key_path = &kp};
        w15_obj pk = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&pa}};
        w15_obj spinner = make_layer(&cls_tags[C_BASE], "CALayer", 10, 10, 20, 20);
        spinner.bg = &col_red;
        spinner.anims = &pk;
        w15_obj spose = spinner;
        spinner.presentation = &spose;
        wsubs.items[0] = &spinner;
        assert(!ca_scene_build(&scene, &reader, roots, 1, 400, 400, 1.0));
        assert(scene.header.count == 2);
    }

    static const char *const blend_modes[] = {
        "destOut", "overlayBlendMode", "screenBlendMode", "softLightBlendMode", "plusL", "plusD"
    };
    for (unsigned i = 0; i < 6; ++i) {
        w15_obj bm = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = blend_modes[i]};
        w15_obj fg = make_layer(&cls_tags[C_BASE], "CALayer", 0, 0, 40, 20);
        fg.composite = &bm;
        w15_obj container = make_layer(&cls_tags[C_BASE], "CALayer", 10, 10, 40, 20);
        w15_obj csubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&fg}};
        container.subs = &csubs;
        wsubs.items[0] = &container;
        /* Without rasterizer, non-root container declines compositing-filter; with rasterizer enabled,
         * has_raster_blend_child() routes it to raster_subtree("compositing-filter", ...)! */
        assert(has_raster_blend_child(&csubs, 1) == 1);
    }
    w15_obj mul_bm = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "multiplyBlendMode"};
    w15_obj mul_fg = make_layer(&cls_tags[C_BASE], "CALayer", 0, 0, 40, 20);
    mul_fg.composite = &mul_bm;
    w15_obj mul_subs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&mul_fg}};
    assert(has_raster_blend_child(&mul_subs, 1) == 0);

    ca_layer_capture_shutdown();
    puts("w15 6: YouTube ripple + Reddit UIWindowLayer CATransition + Telegram overlayBlendMode + transform.rotation* passed");
}

/* 7. Wave 19: navbar transform.scale (m33/m43), static contentsTransform, sub-image
 * fast-copy guard, CAShapeLayer strokeStart/strokeEnd + tight stroke raster, & CA_CLS_PORTAL. */
static void test_w19_navbar_scale_and_shapes(void) {
    init_runtime();
    sel.render = (void *)0x106;
    ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};
    connected = 1;
    cache.epoch = 1;

    /* 7a. Navbar icon with transform.scale (uniform 3D m11=m22=m33=0.75 + m43=2.0),
     * contentsScale=3.0, contentsGravity="center", 66x66 px icon in 22x22 pt bounds.
     * Previously diag_transform rejected m33!=1.0 and snapped back to modelLayer! */
    static uint8_t icon_px[66 * 66 * 4];
    memset(icon_px, 0xCC, sizeof(icon_px));
    w15_obj icon_data = {.cls = &cls_tags[C_DATA], .bytes = icon_px, .byte_len = (ptrdiff_t)sizeof(icon_px)};
    w15_obj icon_img = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 66, .ih = 66,
                        .bpc = 8, .bpp = 32, .bpr = 66 * 4, .bitmap_info = 0x2002,
                        .cs = &cs_srgb, .data = &icon_data, .bytes = icon_px};
    w15_obj str_center = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "center"};
    w15_obj kp_scale = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "transform.scale"};
    w15_obj anim_scale = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CASpringAnimation", .key_path = &kp_scale};
    w15_obj icon_anims = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&anim_scale}};

    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &col_white;
    w15_obj icon = make_layer(&cls_tags[C_BASE], "CALayer", 320, 44, 22, 22);
    icon.contents = &icon_img;
    icon.scale = 3.0;
    icon.gravity_str = &str_center;
    icon.anims = &icon_anims;
    w15_obj icon_pose = icon;
    /* Uniform 3D scale 0.75 centered at anchorPoint (0.5, 0.5) -> frame is 16.5x16.5 at (322.75, 46.75) */
    icon_pose.xform.cell[0] = 0.75;
    icon_pose.xform.cell[5] = 0.75;
    icon_pose.xform.cell[10] = 0.75; /* m33 = 0.75! */
    icon_pose.xform.cell[14] = 2.0;  /* m43 = 2.0! */
    icon_pose.frame = (ca_rect){322.75, 46.75, 16.5, 16.5};
    icon.presentation = &icon_pose;

    w15_obj wsubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&icon}};
    win.subs = &wsubs;
    void *roots[1] = {&win};
    assert(!ca_scene_build(&scene, &reader, roots, 1, 1080, 2400, 3.0));
    assert(scene.header.count == 2);
    /* Exact 1x scaled size: 16.5 * 3 = 49.5 px (NOT 66 px model snap, NOT 37.125 px double-scale!) */
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(scene.draws[1].dst[2] > 49.4f && scene.draws[1].dst[2] < 49.6f);
    assert(scene.draws[1].dst[3] > 49.4f && scene.draws[1].dst[3] < 49.6f);

    /* Negative: singular m33 == 0 or perspective m34 != 0 still rejected by diag_transform(). */
    ca_transform bad_m33 = icon_pose.xform;
    bad_m33.cell[10] = 0.0;
    assert(!diag_transform(bad_m33, 0));
    ca_transform bad_m34 = icon_pose.xform;
    bad_m34.cell[11] = -0.002;
    assert(!diag_transform(bad_m34, 0));

    /* 7b. Static (non-animated, non-nine-slice) non-identity contentsTransform (RTL flip)
     * must NOT be silently dropped by gravity(). */
    icon.anims = NULL;
    icon.presentation = NULL;
    icon.cxform = (ca_affine){-1.0, 0.0, 0.0, 1.0, 22.0, 0.0};
    ++cache.epoch;
    g_bitmap_ctx_calls = 0;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 1080, 2400, 3.0));
    assert(g_bitmap_ctx_calls == 1); /* routed through transformed_contents_texture()! */
    assert(scene.draws[1].kind == IW_SCENE_TEXTURE);
    icon.cxform = (ca_affine){1.0, 0.0, 0.0, 1.0, 0.0, 0.0};

    /* 7c. image_pixels() sub-image guard: an atlas sub-image with parent bpr >> w*4 or
     * len >> h*bpr must fall back to CGBitmapContextCreate instead of reading atlas (0,0). */
    static uint8_t atlas_px[64 * 64 * 4];
    w15_obj atlas_data = {.cls = &cls_tags[C_DATA], .bytes = atlas_px, .byte_len = (ptrdiff_t)sizeof(atlas_px)};
    w15_obj sub_img = {.cls = &cls_tags[C_IMAGE], .tid = 10, .iw = 8, .ih = 8,
                       .bpc = 8, .bpp = 32, .bpr = 64 * 4, /* parent atlas stride = 256, wait row=32 -> bpr=256 <= max_bpr=256, len=16384 > max_len */
                       .bitmap_info = 0x2002, .cs = &cs_srgb, .data = &atlas_data, .bytes = atlas_px};
    ca_texture_key skey = {.image = &sub_img, .multiply = {1, 1, 1, 1}};
    g_bitmap_ctx_calls = 0;
    assert(image_pixels(skey, 0, 8, 8));
    assert(g_bitmap_ctx_calls == 1); /* fell back safely! */

    /* 7d. CAShapeLayer subclasses: strokeEnd <= strokeStart skips shape-active-stroke natively,
     * and active stroke on unclipped leaf bounds raster_subtree() to tight path+stroke box! */
    w15_obj spinner_path = {.cls = &cls_tags[C_PATH], .path_is_rect = 1, .path_box = {0, 0, 24, 24}};
    w15_obj spinner = make_layer(&cls_tags[C_RIPPLE_SHAPE], "LoadingSpinner", 100, 200, 24, 24);
    spinner.path = &spinner_path;
    spinner.fill_color = &col_red;
    spinner.stroke_color = &col_white;
    spinner.line_width = 2.0;
    spinner.stroke_start = 0.0;
    spinner.stroke_end = 0.0; /* zero-length stroke -> native GPU draw, 0 raster fallbacks! */
    wsubs.items[0] = &spinner;
    ++cache.epoch;
    assert(!ca_scene_build_with_raster(&scene, &reader, roots, 1, 1080, 2400, 3.0, raster_subtree));
    assert(scene.fallbacks == 0 && scene.header.count == 2);

    /* Animated strokeStart/strokeEnd on presentationLayer (0.0 -> 0.75): triggers
     * raster_subtree("shape-active-stroke") with TIGHT bounding box (<< 1080x2400)! */
    w15_obj kp_se = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "strokeEnd"};
    w15_obj anim_se = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CABasicAnimation", .key_path = &kp_se};
    w15_obj sp_anims = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&anim_se}};
    spinner.anims = &sp_anims;
    w15_obj sp_pose = spinner;
    sp_pose.stroke_start = 0.0;
    sp_pose.stroke_end = 0.75;
    sp_pose.miter_limit = 4.0;
    spinner.presentation = &sp_pose;
    ++cache.epoch;
    g_last_bitmap_w = g_last_bitmap_h = 0;
    assert(!ca_scene_build_with_raster(&scene, &reader, roots, 1, 1080, 2400, 3.0, raster_subtree));
    assert(scene.fallbacks == 1);
    /* Tight box: (24 + 2*(2*4+2)) * 3 = 132x132 px, NOT 1080x2400! */
    assert(g_last_bitmap_w > 0 && g_last_bitmap_w <= 160);
    assert(g_last_bitmap_h > 0 && g_last_bitmap_h <= 160);

    /* 7e. CA_CLS_PORTAL cache consistency in classify_rect_mask(). */
    store_class_flags(&cls_tags[C_PORTAL], CA_CLS_COMPUTED | CA_CLS_PORTAL);
    w15_obj portal_mask = make_layer(&cls_tags[C_PORTAL], "CAPortalLayer", 0, 0, 40, 40);
    portal_mask.bg = &col_white;
    ca_node mask_node = {0};
    classify_rect_mask(&portal_mask, &mask_node);
    assert(mask_node.mask_is_rect == 0); /* portal mask must NOT be folded as a plain rect! */

    ca_layer_capture_shutdown();
    puts("w19 7: navbar transform.scale(m33/m43), static contentsTransform, subimage guard, strokeStart/End & tight stroke raster, CA_CLS_PORTAL passed");
}

/* 8. Live zeus sheet/segment lag: translation- & opacity-invariant shadow cache,
 * layer-anchored continuous coverage, and inline rounded clip for huge/animating sheets. */
static void test_w21_sheet_segment_shadow_cache(void) {
    init_runtime();
    static w15_obj str_continuous = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "continuous"};
    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 360, 800);
    win.bg = &col_white;
    w15_obj sheet = make_layer(&cls_tags[C_BASE], "UIDropShadowView", 0, 100.1, 360, 700);
    sheet.bg = &col_white;
    sheet.shadow = 1.0f;
    sheet.shadow_color = &col_black_shadow;
    sheet.shadow_radius = 10.0;
    w15_obj wsubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&sheet}};
    win.subs = &wsubs;
    ca_scene_reader reader = {read_node, child_at, z_position, read_paint, release_children};
    void *roots[1] = {&win};
    connected = 1;

    /* a) Fractional slides reuse the same shadow bitmap. */
    ++cache.epoch;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 1080, 2400, 3.0));
    assert(scene.header.count == 3 && scene.draws[1].kind == IW_SCENE_TEXTURE);
    uint32_t tex = scene.draws[1].texture;
    unsigned ups = g_upload_ops;
    const double ys[] = {100.47, 101.83, 150.29, 100.1};
    for (unsigned i = 0; i < 4; ++i) {
        sheet.frame.y = ys[i];
        ++cache.epoch;
        assert(!ca_scene_build(&scene, &reader, roots, 1, 1080, 2400, 3.0));
        assert(g_upload_ops == ups && scene.draws[1].texture == tex);
        float want_y = (float)(ys[i] * 3.0 - 90.0);
        assert(fabsf(scene.draws[1].dst[1] - want_y) < 0.01f);
    }

    /* b) shadowOpacity animation modulates draw opacity with 0 re-uploads. */
    const float ops[] = {0.05f, 0.15f, 0.30f, 0.02f};
    for (unsigned i = 0; i < 4; ++i) {
        sheet.shadow = ops[i];
        ++cache.epoch;
        assert(!ca_scene_build(&scene, &reader, roots, 1, 1080, 2400, 3.0));
        assert(g_upload_ops == ups && scene.draws[1].texture == tex);
        assert(fabsf(scene.draws[1].opacity - 0.5f * ops[i]) < 1e-4f);
    }
    sheet.shadow = 0.0f;

    /* c) Huge continuous-corner sheet in live mode: inline rounded clip, no mask upload. */
    sheet.radius = 10.0;
    sheet.clips = 1;
    sheet.corner_curve = &str_continuous;
    for (unsigned i = 0; i < 3; ++i) {
        sheet.frame.y = ys[i];
        ++cache.epoch;
        assert(!ca_scene_build_with_raster(&scene, &reader, roots, 1, 1080, 2400, 3.0, raster_subtree));
        assert(scene.path_clips == 0 && g_upload_ops == ups);
        for (uint32_t k = 0; k < scene.header.count; ++k)
            assert(scene.draws[k].kind != IW_SCENE_BEGIN_CLIP);
    }

    ca_layer_capture_shutdown();
    puts("w21 8: fractional/opacity-invariant shadow cache, inline huge-sheet clip passed");
}

/* 9. W24 / Astra Rank #2: animation observation propagation from ca_layer_capture. */
static void test_w24_animation_observation(void) {
    init_runtime();
    g_env_async = "0";
    w15_obj win = make_layer(&cls_tags[C_WINDOW], "UIWindowLayer", 0, 0, 400, 400);
    win.bg = &col_white;
    w15_obj child = make_layer(&cls_tags[C_BASE], "CALayer", 10, 10, 40, 40);
    child.bg = &col_red;
    w15_obj wsubs = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&child}};
    win.subs = &wsubs;
    void *roots[1] = {&win};

    int seen = -1, complete = -1;
    /* Clean visible tree, no animations: complete=1, seen=0. */
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 1 && seen == 0 && complete == 1);

    /* Unchanged clean tree (dedup returns 0): still complete=1, seen=0. */
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 1 && seen == 0 && complete == 1);

    /* Active supported animation on child: complete=1, seen=1. */
    w15_obj kp = {.cls = &cls_tags[C_STRING], .cname = "NSString", .utf8 = "opacity"};
    w15_obj pa = {.cls = &cls_tags[C_PROP_ANIM], .cname = "CABasicAnimation", .key_path = &kp};
    w15_obj pk = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&pa}};
    w15_obj cpose = child;
    cpose.opacity = 0.5f;
    child.anims = &pk;
    child.presentation = &cpose;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 1 && seen == 1 && complete == 1);

    /* Animation ends (scene returns to unchanged or changed): complete=1, seen=0. */
    child.anims = NULL;
    child.presentation = NULL;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 1 && seen == 0 && complete == 1);
    /* Second tick unchanged: still complete=1, seen=0. */
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 1 && seen == 0 && complete == 1);

    /* Hidden layer skips animationKeys/children -> complete=0. */
    child.hidden = 1;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 1);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 0 && complete == 0);
    child.hidden = 0;

    /* Zero-opacity layer skips children -> complete=0. */
    child.opacity = 0.0f;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 0 && complete == 0);
    child.opacity = 1.0f;

    /* Clipped offscreen container skips subtree -> complete=0. */
    child.clips = 1;
    child.frame = (ca_rect){500, 500, 40, 40};
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 0 && complete == 0);
    child.clips = 0;
    child.frame = (ca_rect){10, 10, 40, 40};

    /* Portal layer -> complete=0. */
    w15_obj portal = make_layer(&cls_tags[C_PORTAL], "CAPortalLayer", 0, 0, 40, 40);
    wsubs.items[0] = &portal;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 0 && complete == 0);

    /* Declined capture -> complete=0, seen=0. */
    w15_obj trans = {.cls = &cls_tags[C_TRANSITION_ANIM], .cname = "CATransition"};
    w15_obj tanims = {.cls = &cls_tags[C_ARRAY], .count = 1, .items = {&trans}};
    child.anims = &tanims;
    wsubs.items[0] = &child;
    assert(ca_layer_capture(NULL, roots, 1, 400, 400, 1.0) == 0);
    assert(ca_layer_capture_animation_observation(&seen, &complete) == 0 && seen == 0 && complete == 0);
    child.anims = NULL;

    ca_layer_capture_shutdown();
    puts("w24 9: animation observation (complete/seen/hidden/zero-opacity/clipped/portal/declined) passed");
}

int main(void) {
    test_upload_arena();
    test_lru_tab_switch_and_cap();
    test_direct_bgra_fast_copy();
    test_box_blur_and_downsampling();
    test_single_walk_lazy_copy_and_async_submit();
    test_youtube_ripple_and_reddit_transition();
    test_w19_navbar_scale_and_shapes();
    test_w21_sheet_segment_shadow_cache();
    test_w24_animation_observation();
    puts("wave15+19+24 fastpath: all 9 suites passed");
    return 0;
}
