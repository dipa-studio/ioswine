/* The actual upload/cache and IOSurface locking paths with fixture surfaces.
 * Pitched storage deliberately poisons padding and mutates a stable pointer. */
#define CA_LAYER_CAPTURE_TEST 1
#include "../../../libsystem_kernel/src/ca_layer_capture.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    unsigned char pixel[32];
    size_t pitch, off, length;
    int locks, refs, fail_unlock;
    uint32_t generation;
    uint32_t sid;
    unsigned lock_calls;
} surface;

static int commands, fail_upload;
static uint32_t next;
static unsigned char uploaded[16];
static void *retain(void *s) {
    ++((surface *)s)->refs;
    return s;
}
static void release(void *s) { --((surface *)s)->refs; }
static uint32_t surface_get_seed(void *s) { return ((surface *)s)->generation; }
static uint32_t surface_get_id(void *s) { return ((surface *)s)->sid; }
static int lock_read(void *s, uint32_t options, uint32_t *seed) {
    surface *p = s;
    assert(options == 1 && !p->locks);
    p->locks++;
    p->lock_calls++;
    *seed = p->generation;
    return 0;
}
static int unlock_read(void *s, uint32_t options, uint32_t *seed) {
    surface *p = s;
    assert(options == 1 && p->locks == 1 && !seed);
    p->locks--;
    return p->fail_unlock;
}
static size_t pitch(void *s, size_t i) {
    assert(!i);
    return ((surface *)s)->pitch;
}
static size_t off(void *s, size_t i) {
    assert(!i);
    return ((surface *)s)->off;
}
static size_t length(void *s) { return ((surface *)s)->length; }
static void *base(void *s, size_t i) {
    surface *p = s;
    assert(!i && p->locks == 1);
    return p->pixel + p->off;
}
int ca_layer_upload(uint32_t w, uint32_t h, const void *p, uint32_t *handle) {
    assert(w == 2 && h == 2);
    ++commands;
    if (fail_upload)
        return 0;
    memcpy(uploaded, p, 16);
    *handle = ++next;
    return 1;
}
void ca_layer_disconnect(void) {}
static unsigned registrations, fail_register;
static uint32_t forced_matrix_handle;
int ca_layer_register_matrix(const float coeff[20], uint32_t *handle) {
    for (unsigned i = 0; i < 20; ++i)
        assert(__builtin_isfinite(coeff[i]));
    ++registrations;
    if (fail_register)
        return 0;
    *handle = forced_matrix_handle ? forced_matrix_handle : registrations + 550;
    return 1;
}
int ca_layer_register_material(const IWBackdropMaterial *mat, uint32_t *handle) {
    (void)mat;
    (void)handle;
    assert(0 && "unexpected backdrop material registration");
    return 0;
}
static uint32_t last_released;
int ca_layer_release(uint32_t handle) {
    last_released = handle;
    return 1;
}

static void *bitmap_bytes, *expected_path;
static int draw_calls, ctms, fill_mode, corner_calls;
static double expected_radius;
static void *bitmap(void *p, size_t w, size_t h, size_t bpc, size_t stride, void *rgb, uint32_t fmt) {
    (void)rgb;
    assert(w == 2 && h == 2 && bpc == 8 && stride == 8 && fmt == 0x2002);
    bitmap_bytes = p;
    ctms = 0;
    return p;
}
static void clear_rect(void *ctx, ca_rect r) {
    assert(ctx == bitmap_bytes && !r.x && !r.y && r.w == 2 && r.h == 2);
    memset(ctx, 0, 16);
}
static void translate(void *ctx, double x, double y) {
    assert(ctx == bitmap_bytes &&
           ((ctms == 0 && x == 0 && y == 2) ||
            (ctms == 2 && x == (expected_radius ? 0 : -7.5) && y == (expected_radius ? 0 : 3))));
    ctms++;
}
static void scale_ctm(void *ctx, double x, double y) {
    assert(ctx == bitmap_bytes && ctms++ == 1 && x == 2 && y == -2);
}
static void fill_rgba(void *ctx, double r, double g, double b, double a) {
    assert(ctx == bitmap_bytes && r == 1 && g == .5 && b == 0 && a == .5);
}
static void add_path(void *ctx, void *path) {
    assert(ctx == bitmap_bytes && path == expected_path && ctms == 3);
}
static void draw_path(void *ctx, int mode) {
    assert(ctx == bitmap_bytes && mode == fill_mode);
    ++draw_calls;
    /* Distinguish even-odd/nonzero at this seam, not a CG raster oracle. */
    ((uint8_t *)ctx)[0] = (uint8_t)(mode + 1);
}
static void end_ctx(void *ctx) { assert(ctx == bitmap_bytes); }

