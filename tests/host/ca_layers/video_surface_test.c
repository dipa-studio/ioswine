/* SPDX-License-Identifier: MIT
 * Host regression for video surfaces in ca_layer_capture:
 *   1. 2-plane NV12 IOSurfaces ('420v' limited range and '420f' full range)
 *   2. CAImageQueue contents: empty queue (no decline), populated queue -> IOSurface upload. */
#define CA_LAYER_CAPTURE_TEST 1
#define CA_LAYER_TYPED_GETTERS 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { CLS_LAYER = 1, CLS_SURF = 2, CLS_IQ = 3, CLS_STRING = 4 };
static int classes[8];

typedef struct mock_obj {
    unsigned cls, refs;
    uint32_t fmt, seed, sid;
    uint32_t w, h, y_stride, uv_stride;
    size_t uv_off, alloc_size;
    uint8_t *buf;
    struct mock_obj *iq_surface;
} mock_obj;

static uint8_t last_upload[64 * 64 * 4];
static uint32_t last_w, last_h;
static unsigned next_handle = 1, upload_count;

static void *t_retain(void *p) { if (p) ++((mock_obj *)p)->refs; return p; }
static void t_release(void *p) { assert(p && ((mock_obj *)p)->refs); --((mock_obj *)p)->refs; }
static size_t t_type_id(void *p) { return ((mock_obj *)p)->cls; }
static size_t t_cg_type(void) { return 90; }
static size_t t_back_type(void) { return 91; }
static size_t t_surface_type(void) { return CLS_SURF; }
static size_t t_ca_surface_type(void) { return 92; }
static size_t t_image_queue_type(void) { return CLS_IQ; }
static void *t_iq_copy_last(void *iq) {
    mock_obj *s = ((mock_obj *)iq)->iq_surface;
    return s ? t_retain(s) : NULL;
}
static int t_lock(void *s, uint32_t opts, uint32_t *seed) {
    (void)opts;
    if (seed) *seed = ((mock_obj *)s)->seed;
    return 0;
}
static int t_unlock(void *s, uint32_t opts, uint32_t *seed) { (void)s; (void)opts; (void)seed; return 0; }
static uint32_t t_get_seed(void *s) { return ((mock_obj *)s)->seed; }
static uint32_t t_sid(void *s) { return ((mock_obj *)s)->sid; }
static uint32_t t_format(void *s) { return ((mock_obj *)s)->fmt; }
static uint32_t t_comp(void *s, size_t p) { (void)s; (void)p; return 0; }
static size_t t_planes(void *s) {
    uint32_t f = ((mock_obj *)s)->fmt;
    return (f == 0x34323076u || f == 0x34323066u) ? 2 : 1;
}
static size_t t_sw(void *s, size_t p) { return p ? ((mock_obj *)s)->w / 2 : ((mock_obj *)s)->w; }
static size_t t_sh(void *s, size_t p) { return p ? ((mock_obj *)s)->h / 2 : ((mock_obj *)s)->h; }
static size_t t_stride(void *s, size_t p) { return p ? ((mock_obj *)s)->uv_stride : ((mock_obj *)s)->y_stride; }
static size_t t_bpe(void *s, size_t p) { (void)s; return p ? 2 : 1; }
static size_t t_off(void *s, size_t p) { return p ? ((mock_obj *)s)->uv_off : 0; }
static size_t t_alloc(void *s) { return ((mock_obj *)s)->alloc_size; }
static void *t_plane(void *s, size_t p) {
    mock_obj *o = s;
    return p ? (o->buf + o->uv_off) : o->buf;
}
static const char *t_class_name(void *p) { (void)p; return "AVSampleBufferDisplayLayer"; }

/* Minimal typed getter stubs for read_contents(). */
static mock_obj str_resize = {.cls = CLS_STRING, .refs = 99};
static void *g_null_ptr(void *p, void *s) { (void)p; (void)s; return NULL; }
static void *g_gravity_resize(void *p, void *s) { (void)p; (void)s; return &str_resize; }
static void *g_utf8(void *p, void *s) { (void)p; (void)s; return (void *)"resize"; }
static unsigned char g_zero_u8(void *p, void *s) { (void)p; (void)s; return 0; }
static ca_rect g_unit_rect(void *p, void *s) { (void)p; (void)s; return (ca_rect){0, 0, 1, 1}; }
static ca_affine g_ident_affine(void *p, void *s) { (void)p; (void)s; return (ca_affine){1, 0, 0, 1, 0, 0}; }
static double g_one_double(void *p, void *s) { (void)p; (void)s; return 1.0; }
static uintptr_t t_msg(void *p, void *s, void *arg) {
    if (p && s == sel.isKind) return arg == &classes[((mock_obj *)p)->cls];
    return 0;
}

int ca_layer_upload(uint32_t w, uint32_t h, const void *pixels, uint32_t *out_handle) {
    size_t bytes = (size_t)w * h * 4u;
    assert(bytes <= sizeof(last_upload));
    memcpy(last_upload, pixels, bytes);
    last_w = w; last_h = h;
    *out_handle = next_handle++;
    ++upload_count;
    return 1;
}
int ca_layer_release(uint32_t handle) { (void)handle; return 1; }
int ca_layer_register_matrix(const float coeff[20], uint32_t *out) { (void)coeff; (void)out; return 0; }
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *out) { (void)mat; (void)out; return 0; }
void ca_layer_disconnect(void) {}

