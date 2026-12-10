/* WebKit RemoteLayerBackingStore tiles on an extended-color screen are
 * 'w30r' (opaque) or 'b3a8' (BGR10_XR plane + A8 plane) IOSurfaces. The
 * fast path must accept and convert them instead of declining with
 * "surface-format" and rasterizing the whole web view subtree. */
#define CA_LAYER_CAPTURE_TEST 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int ca_layer_upload(uint32_t w, uint32_t h, const void *p, uint32_t *handle) {
    (void)w, (void)h, (void)p;
    *handle = 1;
    return 1;
}
void ca_layer_disconnect(void) {}
int ca_layer_register_matrix(const float coeff[20], uint32_t *handle) {
    (void)coeff, (void)handle;
    return 0;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle) {
    (void)mat, (void)handle;
    return 0;
}
int ca_layer_release(uint32_t handle) {
    (void)handle;
    return 1;
}

enum { W = 3, H = 2, PITCH0 = 16, PITCH1 = 4 };
typedef struct {
    uint32_t fmt;
    size_t planes, bpe1, w1, comp1;
    unsigned char bytes[PITCH0 * H + PITCH1 * H];
} fixture;

static uint32_t f_format(void *s) { return ((fixture *)s)->fmt; }
static uint32_t f_compression(void *s, size_t i) { return i ? (uint32_t)((fixture *)s)->comp1 : 0; }
static size_t f_planes(void *s) { return ((fixture *)s)->planes; }
static size_t f_sw(void *s, size_t i) { return i ? ((fixture *)s)->w1 : W; }
static size_t f_sh(void *s, size_t i) { (void)s, (void)i; return H; }
static size_t f_stride(void *s, size_t i) { (void)s; return i ? PITCH1 : PITCH0; }
static size_t f_bpe(void *s, size_t i) { return i ? ((fixture *)s)->bpe1 : 4; }
static size_t f_offset(void *s, size_t i) { (void)s; return i ? PITCH0 * H : 0; }
static size_t f_alloc(void *s) { return sizeof(((fixture *)s)->bytes); }
static void *f_plane(void *s, size_t i) { return ((fixture *)s)->bytes + f_offset(s, i); }

static void put_xr(fixture *f, unsigned x, unsigned y, uint32_t r, uint32_t g, uint32_t b) {
    uint32_t v = b | g << 10 | r << 20;
    unsigned char *p = f->bytes + y * PITCH0 + x * 4;
    p[0] = (unsigned char)v, p[1] = (unsigned char)(v >> 8), p[2] = (unsigned char)(v >> 16), p[3] = (unsigned char)(v >> 24);
}

static const unsigned char *px(unsigned x, unsigned y) { return (const unsigned char *)pixel_buf + (y * W + x) * 4; }

int main(void) {
    ca.format = f_format;
    ca.compression = f_compression;
    ca.planes = f_planes;
    ca.sw = f_sw;
    ca.sh = f_sh;
    ca.stride = f_stride;
    ca.bpe = f_bpe;
    ca.offset = f_offset;
    ca.alloc_size = f_alloc;
    ca.plane = f_plane;

    assert(xr10_to_8(0) == 0 && xr10_to_8(384) == 0 && xr10_to_8(894) == 255 && xr10_to_8(1023) == 255);
    assert(xr10_to_8(639) == 128 && xr10_to_8(386) == 1);

    fixture f;
    memset(&f, 0xa5, sizeof(f)); /* poison row padding */
    f.fmt = SURFACE_W30R, f.planes = 0, f.bpe1 = 0, f.w1 = W, f.comp1 = 0;
    put_xr(&f, 0, 0, 894, 384, 384);  /* red */
    put_xr(&f, 1, 0, 384, 894, 384);  /* green */
    put_xr(&f, 2, 0, 384, 384, 894);  /* blue */
    put_xr(&f, 0, 1, 1023, 200, 639); /* extended / negative values clamp */
    put_xr(&f, 1, 1, 894, 894, 894);
    put_xr(&f, 2, 1, 384, 384, 384);
    f.bytes[1 * PITCH0 + 3] |= 0xc0; /* the two padding bits are ignored */
    assert(surface_format_supported(&f));
    assert(surface_pixels(&f, W, H));
    const unsigned char red[4] = {0, 0, 255, 255}, green[4] = {0, 255, 0, 255}, blue[4] = {255, 0, 0, 255};
    const unsigned char odd[4] = {128, 0, 255, 255}, white[4] = {255, 255, 255, 255}, black[4] = {0, 0, 0, 255};
    assert(!memcmp(px(0, 0), red, 4) && !memcmp(px(1, 0), green, 4) && !memcmp(px(2, 0), blue, 4));
    assert(!memcmp(px(0, 1), odd, 4) && !memcmp(px(1, 1), white, 4) && !memcmp(px(2, 1), black, 4));

    /* 'b3a8': alpha from the A8 plane; premultiplied colors stay <= alpha. */
    f.fmt = SURFACE_B3A8, f.planes = 2, f.bpe1 = 1;
    unsigned char *a = f.bytes + PITCH0 * H;
    a[0] = 255, a[1] = 128, a[2] = 0;
    a[PITCH1 + 0] = 64, a[PITCH1 + 1] = 255, a[PITCH1 + 2] = 255;
    put_xr(&f, 1, 0, 384, 639, 384); /* green premultiplied by 0.5 */
    put_xr(&f, 2, 0, 384, 384, 384);
    assert(surface_format_supported(&f));
    assert(surface_pixels(&f, W, H));
    const unsigned char a0[4] = {0, 0, 255, 255}, a1[4] = {0, 128, 0, 128}, a2[4] = {0, 0, 0, 0};
    const unsigned char a3[4] = {64, 0, 64, 64};
    assert(!memcmp(px(0, 0), a0, 4) && !memcmp(px(1, 0), a1, 4) && !memcmp(px(2, 0), a2, 4));
    assert(!memcmp(px(0, 1), a3, 4) && !memcmp(px(1, 1), white, 4) && !memcmp(px(2, 1), black, 4));

    /* Malformed biplanar layouts and unknown formats still decline. */
    f.planes = 1;
    assert(!surface_format_supported(&f));
    f.planes = 2, f.bpe1 = 2;
    assert(!surface_format_supported(&f));
    f.bpe1 = 1, f.w1 = W - 1;
    assert(!surface_format_supported(&f));
    f.w1 = W, f.comp1 = 1;
    assert(!surface_format_supported(&f));
    f.comp1 = 0;
    assert(surface_format_supported(&f));
    f.fmt = 0x52476841u; /* 'RGhA' */
    assert(!surface_format_supported(&f));
    f.fmt = SURFACE_W30R;
    assert(!surface_format_supported(&f)); /* w30r is single-plane */

    /* BGRA is still copied verbatim. */
    f.fmt = SURFACE_BGRA, f.planes = 0;
    for (unsigned i = 0; i < PITCH0 * H; ++i)
        f.bytes[i] = (unsigned char)i;
    assert(surface_format_supported(&f) && surface_pixels(&f, W, H));
    assert(!memcmp(px(0, 1), f.bytes + PITCH0, W * 4));

    puts("webkit-surface: w30r/b3a8 XR10 conversion, premultiplied alpha plane, layout checks passed");
    return 0;
}