static void *continuous_path(ca_rect box, double x, double y, const void *transform) {
    assert(!box.x && !box.y && box.w == 1 && box.h == 1 && x == expected_radius && y == x && !transform);
    ++corner_calls;
    return retain(expected_path);
}

/* x86 host dispatch for the integer/object-only subset used by source_over.
 * Two distinct string objects have identical spelling: packet behavior must
 * depend on CA's exact empty-atom identity, not string equality. */
static char nil_atom[] = "<nil>", custom_nil[] = "<nil>", over[] = "sourceOver";
static int filter_cls, string_cls, other_cls, filter_obj, enabled;
static void *object_class, *type_object;
static uintptr_t fake_filter_msg(void *obj, void *selector, void *arg) {
    if (selector == sel.isKind)
        return obj == &filter_obj ? arg == &filter_cls : arg == &string_cls;
    if (selector == sel.cls)
        return (uintptr_t)object_class;
    if (selector == sel.type)
        return (uintptr_t)type_object;
    if (selector == sel.utf8)
        return (uintptr_t)obj;
    assert(selector == sel.enabled);
    return (uintptr_t)enabled;
}

static void test_filter_atom(void) {
    ca.msg = fake_filter_msg;
    ca.filter_class = &filter_cls;
    ca.string_class = &string_cls;
    sel.isKind = &sel.isKind;
    sel.cls = &sel.cls;
    sel.type = &sel.type;
    sel.utf8 = &sel.utf8;
    sel.enabled = &sel.enabled;
    ca.empty_atom = nil_atom;
    object_class = &filter_cls;
    type_object = nil_atom;
    enabled = 1;
    logged_empty_operator = 1;
    assert(source_over(NULL, NULL) && source_over(&filter_obj, NULL));
    type_object = custom_nil;
    assert(!source_over(&filter_obj, NULL) && !source_over(custom_nil, NULL));
    type_object = over;
    assert(source_over(&filter_obj, NULL));
    type_object = nil_atom;
    object_class = &other_cls;
    assert(!source_over(&filter_obj, NULL));
    enabled = 0;
    assert(source_over(&filter_obj, NULL));
}