static void setup_ca(void) {
    memset(&ca, 0, sizeof(ca));
    memset(&sel, 0, sizeof(sel));
    memset(&cache, 0, sizeof(cache));
    ca.ready = 1;
    ca.msg = (void *)t_msg;
    ca.retain = t_retain;
    ca.release = t_release;
    ca.type_id = t_type_id;
    ca.class_name = t_class_name;
    ca.cg_type = t_cg_type;
    ca.back_type = t_back_type;
    ca.surface_type = t_surface_type;
    ca.ca_surface_type = t_ca_surface_type;
    ca.image_queue_type = t_image_queue_type;
    ca.image_queue_copy_last = t_iq_copy_last;
    ca.lock = t_lock;
    ca.unlock = t_unlock;
    ca.get_seed = t_get_seed;
    ca.surface_id = t_sid;
    ca.format = t_format;
    ca.compression = t_comp;
    ca.planes = t_planes;
    ca.sw = t_sw;
    ca.sh = t_sh;
    ca.stride = t_stride;
    ca.bpe = t_bpe;
    ca.offset = t_off;
    ca.alloc_size = t_alloc;
    ca.plane = t_plane;
    ca.cg_tid = t_cg_type();
    ca.back_tid = t_back_type();
    ca.surface_tid = t_surface_type();
    ca.ca_surface_tid = t_ca_surface_type();
    ca.image_queue_tid = t_image_queue_type();
    ca.string_class = &classes[CLS_STRING];
    ca.tinted = &classes[7];
    sel.mult = (void *)g_null_ptr;
    sel.swizzle = (void *)g_null_ptr;
    sel.gravity = (void *)g_gravity_resize;
    sel.utf8 = (void *)g_utf8;
    sel.literalContentsCenter = (void *)g_zero_u8;
    sel.isKind = &sel.isKind;
    sel.rect = (void *)g_unit_rect;
    sel.center = (void *)g_unit_rect;
    sel.contentsTransform = (void *)g_ident_affine;
    sel.scale = (void *)g_one_double;
    sel.delegate = (void *)g_null_ptr;
    sel.cls = (void *)g_null_ptr;
    cache.epoch = 1;
    connected = 1;
}

int main(void) {
    setup_ca();
    mock_obj layer = {.cls = CLS_LAYER, .refs = 1};
    ca_node node = {.frame = {0, 0, 4, 4}, .bounds = {0, 0, 4, 4}, .sx = 1, .sy = 1, .opacity = 1};
    float mult[4] = {1, 1, 1, 1};

    /* 1. 420v (BT.601 limited) pure red (Y=81, U=90, V=240) -> BGRA ~(0, 0, 255, 255). */
    uint8_t nv12_buf[16 * 4 + 16 * 2];
    memset(nv12_buf, 81, 16 * 4);
    for (size_t i = 0; i < 16 * 2; i += 2) { nv12_buf[64 + i] = 90; nv12_buf[64 + i + 1] = 240; }
    mock_obj surf_420v = {
        .cls = CLS_SURF, .refs = 1, .fmt = 0x34323076u, .seed = 1, .sid = 10,
        .w = 4, .h = 4, .y_stride = 16, .uv_stride = 16, .uv_off = 64, .alloc_size = sizeof(nv12_buf),
        .buf = nv12_buf,
    };
    ca_paint paint = {0};
    const char *err = read_contents(&layer, &layer, &node, 0, &surf_420v, &paint, 0, mult);
    assert(err == NULL && paint.texture != 0 && upload_count == 1 && last_w == 4 && last_h == 4);
    assert(last_upload[0] <= 2 && last_upload[1] <= 2 && last_upload[2] >= 253 && last_upload[3] == 255);

    /* 2. 420f (full range) pure white (Y=255, U=128, V=128) -> BGRA (255, 255, 255, 255). */
    uint8_t nv12_full[16 * 4 + 16 * 2];
    memset(nv12_full, 255, 16 * 4);
    memset(nv12_full + 64, 128, 16 * 2);
    mock_obj surf_420f = {
        .cls = CLS_SURF, .refs = 1, .fmt = 0x34323066u, .seed = 1, .sid = 11,
        .w = 4, .h = 4, .y_stride = 16, .uv_stride = 16, .uv_off = 64, .alloc_size = sizeof(nv12_full),
        .buf = nv12_full,
    };
    paint = (ca_paint){0};
    err = read_contents(&layer, &layer, &node, 0, &surf_420f, &paint, 0, mult);
    assert(err == NULL && paint.texture != 0 && upload_count == 2);
    assert(last_upload[0] == 255 && last_upload[1] == 255 && last_upload[2] == 255 && last_upload[3] == 255);

    /* 3. Empty CAImageQueue -> no decline, no texture. */
    mock_obj iq = {.cls = CLS_IQ, .refs = 1, .iq_surface = NULL};
    paint = (ca_paint){0};
    err = read_contents(&layer, &layer, &node, 0, &iq, &paint, 0, mult);
    assert(err == NULL && paint.texture == 0 && upload_count == 2);

    /* 4. Populated CAImageQueue -> resolves IOSurface and uploads texture without leaking refs. */
    surf_420v.seed = 2; /* bump seed to trigger fresh upload */
    iq.iq_surface = &surf_420v;
    paint = (ca_paint){0};
    err = read_contents(&layer, &layer, &node, 0, &iq, &paint, 0, mult);
    assert(err == NULL && paint.texture != 0 && upload_count == 3);
    /* Surface refcount: original 1 + 1 held by cache entry. */
    reset_session();
    assert(surf_420v.refs == 1 && surf_420f.refs == 1 && iq.refs == 1);
    puts("video_surface_test: 420v/420f NV12 + empty/populated CAImageQueue passed");
    return 0;
}