int main(void) {
    ca_color_matrix matrix = {.coeff = {[0] = 1, [6] = 1, [12] = 1, [18] = 1}};
    assert(matrix_identity(&matrix));
    matrix.coeff[4] = .125f;
    assert(!matrix_identity(&matrix));
    char bits[9] = {0};
    uint32_t bias;
    memcpy(&bias, &matrix.coeff[4], sizeof(bias));
    assert(hex32(bits, 0, sizeof(bits), bias) == 8 && !strcmp(bits, "3e000000"));
    uint32_t mid = 0;
    ca_color_matrix nonfinite = matrix;
    nonfinite.coeff[19] = NAN;
    assert(!strcmp(register_vibrant(&nonfinite, &mid), "vibrant-input-matrix") && !registrations);
    nonfinite.coeff[19] = INFINITY;
    assert(!strcmp(register_vibrant(&nonfinite, &mid), "vibrant-input-matrix") && !registrations);
    nonfinite.coeff[19] = -INFINITY;
    assert(!strcmp(register_vibrant(&nonfinite, &mid), "vibrant-input-matrix") && !registrations);
    validate_only = 1;
    assert(!register_vibrant(&matrix, &mid) && mid && !registrations);
    validate_only = 0;
    fail_register = 1;
    assert(!strcmp(register_vibrant(&matrix, &mid), "helper-vibrant-matrix") && registrations == 1 && !matrix_count);
    fail_register = 0;
    forced_matrix_handle = IW_SCENE_MAX_MATRIX_HANDLE + 1;
    assert(!strcmp(register_vibrant(&matrix, &mid), "helper-vibrant-matrix") && registrations == 2 && !matrix_count);
    forced_matrix_handle = 0;
    assert(!register_vibrant(&matrix, &mid) && mid == 553 && registrations == 3);
    ++cache.epoch;
    assert(!register_vibrant(&matrix, &mid) && mid == 553 && registrations == 3);
    for (unsigned i = 1; i <= 63; i++) {
        matrix.coeff[0] = (float)(1 + i);
        assert(!register_vibrant(&matrix, &mid));
    }
    matrix.coeff[0] = 65;
    assert(!strcmp(register_vibrant(&matrix, &mid), "vibrant-matrix-limit") && registrations == 66);
    last_released = 0;
    reset_session();
    assert(!last_released && !matrix_count);
    assert(!register_vibrant(&matrix, &mid) && registrations == 67 && matrix_count == 1);
    reset_session();
    test_filter_atom();
    ca_rect box;
    assert(place_image("topLeft",.25,.5,&box) && box.x==0 && box.y==.5 && box.w==.25 && box.h==.5);
    assert(place_image("bottomLeft",.25,.5,&box) && box.x==0 && box.y==0);
    assert(place_image("bottomRight",.25,.5,&box) && box.x==.75 && box.y==0);
    assert(place_image("top",.25,.5,&box) && box.x==.375 && box.y==.5);
    assert(place_image("bottom",.25,.5,&box) && box.x==.375 && box.y==0);
    assert(place_image("left",.25,.5,&box) && box.x==0 && box.y==.25);
    assert(place_image("center",2,.5,&box) && box.x==-.5 && box.y==.25);
    assert(place_image("resizeAspectFill",2,.5,&box) && box.w==4 && box.h==1 && box.x==-1.5);
    assert(!place_image("unknown",.25,.5,&box));
    ca.retain = retain;
    ca.copy_path = retain;
    ca.release = release;
    ca.lock = lock_read;
    ca.unlock = unlock_read;
    ca.stride = pitch;
    ca.offset = off;
    ca.alloc_size = length;
    ca.plane = base;
    surface a = {.pitch = 12, .off = 4, .length = 24, .generation = 1}, b = a;
    memset(a.pixel, 0xcc, sizeof(a.pixel));
    for (unsigned i = 0; i < 8; ++i) {
        a.pixel[4 + i] = 10 + i;
        a.pixel[16 + i] = 50 + i;
    }
    ca_texture_key k = {.surface = &a, .multiply = {1, 1, 1, 1}};
    uint32_t first = 0, handle = 0;
    cache.epoch = 1;
    assert(!texture(k, 0, 2, 2, &first) && first && a.refs == 1 && !a.locks && commands == 1);
    assert(!memcmp(uploaded, a.pixel + 4, 8) && !memcmp(uploaded + 8, a.pixel + 16, 8));
    ++cache.epoch;
    assert(!texture(k, 0, 2, 2, &handle) && handle == first && commands == 1);
    a.pixel[17] = 99;
    ++a.generation;
    assert(!texture(k, 0, 2, 2, &handle) && handle != first && commands == 2 && uploaded[9] == 99);
    k.surface = &b;
    assert(!texture(k, 0, 2, 2, &handle) && commands == 3 && b.refs == 1);
    b.generation = 9;
    b.length = 23;
    assert(!strcmp(texture(k, 0, 2, 2, &handle), "image-read") && !b.locks && commands == 3);
    b.length = 24;
    b.fail_unlock = 1;
    assert(!strcmp(texture(k, 0, 2, 2, &handle), "surface-unlock") && !b.locks && commands == 3);
    b.fail_unlock = 0;
    fail_upload = 1;
    assert(!strcmp(texture(k, 0, 2, 2, &handle), "helper-texture") && b.refs == 1);
    fail_upload = 0;
    assert(!texture(k, 0, 2, 2, &handle) && commands == 5 && b.refs == 2);
    k.surface = &a;
    /* Texel BGRA=(64,32,96,128), source is neither white nor opaque. */
    memcpy(a.pixel + 4, (uint8_t[]){64, 32, 96, 128, 0, 0, 0, 0}, 8);
    a.generation++;
    memcpy(k.multiply, (float[]){.25f, .5f, .75f, .5f}, sizeof(k.multiply));
    assert(!texture(k, 0, 2, 2, &handle) && commands == 6);
    assert(!memcmp(uploaded, (uint8_t[]){24, 8, 12, 64, 0, 0, 0, 0}, 8));
    uint32_t multiply_handle = handle;
    assert(!texture(k, 0, 2, 2, &handle) && handle == multiply_handle && commands == 6);
    k.multiply[3] = 0;
    assert(!texture(k, 0, 2, 2, &handle) && handle != multiply_handle && commands == 7);
    assert(!memcmp(uploaded, (uint8_t[16]){0}, 16));
    ca.bitmap = bitmap;
    ca.clear = clear_rect;
    ca.translate = translate;
    ca.scale_ctm = scale_ctm;
    ca.fill_color = fill_rgba;
    ca.add_path = add_path;
    ca.draw_path = draw_path;
    ca.ctx_release = end_ctx;
    surface path_object = {0};
    expected_path = &path_object;
    ca_texture_key vector = {.path = expected_path,
                             .path_box = {7.5, -3, 1, 1},
                             .path_scale = 2,
                             .path_even_odd = 1,
                             .tint = {1, .5, 0, .5},
                             .multiply = {1, 1, 1, 1}};
    fill_mode = 1;
    assert(!texture(vector, 0, 2, 2, &handle) && draw_calls == 1 && uploaded[0] == 2);
    uint32_t path_handle = handle;
    assert(!texture(vector, 0, 2, 2, &handle) && handle == path_handle && draw_calls == 1);
    fill_mode = 0;
    vector.path_even_odd = 0;
    assert(!texture(vector, 0, 2, 2, &handle) && handle != path_handle && draw_calls == 2 &&
           uploaded[0] == 1);
    ca.continuous_path = continuous_path;
    expected_radius = .25;
    ca_texture_key corner = vector;
    corner.path = NULL;
    corner.path_box = (ca_rect){0, 0, 1, 1};
    corner.continuous_radius = expected_radius;
    assert(!texture(corner, 0, 2, 2, &handle) && draw_calls == 3 && corner_calls == 1);
    uint32_t old_corner = handle;
    assert(!texture(corner, 0, 2, 2, &handle) && handle == old_corner && corner_calls == 1);
    corner.continuous_radius = expected_radius = .4;
    assert(!texture(corner, 0, 2, 2, &handle) && handle != old_corner && corner_calls == 2);
    /* A missing CABackingStore image has no seed: compare exact bounded
     * native draw bytes, including transitions to and from transparent. */
    surface tile = {0};
    ca_paint tp = {0};
    int before = commands;
    memset(pixel_buf, 0, 16);
    assert(!remember_text(&tile, 2, 2, &tp) && !tp.texture && commands == before && tile.refs == 1);
    ((uint8_t *)pixel_buf)[3] = 128;
    assert(!remember_text(&tile, 2, 2, &tp) && tp.texture && commands == before + 1);
    uint32_t old_text = tp.texture;
    assert(!remember_text(&tile, 2, 2, &tp) && tp.texture == old_text && commands == before + 1);
    ((uint8_t *)pixel_buf)[7] = 255;
    assert(!remember_text(&tile, 2, 2, &tp) && tp.texture != old_text && last_released == old_text);
    memset(pixel_buf, 0, 16);
    assert(!remember_text(&tile, 2, 2, &tp) && !tp.texture && commands == before + 2);
    reset_session();
    assert(!a.refs && !b.refs && !a.locks && !b.locks && !path_object.refs && !tile.refs);

    /* IOSurfaceGetSeed / IOSurfaceGetID cache invalidation:
     * 1. Unchanged seed hits cache with 0 re-uploads AND 0 lock traps.
     * 2. Changed seed across frames invalidates the stale cache entry,
     *    releases the old GPU handle (no 180-frame leak), and uploads new pixels.
     * 3. Distinct IOSurfaceRef sharing the same IOSurfaceID invalidates stale entries.
     * 4. Deferred release mode (frame_uploads.active) drains via sweep_textures_collect.
     * 5. Background seed change on an unseen surface is evicted immediately by sweep. */
    ca.get_seed = surface_get_seed;
    ca.surface_id = surface_get_id;
    surface video = {.pitch = 12, .off = 4, .length = 24, .generation = 10, .sid = 77};
    memset(video.pixel, 0x11, sizeof(video.pixel));
    ca_texture_key vk = {.surface = &video, .multiply = {1, 1, 1, 1}};
    cache.epoch = 10;
    commands = 0;
    last_released = 0;
    uint32_t vh1 = 0, vh2 = 0, vh3 = 0;
    assert(!texture(vk, 0, 2, 2, &vh1) && vh1 && commands == 1 && video.lock_calls == 1 &&
           video.refs == 1 && resident_textures == 1);
    assert(uploaded[0] == 0x11);

    /* Next frame, unchanged seed: hits cache with 0 uploads and 0 lock traps! */
    ++cache.epoch;
    assert(!texture(vk, 0, 2, 2, &vh2) && vh2 == vh1 && commands == 1 && video.lock_calls == 1 &&
           video.refs == 1 && resident_textures == 1);

    /* Next frame, reused IOSurface updated in place (new pixels + incremented seed):
     * stale entry is evicted, old handle released, new pixels uploaded. */
    ++cache.epoch;
    memset(video.pixel + 4, 0x22, 8);
    ++video.generation;
    redraw_required = 0;
    assert(!texture(vk, 0, 2, 2, &vh2) && vh2 != vh1 && commands == 2 && video.lock_calls == 2 &&
           uploaded[0] == 0x22 && last_released == vh1 && video.refs == 1 && resident_textures == 1 &&
           redraw_required == 1);

    /* Sustained 10-frame video playback on one pooled IOSurface: no resident_textures or ref growth. */
    uint32_t prev_vh = vh2;
    for (unsigned f = 0; f < 10; ++f) {
        ++cache.epoch;
        memset(video.pixel + 4, (uint8_t)(0x30 + f), 8);
        ++video.generation;
        assert(!texture(vk, 0, 2, 2, &vh3) && vh3 != prev_vh && uploaded[0] == (uint8_t)(0x30 + f));
        assert(last_released == prev_vh && video.refs == 1 && resident_textures == 1);
        prev_vh = vh3;
    }

    /* Second IOSurfaceRef wrapper sharing the same IOSurfaceID=77 with a newer seed:
     * invalidates the previous wrapper's stale cache entry too. */
    surface alias = video;
    alias.refs = 0;
    alias.locks = 0;
    alias.lock_calls = 0;
    alias.generation = video.generation + 1;
    memset(alias.pixel + 4, 0x7a, 8);
    ca_texture_key ak = {.surface = &alias, .multiply = {1, 1, 1, 1}};
    ++cache.epoch;
    assert(!texture(ak, 0, 2, 2, &vh3) && vh3 != prev_vh && uploaded[0] == 0x7a);
    assert(last_released == prev_vh && video.refs == 0 && alias.refs == 1 && resident_textures == 1);

    /* Background seed change on an unseen cached IOSurface is evicted immediately on sweep. */
    ++cache.epoch;
    ++alias.generation;
    uint32_t swept[CA_SUBMIT_MAX_RELEASES];
    size_t swept_n = sweep_textures_collect(swept);
    assert(swept_n == 1 && swept[0] == vh3 && alias.refs == 0 && resident_textures == 0);

    /* Deferred release path when frame_uploads.active == 1: stale handle goes to sweep. */
    ++cache.epoch;
    assert(!texture(vk, 0, 2, 2, &vh1) && video.refs == 1 && resident_textures == 1);
    ++cache.epoch;
    ++video.generation;
    frame_uploads.active = 1;
    frame_uploads.payload = sizeof(uint32_t);
    last_released = 0;
    assert(!texture(vk, 0, 2, 2, &vh2) && vh2 != vh1 && last_released == 0 &&
           deferred_release_count == 1 && deferred_releases[0] == vh1);
    assert(finish_frame_uploads());
    swept_n = sweep_textures_collect(swept);
    assert(swept_n == 1 && swept[0] == vh1 && deferred_release_count == 0 &&
           video.refs == 1 && resident_textures == 1);

    ca.get_seed = NULL;
    ca.surface_id = NULL;
    reset_session();
    assert(!video.refs && !alias.refs && !video.locks && !alias.locks);
    sys_munmap(pixel_buf, pixel_capacity);
    puts("backing: pitched texture, seed/identity replacement, IOSurface seed invalidation, clean retry, session releases passed");
}
