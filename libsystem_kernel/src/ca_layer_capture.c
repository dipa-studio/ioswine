/* SPDX-License-Identifier: MIT
 * Main-thread reader for committed, classic UIKit window layers on 23G90.
 * CF/CG/CA calls stay in the guest. All GPU handles live on one private IWM
 * connection. Unrepresentable subtrees can be rasterized into local textures.
 */
#include "ca_layer_capture.h"
#include "ca_layer_scene.h"
#include "ca_layer_transport.h"
#include "../../gpu/metal-plugin/wire.h"
#ifdef CA_LAYER_CAPTURE_TEST
#include <linux/futex.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#define sys_mmap mmap
#define sys_munmap munmap
#define sys_write write
#else
#include "linux.h"
#endif
#include "present.h"
#include "ca_prof.h"

extern const char *lsk_getenv(const char *);
void *memcpy(void *, const void *, size_t);
int memcmp(const void *, const void *, size_t);

typedef struct {
    double cell[16];
} ca_transform;
typedef struct {
    double a, b, c, d, tx, ty;
} ca_affine;
typedef struct { double width, height; } ca_size;
typedef struct { double x, y; } ca_point;
typedef void (*ca_damage_imp)(void *, void *, ca_rect);
/* 23G90 CACornerRadii (4 x CGSize = 64 bytes, indirect result in x8 on arm64).
 * Proven by CG::Path::append_uneven_rounded_rect (0x18463cdf4),
 * CA::OGL::MaskCorners::begin (0x183fdb0d0, permute 0x184244520 = {3,2,0,1}),
 * and UIKitCore _CACornerRadiiMake (0x1893d9970):
 * [0]=minXMaxY (bottomLeft), [1]=maxXMaxY (bottomRight),
 * [2]=maxXMinY (topRight), [3]=minXMinY (topLeft) in top-down UIKit coords. */
typedef struct {
    double bl_w, bl_h;
    double br_w, br_h;
    double tr_w, tr_h;
    double tl_w, tl_h;
} ca_corner_radii;
_Static_assert(sizeof(ca_corner_radii) == 64, "23G90 CACornerRadii ABI");
static const char cg_drawing_layer[] = "_TtC7SwiftUIP33_863CCF9D49B535DAEB1C7D61BEE53B5914CGDrawingLayer";
static const char kb_key_view_layer[] = "_UIKBKeyViewLayer";
static const char swiftui_image_layer[] = "SwiftUI.ImageLayer";
static const char swiftui_image_layer_mangled[] = "_TtC7SwiftUI10ImageLayer";
static const char swiftui_mask_layer[] = "SwiftUI.MaskLayer";
static const char swiftui_mask_layer_mangled[] = "_TtC7SwiftUI9MaskLayer";
/* CALayer scalar method ABIs differ: opacity/shadowOpacity are float,
 * cornerRadius/zPosition are CGFloat, CGRect is the ARM64 four-double HFA,
 * and CATransform3D / CACornerRadii are indirect results (128 / 64 bytes). */
/* This list generates only selector fields and registration. */
// clang-format off
#define CA_SELECTORS(X) \
    X(bounds,"bounds") X(frame,"frame") X(subs,"sublayers") X(z,"zPosition") \
    X(hidden,"isHidden") X(opacity,"opacity") X(clips,"masksToBounds") X(group,"allowsGroupOpacity") \
    X(transform,"transform") X(subTransform,"sublayerTransform") X(flipped,"isGeometryFlipped") \
    X(radius,"cornerRadius") X(corners,"maskedCorners") X(cornerCurve,"cornerCurve") \
    X(usesCornerRadii,"_usesCornerRadii") X(cornerRadii,"cornerRadii") X(cornerContents,"cornerContents") \
    X(mask,"mask") \
    X(border,"borderWidth") X(borderColor,"borderColor") X(borderOffset,"borderOffset") \
    X(edgeAA,"edgeAntialiasingMask") \
    X(shadow,"shadowOpacity") X(bg,"backgroundColor") X(contents,"contents") \
    X(shadowColor,"shadowColor") X(shadowRadius,"shadowRadius") X(shadowOffset,"shadowOffset") X(shadowPath,"shadowPath") \
    X(rect,"contentsRect") X(center,"contentsCenter") X(gravity,"contentsGravity") X(scale,"contentsScale") \
    X(contentsTransform,"contentsTransform") X(swizzle,"contentsSwizzle") \
    X(contentsScaling,"contentsScaling") X(literalContentsCenter,"literalContentsCenter") \
    X(display,"displayIfNeeded") X(animations,"animationKeys") X(animForKey,"animationForKey:") X(presentation,"presentationLayer") \
    X(groupAnims,"animations") X(copy,"copy") \
    X(keyPath,"keyPath") X(mult,"contentsMultiplyColor") \
    X(filters,"filters") X(bgFilters,"backgroundFilters") X(composite,"compositingFilter") \
    X(count,"count") X(at,"objectAtIndex:") X(isKind,"isKindOfClass:") X(utf8,"UTF8String") \
    X(type,"type") X(name,"name") X(enabled,"isEnabled") X(value,"valueForKey:") X(number,"doubleValue") \
    X(usesTiles,"usesTiledLayers") X(textTiles,"tiles") X(needsDisplay,"needsDisplay") X(drawSelf,"drawInContext:") \
    X(displaySelf,"display") \
    X(damage,"setNeedsDisplayInRect:") X(render,"renderInContext:") \
    X(portalSource,"sourceLayer") X(portalPosition,"matchesPosition") X(portalTransform,"matchesTransform") \
    X(portalOpacity,"matchesOpacity") X(portalScale,"sourceLayerOpacityScale") X(portalOverrides,"overrides") \
    X(portalHidesSource,"hidesSourceLayer") X(portalBackdropGroups,"allowsBackdropGroups") \
    X(portalId,"sourceLayerRenderId") X(portalContext,"sourceContextId") \
    X(objcType,"objCType") X(matrixValue,"CAColorMatrixValue") X(parent,"superlayer") \
    X(captureOnly,"captureOnly") X(zoom,"zoom") X(cls,"class") X(special,"_hasRenderLayerSubclass") \
    X(image,"image") X(tint,"tint") X(delegate,"delegate") X(text,"text") X(richText,"attributedText") \
    X(path,"path") X(fillColor,"fillColor") X(strokeColor,"strokeColor") X(fillRule,"fillRule") X(lineWidth,"lineWidth") \
    X(strokeStart,"strokeStart") X(strokeEnd,"strokeEnd") X(miterLimit,"miterLimit") \
    X(gradColors,"colors") X(gradLocations,"locations") X(gradStart,"startPoint") X(gradEnd,"endPoint") \
    X(lineDash,"lineDashPattern") X(lineDashPhase,"lineDashPhase") X(lineCap,"lineCap") X(lineJoin,"lineJoin") \
    X(anchorPoint,"anchorPoint") X(initWithLayer,"initWithLayer:") \
    X(instanceCount,"instanceCount") X(instanceDelay,"instanceDelay") X(instanceTransform,"instanceTransform") \
    X(instanceColor,"instanceColor") X(instanceRedOffset,"instanceRedOffset") \
    X(instanceGreenOffset,"instanceGreenOffset") X(instanceBlueOffset,"instanceBlueOffset") \
    X(instanceAlphaOffset,"instanceAlphaOffset")
// clang-format on

static struct {
    void *msg;
    void *(*get_class)(const char *);
    const char *(*class_name)(void *);
    size_t (*type_id)(void *);
    void *(*retain)(void *);
    void (*release)(void *);
    void *(*string)(void *, const char *, uint32_t);
    void *(*atom_string)(uint32_t);
    size_t (*cg_type)(void), (*back_type)(void), (*surface_type)(void), (*ca_surface_type)(void),
        (*image_queue_type)(void);
    void *(*back_image)(void *), *(*back_tint)(void *), *(*ca_surface)(void *),
        *(*image_queue_copy_last)(void *), *(*iosurface_lookup)(uint32_t);
    double (*media_time)(void);
    size_t (*iw)(void *), (*ih)(void *);
    unsigned char (*is_mask)(void *);
    uint32_t (*alpha_info)(void *);
    size_t (*bits_per_component)(void *);
    size_t (*bits_per_pixel)(void *);
    uint32_t (*bitmap_info)(void *);
    size_t (*bytes_per_row)(void *);
    void *(*image_color_space)(void *);
    void *(*color_space_name)(void *);
    void *(*data_provider)(void *);
    void *(*provider_copy_data)(void *);
    const uint8_t *(*data_byte_ptr)(void *);
    ptrdiff_t (*data_length)(void *);
    const double *(*decode)(void *);
    unsigned char (*is_subimage)(void *, void **, ca_rect *);
    void *(*type_id_desc)(size_t);
    unsigned char (*cf_cstr)(void *, char *, ptrdiff_t, uint32_t);
    void *(*get_ivar)(void *, const char *);
    ptrdiff_t (*ivar_offset)(void *);
    const char *(*ivar_type)(void *);
    void *(*load_weak)(void **);
    void *(*superclass)(void *), *(*instance_method)(void *, void *);
    void *(*method_imp)(void *, void *);
    const char *(*method_types)(void *);
    unsigned char (*add_method)(void *, void *, ca_damage_imp, const char *);
    void *msg_super;
    void *(*rgb_create)(void), *(*match_color)(void *, uint32_t, void *, void *);
    void *(*color_space)(void *);
    size_t (*cg_color_type)(void);
    size_t (*components)(void *);
    const double *(*values)(void *);
    void *(*bitmap)(void *, size_t, size_t, size_t, size_t, void *, uint32_t);
    void (*ctx_release)(void *), (*draw_image)(void *, ca_rect, void *), (*clear)(void *, ca_rect);
    void (*clip_mask)(void *, ca_rect, void *), (*fill_color)(void *, double, double, double, double),
        (*fill)(void *, ca_rect);
    void (*save_gstate)(void *), (*restore_gstate)(void *);
    void (*clip)(void *), (*clip_rect)(void *, ca_rect), (*set_alpha)(void *, double);
    void (*concat_ctm)(void *, ca_affine);
    int (*lock)(void *, uint32_t, uint32_t *), (*unlock)(void *, uint32_t, uint32_t *);
    uint32_t (*get_seed)(void *), (*surface_id)(void *);
    uint32_t (*format)(void *), (*compression)(void *, size_t);
    size_t (*planes)(void *), (*sw)(void *, size_t), (*sh)(void *, size_t), (*stride)(void *, size_t);
    size_t (*bpe)(void *, size_t), (*offset)(void *, size_t), (*alloc_size)(void *);
    void *(*plane)(void *, size_t);
    unsigned char (*path_empty)(void *), (*path_rect)(void *, ca_rect *);
    ca_rect (*path_bounds)(void *);
    size_t (*path_elements)(void *);
    void *(*copy_path)(void *);
    void *(*continuous_path)(ca_rect, double, double, const void *);
    void *(*rounded_path)(ca_rect, double, double, const void *);
    void (*stroke_color)(void *, double, double, double, double), (*line_width)(void *, double);
    void (*translate)(void *, double, double), (*scale_ctm)(void *, double, double);
    void (*add_path)(void *, void *), (*draw_path)(void *, int);
    void *rgb, *radius_key, *amount_key, *values_key, *matrix_key, *aware_key, *color_key,
        *value_class, *array_class, *empty_atom, *backdrop, *tinted, *label, *label_layer,
        *filter_class, *string_class, *number_class, *label_content;
    void *metal, *text_layer, *tiles, *transform_layer, *window_layer, *ca_window_layer, *shape_layer,
        *base_layer, *text_tiler, *text_tile, *field_editor, *text_effects_window, *remote_kb_window,
        *layer_host, *portal_layer, *replicator_layer, *emitter_layer, *eagl_layer, *gradient_layer,
        *proxy_image, *property_animation, *animation_group, *transition_animation, *match_move_animation,
        *base_init_with_layer, *shadow_view;
    void *gravity_resize, *curve_circular, *curve_continuous, *srgb_name;
    size_t cg_tid, back_tid, surface_tid, ca_surface_tid, image_queue_tid, cg_color_tid;
    ptrdiff_t proxy_image_offset;
    int ready;
} ca;
static struct {
#define PROP(var, name) void *var;
    CA_SELECTORS(PROP)
#undef PROP
} sel;

static ca_scene scene;
static ca_texture_cache cache;
static unsigned resident_textures;
static IWLayerDraw previous[IW_SCENE_MAX_DRAWS];
static IWLayerScene last;
typedef struct {
    float coeff[20];
} ca_color_matrix;
_Static_assert(sizeof(ca_color_matrix) == 80, "23G90 CAColorMatrix ABI");
static struct {
    ca_color_matrix matrix;
    uint32_t handle;
} matrix_cache[IW_SCENE_MAX_MATRICES];
static unsigned matrix_count;
static uint32_t vibrant_solid_tex;
static struct {
    IWBackdropMaterial material;
    uint32_t handle;
} material_cache[IW_SCENE_MAX_MATERIALS];
static unsigned material_count;
/* Immutable CGColorRef -> matched SDR RGBA cache, retained while resident and
 * swept per frame epoch and on reset_session(). Only active when connected so
 * preflight/unit tests never retain color objects unexpectedly. */
enum { CA_COLOR_CACHE_SIZE = 64 };
typedef struct {
    void *color;
    float rgba[4];
    uint32_t seen;
} ca_color_entry;
static ca_color_entry color_cache[CA_COLOR_CACHE_SIZE];
/* Immutable per-session direct-mapped ObjC Class classification caches (cleared on reset). */
enum {
    CA_CLS_COMPUTED = 1u << 0,
    CA_CLS_NATIVE_SHAPE = 1u << 1,
    CA_CLS_BACKDROP = 1u << 2,
    CA_CLS_SPECIAL = 1u << 3,
    CA_CLS_TEXT = 1u << 4,
    CA_CLS_ANY_SHAPE = 1u << 5,
    CA_CLS_NAME_CACHED = 1u << 6,
    CA_CLS_DRAWING_MASK = 1u << 7,
    CA_CLS_IMAGE_LAYER = 1u << 8,
    CA_CLS_KB_KEY = 1u << 9,
    CA_CLS_PORTAL = 1u << 10,
};
enum { CA_CLASS_CACHE_SIZE = 64, CA_DELEGATE_CACHE_SIZE = 64, CA_ANIM_CACHE_SIZE = 16 };
_Static_assert((CA_CLASS_CACHE_SIZE & (CA_CLASS_CACHE_SIZE - 1)) == 0, "power of two");
_Static_assert((CA_DELEGATE_CACHE_SIZE & (CA_DELEGATE_CACHE_SIZE - 1)) == 0, "power of two");
_Static_assert((CA_ANIM_CACHE_SIZE & (CA_ANIM_CACHE_SIZE - 1)) == 0, "power of two");
static struct {
    void *cls;
    uint32_t flags;
} class_cache[CA_CLASS_CACHE_SIZE];
static struct {
    void *cls;
    uint8_t is_label;
} delegate_cache[CA_DELEGATE_CACHE_SIZE];
#ifdef CA_LAYER_CAPTURE_TEST
static unsigned class_cache_count;
static unsigned delegate_cache_count;
#endif
static struct {
    void *cls;
    uint8_t kind; /* 1 = other, 2 = CAPropertyAnimation, 3 = CAAnimationGroup, 4 = CATransition, 5 = CAMatchMoveAnimation */
} anim_class_cache[CA_ANIM_CACHE_SIZE];
static unsigned uploads, hits, images, surfaces, backings, tinted_images, accepted;
static const char *last_error;
static const char *missing_symbol;
static isws_visibility_t last_visibility;
static uint64_t last_info_revision;
static int have_info_baseline;
static void *pixel_buf;
static size_t pixel_capacity;
static int64_t retry_at;
static int connected;
/* Tagged op14 explicitly replaces only scanout and requests a disposition
 * word on op20. Zero extent detaches without creating a replacement. */
#define CA_CONFIG_RECEIPTS (1u << 31)
static uint32_t session_output;
static int scanout_configured;
static int redraw_required;
static int64_t hold_until_ns;
static int validate_only;
static int report_recovery;
static int used_presentation, model_values_only;
/* CA_POSE_* values read_node may take from the presentation layer. */
static unsigned pose_allow = CA_POSE_ALL;
static unsigned long pose_reads;
static size_t anim_obs_expected, anim_obs_visited;
static int anim_obs_seen, anim_obs_incomplete;
static int last_anim_seen, last_anim_complete;
static int logged_label, logged_blur, logged_material, logged_shape, logged_multiply, logged_corner,
    logged_corner_radii, logged_empty_operator, logged_shadow, logged_mask, logged_mult_filter;
static int logged_text_tile, logged_text_draw, logged_contents_type;
static unsigned logged_drawing_masks, logged_proxy_images, logged_nine_slice;

/* Own-layer drawing can change without an image identity or seed. Keep the
 * text and drawing-layer budgets independent; only compare bytes in guest memory. */
typedef struct {
    void *layer;
    void *mask;
    ca_rect bounds;
    double scale;
    float filter_mult[4];
    uint64_t generation;
    uint8_t *pixels;
    size_t bytes;
    uint32_t w, h, handle, seen;
} ca_layer_bitmap;
enum { TEXT_BITMAPS = 16, MASK_BITMAPS = 96, BITMAPS = TEXT_BITMAPS + MASK_BITMAPS };
static ca_layer_bitmap bitmaps[BITMAPS]; /* <= 4 MiB in each pool */

enum { RASTER_SLOTS = 32, RASTER_CACHE_BYTES = 32u << 20, RASTER_FRAME_BYTES = 64u << 20 };
static ca_layer_bitmap raster_cache[RASTER_SLOTS]; /* immutable, keyed by dimensions and bytes */
static unsigned raster_attempts, raster_bytes, rendering, last_fallbacks;
static int raster_last_slot = -1;
/* Why the last raster_subtree_unlogged() returned its reason unchanged. */
static const char *raster_why;
static void *raster_why_layer;   /* raster_cache slot of the last cache_subtree result */
static uint64_t raster_serial;      /* raster_cache[i].generation: insert serial */

/* Bounded cache for rasterized alpha silhouettes (drop shadows & CALayer.mask).
 * Stores only GPU handles + structural digest + retained immutable refs/paths;
 * no CPU pixel copies survive past upload. */
enum {
    ALPHA_CACHE_SLOTS = 24,
    ALPHA_MAX_DEPTH = 8,
    ALPHA_MAX_NODES = 32,
    ALPHA_MAX_REFS = 32,
    ALPHA_MAX_PATHS = 8,
    ALPHA_MAX_BYTES = 16u << 20,
};
typedef struct {
    uint64_t h1, h2;
    uint32_t width, height, kind; /* 1 = shadow, 2 = layer-mask, 3 = transformed-contents */
    uint32_t ref_count, path_count;
    void *refs[ALPHA_MAX_REFS];
    void *paths[ALPHA_MAX_PATHS];
    uint32_t handle, empty, seen;
} ca_alpha_entry;
static ca_alpha_entry alpha_cache[ALPHA_CACHE_SLOTS];

/* Cross-frame LRU retention caps (guest-side hysteresis).
 * Keeps recently-seen tab/screen textures resident across frames so switching
 * Tab A -> Tab B -> Tab A uploads 0 textures, while staying strictly below
 * metal-helper's 1024-handle / 256 MiB limit. */
enum {
    CA_LRU_MAX_TEXTURES = 384u,
    CA_LRU_MAX_BYTES = 96u << 20,
    CA_LRU_MAX_IDLE_FRAMES = 180u,
    UPLOAD_ARENA_SIZE = 8u << 20,
    CA_SUBMIT_MAX_RELEASES = CA_TEXTURE_LIMIT + BITMAPS + ALPHA_CACHE_SLOTS + RASTER_SLOTS,
};

static uint32_t deferred_releases[CA_SUBMIT_MAX_RELEASES];
static size_t deferred_release_count;

/* Option A async scanout submit thread (2-slot double-buffered SPSC ring + futex).
 * Offloads op20 (ca_layer_submit) + op7 (ca_layer_release_many) off the main
 * thread in scanout mode so UIKit never blocks on SurfaceFlinger VSync.
 * Syncs before any main-thread IWM RPC (OP_UPLOAD_BATCH, op14, op21, op22,
 * inline release, disconnect/shutdown) to preserve strict socket exclusivity. */
typedef struct {
    uint32_t state; /* 0 = FREE (producer), 1 = READY (worker) */
    uint32_t release_count;
    size_t scene_bytes;
    uint32_t releases[CA_SUBMIT_MAX_RELEASES];
    IWLayerScene header;
    IWLayerDraw draws[IW_SCENE_MAX_DRAWS];
} ca_submit_slot;
_Static_assert(offsetof(ca_submit_slot, draws) == offsetof(ca_submit_slot, header) + sizeof(IWLayerScene),
               "contiguous async submit packet");

static struct {
    ca_submit_slot slots[2];
    uint32_t prod_idx;
    uint32_t work_seq;
    uint32_t done_seq;
    uint32_t enqueued;
    uint32_t stop;
    uint32_t error;         /* 0 = ok, 1 = helper-release, 2 = helper-scene */
    uint32_t need_reconfig; /* atomic g_need_reconfig set when disposition == 2 */
    int started;
#ifdef CA_LAYER_CAPTURE_TEST
    pthread_t thread;
#else
    int32_t tid;
#endif
} g_submit;

static void ca_futex_wait(uint32_t *addr, uint32_t expected) {
#ifdef CA_LAYER_CAPTURE_TEST
    (void)syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, NULL, NULL, 0);
#else
    (void)sys4(SYS_futex, (long)addr, FUTEX_WAIT_PRIVATE, (long)expected, 0);
#endif
}

static void ca_futex_wake(uint32_t *addr, int count) {
#ifdef CA_LAYER_CAPTURE_TEST
    (void)syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
#else
    (void)sys3(SYS_futex, (long)addr, FUTEX_WAKE_PRIVATE, (long)count);
#endif
}

static int ca_submit_enabled(void) {
    const char *v = lsk_getenv("IOSWINE_CA_ASYNC_SUBMIT");
#ifdef CA_LAYER_CAPTURE_TEST
    return v && v[0] == '1' && !v[1];
#else
    return !(v && v[0] == '0' && !v[1]);
#endif
}

static void ca_submit_worker_run(void) {
    uint32_t idx = 0;
    for (;;) {
        uint32_t seq = __atomic_load_n(&g_submit.work_seq, __ATOMIC_SEQ_CST);
        ca_submit_slot *s = &g_submit.slots[idx];
        if (__atomic_load_n(&s->state, __ATOMIC_SEQ_CST) == 1u) {
            uint32_t err = 0;
            if (!__atomic_load_n(&g_submit.error, __ATOMIC_ACQUIRE)) {
                if (s->release_count && !ca_layer_release_many(s->releases, s->release_count)) {
                    err = 1u;
                } else if (s->scene_bytes) {
                    uint32_t disp = UINT32_MAX;
                    uint64_t prof_t0 = CA_PROF_NOW();
                    int sent = ca_layer_submit(&s->header, s->scene_bytes, &disp, sizeof(disp));
                    CA_PROF_RPC(prof_t0);
                    if (!sent) {
                        err = 2u;
                    } else if (disp == 2u) {
                        __atomic_store_n(&g_submit.need_reconfig, 1u, __ATOMIC_RELEASE);
                    } else if (disp != 0u) {
                        err = 2u;
                    }
                }
                if (err)
                    __atomic_store_n(&g_submit.error, err, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&s->state, 0u, __ATOMIC_SEQ_CST);
            __atomic_add_fetch(&g_submit.done_seq, 1u, __ATOMIC_SEQ_CST);
            ca_futex_wake(&g_submit.done_seq, 1);
            idx ^= 1u;
            continue;
        }
        if (__atomic_load_n(&g_submit.stop, __ATOMIC_SEQ_CST))
            break;
        ca_futex_wait(&g_submit.work_seq, seq);
    }
}

#ifdef CA_LAYER_CAPTURE_TEST
static void *ca_submit_pthread(void *arg) {
    (void)arg;
    ca_submit_worker_run();
    return NULL;
}

static int ca_submit_spawn(void) {
    return pthread_create(&g_submit.thread, NULL, ca_submit_pthread, NULL) == 0;
}

static void ca_submit_join(void) {
    (void)pthread_join(g_submit.thread, NULL);
}
#else
#define CA_SUBMIT_STACK_BYTES (64u << 10)
static uint8_t g_ca_submit_stack[CA_SUBMIT_STACK_BYTES] __attribute__((aligned(16)));

__attribute__((used, visibility("hidden")))
void ca_submit_thread_entry(void) {
    ca_submit_worker_run();
}

__asm__(
    ".text\n"
    ".p2align 2\n"
    "_ca_submit_clone:\n"
    "mov x4, x2\n"        /* child_tid = tid_ptr */
    "mov x3, #0\n"        /* tls = 0 */
    "mov x8, #220\n"      /* SYS_clone */
    "svc #0\n"
    "cbnz x0, 1f\n"
    "bl _lsk_thread_private_tsd\n"
    "bl _ca_submit_thread_entry\n"
    "mov x0, #0\n"
    "mov x8, #93\n"       /* SYS_exit */
    "svc #0\n"
    "1: ret\n"
);
extern long ca_submit_clone(long flags, void *stack_top, int32_t *tid_ptr);

static int ca_submit_spawn(void) {
    g_submit.tid = 0;
    /* CLONE_VM|CLONE_FS|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD|CLONE_SYSVSEM|
     * CLONE_PARENT_SETTID|CLONE_CHILD_CLEARTID = 0x00350f00 */
    long r = ca_submit_clone(0x00350f00L, g_ca_submit_stack + CA_SUBMIT_STACK_BYTES, &g_submit.tid);
    return r > 0;
}

static void ca_submit_join(void) {
    /* CLONE_CHILD_CLEARTID clears g_submit.tid and wakes via a shared futex
     * key (FUTEX_WAKE), not FUTEX_WAKE_PRIVATE. Match loader/dsc.c by waiting
     * with shared FUTEX_WAIT (0) on tid while keeping private futexes for
     * work_seq/done_seq. */
    for (;;) {
        int32_t tid = __atomic_load_n(&g_submit.tid, __ATOMIC_ACQUIRE);
        if (!tid)
            break;
        (void)sys4(SYS_futex, (long)&g_submit.tid, FUTEX_WAIT, (long)(uint32_t)tid, 0);
    }
}
#endif

static int ca_submit_start(void) {
    if (g_submit.started)
        return 1;
    g_submit.slots[0].state = 0;
    g_submit.slots[1].state = 0;
    g_submit.prod_idx = 0;
    g_submit.work_seq = 0;
    g_submit.done_seq = 0;
    g_submit.enqueued = 0;
    g_submit.stop = 0;
    g_submit.error = 0;
    g_submit.need_reconfig = 0;
    if (!ca_submit_spawn())
        return 0;
    g_submit.started = 1;
    return 1;
}

/* Wait until all in-flight async submits/releases have completed so the main
 * thread has exclusive ownership of the IWM socket. */
static void ca_submit_sync(void) {
    if (!g_submit.started)
        return;
    int prof = -1;
    for (;;) {
        uint32_t done = __atomic_load_n(&g_submit.done_seq, __ATOMIC_SEQ_CST);
        if (done == g_submit.enqueued)
            break;
        if (prof < 0)
            prof = CA_PROF_ENTER(CA_PROF_ST_WAIT);
        ca_futex_wait(&g_submit.done_seq, done);
    }
    CA_PROF_LEAVE(prof);
}

static void ca_submit_stop(void) {
    if (!g_submit.started)
        return;
    ca_submit_sync();
    __atomic_store_n(&g_submit.stop, 1u, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_submit.work_seq, 1u, __ATOMIC_SEQ_CST);
    ca_futex_wake(&g_submit.work_seq, 1);
    ca_submit_join();
    g_submit.started = 0;
    g_submit.error = 0;
    g_submit.need_reconfig = 0;
}

/* Enqueue a scanout scene + optional texture releases to the async worker.
 * Waits only if both ring slots are occupied (allows 1 frame in-flight while
 * preparing the next). Returns 1 on enqueue, 0 if a prior async error is pending. */
static int ca_submit_enqueue(const uint32_t *releases, size_t release_count,
                             const IWLayerScene *header, const IWLayerDraw *draws, size_t draw_bytes) {
    if (!g_submit.started && !ca_submit_start())
        return -1; /* fallback to synchronous submit */
    ca_submit_slot *s = &g_submit.slots[g_submit.prod_idx];
    int prof = -1;
    for (;;) {
        if (__atomic_load_n(&s->state, __ATOMIC_SEQ_CST) == 0u)
            break;
        uint32_t done = __atomic_load_n(&g_submit.done_seq, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&s->state, __ATOMIC_SEQ_CST) == 0u)
            break;
        if (prof < 0)
            prof = CA_PROF_ENTER(CA_PROF_ST_WAIT);
        ca_futex_wait(&g_submit.done_seq, done);
    }
    CA_PROF_LEAVE(prof);
    if (__atomic_load_n(&g_submit.error, __ATOMIC_ACQUIRE))
        return 0;
    s->release_count = (uint32_t)release_count;
    if (release_count)
        memcpy(s->releases, releases, release_count * sizeof(uint32_t));
    if (header) {
        s->header = *header;
        if (draw_bytes)
            memcpy(s->draws, draws, draw_bytes);
        s->scene_bytes = sizeof(IWLayerScene) + draw_bytes;
    } else {
        s->scene_bytes = 0;
    }
    ++g_submit.enqueued;
    __atomic_store_n(&s->state, 1u, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&g_submit.work_seq, 1u, __ATOMIC_SEQ_CST);
    ca_futex_wake(&g_submit.work_seq, 1);
    g_submit.prod_idx ^= 1u;
    return 1;
}

/* Scene traversal copies texture IDs into paint records (including ancestors
 * still on the stack). Keep each provisional ID valid across intermediate
 * flushes and subtree rewinds, until the entire walk is over. Reserve only
 * the last 4096 values of the session's monotonically allocated u32 space. */
#define FIRST_UPLOAD_REF (UINT32_MAX - CA_LAYER_LIMIT + 1u)
static uint8_t *upload_arena;
static size_t upload_arena_used;
static struct {
    int active, failed;
    unsigned total, count;
    size_t payload;
    ca_layer_upload_entry entries[CA_LAYER_UPLOAD_BATCH_MAX];
    void *copies[CA_LAYER_UPLOAD_BATCH_MAX];
    uint32_t ids[CA_LAYER_LIMIT];
} frame_uploads;

static void clear_upload_queue(void) {
    for (unsigned i = 0; i < frame_uploads.count; ++i) {
        ca_layer_upload_entry *e = &frame_uploads.entries[i];
        if (frame_uploads.copies[i])
            sys_munmap(frame_uploads.copies[i], (size_t)e->width * e->height * 4);
    }
    upload_arena_used = 0;
    frame_uploads.count = 0;
    frame_uploads.payload = sizeof(uint32_t);
}

static int flush_uploads(void) {
    unsigned n = frame_uploads.count;
    if (frame_uploads.failed || !n)
        return !frame_uploads.failed;
    ca_submit_sync();
    ca_layer_upload_entry *e = frame_uploads.entries;
    uint32_t *ids = frame_uploads.ids + frame_uploads.total - n;
    int ok = n == 1 ? ca_layer_upload(e->width, e->height, e->pixels, ids)
                    : ca_layer_upload_batch(e, n, ids);
    for (unsigned i = 0; ok && i < n; ++i)
        ok = ids[i] && ids[i] < FIRST_UPLOAD_REF;
    clear_upload_queue();
    frame_uploads.failed = !ok;
    return ok;
}

static int upload_texture(uint32_t w, uint32_t h, const void *pixels, uint32_t *out) {
    if (!frame_uploads.active) {
        ca_submit_sync();
        return ca_layer_upload(w, h, pixels, out);
    }
    size_t bytes = (size_t)w * h * 4;
    size_t packet = 4 * sizeof(uint32_t) + bytes;
    if (frame_uploads.failed || frame_uploads.total == CA_LAYER_LIMIT ||
        packet > IW_MAX_MESSAGE - sizeof(uint32_t))
        return 0;
    if ((frame_uploads.count == CA_LAYER_UPLOAD_BATCH_MAX || packet > IW_MAX_MESSAGE - frame_uploads.payload) &&
        !flush_uploads())
        return 0;
    /* A retained bitmap owns its immutable copy until release_texture();
     * solid coverage is static. Only the reusable raster scratch needs a copy. */
    void *copy = NULL;
    if (pixels == pixel_buf) {
        size_t aligned = (bytes + 15u) & ~(size_t)15u;
        if (aligned <= UPLOAD_ARENA_SIZE) {
            if (!upload_arena) {
                void *p = sys_mmap(NULL, UPLOAD_ARENA_SIZE, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if ((uintptr_t)p >= (uintptr_t)-4095)
                    return 0;
                upload_arena = p;
                upload_arena_used = 0;
            }
            if (upload_arena_used + aligned > UPLOAD_ARENA_SIZE) {
                if (!flush_uploads())
                    return 0;
            }
            void *dst = upload_arena + upload_arena_used;
            upload_arena_used += aligned;
            memcpy(dst, pixels, bytes);
            pixels = dst;
        } else {
            copy = sys_mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if ((uintptr_t)copy >= (uintptr_t)-4095)
                return 0;
            memcpy(copy, pixels, bytes);
            pixels = copy;
        }
    }
    unsigned i = frame_uploads.count++;
    frame_uploads.entries[i] = (ca_layer_upload_entry){w, h, pixels};
    frame_uploads.copies[i] = copy;
    frame_uploads.payload += packet;
    *out = FIRST_UPLOAD_REF + frame_uploads.total++;
    return 1;
}

static uint32_t resolve_texture(uint32_t id) {
    return id < FIRST_UPLOAD_REF ? id : frame_uploads.ids[id - FIRST_UPLOAD_REF];
}

static int release_texture(uint32_t id) {
    if (frame_uploads.failed)
        return 0;
    if (frame_uploads.active && id >= FIRST_UPLOAD_REF) {
        if (id - FIRST_UPLOAD_REF >= frame_uploads.total - frame_uploads.count && !flush_uploads())
            return 0;
        id = resolve_texture(id);
    }
    ca_submit_sync();
    int ok = ca_layer_release(id);
    if (!ok && frame_uploads.active)
        frame_uploads.failed = 1;
    return ok;
}

static int finish_frame_uploads(void) {
    if (!flush_uploads())
        return 0; /* caller resets the session, including previously flushed batches */
    frame_uploads.active = 0;
    if (frame_uploads.total) {
        for (unsigned i = 0; i < CA_TEXTURE_LIMIT; ++i)
            cache.entry[i].handle = resolve_texture(cache.entry[i].handle);
        for (unsigned i = 0; i < BITMAPS; ++i)
            bitmaps[i].handle = resolve_texture(bitmaps[i].handle);
        for (unsigned i = 0; i < RASTER_SLOTS; ++i)
            raster_cache[i].handle = resolve_texture(raster_cache[i].handle);
        for (unsigned i = 0; i < ALPHA_CACHE_SLOTS; ++i)
            alpha_cache[i].handle = resolve_texture(alpha_cache[i].handle);
        vibrant_solid_tex = resolve_texture(vibrant_solid_tex);
        for (unsigned i = 0; i < scene.header.count; ++i)
            scene.draws[i].texture = resolve_texture(scene.draws[i].texture);
        frame_uploads.total = 0;
    }
    return 1;
}

/* A no-color CGDrawingLayer has two inputs: an immutable coverage image and
 * independently invalidated SwiftUI paint. On 23G90 its update witness calls
 * setNeedsDisplay (0x18da2a9f8), which sends setNeedsDisplayInRect:
 * (0x183f7b0f8). Observe that inherited selector on this one concrete class.
 * The observer forwards to super and lives with the ObjC class, even between
 * captures. Colliding layers merely invalidate one another's cached paint. */
enum { DAMAGE_LANES = 256 };
static struct {
    void *cls, *superclass;
    void (*forward)(void *, void *, ca_rect);
    uint64_t generation[DAMAGE_LANES];
    int installed;
} drawing_damage;

static unsigned bitmap_hash(void *layer) {
    uintptr_t x = (uintptr_t)layer >> 3;
    return (unsigned)((x ^ (x >> 11)) * 2654435761u);
}

static void mark_drawing_dirty(void *layer) {
    unsigned lane = bitmap_hash(layer) % DAMAGE_LANES;
    __atomic_add_fetch(&drawing_damage.generation[lane], 1, __ATOMIC_RELEASE);
}

static void drawing_invalidated(void *layer, void *cmd, ca_rect rect) {
    mark_drawing_dirty(layer);
    struct { void *receiver, *superclass; } super = {layer, drawing_damage.superclass};
    drawing_damage.forward(&super, cmd, rect);
}
static void filter_detail(void *layer);
static void vibrant_detail(void *layer, void *filter, unsigned index, int background);
static int logged_vibrant;
static void image_detail(void *layer, size_t w, size_t h, ca_rect box);
static void shape_detail(void *layer);
static void multiply_detail(void *layer, const float rgba[4]);
static void corner_paint_detail(void *layer, const ca_node *n, const ca_paint *p);
static void corner_radii_detail(void *layer, const ca_node *n, const char *curve);
static void drawing_mask_detail(unsigned kind, void *image, size_t w, size_t h, double scale,
                                int has_color, const char *result);
static void contents_type_detail(void *layer, const ca_node *n, void *contents, size_t cf_type,
                                 int swizzle_mode, int has_mult);
static void proxy_image_detail(int swizzle_mode, int is_mask, int has_mult, size_t w, size_t h,
                               void *layer, const char *result);
static void nine_slice_detail(void *layer, const ca_node *n, size_t w, size_t h, const char *result);
static void mask_detail(void *layer);
static void native_shadow_detail(void *layer, const ca_node *n, uint32_t w, uint32_t h, unsigned ds);
static void native_mask_detail(void *layer, void *mask, uint32_t w, uint32_t h, int geometric);
static void native_mult_filter_detail(void *layer, const float rgba[4]);

static int starts_with(const char *s, const char *prefix) {
    if (!s || !prefix)
        return 0;
    while (*prefix && *s == *prefix) {
        ++s;
        ++prefix;
    }
    return !*prefix;
}

static int equal(const char *a, const char *b) {
    if (!a || !b)
        return a == b;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int feature_list_contains(const char *list, const char *name) {
    while (list && *list) {
        const char *at = list, *word = name;
        while (*at && *word && *at == *word) {
            ++at;
            ++word;
        }
        if (!*word && (!*at || *at == ':'))
            return 1;
        while (*list && *list != ':')
            ++list;
        if (*list)
            ++list;
    }
    return 0;
}

/* 23G90 SwiftUICore _SwiftUIProxyImage stores a weak CGImageRef in _image
 * (offset 8, encoding "@"). Resolve through libobjc instead of hardcoding. */
static void find_proxy_image(void) {
    if (ca.proxy_image || !ca.get_class || !ca.get_ivar || !ca.ivar_offset || !ca.ivar_type || !ca.load_weak)
        return;
    void *cls = ca.get_class("_SwiftUIProxyImage");
    if (!cls)
        return;
    void *ivar = ca.get_ivar(cls, "_image");
    if (!ivar || !equal(ca.ivar_type(ivar), "@"))
        return;
    ptrdiff_t off = ca.ivar_offset(ivar);
    if (off < (ptrdiff_t)sizeof(void *) || (off % (ptrdiff_t)sizeof(void *)) != 0)
        return;
    ca.proxy_image = cls;
    ca.proxy_image_offset = off;
}

static int metadata(void *(*resolve)(const char *)) {
    if (ca.ready)
        return 1;
#define RES(var, name) \
    do { \
        ca.var = resolve(name); \
        if (!ca.var) { \
            missing_symbol = name; \
            return 0; \
        } \
    } while (0)
    RES(msg, "objc_msgSend");
    RES(get_class, "objc_getClass");
    RES(class_name, "object_getClassName");
    RES(type_id, "CFGetTypeID");
    RES(retain, "CFRetain");
    RES(release, "CFRelease");
    RES(string, "CFStringCreateWithCString");
    RES(atom_string, "CAAtomGetString");
    RES(cg_type, "CGImageGetTypeID");
    RES(back_type, "CABackingStoreGetTypeID");
    RES(surface_type, "IOSurfaceGetTypeID");
    RES(ca_surface_type, "CAIOSurfaceGetTypeID");
    ca.image_queue_type = resolve("CAImageQueueGetTypeID");
    RES(back_image, "CABackingStoreCopyCGImage");
    RES(back_tint, "CABackingStoreCopyTintColor");
    RES(ca_surface, "CAIOSurfaceGetIOSurface");
    ca.iosurface_lookup = resolve("IOSurfaceLookup");
    ca.media_time = resolve("CACurrentMediaTime");
    RES(iw, "CGImageGetWidth");
    RES(ih, "CGImageGetHeight");
    RES(is_mask, "CGImageIsMask");
    /* Optional diagnostics, fast BGRA8 readback, and SwiftUI proxy-image unwrapping. */
    ca.alpha_info = resolve("CGImageGetAlphaInfo");
    ca.bits_per_component = resolve("CGImageGetBitsPerComponent");
    ca.bits_per_pixel = resolve("CGImageGetBitsPerPixel");
    ca.bitmap_info = resolve("CGImageGetBitmapInfo");
    ca.bytes_per_row = resolve("CGImageGetBytesPerRow");
    ca.image_color_space = resolve("CGImageGetColorSpace");
    ca.color_space_name = resolve("CGColorSpaceGetName");
    ca.data_provider = resolve("CGImageGetDataProvider");
    ca.provider_copy_data = resolve("CGDataProviderCopyData");
    ca.data_byte_ptr = resolve("CFDataGetBytePtr");
    ca.data_length = resolve("CFDataGetLength");
    ca.decode = resolve("CGImageGetDecode");
    ca.is_subimage = resolve("CGImageIsSubimage");
    ca.type_id_desc = resolve("CFCopyTypeIDDescription");
    ca.cf_cstr = resolve("CFStringGetCString");
    ca.get_ivar = resolve("class_getInstanceVariable");
    ca.ivar_offset = resolve("ivar_getOffset");
    ca.ivar_type = resolve("ivar_getTypeEncoding");
    ca.load_weak = resolve("objc_loadWeakRetained");
    ca.superclass = resolve("class_getSuperclass");
    ca.instance_method = resolve("class_getInstanceMethod");
    ca.method_imp = resolve("class_getMethodImplementation");
    ca.method_types = resolve("method_getTypeEncoding");
    ca.add_method = resolve("class_addMethod");
    ca.msg_super = resolve("objc_msgSendSuper");
    RES(rgb_create, "CGColorSpaceCreateDeviceRGB");
    RES(match_color, "CGColorCreateCopyByMatchingToColorSpace");
    ca.color_space = resolve("CGColorGetColorSpace");
    ca.cg_color_type = resolve("CGColorGetTypeID");
    RES(components, "CGColorGetNumberOfComponents");
    RES(values, "CGColorGetComponents");
    RES(bitmap, "CGBitmapContextCreate");
    RES(ctx_release, "CGContextRelease");
    RES(draw_image, "CGContextDrawImage");
    RES(clear, "CGContextClearRect");
    RES(clip_mask, "CGContextClipToMask");
    RES(fill_color, "CGContextSetRGBFillColor");
    RES(fill, "CGContextFillRect");
    ca.save_gstate = resolve("CGContextSaveGState");
    ca.restore_gstate = resolve("CGContextRestoreGState");
    ca.clip = resolve("CGContextClip");
    ca.clip_rect = resolve("CGContextClipToRect");
    ca.set_alpha = resolve("CGContextSetAlpha");
    ca.concat_ctm = resolve("CGContextConcatCTM");
    RES(lock, "IOSurfaceLock");
    RES(unlock, "IOSurfaceUnlock");
    ca.get_seed = resolve("IOSurfaceGetSeed");
    ca.surface_id = resolve("IOSurfaceGetID");
    RES(format, "IOSurfaceGetPixelFormat");
    RES(compression, "IOSurfaceGetCompressionTypeOfPlane");
    RES(planes, "IOSurfaceGetPlaneCount");
    RES(sw, "IOSurfaceGetWidthOfPlane");
    RES(sh, "IOSurfaceGetHeightOfPlane");
    RES(stride, "IOSurfaceGetBytesPerRowOfPlane");
    RES(bpe, "IOSurfaceGetBytesPerElementOfPlane");
    RES(offset, "IOSurfaceGetOffsetOfPlane");
    RES(alloc_size, "IOSurfaceGetAllocSize");
    RES(plane, "IOSurfaceGetBaseAddressOfPlane");
    RES(path_empty, "CGPathIsEmpty");
    RES(path_rect, "CGPathIsRect");
    RES(path_bounds, "CGPathGetPathBoundingBox");
    RES(path_elements, "CGPathGetNumberOfElements");
    RES(copy_path, "CGPathCreateCopy");
    cache.paths_equal = resolve("CGPathEqualToPath");
    if (!cache.paths_equal) {
        missing_symbol = "CGPathEqualToPath";
        return 0;
    }
    RES(continuous_path, "CGPathCreateWithContinuousRoundedRect");
    RES(rounded_path, "CGPathCreateWithRoundedRect");
    RES(stroke_color, "CGContextSetRGBStrokeColor");
    RES(line_width, "CGContextSetLineWidth");
    RES(translate, "CGContextTranslateCTM");
    RES(scale_ctm, "CGContextScaleCTM");
    RES(add_path, "CGContextAddPath");
    RES(draw_path, "CGContextDrawPath");
#undef RES
    void *(*register_sel)(const char *) = resolve("sel_registerName");
    if (!register_sel)
        return 0;
#define PROP(var, name) sel.var = register_sel(name);
    CA_SELECTORS(PROP)
#undef PROP
    ca.backdrop = ca.get_class("CABackdropLayer");
    ca.tinted = ca.get_class("CATintedImage");
    ca.label = ca.get_class("UILabel");
    ca.label_layer = ca.get_class("_UILabelLayer");
    ca.label_content = ca.get_class("_UILabelContentLayer");
    ca.filter_class = ca.get_class("CAFilter");
    ca.string_class = ca.get_class("NSString");
    ca.number_class = ca.get_class("NSNumber");
    ca.value_class = ca.get_class("NSValue");
    ca.array_class = ca.get_class("NSArray");
    ca.metal = ca.get_class("CAMetalLayer");
    ca.tiles = ca.get_class("CATiledLayer");
    ca.window_layer = ca.get_class("UIWindowLayer");
    ca.ca_window_layer = ca.get_class("CAWindowLayer");
    ca.text_layer = ca.get_class("CATextLayer");
    ca.transform_layer = ca.get_class("CATransformLayer");
    ca.shape_layer = ca.get_class("CAShapeLayer");
    ca.base_layer = ca.get_class("CALayer");
    ca.text_tiler = ca.get_class("_UITextTiledLayer");
    ca.text_tile = ca.get_class("_UITileLayer");
    ca.field_editor = ca.get_class("UIFieldEditor");
    ca.text_effects_window = ca.get_class("UITextEffectsWindow");
    ca.remote_kb_window = ca.get_class("UIRemoteKeyboardWindow");
    ca.layer_host = ca.get_class("CALayerHost");
    ca.portal_layer = ca.get_class("CAPortalLayer");
    ca.replicator_layer = ca.get_class("CAReplicatorLayer");
    ca.emitter_layer = ca.get_class("CAEmitterLayer");
    ca.eagl_layer = ca.get_class("CAEAGLLayer");
    ca.gradient_layer = ca.get_class("CAGradientLayer");
    ca.shadow_view = ca.get_class("_UIShadowView");
    ca.property_animation = ca.get_class("CAPropertyAnimation");
    ca.animation_group = ca.get_class("CAAnimationGroup");
    ca.transition_animation = ca.get_class("CATransition");
    ca.match_move_animation = ca.get_class("CAMatchMoveAnimation");
    ca.base_init_with_layer = (ca.method_imp && ca.base_layer && sel.initWithLayer)
                                  ? ca.method_imp(ca.base_layer, sel.initWithLayer)
                                  : NULL;
    void *const *sym;
    sym = resolve("kCAGravityResize");
    ca.gravity_resize = sym ? *sym : NULL;
    sym = resolve("kCACornerCurveCircular");
    ca.curve_circular = sym ? *sym : NULL;
    sym = resolve("kCACornerCurveContinuous");
    ca.curve_continuous = sym ? *sym : NULL;
    sym = resolve("kCGColorSpaceSRGB");
    ca.srgb_name = sym ? *sym : NULL;
    find_proxy_image();
    ca.empty_atom = ca.atom_string(0); /* static CFString, not an owned reference */
    if (!ca.rgb)
        ca.rgb = ca.rgb_create();
    if (!ca.radius_key)
        ca.radius_key = ca.string(NULL, "inputRadius", 0x08000100);
    if (!ca.amount_key)
        ca.amount_key = ca.string(NULL, "inputAmount", 0x08000100);
    if (!ca.values_key)
        ca.values_key = ca.string(NULL, "inputValues", 0x08000100);
    if (!ca.matrix_key)
        ca.matrix_key = ca.string(NULL, "inputColorMatrix", 0x08000100);
    if (!ca.aware_key)
        ca.aware_key = ca.string(NULL, "inputBackdropAware", 0x08000100);
    if (!ca.color_key)
        ca.color_key = ca.string(NULL, "inputColor", 0x08000100);
    ca.cg_tid = ca.cg_type();
    ca.back_tid = ca.back_type();
    ca.surface_tid = ca.surface_type();
    ca.ca_surface_tid = ca.ca_surface_type();
    ca.image_queue_tid = ca.image_queue_type ? ca.image_queue_type() : 0;
    ca.cg_color_tid = ca.cg_color_type ? ca.cg_color_type() : 0;
    ca.ready = ca.rgb && ca.radius_key && ca.amount_key && ca.backdrop && ca.tinted && ca.filter_class &&
               ca.number_class;
    if (ca.ready)
        missing_symbol = NULL;
    return ca.ready;
}

#if defined(CA_LAYER_CAPTURE_TEST) && defined(CA_LAYER_TYPED_GETTERS)
/* A host fixture can supply a correctly typed method for each return ABI. */
#define GET(type, obj, selector) ((type (*)(void *, void *))sel.selector)((obj), sel.selector)
#else
#define GET(type, obj, selector) ((type (*)(void *, void *))ca.msg)((obj), sel.selector)
#endif
static void *child_at(void *array, size_t i) {
    return ((void *(*)(void *, void *, size_t))ca.msg)(array, sel.at, i);
}
static void release_children(void *children) {
    if (children && sel.copy && ca.release)
        ca.release(children);
}

static size_t cg_tid(void) { return ca.cg_tid ? ca.cg_tid : ca.cg_type ? ca.cg_type() : 0; }
static size_t back_tid(void) { return ca.back_tid ? ca.back_tid : ca.back_type ? ca.back_type() : 0; }
static size_t surface_tid(void) { return ca.surface_tid ? ca.surface_tid : ca.surface_type ? ca.surface_type() : 0; }
static size_t ca_surface_tid(void) {
    return ca.ca_surface_tid ? ca.ca_surface_tid : ca.ca_surface_type ? ca.ca_surface_type() : 0;
}
static size_t image_queue_tid(void) {
    return ca.image_queue_tid ? ca.image_queue_tid : ca.image_queue_type ? ca.image_queue_type() : 0;
}

static unsigned class_slot(void *cls, unsigned size) {
    uintptr_t x = (uintptr_t)cls >> 2;
    return (unsigned)(((x ^ (x >> 11)) * 2654435761u) & (size - 1u));
}

static uint32_t lookup_class_flags(void *cls) {
    if (!connected || validate_only || !cls)
        return 0;
    unsigned slot = class_slot(cls, CA_CLASS_CACHE_SIZE);
    return class_cache[slot].cls == cls ? class_cache[slot].flags : 0;
}

static void store_class_flags(void *cls, uint32_t flags) {
    if (!connected || validate_only || !cls || !flags)
        return;
    unsigned slot = class_slot(cls, CA_CLASS_CACHE_SIZE);
#ifdef CA_LAYER_CAPTURE_TEST
    if (!class_cache[slot].cls)
        ++class_cache_count;
#endif
    class_cache[slot].cls = cls;
    class_cache[slot].flags = flags;
}

static uint32_t layer_name_flags(void *layer, void *cls) {
    if (!cls || cls == ca.base_layer || !ca.class_name)
        return 0;
    const char *lname = ca.class_name(layer);
    uint32_t flags = CA_CLS_NAME_CACHED;
    if (equal(lname, cg_drawing_layer))
        flags |= CA_CLS_DRAWING_MASK;
    else if (equal(lname, kb_key_view_layer))
        flags |= CA_CLS_DRAWING_MASK | CA_CLS_KB_KEY;
    else if (equal(lname, swiftui_image_layer) || equal(lname, swiftui_image_layer_mangled))
        flags |= CA_CLS_IMAGE_LAYER;
    return flags;
}

static void clear_class_caches(void) {
    for (unsigned i = 0; i < CA_CLASS_CACHE_SIZE; ++i) {
        class_cache[i].cls = NULL;
        class_cache[i].flags = 0;
    }
    for (unsigned i = 0; i < CA_DELEGATE_CACHE_SIZE; ++i) {
        delegate_cache[i].cls = NULL;
        delegate_cache[i].is_label = 0;
    }
#ifdef CA_LAYER_CAPTURE_TEST
    if (class_cache_count)
        class_cache_count = 0;
    if (delegate_cache_count)
        delegate_cache_count = 0;
#endif
    for (unsigned i = 0; i < CA_ANIM_CACHE_SIZE; ++i) {
        anim_class_cache[i].cls = NULL;
        anim_class_cache[i].kind = 0;
    }
}

static void clear_color_cache(void) {
    for (unsigned i = 0; i < CA_COLOR_CACHE_SIZE; ++i) {
        if (color_cache[i].color) {
            ca.release(color_cache[i].color);
            color_cache[i] = (ca_color_entry){0};
        }
    }
}

static void text_tile_detail(void *layer, void *contents, void *image, void *surface, void *tint,
                             const ca_node *n);
static int layer_has_custom_copy_init(void *l);
/* ca_layer_scene.c rect_ok(): finite, within +/-2^24 and non-negative size. */
static int scene_rect_ok(ca_rect r) {
    double v[4] = {r.x, r.y, r.w, r.h};
    for (unsigned i = 0; i < 4; ++i)
        if (!(v[i] >= -16777216.0 && v[i] <= 16777216.0))
            return 0;
    return r.w >= 0 && r.h >= 0;
}
/* Sibling order follows the presentation zPosition while it animates
 * (inspect_animation accepts "zPosition" as geometry). */
static double z_position(void *layer) {
    if (!model_values_only && sel.animations && sel.presentation) {
        void *keys = GET(void *, layer, animations);
        if (keys && GET(size_t, keys, count) && !layer_has_custom_copy_init(layer)) {
            void *pose = GET(void *, layer, presentation);
            if (pose)
                return GET(double, pose, z);
        }
    }
    return GET(double, layer, z);
}
static int is_kind(void *obj, void *cls) {
    return obj && cls && ((unsigned char (*)(void *, void *, void *))ca.msg)(obj, sel.isKind, cls);
}
static int delegate_is_label(void *delegate) {
    if (!delegate)
        return 0;
    if (!connected || validate_only)
        return is_kind(delegate, ca.label);
    void *cls = GET(void *, delegate, cls);
    if (!cls)
        return is_kind(delegate, ca.label);
    unsigned slot = class_slot(cls, CA_DELEGATE_CACHE_SIZE);
    if (delegate_cache[slot].cls == cls)
        return delegate_cache[slot].is_label;
    int yes = is_kind(delegate, ca.label) ? 1 : 0;
#ifdef CA_LAYER_CAPTURE_TEST
    if (!delegate_cache[slot].cls)
        ++delegate_cache_count;
#endif
    delegate_cache[slot].cls = cls;
    delegate_cache[slot].is_label = (uint8_t)yes;
    return yes;
}
static const char *str(void *obj) { return obj ? GET(const char *, obj, utf8) : NULL; }
static const char *filter_type(void *f) {
    if (is_kind(f, ca.filter_class))
        return str(GET(void *, f, type));
    if (is_kind(f, ca.string_class))
        return str(f);
    return NULL;
}

/* CAFilter.name is mutable and need not match its operator: never use it
 * for behavior. A disabled CA filter is inactive regardless of its name. */
static int source_over(void *filter, void *layer) {
    if (!filter)
        return 1;
    if (is_kind(filter, ca.filter_class)) {
        if (!GET(unsigned char, filter, enabled))
            return 1;
        /* 23G90 -[CAFilter type] returns CAAtomGetString(_type).
         * Atom zero is a specific constant object, not NSString spelling.
         * CA_copyRenderValue explicitly returns null for exactly _type==0. */
        if (ca.empty_atom && GET(void *, filter, cls) == ca.filter_class &&
            GET(void *, filter, type) == ca.empty_atom) {
            if (!logged_empty_operator) {
                filter_detail(layer);
                logged_empty_operator = 1;
            }
            return 1;
        }
    }
    const char *ft = filter_type(filter);
    return equal(ft, "sourceOver") || equal(ft, "normalBlendMode");
}
/* Key-down popups inside UITextEffectsWindow / UIRemoteKeyboardWindow set
 * shadowOpacity > 0, layer.mask, and colorBurnBlendMode on ordinary CALayers.
 * Handle those inside the keyboard window rather than declining on keypress. */
static int in_keyboard_window(void *layer) {
    if (!ca.text_effects_window && !ca.remote_kb_window)
        return 0;
    for (unsigned step = 0; layer && step < 64; ++step) {
        void *win = GET(void *, layer, delegate);
        if (is_kind(win, ca.text_effects_window) || is_kind(win, ca.remote_kb_window))
            return 1;
        layer = GET(void *, layer, parent);
    }
    return 0;
}
/* Classic 23G90 keyboard keycap layers (_UIKBKeyViewLayer) and key-down popup
 * containers (UIKBVisualEffectView inside the keyboard window) apply
 * colorBurnBlendMode; pass through only that observed operator. */
static int kb_popup_effect_layer(void *layer) {
    void *owner = GET(void *, layer, delegate);
    return owner && equal(ca.class_name(owner), "UIKBVisualEffectView") && in_keyboard_window(layer);
}
static int kb_key_compositing(void *filter, void *layer, unsigned cls_flags) {
    if (!equal(filter_type(filter), "colorBurnBlendMode"))
        return 0;
    int is_kb = (cls_flags & CA_CLS_NAME_CACHED) ? !!(cls_flags & CA_CLS_KB_KEY)
                                                 : equal(ca.class_name(layer), kb_key_view_layer);
    return is_kb || kb_popup_effect_layer(layer);
}
static int filter_number(void *f, void *key, double *out) {
    void *value = ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, key);
    if (!is_kind(value, ca.number_class))
        return 0;
    *out = GET(double, value, number);
    return __builtin_isfinite(*out);
}
static int diag_transform(ca_transform t, int identity) {
    for (int i = 0; i < 16; ++i) {
        if ((i == 0 || i == 5 || i == 10) && !identity) {
            if (!(t.cell[i] > 0) || !__builtin_isfinite(t.cell[i]))
                return 0;
        } else if ((i == 12 || i == 13 || i == 14) && !identity) {
            if (!__builtin_isfinite(t.cell[i]))
                return 0;
        } else if (t.cell[i] != (i % 5 == 0 ? 1.0 : 0.0))
            return 0;
    }
    return 1;
}

/* A finite 2-D affine transform (no perspective) with zero determinant maps
 * the layer onto a line or a point. */
static int flat_degenerate(ca_transform t) {
    for (int i = 0; i < 16; ++i)
        if (!__builtin_isfinite(t.cell[i]))
            return 0;
    if (t.cell[3] != 0 || t.cell[7] != 0 || t.cell[11] != 0 || t.cell[15] != 1)
        return 0;
    return t.cell[0] * t.cell[5] - t.cell[1] * t.cell[4] == 0;
}

static int representable_corner_mask(unsigned mask) {
    if (!mask || mask > 15u)
        return 0;
    unsigned v = ((mask & 3u) ? 3u : 0u) | ((mask & 12u) ? 12u : 0u);
    unsigned h = ((mask & 5u) ? 5u : 0u) | ((mask & 10u) ? 10u : 0u);
    return mask == (v & h);
}

/* A pi rotation around Z (including sin(pi)'s floating-point residual).
 * Keep other rotations, perspective and Z coupling on the existing path. */
static int half_turn_transform(ca_transform t) {
    if (t.cell[0] != -1.0 || t.cell[5] != -1.0 ||
        !(__builtin_fabs(t.cell[1]) <= 4e-16 && __builtin_fabs(t.cell[4]) <= 4e-16))
        return 0;
    t.cell[0] = t.cell[5] = 1.0;
    t.cell[1] = t.cell[4] = 0;
    return diag_transform(t, 0);
}

static int raster_affine(ca_transform t) {
    if (!__builtin_isfinite(t.cell[0]) || !__builtin_isfinite(t.cell[1]) ||
        !__builtin_isfinite(t.cell[4]) || !__builtin_isfinite(t.cell[5]))
        return 0;
    t.cell[0] = t.cell[5] = 1;
    t.cell[1] = t.cell[4] = 0;
    return diag_transform(t, 0);
}

/* Planar 2D positive scale + translation sublayerTransform (plus optional
 * finite row 2 such as m34 = -1/500 perspective hint on flat z=0 children).
 * Pure XY translation (m11==1, m22==1, row 2 == [0,0,1,0]) has zero Z coupling
 * and requires no child flatness proof; scaled or Z-coupled matrices require
 * flat_2d_children(). */
static int planar_2d_subtransform(ca_transform t, double *out_sx, double *out_sy,
                                  double *out_tx, double *out_ty, int *needs_flat) {
    if (!(t.cell[0] > 0.0) || !__builtin_isfinite(t.cell[0]) ||
        !(t.cell[5] > 0.0) || !__builtin_isfinite(t.cell[5]) ||
        !__builtin_isfinite(t.cell[8]) || !__builtin_isfinite(t.cell[9]) ||
        !__builtin_isfinite(t.cell[10]) || !__builtin_isfinite(t.cell[11]) ||
        !__builtin_isfinite(t.cell[12]) || !__builtin_isfinite(t.cell[13]))
        return 0;
    if (t.cell[1] != 0.0 || t.cell[2] != 0.0 || t.cell[3] != 0.0 ||
        t.cell[4] != 0.0 || t.cell[6] != 0.0 || t.cell[7] != 0.0 ||
        t.cell[14] != 0.0 || t.cell[15] != 1.0)
        return 0;
    int z_coupled = (t.cell[8] != 0.0 || t.cell[9] != 0.0 || t.cell[10] != 1.0 || t.cell[11] != 0.0);
    if (out_sx) *out_sx = t.cell[0];
    if (out_sy) *out_sy = t.cell[5];
    if (out_tx) *out_tx = t.cell[12];
    if (out_ty) *out_ty = t.cell[13];
    if (needs_flat) *needs_flat = z_coupled || t.cell[0] != 1.0 || t.cell[5] != 1.0;
    return 1;
}

static int is_known_safe_copy_init_class(void *cls) {
    return !cls || cls == ca.base_layer || cls == ca.shape_layer || cls == ca.backdrop ||
           cls == ca.window_layer || cls == ca.ca_window_layer || cls == ca.text_layer ||
           cls == ca.label_layer || cls == ca.label_content || cls == ca.text_tiler ||
           cls == ca.text_tile || cls == ca.portal_layer || cls == ca.replicator_layer;
}

static int layer_has_custom_copy_init(void *l) {
    if (!l || !ca.method_imp || !sel.initWithLayer)
        return 0;
    void *base_imp = ca.base_init_with_layer;
    if (!base_imp && ca.base_layer)
        base_imp = ca.base_init_with_layer = ca.method_imp(ca.base_layer, sel.initWithLayer);
    if (!base_imp)
        return 0;
    void *cls = GET(void *, l, cls);
    if (is_known_safe_copy_init_class(cls))
        return 0;
    return ca.method_imp(cls, sel.initWithLayer) != base_imp;
}

static double stable_layer_scale(void *layer, double fallback) {
    double ls = sel.scale ? GET(double, layer, scale) : 0.0;
    if (ls > 1.0 && ls <= 8.0 && __builtin_isfinite(ls))
        return ls;
    if (scene.scale > 0.0 && scene.scale <= 8.0 && __builtin_isfinite(scene.scale))
        return scene.scale;
    if (ls > 0.0 && ls <= 8.0 && __builtin_isfinite(ls))
        return ls;
    return fallback;
}

static int flat_2d_children(void *subs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        void *ch = child_at(subs, i);
        if (!ch)
            return 0;
        if (GET(unsigned char, ch, hidden) || GET(float, ch, opacity) == 0.0f)
            continue;
        if (ca.transform_layer && is_kind(ch, ca.transform_layer))
            return 0;
        if (GET(double, ch, z) != 0.0)
            return 0;
        ca_transform ct = GET(ca_transform, ch, transform);
        if (!__builtin_isfinite(ct.cell[0]) || !__builtin_isfinite(ct.cell[1]) ||
            !__builtin_isfinite(ct.cell[4]) || !__builtin_isfinite(ct.cell[5]) ||
            !__builtin_isfinite(ct.cell[12]) || !__builtin_isfinite(ct.cell[13]))
            return 0;
        if (ct.cell[2] != 0.0 || ct.cell[3] != 0.0 ||
            ct.cell[6] != 0.0 || ct.cell[7] != 0.0 ||
            ct.cell[14] != 0.0 || ct.cell[15] != 1.0)
            return 0;
    }
    return 1;
}

/* A 3-D transform without its own perspective whose z = 0 projection is a
 * positive or edge-on axis scale: a rotation about the X or Y axis (UIPickerView
 * and UIDatePicker wheel rows, card flips). A layer flattens into its
 * superlayer's plane, so CA draws exactly that projection. 1 = projection
 * usable (cells 0/5 > 0), -1 = edge-on or back-facing (nothing to draw). */
static int orthographic_diag(ca_transform t) {
    for (unsigned i = 0; i < 16; ++i)
        if (!__builtin_isfinite(t.cell[i]))
            return 0;
    if (t.cell[1] != 0 || t.cell[4] != 0 || t.cell[3] != 0 || t.cell[7] != 0 || t.cell[11] != 0 ||
        t.cell[15] != 1)
        return 0;
    if (t.cell[2] == 0 && t.cell[6] == 0 && t.cell[8] == 0 && t.cell[9] == 0)
        return 0; /* not a 3-D rotation: the 2-D paths decide */
    return t.cell[0] > 1e-6 && t.cell[5] > 1e-6 ? 1 : -1;
}

/* Wheel rows under a perspective sublayerTransform (m34): drawn as their
 * orthographic projection. Exact without the perspective; with it, rows far
 * from the wheel center are drawn slightly too wide. */
static int orthographic_children(void *subs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        void *ch = child_at(subs, i);
        if (!ch)
            return 0;
        if (GET(unsigned char, ch, hidden) || GET(float, ch, opacity) == 0.0f)
            continue;
        if ((ca.transform_layer && is_kind(ch, ca.transform_layer)) || GET(double, ch, z) != 0.0)
            return 0;
        ca_transform ct = GET(ca_transform, ch, transform);
        if (orthographic_diag(ct))
            continue;
        if (!__builtin_isfinite(ct.cell[0]) || !__builtin_isfinite(ct.cell[1]) ||
            !__builtin_isfinite(ct.cell[4]) || !__builtin_isfinite(ct.cell[5]) ||
            !__builtin_isfinite(ct.cell[12]) || !__builtin_isfinite(ct.cell[13]) ||
            ct.cell[2] != 0.0 || ct.cell[3] != 0.0 || ct.cell[6] != 0.0 || ct.cell[7] != 0.0 ||
            ct.cell[15] != 1.0)
            return 0;
    }
    return 1;
}

/* A CATransformLayer renders only its sublayers, which join its 3-D context
 * instead of flattening into its plane (Spotify Encore LayoutOnlyLayer).
 * When every visible member stays parallel to the screen (no perspective,
 * no x/y-dependent depth) the context projects exactly like a flattening
 * container and zPosition only orders siblings. A nested transform layer
 * merges its sublayers into the same depth sort, so then every depth in the
 * context must be 0 for tree order to remain the paint order. */
static int flat_transform_context(void *subs, size_t count, int nested, unsigned depth) {
    if (depth > 8 || count > CA_LAYER_LIMIT)
        return 0;
    int zero_depth = nested;
    for (size_t i = 0; i < count && !zero_depth; ++i) {
        void *ch = child_at(subs, i);
        if (!ch)
            return 0;
        if (!GET(unsigned char, ch, hidden) && GET(float, ch, opacity) != 0.0f &&
            is_kind(ch, ca.transform_layer))
            zero_depth = 1;
    }
    for (size_t i = 0; i < count; ++i) {
        void *ch = child_at(subs, i);
        if (!ch)
            return 0;
        if (GET(unsigned char, ch, hidden) || GET(float, ch, opacity) == 0.0f)
            continue;
        double z = GET(double, ch, z);
        if (!__builtin_isfinite(z) || (zero_depth && z != 0.0))
            return 0;
        ca_transform ct = GET(ca_transform, ch, transform);
        if (!__builtin_isfinite(ct.cell[0]) || !__builtin_isfinite(ct.cell[1]) ||
            !__builtin_isfinite(ct.cell[4]) || !__builtin_isfinite(ct.cell[5]) ||
            !__builtin_isfinite(ct.cell[12]) || !__builtin_isfinite(ct.cell[13]))
            return 0;
        if (ct.cell[2] != 0.0 || ct.cell[3] != 0.0 || ct.cell[6] != 0.0 || ct.cell[7] != 0.0 ||
            ct.cell[11] != 0.0 || ct.cell[14] != 0.0 || ct.cell[15] != 1.0)
            return 0;
        if (is_kind(ch, ca.transform_layer)) {
            void *gsubs = GET(void *, ch, subs);
            size_t gc = gsubs ? GET(size_t, gsubs, count) : 0;
            if (gc && !flat_transform_context(gsubs, gc, 1, depth + 1))
                return 0;
        }
    }
    return 1;
}

static int is_cutout_blend_filter(void *filter) {
    if (!filter)
        return 0;
    if (is_kind(filter, ca.filter_class) && !GET(unsigned char, filter, enabled))
        return 0;
    const char *t = filter_type(filter);
    return equal(t, "destOut") || equal(t, "destIn");
}

static int is_raster_blend_filter(void *filter) {
    if (!filter)
        return 0;
    if (is_kind(filter, ca.filter_class) && !GET(unsigned char, filter, enabled))
        return 0;
    const char *t = filter_type(filter);
    return equal(t, "destOut") || equal(t, "destIn") || equal(t, "overlayBlendMode") ||
           equal(t, "screenBlendMode") || equal(t, "softLightBlendMode") ||
           equal(t, "plusL") || equal(t, "plusD");
}

static int has_raster_blend_child(void *subs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        void *ch = child_at(subs, i);
        if (!ch || GET(unsigned char, ch, hidden) || GET(float, ch, opacity) == 0.0f)
            continue;
        if (is_raster_blend_filter(GET(void *, ch, composite)))
            return 1;
    }
    return 0;
}

static int read_color(void *color, float rgba[4]);

/* 23G90 CALayer has two corner APIs:
 * 1. Classic cornerRadius + maskedCorners + cornerCurve (_usesCornerRadii == 0).
 * 2. Per-corner CACornerRadii (_usesCornerRadii == 1, set by iOS 26
 *    UIView.cornerConfiguration -> sub_18991e8f8 -> setCornerRadii: +
 *    setCornerCurve:continuous while leaving cornerRadius == 0).
 * In renderInContext: (0x183ffdeac), _renderBackgroundInContext: (0x184000460),
 * and CA::OGL::MaskCorners::begin (0x183fdb03c), _usesCornerRadii == 1 takes
 * precedence and ignores cornerRadius and maskedCorners. */
static const char *read_corners(void *layer, void *corner_src, ca_node *n) {
    if (GET(void *, corner_src, cornerContents))
        return "corner-contents";
    int uses_radii = !!GET(unsigned char, corner_src, usesCornerRadii);
    double cr[4] = {0, 0, 0, 0}; /* [0]=TL, [1]=TR, [2]=BL, [3]=BR */
    if (uses_radii) {
        ca_corner_radii r = GET(ca_corner_radii, corner_src, cornerRadii);
        const double pairs[4][2] = {
            {r.tl_w, r.tl_h},
            {r.tr_w, r.tr_h},
            {r.bl_w, r.bl_h},
            {r.br_w, r.br_h},
        };
        for (unsigned i = 0; i < 4; ++i) {
            double w = pairs[i][0], h = pairs[i][1];
            if (!__builtin_isfinite(w) || !__builtin_isfinite(h) || w < 0 || h < 0)
                return "geometry";
            if (w || h)
                n->unsupported_stroke_corners = 1;
            if (w == 0 || h == 0)
                continue;
            if (w != h)
                return "elliptical-corner";
            cr[i] = w;
        }
    } else {
        double raw = GET(double, corner_src, radius);
        uint64_t raw_bits;
        memcpy(&raw_bits, &raw, sizeof(raw_bits));
        if (raw_bits == 0x7ffc000000000000ULL) {
            /* 23G90 kCALayerCornerRadiusAutomaticPill (0x184252c80). */
            if (!__builtin_isfinite(n->bounds.w) || !__builtin_isfinite(n->bounds.h) || n->bounds.w < 0 ||
                n->bounds.h < 0)
                return "geometry";
            raw = (n->bounds.w < n->bounds.h ? n->bounds.w : n->bounds.h) * 0.5;
        }
        if (!__builtin_isfinite(raw) || raw < 0)
            return "geometry";
        if (raw > 0) {
            size_t mask = GET(size_t, corner_src, corners);
            n->stroke_corner_radius = raw;
            n->unsupported_stroke_corners = mask != 15u;
            if (mask > 15u)
                return "corner-shape";
            for (unsigned i = 0; i < 4; ++i)
                cr[i] = (mask & (1u << i)) ? raw : 0.0;
        }
    }
    unsigned cmask = 0;
    double common = 0;
    int heterogeneous = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (cr[i] > 0) {
            cmask |= 1u << i;
            if (common == 0)
                common = cr[i];
            else if (cr[i] != common)
                heterogeneous = 1;
        }
    }
    if (!cmask) {
        n->radius = 0;
        n->corner_mask = 0;
        n->continuous_radius = 0;
        return NULL;
    }
    void *curve_obj = GET(void *, corner_src, cornerCurve);
    const char *curve = NULL;
    int circular = ca.curve_circular && curve_obj == ca.curve_circular;
    int continuous = !circular && ca.curve_continuous && curve_obj == ca.curve_continuous;
    if (!circular && !continuous) {
        curve = str(curve_obj);
        circular = equal(curve, "circular");
        continuous = equal(curve, "continuous");
    }
    n->stroke_continuous = !uses_radii && continuous;
    if (!circular && !continuous)
        return "corner-shape";
    int backdrop = (n->cls_flags & CA_CLS_COMPUTED) ? !!(n->cls_flags & CA_CLS_BACKDROP) : is_kind(layer, ca.backdrop);
    /* Non-clipping, non-backdrop layers without backgroundColor have no
     * painted geometry affected by corner rounding (border/shadow are checked
     * right after this in read_node). */
    /* A native gradient paints its whole bounds and follows the corners too. */
    int gradient_leaf = !n->clips && !backdrop && !n->count && ca.gradient_layer && is_kind(layer, ca.gradient_layer);
    if (!n->clips && !backdrop) {
        void *bg = n->has_bg ? n->bg : GET(void *, layer, bg);
        n->bg = bg;
        n->has_bg = 1;
        if (!bg && !gradient_leaf) {
            n->radius = 0;
            n->corner_mask = 0;
            n->continuous_radius = 0;
            return NULL;
        }
    }
    int empty_leaf = !uses_radii && continuous && !n->count && (n->cls == ca.base_layer || backdrop) &&
                     !n->content_pose && !GET(void *, layer, contents);
    int leaf_fill_only = empty_leaf && n->cls == ca.base_layer;
    int backdrop_leaf = empty_leaf && backdrop;
    /* A classic continuous path covers either the background alone, or the
     * whole composited subtree when masksToBounds is set. */
    if (!uses_radii && continuous && cmask == 15u && !heterogeneous && (n->clips || !backdrop || backdrop_leaf)) {
        n->continuous_radius = common;
        n->continuous_clip = (n->clips && !leaf_fill_only) || backdrop_leaf || gradient_leaf;
        n->radius = 0;
        n->corner_mask = 0;
        return NULL;
    }
    if (heterogeneous || !representable_corner_mask(cmask))
        return "corner-shape";
    /* For _usesCornerRadii == 1 (iOS 26 UICornerConfiguration), 23G90 CALayer's
     * renderInContext: (0x183ffe4b4) and _renderBackgroundInContext:
     * (0x184000528) both clip/fill with _CA_CGContextAddUnevenRoundRect
     * (circular quarter-arcs, 0x18463cdf4) even though UIKit sets continuous.
     * In live mode (n->allow_raster), also accept classic continuous partial
     * corners (e.g. UISheetPresentationController top-2-corner mask=0x3) via
     * the native inline GPU rounded-rect path instead of a 9.76 MB CPU
     * raster_subtree fallback every animation frame. */
    if (!circular && !(continuous && (uses_radii || n->allow_raster)))
        return "corner-shape";
    n->radius = common;
    n->corner_mask = cmask;
    n->continuous_radius = 0;
    n->continuous_clip = 0;
    if (uses_radii && !validate_only && !logged_corner_radii) {
        corner_radii_detail(layer, n, curve ? curve : (continuous ? "continuous" : "circular"));
        logged_corner_radii = 1;
    }
    return NULL;
}

enum {
    ANIM_OPACITY = 1,
    ANIM_BG = 2,
    ANIM_GEOMETRY = 4,
    ANIM_CONTENTS = 8,
    ANIM_CORNERS = 16,
    ANIM_SHAPE = 32,
    ANIM_SHADOW = 64,
    ANIM_BORDER = 128,
    ANIM_HIDDEN = 256,
    ANIM_OTHER = 512,
    ANIM_CLIPS = 1024,
    ANIM_FILTERS = 2048,
    ANIM_SUBTRANSFORM = 4096,
    ANIM_GRADIENT = 8192,
};

static uint8_t classify_animation_uncached(void *anim) {
    if (ca.animation_group && is_kind(anim, ca.animation_group))
        return 3;
    if (is_kind(anim, ca.property_animation))
        return 2;
    if ((ca.transition_animation && is_kind(anim, ca.transition_animation)) ||
        equal(ca.class_name(anim), "CATransition"))
        return 4;
    if ((ca.match_move_animation && is_kind(anim, ca.match_move_animation)) ||
        equal(ca.class_name(anim), "CAMatchMoveAnimation"))
        return 5;
    return 1;
}

static uint8_t classify_animation(void *anim) {
    if (connected && !validate_only) {
        void *acls = GET(void *, anim, cls);
        if (acls) {
            unsigned slot = class_slot(acls, CA_ANIM_CACHE_SIZE);
            if (anim_class_cache[slot].cls == acls)
                return anim_class_cache[slot].kind;
            uint8_t kind = classify_animation_uncached(anim);
            anim_class_cache[slot].cls = acls;
            anim_class_cache[slot].kind = kind;
            return kind;
        }
    }
    return classify_animation_uncached(anim);
}

static int inspect_animation(void *layer, void *layer_cls, void *anim, int is_shape, int is_backdrop,
                             int allow_raster, unsigned depth, unsigned *total, unsigned *flags) {
    if (!anim || depth > 4 || *total >= 64)
        return 0;
    ++(*total);
    uint8_t akind = classify_animation(anim);
    if (akind == 3) {
        if (depth == 4)
            return 0;
        void *subs = GET(void *, anim, groupAnims);
        size_t n = subs ? GET(size_t, subs, count) : 0;
        if (n > 64 - *total)
            return 0;
        for (size_t i = 0; i < n; ++i) {
            if (!inspect_animation(layer, layer_cls, child_at(subs, i), is_shape, is_backdrop, allow_raster,
                                   depth + 1, total, flags))
                return 0;
        }
        return 1;
    }
    if (akind == 4) {
        /* Reddit attaches CATransition directly to UIWindowLayer (root layer,
         * where subtree rasterization is forbidden). Accept cleanly via the
         * committed-model pose; non-window CATransitions still set ANIM_OTHER. */
        if (layer_cls && (layer_cls == ca.window_layer || layer_cls == ca.ca_window_layer))
            return 1;
        *flags |= ANIM_OTHER;
        return 1;
    }
    if (akind == 5) {
        /* Aidoku _UIContextMenuPlatterTransitionView attaches CAMatchMoveAnimation:
         * in live mode sample presentation geometry and opacity instead of dropping frames. */
        if (allow_raster)
            *flags |= ANIM_GEOMETRY | ANIM_OPACITY;
        else
            *flags |= ANIM_OTHER;
        return 1;
    }
    if (akind != 2) {
        *flags |= ANIM_OTHER;
        return 1;
    }
    const char *path = str(GET(void *, anim, keyPath));
    if (equal(path, "opacity") || equal(path, "allowsGroupOpacity"))
        *flags |= ANIM_OPACITY;
    else if (equal(path, "hidden"))
        *flags |= ANIM_HIDDEN;
    else if (equal(path, "masksToBounds"))
        *flags |= ANIM_CLIPS;
    else if (equal(path, "backgroundColor"))
        *flags |= ANIM_BG;
    else if (equal(path, "sublayerTransform") || starts_with(path, "sublayerTransform."))
        *flags |= ANIM_SUBTRANSFORM;
    else if (equal(path, "position") || equal(path, "position.x") || equal(path, "position.y") ||
             equal(path, "position.z") || equal(path, "anchorPoint") || equal(path, "anchorPointZ") ||
             equal(path, "frame") || equal(path, "zPosition") ||
             equal(path, "bounds") || equal(path, "bounds.origin") ||
             equal(path, "bounds.origin.x") || equal(path, "bounds.origin.y") || equal(path, "bounds.size") ||
             equal(path, "bounds.size.width") || equal(path, "bounds.size.height") ||
             equal(path, "transform") || equal(path, "transform.scale") || equal(path, "transform.scale.x") ||
             equal(path, "transform.scale.y") || equal(path, "transform.scale.z") ||
             equal(path, "transform.rotation") || equal(path, "transform.rotation.x") ||
             equal(path, "transform.rotation.y") || equal(path, "transform.rotation.z") ||
             equal(path, "transform.translation") || equal(path, "transform.translation.x") ||
             equal(path, "transform.translation.y") || equal(path, "transform.translation.z"))
        *flags |= ANIM_GEOMETRY;
    else if (equal(path, "contents") || equal(path, "contentsTransform") ||
             equal(path, "contentsMultiplyColor") || equal(path, "contentsScale") ||
             equal(path, "contentsRect") || equal(path, "contentsCenter") ||
             equal(path, "contentsGravity") || equal(path, "contentsScaling") ||
             equal(path, "literalContentsCenter") || equal(path, "contentsSwizzle"))
        *flags |= ANIM_CONTENTS;
    else if (equal(path, "cornerRadius") || equal(path, "cornerRadii") ||
             starts_with(path, "cornerRadii.") ||
             equal(path, "maskedCorners") || equal(path, "cornerCurve") ||
             equal(path, "continuousCorners") || equal(path, "cornerContents"))
        *flags |= ANIM_CORNERS;
    else if (equal(path, "shadowOpacity") || equal(path, "shadowRadius") || equal(path, "shadowOffset") ||
             equal(path, "shadowOffset.width") || equal(path, "shadowOffset.height") ||
             equal(path, "shadowOffset.x") || equal(path, "shadowOffset.y") ||
             equal(path, "shadowPath") || equal(path, "shadowColor") || equal(path, "shadowPathIsBounds"))
        *flags |= ANIM_SHADOW;
    else if (equal(path, "borderWidth") || equal(path, "borderColor") || equal(path, "borderOffset"))
        *flags |= ANIM_BORDER;
    else if (is_shape && (equal(path, "path") || equal(path, "strokeStart") || equal(path, "strokeEnd") ||
                          equal(path, "fillColor") || equal(path, "strokeColor") ||
                          equal(path, "lineWidth") || equal(path, "lineDashPhase")))
        *flags |= ANIM_SHAPE;
    else if ((equal(path, "colors") || equal(path, "locations") || equal(path, "startPoint") ||
              equal(path, "endPoint") || starts_with(path, "startPoint.") || starts_with(path, "endPoint.")) &&
             ca.gradient_layer && is_kind(layer, ca.gradient_layer))
        *flags |= ANIM_GRADIENT;
    else if (is_backdrop && equal(path, "scale"))
        return 1; /* CABackdropLayer downsampling scale factor during blur fade-in/out */
    else if (is_backdrop && (equal(path, "filters.gaussianBlur.inputRadius") ||
                             equal(path, "filters.colorSaturate.inputAmount") ||
                             equal(path, "filters.colorBrightness.inputAmount") ||
                             equal(path, "filters.luminanceCurveMap.inputAmount")))
        *flags |= ANIM_FILTERS;
    else if (equal(path, "currentFrame") && equal(ca.class_name(layer), "Lottie.CoreAnimationLayer"))
        return 1; /* Lottie progress-tracking driver; visual animations live on child layers */
    else if (equal(path, "opaque") || equal(path, "doubleSided") || equal(path, "needsDisplayOnBoundsChange") ||
             equal(path, "hitTestsAsOpaque") || equal(path, "allowsHitTesting") ||
             equal(path, "drawsAsynchronously") || equal(path, "invertsShadow") ||
             equal(path, "onOrderIn") || equal(path, "onOrderOut") || equal(path, "kCAOnOrderIn") ||
             equal(path, "sublayers") || equal(path, "allowsEdgeAntialiasing") ||
             equal(path, "edgeAntialiasingMask") || equal(path, "allowsGroupBlending") ||
             equal(path, "allowsDisplayCompositing") || equal(path, "shouldRasterize") ||
             equal(path, "rasterizationScale") || equal(path, "sortsSublayers") ||
             equal(path, "acceleratesDrawing") || equal(path, "minificationFilter") ||
             equal(path, "magnificationFilter") || equal(path, "contentsFormat") ||
             equal(path, "uiFractionalProgress") || equal(path, "updateContainers") ||
             starts_with(path, "filters.opacityPair.") ||
             starts_with(path, "filters.displacementMap.") ||
             starts_with(path, "_ui_") || starts_with(path, "_UI") || starts_with(path, "__UI") ||
             starts_with(path, "UIView") || starts_with(path, "com.apple.UIKit."))
        return 1; /* UIKit / Telegram non-visual / animation-tracking sentinel keyPaths */
    else
        *flags |= ANIM_OTHER;
    return 1;
}

/* Model layers own their children, backing stores and display callbacks.
 * Sample only the animated properties from CA's read-only presentation layer. */
static int animated_properties(void *layer, void *layer_cls, void *keys, size_t count, int is_shape,
                               int is_backdrop, int allow_raster) {
    unsigned flags = 0, total = 0;
    if (count > 64)
        return -1;
    for (size_t i = 0; i < count; ++i) {
        void *anim = ((void *(*)(void *, void *, void *))ca.msg)(layer, sel.animForKey, child_at(keys, i));
        if (!inspect_animation(layer, layer_cls, anim, is_shape, is_backdrop, allow_raster, 0, &total, &flags))
            return -1;
    }
    return (int)flags;
}

static int classify_shape_layer(void *layer, void *cls, int *out_any_shape) {
    if (!ca.shape_layer || !is_kind(layer, ca.shape_layer)) {
        if (out_any_shape)
            *out_any_shape = 0;
        return 0;
    }
    if (out_any_shape)
        *out_any_shape = 1;
    if (cls == ca.shape_layer)
        return 1;
    /* Accept any CAShapeLayer subclass (e.g. YouTube MDCLegacyInkLayerForegroundRipple)
     * that inherits CAShapeLayer's own drawInContext: and display IMPs unchanged. */
    if (ca.method_imp && sel.drawSelf && sel.displaySelf && cls) {
        void *shape_draw = ca.method_imp(ca.shape_layer, sel.drawSelf);
        void *shape_disp = ca.method_imp(ca.shape_layer, sel.displaySelf);
        if (shape_draw && shape_disp &&
            ca.method_imp(cls, sel.drawSelf) == shape_draw &&
            ca.method_imp(cls, sel.displaySelf) == shape_disp)
            return 1;
    }
    const char *name = ca.class_name(layer);
    return equal(name, "_TtC7SwiftUIP33_E19F490D25D5E0EC8A24903AF958E34115ColorShapeLayer") ||
           equal(name, swiftui_mask_layer) || equal(name, swiftui_mask_layer_mangled);
}

static int is_supported_shape_layer(void *layer, void *cls) {
    return classify_shape_layer(layer, cls, NULL);
}

static int has_enabled_filters(void *filters) {
    size_t nf = filters ? GET(size_t, filters, count) : 0;
    if (nf > 64)
        return 1;
    for (size_t i = 0; i < nf; ++i) {
        void *f = child_at(filters, i);
        if (!is_kind(f, ca.filter_class) || GET(unsigned char, f, enabled))
            return 1;
    }
    return 0;
}

/* Classify an opaque, static, leaf rectangular or circular rounded-rect mask
 * (plain CALayer or rect CAShapeLayer) so ca_layer_scene can fold it directly
 * into scissor/rounded-mask without uploading a coverage texture. */
static void classify_rect_mask(void *mask, ca_node *n) {
    void *mkeys = GET(void *, mask, animations);
    if (mkeys && GET(size_t, mkeys, count))
        return;
    if (GET(float, mask, opacity) != 1.0f || GET(unsigned char, mask, flipped))
        return;
    ca_transform mt = GET(ca_transform, mask, transform);
    if (!diag_transform(mt, 0))
        return;
    void *msubs = GET(void *, mask, subs);
    if (msubs && GET(size_t, msubs, count))
        return;
    if (GET(void *, mask, contents) || GET(void *, mask, mask) || GET(float, mask, shadow) > 0 ||
        GET(double, mask, border) > 0)
        return;
    if (!source_over(GET(void *, mask, composite), mask))
        return;
    if (has_enabled_filters(GET(void *, mask, filters)))
        return;
    if (has_enabled_filters(GET(void *, mask, bgFilters)))
        return;
    ca_rect mframe = GET(ca_rect, mask, frame);
    ca_rect mbounds = GET(ca_rect, mask, bounds);
    if (!__builtin_isfinite(mframe.x) || !__builtin_isfinite(mframe.y) || !__builtin_isfinite(mframe.w) ||
        !__builtin_isfinite(mframe.h) || mframe.w < 0 || mframe.h < 0 ||
        !__builtin_isfinite(mbounds.x) || !__builtin_isfinite(mbounds.y) ||
        !__builtin_isfinite(mbounds.w) || !__builtin_isfinite(mbounds.h) || mbounds.w < 0 || mbounds.h < 0)
        return;
    void *mcls = GET(void *, mask, cls);
    uint32_t mflags = lookup_class_flags(mcls);
    int mask_is_shape = (mflags & CA_CLS_COMPUTED) ? !!(mflags & CA_CLS_NATIVE_SHAPE)
                                                   : is_supported_shape_layer(mask, mcls);
    if (mask_is_shape) {
        if (GET(unsigned char, mask, clips))
            return;
        void *mbg = GET(void *, mask, bg);
        if (mbg) {
            float bgc[4] = {0};
            if (!read_color(mbg, bgc) || bgc[3] > 0)
                return;
        }
        void *stroke = GET(void *, mask, strokeColor);
        if (stroke) {
            float sc[4] = {0};
            if (!read_color(stroke, sc) || (sc[3] > 0 && GET(double, mask, lineWidth) > 0))
                return;
        }
        void *fill = GET(void *, mask, fillColor);
        float fc[4] = {0};
        if (!fill || !read_color(fill, fc) || fc[3] != 1.0f)
            return;
        void *path = GET(void *, mask, path);
        ca_rect pr = {0};
        if (!path || ca.path_empty(path) || !ca.path_rect(path, &pr) ||
            !__builtin_isfinite(pr.x) || !__builtin_isfinite(pr.y) ||
            !__builtin_isfinite(pr.w) || !__builtin_isfinite(pr.h) || pr.w < 0 || pr.h < 0)
            return;
        n->mask_frame = (ca_rect){mframe.x + (pr.x - mbounds.x) * mt.cell[0],
                                  mframe.y + (pr.y - mbounds.y) * mt.cell[5],
                                  pr.w * mt.cell[0], pr.h * mt.cell[5]};
        n->mask_radius = 0;
        n->mask_corners = 0;
        n->mask_is_rect = 1;
        return;
    }
    if ((mflags & CA_CLS_COMPUTED)
            ? !!(mflags & (CA_CLS_BACKDROP | CA_CLS_SPECIAL | CA_CLS_ANY_SHAPE | CA_CLS_PORTAL))
            : (is_kind(mask, ca.backdrop) || is_kind(mask, ca.tiles) || is_kind(mask, ca.transform_layer) ||
               is_kind(mask, ca.metal) || is_kind(mask, ca.shape_layer) ||
               (mcls != ca.window_layer && mcls != ca.ca_window_layer && GET(unsigned char, mcls, special))))
        return;
    void *mbg = GET(void *, mask, bg);
    float bgc[4] = {0};
    if (!mbg || !read_color(mbg, bgc) || bgc[3] != 1.0f)
        return;
    ca_node tmp = {.bounds = mbounds, .cls = mcls, .bg = mbg, .has_bg = 1};
    if (read_corners(mask, mask, &tmp) || tmp.continuous_radius > 0)
        return;
    if (tmp.radius > 0 && mt.cell[0] != mt.cell[5])
        return;
    n->mask_frame = mframe;
    n->mask_radius = tmp.radius * mt.cell[0];
    n->mask_corners = tmp.corner_mask;
    n->mask_is_rect = 1;
}

static int rect_outside_clip(ca_rect f, const ca_node *n) {
    if (!n->has_parent_clip || !__builtin_isfinite(f.x) || !__builtin_isfinite(f.y) ||
        !__builtin_isfinite(f.w) || !__builtin_isfinite(f.h) || f.w < 0 || f.h < 0)
        return 0;
    double x0 = n->parent_x + f.x * n->parent_sx;
    double y0 = n->parent_y + f.y * n->parent_sy;
    double x1 = x0 + f.w * n->parent_sx;
    double y1 = y0 + f.h * n->parent_sy;
    if (!__builtin_isfinite(x0) || !__builtin_isfinite(y0) ||
        !__builtin_isfinite(x1) || !__builtin_isfinite(y1))
        return 0;
    if (f.w == 0 || f.h == 0)
        return 1;
    ca_rect c = n->parent_clip;
    return x1 <= c.x || y1 <= c.y || x0 >= c.x + c.w || y0 >= c.y + c.h;
}

static const char *read_shadow_props(void *layer, void *src, ca_node *n) {
    float so = GET(float, src, shadow);
    if (!__builtin_isfinite(so))
        return "geometry";
    if (!(so > 0) || in_keyboard_window(layer))
        return NULL;
    /* Effective 8-bit shadow alpha is invisible whenever shadowOpacity < 1/255
     * (e.g. UIDropShadowView animating shadowOpacity through 0.002-0.003 during
     * sheet dismiss fade). Skip cleanly instead of allocating a large blur texture. */
    if (so < 1.0f / 255.0f)
        return NULL;
    if (!sel.shadowColor || !sel.shadowRadius || !sel.shadowOffset || !sel.shadowPath ||
        !ca.save_gstate || !ca.restore_gstate || !ca.clip || !ca.clip_rect || !ca.set_alpha)
        return "shadow";
    void *scolor = GET(void *, src, shadowColor);
    if (!scolor)
        return NULL;
    float srgba[4] = {0};
    if (!read_color(scolor, srgba))
        return "shadow";
    if (so > 1.0f)
        so = 1.0f;
    float eff_a = srgba[3] * so;
    /* A shadow below 1.5/255 moves an 8-bit destination channel by at most
     * 1.5 steps (DuckDuckGo UIDropShadowView: 0.02 * 0.2 = 0.004), yet its
     * layer-alpha silhouette spans the whole animated sheet subtree. */
    if (!(eff_a >= 1.5f / 255.0f))
        return NULL;
    if (n->layer_mask)
        return "shadow";
    double srad = GET(double, src, shadowRadius);
    ca_size soff = GET(ca_size, src, shadowOffset);
    if (!__builtin_isfinite(srad) || srad < 0 ||
        !__builtin_isfinite(soff.width) || !__builtin_isfinite(soff.height))
        return "shadow";
    void *spath = GET(void *, src, shadowPath);
    if (spath && ca.path_empty(spath))
        return NULL;
    n->has_shadow = 1;
    n->shadow_rgba[0] = srgba[0];
    n->shadow_rgba[1] = srgba[1];
    n->shadow_rgba[2] = srgba[2];
    n->shadow_rgba[3] = eff_a;
    n->shadow_radius = srad;
    n->shadow_ox = soff.width;
    n->shadow_oy = soff.height;
    n->shadow_path = spath;
    return NULL;
}

static int local_raster_tree(void *l, unsigned depth, unsigned *nodes, int local_subtransform,
                             int *has_custom_copy_init);

static int chain_origin_in_lca(void *const *chain, unsigned lca_idx, const ca_node *leaf_node,
                               int want_bounds_space, double *out_x, double *out_y,
                               double *out_sx, double *out_sy) {
    double x = 0.0, y = 0.0, sx = 1.0, sy = 1.0;
    for (unsigned k = lca_idx; k > 0; --k) {
        void *parent = chain[k];
        void *child = chain[k - 1];
        if (sel.subTransform) {
            void *psrc = parent;
            if (!model_values_only && !layer_has_custom_copy_init(parent) && sel.animations && sel.presentation) {
                void *pk = GET(void *, parent, animations);
                if (pk && GET(size_t, pk, count)) {
                    void *pp = GET(void *, parent, presentation);
                    if (pp)
                        psrc = pp;
                }
            }
            ca_transform sub = GET(ca_transform, psrc, subTransform);
            if (!diag_transform(sub, 1)) {
                double ssx = 1.0, ssy = 1.0, stx = 0.0, sty = 0.0;
                int nf_dummy = 0;
                if (!planar_2d_subtransform(sub, &ssx, &ssy, &stx, &sty, &nf_dummy))
                    return 0;
                ca_rect pb = GET(ca_rect, psrc, bounds);
                if (!__builtin_isfinite(pb.x) || !__builtin_isfinite(pb.y) ||
                    !__builtin_isfinite(pb.w) || !__builtin_isfinite(pb.h))
                    return 0;
                ca_point ap = {0.5, 0.5};
                if (sel.anchorPoint) {
                    ap = GET(ca_point, psrc, anchorPoint);
                    if (!__builtin_isfinite(ap.x) || !__builtin_isfinite(ap.y))
                        return 0;
                }
                double px = pb.x + pb.w * ap.x, py = pb.y + pb.h * ap.y;
                x += (stx + (1.0 - ssx) * px) * sx;
                y += (sty + (1.0 - ssy) * py) * sy;
                sx *= ssx;
                sy *= ssy;
            }
        }
        ca_rect f, b;
        double csx = 1.0, csy = 1.0;
        if (k == 1 && leaf_node) {
            f = leaf_node->frame;
            b = leaf_node->bounds;
            csx = leaf_node->sx;
            csy = leaf_node->sy;
        } else {
            void *csrc = child;
            if (!model_values_only && !layer_has_custom_copy_init(child) && sel.animations && sel.presentation) {
                void *ck = GET(void *, child, animations);
                if (ck && GET(size_t, ck, count)) {
                    void *cp = GET(void *, child, presentation);
                    if (cp)
                        csrc = cp;
                }
            }
            f = GET(ca_rect, csrc, frame);
            b = GET(ca_rect, csrc, bounds);
            if (!__builtin_isfinite(f.x) || !__builtin_isfinite(f.y) ||
                !__builtin_isfinite(b.x) || !__builtin_isfinite(b.y))
                return 0;
            if (k > 1 || want_bounds_space) {
                ca_transform ct = GET(ca_transform, csrc, transform);
                if (!diag_transform(ct, 0))
                    return 0;
                csx = ct.cell[0];
                csy = ct.cell[5];
            }
        }
        double dx = x + f.x * sx, dy = y + f.y * sy;
        if (k > 1 || want_bounds_space) {
            sx *= csx;
            sy *= csy;
            x = dx - b.x * sx;
            y = dy - b.y * sy;
        } else {
            x = dx;
            y = dy;
        }
        if (!__builtin_isfinite(x) || !__builtin_isfinite(y) ||
            !(sx > 0.0 && sy > 0.0) || !__builtin_isfinite(sx) || !__builtin_isfinite(sy))
            return 0;
    }
    *out_x = x;
    *out_y = y;
    *out_sx = sx;
    *out_sy = sy;
    return 1;
}

static int compute_portal_source_offset(void *portal, const ca_node *n, void *source,
                                        double *out_ox, double *out_oy) {
    if (!portal || !source || portal == source || !sel.parent)
        return 0;
    void *pchain[64], *schain[64];
    unsigned pcount = 0, scount = 0;
    for (void *cur = portal; cur && pcount < 64; cur = GET(void *, cur, parent))
        pchain[pcount++] = cur;
    for (void *cur = source; cur && scount < 64; cur = GET(void *, cur, parent))
        schain[scount++] = cur;
    unsigned pi = 0, si = 0;
    int found = 0;
    for (pi = 0; pi < pcount && !found; ++pi) {
        for (si = 0; si < scount; ++si) {
            if (pchain[pi] == schain[si]) {
                found = 1;
                break;
            }
        }
        if (found)
            break;
    }
    if (!found || si == 0)
        return 0;
    double px = 0.0, py = 0.0, psx = 1.0, psy = 1.0;
    double sx0 = 0.0, sy0 = 0.0, ssx = 1.0, ssy = 1.0;
    if (!chain_origin_in_lca(pchain, pi, n, 1, &px, &py, &psx, &psy) ||
        !chain_origin_in_lca(schain, si, NULL, 0, &sx0, &sy0, &ssx, &ssy))
        return 0;
    double ox = (sx0 - px) / psx;
    double oy = (sy0 - py) / psy;
    if (!__builtin_isfinite(ox) || !__builtin_isfinite(oy))
        return 0;
    *out_ox = ox;
    *out_oy = oy;
    return 1;
}

static size_t append(char *buf, size_t pos, size_t cap, const char *s);
/* Not silent: name each (operator, class) whose compositingFilter the GPU
 * scene cannot express (destOut/destIn dropped, other blends as sourceOver). */
static void degraded_blend_detail(void *layer, void *composite, int cutout) {
    static struct {
        const char *op;
        void *cls;
    } seen[16];
    static unsigned seen_count;
    if (validate_only || !ca.class_name || seen_count >= 16)
        return;
    const char *op = filter_type(composite);
    void *cls = GET(void *, layer, cls);
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i].cls == cls && equal(seen[i].op, op))
            return;
    seen[seen_count].op = op;
    seen[seen_count].cls = cls;
    ++seen_count;
    char line[256];
    void *owner = GET(void *, layer, delegate);
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] degraded reason=");
    pos = append(line, pos, sizeof(line), cutout ? "cutout-dropped" : "blend-as-sourceOver");
    pos = append(line, pos, sizeof(line), " op=");
    pos = append(line, pos, sizeof(line), op ? op : "?");
    pos = append(line, pos, sizeof(line), " layer=");
    pos = append(line, pos, sizeof(line), ca.class_name(layer));
    pos = append(line, pos, sizeof(line), " owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static int pose_props(unsigned allow) {
    int props = 0;
    if (allow & CA_POSE_GEOMETRY)
        props |= ANIM_GEOMETRY | ANIM_SUBTRANSFORM | ANIM_HIDDEN;
    if (allow & CA_POSE_OPACITY)
        props |= ANIM_OPACITY;
    if (allow & CA_POSE_STYLE)
        props |= ANIM_BG | ANIM_CONTENTS | ANIM_CORNERS | ANIM_SHAPE | ANIM_SHADOW | ANIM_BORDER | ANIM_OTHER |
                 ANIM_CLIPS | ANIM_FILTERS;
    return props;
}

/* ca_scene_pose: a subtree retry with fewer presentation values (ca_layer_scene.c). */
static unsigned scene_pose_mask(unsigned mask) {
    unsigned prev = pose_allow;
    pose_allow = mask;
    model_values_only = !mask;
    if (mask != CA_POSE_ALL)
        anim_obs_incomplete = 1;
    return prev;
}

static unsigned long scene_pose_reads(void) { return pose_reads; }

static const char *read_node(void *layer, ca_node *n) {
    if (scene.portal_depth)
        anim_obs_incomplete = 1;
    ++anim_obs_visited;
    n->hidden = GET(unsigned char, layer, hidden);
    if (n->hidden) {
        anim_obs_incomplete = 1;
        return NULL;
    }
    void *cls = GET(void *, layer, cls);
    n->cls = cls;
    uint32_t cached_flags = lookup_class_flags(cls);
    if (cached_flags) {
        n->cls_flags = cached_flags;
        n->native_shape = !!(cached_flags & CA_CLS_NATIVE_SHAPE);
        n->any_shape = !!(cached_flags & CA_CLS_ANY_SHAPE);
    } else {
        int any_shape = 0;
        if (classify_shape_layer(layer, cls, &any_shape))
            n->native_shape = 1;
        n->any_shape = (unsigned)any_shape;
    }
    int is_transform_layer = ca.transform_layer &&
                             (!(cached_flags & CA_CLS_COMPUTED) || (cached_flags & CA_CLS_SPECIAL)) &&
                             is_kind(layer, ca.transform_layer);
    void *keys = GET(void *, layer, animations);
    size_t count = keys ? GET(size_t, keys, count) : 0;
    if (count && !scene.portal_depth) {
        anim_obs_seen = 1;
        CA_PROF_ANIM();
    }
    int is_backdrop = count ? ((cached_flags & CA_CLS_COMPUTED) ? !!(cached_flags & CA_CLS_BACKDROP)
                                                                : is_kind(layer, ca.backdrop))
                            : 0;
    int props = count ? animated_properties(layer, cls, keys, count, (int)n->native_shape, is_backdrop,
                                            (int)n->allow_raster)
                      : 0;
    if (!n->allow_raster && (props & ANIM_OTHER))
        props = -1;
    if (props < 0) {
        n->opacity = GET(float, layer, opacity);
        if (!n->opacity) {
            anim_obs_incomplete = 1;
            return NULL;
        }
        if (n->has_parent_clip && GET(unsigned char, layer, clips)) {
            void *apose = (!model_values_only && !layer_has_custom_copy_init(layer))
                              ? GET(void *, layer, presentation)
                              : NULL;
            ca_rect mf = GET(ca_rect, layer, frame);
            ca_rect pf = apose ? GET(ca_rect, apose, frame) : mf;
            if (rect_outside_clip(mf, n) && rect_outside_clip(pf, n)) {
                anim_obs_incomplete = 1;
                n->hidden = 1;
                return NULL;
            }
        }
        return "presentation-animation";
    }
    if (props & ANIM_OTHER) {
        /* The key path may change paint outside the native property reader. */
        props |= ANIM_GEOMETRY | ANIM_OPACITY | ANIM_SHADOW;
    }
    if (pose_allow != CA_POSE_ALL)
        props &= pose_props(pose_allow);
    void *pose = (props && !model_values_only && !layer_has_custom_copy_init(layer))
                     ? GET(void *, layer, presentation)
                     : NULL;
    if (pose) {
        used_presentation = 1;
        ++pose_reads;
    }
    n->pose = pose;
    if (pose && (props & ANIM_HIDDEN) && GET(unsigned char, pose, hidden)) {
        anim_obs_incomplete = 1;
        n->hidden = 1;
        return NULL;
    }
    n->opacity = GET(float, (pose && (props & ANIM_OPACITY)) ? pose : layer, opacity);
    if (!n->opacity) {
        anim_obs_incomplete = 1;
        return NULL;
    }
    if (pose && (props & ANIM_BG)) {
        n->bg = GET(void *, pose, bg);
        n->has_bg = 1;
    }
    if (pose && (props & ANIM_CONTENTS))
        n->content_pose = pose;
    if (pose && (props & (ANIM_SHAPE | ANIM_GRADIENT)))
        n->shape_pose = pose; /* a gradient layer is never a shape layer */
    if (pose && (props & ANIM_FILTERS))
        n->filter_pose = pose;
    void *geometry = pose && (props & ANIM_GEOMETRY) ? pose : layer;
    ca_transform t = GET(ca_transform, geometry, transform);
    if (geometry != layer && !diag_transform(t, 0) && !(props & ANIM_OTHER) &&
        (!n->allow_raster || !raster_affine(t))) {
        geometry = layer;
        t = GET(ca_transform, layer, transform);
    }
    n->bounds = GET(ca_rect, geometry, bounds);
    n->frame = GET(ca_rect, geometry, frame); /* includes position, anchorPoint and transform */
    if (!scene_rect_ok(n->frame) || !scene_rect_ok(n->bounds)) {
        /* A leaf with infinite/huge geometry (e.g. a _UITableViewCellSeparatorView
         * hairline with x/width out of range) has no drawable pixels; skip it
         * instead of declining the whole frame. Containers still decline. */
        void *lsubs = GET(void *, layer, subs);
        if (!lsubs || !GET(size_t, lsubs, count)) {
            anim_obs_incomplete = 1;
            n->hidden = 1;
            return NULL;
        }
    }
    n->clips = GET(unsigned char, (pose && (props & (ANIM_CLIPS | ANIM_OTHER))) ? pose : layer, clips);
    if (is_transform_layer)
        n->clips = 0; /* CATransformLayer ignores masksToBounds */
    /* An offscreen clipped container (e.g. pushed-offscreen UINavigationController
     * view controller or collapsed menu) contributes nothing; skip its entire
     * subtree before checking unsupported transforms, masks, filters, or shadows. */
    if (n->clips && rect_outside_clip(n->frame, n)) {
        anim_obs_incomplete = 1;
        n->hidden = 1;
        return NULL;
    }
    int ortho = orthographic_diag(t);
    if (ortho < 0 || flat_degenerate(t)) {
        /* Edge-on 3-D rotation, or scaled to zero on an axis (React Native
         * scale-in/out): no pixels. */
        anim_obs_incomplete = 1;
        n->hidden = 1;
        return NULL;
    }
    if (ortho) {
        /* frame already is the z = 0 projection's bounding box. */
        t.cell[2] = t.cell[6] = t.cell[8] = t.cell[9] = t.cell[14] = 0;
        t.cell[10] = 1;
    }
    n->sx = t.cell[0];
    n->sy = t.cell[5];
    n->half_turn = (validate_only || (connected & CA_LAYER_TURNED_UV)) && half_turn_transform(t);
    if (!n->half_turn && !diag_transform(t, 0)) {
        n->xy = t.cell[4];
        n->yx = t.cell[1];
        n->raster_geometry = raster_affine(t);
        return "layer-transform";
    }
    n->raster_geometry = 1;
    if (GET(unsigned char, layer, flipped))
        return "layer-transform";
    if (ca.replicator_layer && sel.instanceCount && !(cached_flags & CA_CLS_COMPUTED) &&
        is_kind(layer, ca.replicator_layer)) {
        /* renderInContext: draws a replicator's sublayers once. Hand every
         * visible replicator to raster_subtree, which composites the instances. */
        if (GET(long, pose ? pose : layer, instanceCount) <= 0) {
            anim_obs_incomplete = 1;
            n->hidden = 1;
            return NULL;
        }
        return "special-layer";
    }
    if (props & ANIM_OTHER)
        return "presentation-animation";
    void *subs = GET(void *, layer, subs);
    size_t sc = subs ? GET(size_t, subs, count) : 0;
    int is_portal = (cached_flags & CA_CLS_COMPUTED)
                        ? !!(cached_flags & CA_CLS_PORTAL)
                        : (ca.portal_layer && cls != ca.base_layer && is_kind(layer, ca.portal_layer));
    if (is_portal) {
        anim_obs_incomplete = 1;
        void *psrc = sel.portalSource ? GET(void *, layer, portalSource) : NULL;
        uint64_t pid = sel.portalId ? GET(uint64_t, layer, portalId) : 0;
        unsigned pctx = sel.portalContext ? GET(unsigned, layer, portalContext) : 0;
        if (!psrc && (pid || pctx) && !n->allow_raster)
            return "special-layer";
        n->is_portal = 1;
        n->portal_source = psrc;
        float pscale = sel.portalScale ? GET(float, layer, portalScale) : 1.0f;
        n->portal_opacity_scale = (__builtin_isfinite(pscale) && pscale >= 0.0f && pscale <= 1.0f) ? pscale : 1.0f;
        n->portal_matches_opacity = sel.portalOpacity ? !!GET(unsigned char, layer, portalOpacity) : 0;
        n->portal_hides_source = sel.portalHidesSource ? !!GET(unsigned char, layer, portalHidesSource) : 0;
        n->portal_matches_position = sel.portalPosition ? !!GET(unsigned char, layer, portalPosition) : 0;
        n->portal_matches_transform = sel.portalTransform ? !!GET(unsigned char, layer, portalTransform) : 0;
        n->portal_allows_backdrop = sel.portalBackdropGroups ? !!GET(unsigned char, layer, portalBackdropGroups) : 0;
        if (psrc && n->portal_matches_position) {
            double ox = 0.0, oy = 0.0;
            if (compute_portal_source_offset(layer, n, psrc, &ox, &oy)) {
                n->has_portal_src_offset = 1;
                n->portal_src_ox = ox;
                n->portal_src_oy = oy;
            }
        }
    }
    /* An offscreen non-shape, non-portal, non-shadow leaf cannot paint inside parent_clip. */
    if (!sc && !n->native_shape && !n->is_portal && rect_outside_clip(n->frame, n)) {
        void *ssrc = (pose && (props & ANIM_SHADOW)) ? pose : layer;
        if (GET(float, ssrc, shadow) == 0.0f) {
            n->hidden = 1;
            return NULL;
        }
    }
    if (sc) {
        if (sel.copy && GET(unsigned char, layer, needsDisplay)) {
            subs = GET(void *, subs, copy);
            if (!subs)
                return "child-order";
            sc = GET(size_t, subs, count);
            n->children_copied = 1;
        }
        n->children = subs;
        n->count = sc;
    }
    n->sub_sx = 1.0;
    n->sub_sy = 1.0;
    if (n->count) {
        void *sub_src = (pose && (props & ANIM_SUBTRANSFORM)) ? pose : layer;
        ca_transform sub = GET(ca_transform, sub_src, subTransform);
        if (!diag_transform(sub, 1)) {
            double sub_sx = 1.0, sub_sy = 1.0, sub_tx = 0.0, sub_ty = 0.0;
            int needs_flat = 0;
            if (planar_2d_subtransform(sub, &sub_sx, &sub_sy, &sub_tx, &sub_ty, &needs_flat) &&
                (!needs_flat || flat_2d_children(n->children, n->count) ||
                 orthographic_children(n->children, n->count))) {
                ca_point anchor = {0.5, 0.5};
                if (sel.anchorPoint) {
                    void *ap_src = (pose && (props & ANIM_GEOMETRY)) ? pose : layer;
                    anchor = GET(ca_point, ap_src, anchorPoint);
                    if (!__builtin_isfinite(anchor.x) || !__builtin_isfinite(anchor.y))
                        return "geometry";
                }
                n->sub_sx = sub_sx;
                n->sub_sy = sub_sy;
                n->sub_tx = sub_tx;
                n->sub_ty = sub_ty;
                n->sub_px = n->bounds.x + n->bounds.w * anchor.x;
                n->sub_py = n->bounds.y + n->bounds.h * anchor.y;
            } else {
                return "sublayer-transform";
            }
        }
    }
    if (is_transform_layer) {
        /* It draws none of its own background, contents, border, shadow,
         * mask or filters, and applies opacity to each sublayer, not as a
         * group: walk it as a non-painting container while its context is
         * flat. True 3-D keeps declining. */
        if (!flat_transform_context(n->children, n->count, 0, 0))
            return "special-layer";
        n->transform_container = 1;
        n->group_opacity = 0;
        anim_obs_expected += n->count;
        return NULL;
    }
    /* allowsGroupOpacity only takes effect when opacity != 1.0f. */
    n->group_opacity = n->opacity != 1.0f
                           ? GET(unsigned char, (pose && (props & ANIM_OPACITY)) ? pose : layer, group)
                           : 0;
    void *corner_src = (pose && (props & ANIM_CORNERS)) ? pose : layer;
    const char *corner_err = read_corners(layer, corner_src, n);
    if (corner_err && corner_src != layer) {
        n->radius = 0;
        n->corner_mask = 0;
        n->continuous_radius = 0;
        n->continuous_clip = 0;
        n->stroke_corner_radius = 0;
        n->stroke_continuous = 0;
        n->unsupported_stroke_corners = 0;
        corner_err = read_corners(layer, layer, n);
    }
    if (corner_err)
        return corner_err;
    void *mask = GET(void *, layer, mask);
    if (mask && !kb_popup_effect_layer(layer)) {
        if (!is_kind(mask, ca.base_layer))
            return "layer-mask";
        if (GET(unsigned char, mask, hidden) || GET(float, mask, opacity) == 0.0f) {
            if (n->count)
                anim_obs_incomplete = 1;
            n->hidden = 1;
            return NULL;
        }
        n->layer_mask = mask;
        classify_rect_mask(mask, n);
    }
    void *composite = GET(void *, layer, composite);
    void *bgf = GET(void *, layer, bgFilters);
    if (composite && !source_over(composite, layer) && !kb_key_compositing(composite, layer, n->cls_flags)) {
        if (n->allow_raster && !n->count && equal(filter_type(composite), "lightenSourceOver")) {
            /* Aidoku 78x44 pt decorative leaf (Astra #7): omit cleanly in live
             * scanout mode without aliasing lighten to sourceOver. */
            n->hidden = 1;
            return NULL;
        }
        if (n->allow_raster && is_raster_blend_filter(composite)) {
            /* Only reached when the parent could not be locally rasterized as a
             * single bitmap (e.g. Telegram 13.5 UIView containing both a
             * CABackdropLayer sibling and a destOut cutout child). Degrade
             * gracefully in scanout mode instead of white-screening the app. */
            int cutout = is_cutout_blend_filter(composite);
            if (cutout && scene.cutout_coverage) {
                /* The scene turns the parent's painted content into a clip
                 * group masked by this layer's (inverted) alpha. */
                n->cutout = equal(filter_type(composite), "destOut") ? 1u : 2u;
                if (n->count)
                    anim_obs_incomplete = 1;
                return NULL;
            }
            degraded_blend_detail(layer, composite, cutout);
            if (cutout) {
                if (n->count)
                    anim_obs_incomplete = 1;
                n->hidden = 1;
                return NULL;
            }
            /* overlayBlendMode / screenBlendMode / softLightBlendMode / plusL / plusD:
             * composite as normal sourceOver when parent cannot be rasterized. */
        } else {
            /* Defer only this leaf or 1-child container operator to the paint-order destination check. */
            if (n->count > 1 || n->native_shape || !is_kind(composite, ca.string_class) ||
                !equal(str(composite), "sourceAtop"))
                return "compositing-filter";
            if (n->layer_mask)
                return "layer-mask";
            n->source_atop = 1;
        }
    }
    if (has_enabled_filters(bgf))
        return "compositing-filter";
    if (n->allow_raster && n->count && has_raster_blend_child(n->children, n->count)) {
        unsigned rnodes = 0;
        if (local_raster_tree(layer, 0, &rnodes, 0, NULL))
            return "compositing-filter";
    }
    if (n->count && !n->clips && !n->continuous_clip) {
        void *f = GET(void *, layer, filters);
        n->filters = f;
        n->has_filters_checked = 1;
        if (has_enabled_filters(f))
            n->has_filters = 1;
    }
    void *shadow_src = (pose && (props & ANIM_SHADOW)) ? pose : layer;
    const char *shadow_err = read_shadow_props(layer, shadow_src, n);
    if (shadow_err && shadow_src != layer) {
        n->has_shadow = 0;
        n->shadow_path = NULL;
        shadow_err = read_shadow_props(layer, layer, n);
    }
    if (shadow_err)
        return shadow_err;
    /* 23G90 -[CALayer _renderBorderInContext:] (0x184004634) draws nothing
     * unless borderWidth > 0 and borderColor is non-nil with alpha > 0. */
    void *border_src = (pose && (props & ANIM_BORDER)) ? pose : layer;
    double border = GET(double, border_src, border);
    if (!__builtin_isfinite(border) && border_src != layer) {
        border_src = layer;
        border = GET(double, layer, border);
    }
    if (border > 0) {
        if (!__builtin_isfinite(border))
            return "geometry";
        void *color = GET(void *, border_src, borderColor);
        if (color) {
            if (border_src != layer && sel.borderOffset && GET(double, border_src, borderOffset) != 0)
                return "border-offset";
            n->border_width = border;
            n->border_color = color;
        }
    }
    anim_obs_expected += n->count;
    return NULL;
}

static int read_color(void *color, float rgba[4]) {
    if (!color)
        return 1;
    int use_cache = connected && !validate_only;
    unsigned base = 0;
    if (use_cache) {
        uintptr_t h = ((uintptr_t)color >> 4) * 2654435761u;
        base = (unsigned)(h & (CA_COLOR_CACHE_SIZE - 1u));
        for (unsigned k = 0; k < 4; ++k) {
            ca_color_entry *e = &color_cache[(base + k) & (CA_COLOR_CACHE_SIZE - 1u)];
            if (e->color == color) {
                e->seen = cache.epoch;
                for (int i = 0; i < 4; ++i)
                    rgba[i] = e->rgba[i];
                return 1;
            }
        }
    }
    if (ca.cg_color_tid && ca.type_id && ca.type_id(color) != ca.cg_color_tid)
        return 0;
    void *converted = NULL;
    void *src = color;
    if (!ca.color_space || ca.color_space(color) != ca.rgb) {
        converted = ca.match_color(ca.rgb, 0, color, NULL);
        if (!converted)
            return 0;
        src = converted;
    }
    const double *v = ca.values(src);
    int ok = v && ca.components(src) == 4;
    for (int i = 0; ok && i < 4; ++i) {
        if (!__builtin_isfinite(v[i]))
            ok = 0;
        else
            rgba[i] = v[i] < 0 ? 0 : v[i] > 1 ? 1 : (float)v[i]; /* SDR output */
    }
    if (converted)
        ca.release(converted);
    if (ok && use_cache) {
        ca_color_entry *victim = NULL;
        for (unsigned k = 0; k < 4; ++k) {
            ca_color_entry *e = &color_cache[(base + k) & (CA_COLOR_CACHE_SIZE - 1u)];
            if (!e->color) {
                victim = e;
                break;
            }
            if (!victim || (int32_t)(e->seen - victim->seen) < 0)
                victim = e;
        }
        if (victim->color)
            ca.release(victim->color);
        victim->color = ca.retain(color);
        for (int i = 0; i < 4; ++i)
            victim->rgba[i] = rgba[i];
        victim->seen = cache.epoch;
    }
    return ok;
}

static int reserve_pixels(size_t n) {
    if (pixel_capacity >= n)
        return 1;
    void *p = sys_mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)p >= (uintptr_t)-4095)
        return 0;
    if (pixel_buf)
        sys_munmap(pixel_buf, pixel_capacity);
    pixel_buf = p;
    pixel_capacity = n;
    return 1;
}

static int image_is_srgb_or_device_rgb(void *cs) {
    if (!cs)
        return 0;
    if (cs == ca.rgb)
        return 1;
    if (!ca.color_space_name)
        return 0;
    void *name = ca.color_space_name(cs);
    if (!name)
        return 0;
    if (ca.srgb_name && name == ca.srgb_name)
        return 1;
    const char *s = str(name);
    return equal(s, "kCGColorSpaceSRGB") || equal(s, "kCGColorSpaceDeviceRGB") ||
           equal(s, "kCGColorSpaceExtendedSRGB");
}

/* Tight, top-down BGRA. CG draws into the default bitmap CTM: the top of a
 * CGImage maps to the first memory row. No UIKit view or subtree is drawn. */
static int image_pixels(ca_texture_key key, int tinted, uint32_t w, uint32_t h) {
    size_t n = (size_t)w * h * 4;
    if (!reserve_pixels(n))
        return 0;
    /* Fast path: when untinted, unswizzled, identity-multiplied, and the
     * CGImage is already 8-bpc / 32-bpp premultiplied BGRA8 (0x2002) or opaque
     * BGRX8 (0x2006) in DeviceRGB/sRGB/ExtendedSRGB with no custom decode array,
     * copy directly from its CGDataProvider instead of allocating a
     * CGBitmapContext + CGContextDrawImage. */
    if (!tinted && !key.swizzle_aaaa &&
        ca.iw(key.image) == w && ca.ih(key.image) == h &&
        key.multiply[0] == 1.0f && key.multiply[1] == 1.0f &&
        key.multiply[2] == 1.0f && key.multiply[3] == 1.0f &&
        ca.bits_per_component && ca.bits_per_pixel && ca.bitmap_info && ca.bytes_per_row &&
        ca.image_color_space && ca.data_provider && ca.provider_copy_data &&
        ca.data_byte_ptr && ca.data_length &&
        /* A CGImageCreateWithImageInRect sub-image shares the parent's
         * provider bytes; its origin is not visible from stride or length. */
        ca.is_subimage && !ca.is_subimage(key.image, NULL, NULL) &&
        !ca.is_mask(key.image) && (!ca.decode || !ca.decode(key.image)) &&
        ca.bits_per_component(key.image) == 8 && ca.bits_per_pixel(key.image) == 32) {
        uint32_t binfo = ca.bitmap_info(key.image);
        uint32_t ainfo = binfo & 0x1Fu;
        if ((ainfo == 2u || ainfo == 6u) && (binfo & 0x7000u) == 0x2000u && !(binfo & 0x100u) &&
            image_is_srgb_or_device_rgb(ca.image_color_space(key.image))) {
            size_t row = (size_t)w * 4;
            size_t bpr = ca.bytes_per_row(key.image);
            /* Guard against CGImageCreateWithImageInRect sub-images, which share
             * the parent atlas's CGDataProvider and bytesPerRow: only direct-copy
             * standalone bitmaps whose stride/length match w x h (within standard
             * 256-byte row alignment and 4 KiB page-tail padding). */
            size_t max_bpr = (row <= SIZE_MAX - 255u) ? ((row + 255u) & ~(size_t)255u) : SIZE_MAX;
            if (bpr >= row && bpr <= max_bpr &&
                (h <= 1 || (size_t)(h - 1) <= (SIZE_MAX - row) / bpr)) {
                size_t min_len = (size_t)(h - 1) * bpr + row;
                size_t full_len = (h <= SIZE_MAX / bpr) ? (size_t)h * bpr : SIZE_MAX;
                size_t max_len = (full_len <= SIZE_MAX - 4096u) ? full_len + 4096u : SIZE_MAX;
                void *prov = ca.data_provider(key.image);
                void *data = prov ? ca.provider_copy_data(prov) : NULL;
                if (data) {
                    ptrdiff_t len = ca.data_length(data);
                    const uint8_t *src = ca.data_byte_ptr(data);
                    if (src && len > 0 && (size_t)len >= min_len && (size_t)len <= max_len) {
                        if (ainfo == 2u) {
                            if (bpr == row) {
                                memcpy(pixel_buf, src, n);
                            } else {
                                for (uint32_t y = 0; y < h; ++y)
                                    memcpy((uint8_t *)pixel_buf + (size_t)y * row, src + (size_t)y * bpr, row);
                            }
                        } else {
                            /* 0x2006 = kCGImageAlphaNoneSkipFirst | ByteOrder32Little (BGRX8):
                             * copy B, G, R and force opaque alpha = 0xFF. */
                            for (uint32_t y = 0; y < h; ++y) {
                                const uint8_t *srow = src + (size_t)y * bpr;
                                uint8_t *drow = (uint8_t *)pixel_buf + (size_t)y * row;
                                for (uint32_t x = 0; x < w; ++x) {
                                    drow[4 * x + 0] = srow[4 * x + 0];
                                    drow[4 * x + 1] = srow[4 * x + 1];
                                    drow[4 * x + 2] = srow[4 * x + 2];
                                    drow[4 * x + 3] = 0xFFu;
                                }
                            }
                        }
                        ca.release(data);
                        return 1;
                    }
                    ca.release(data);
                }
            }
        }
    }
    void *ctx = ca.bitmap(pixel_buf, w, h, 8, 4 * w, ca.rgb, 0x2002);
    if (!ctx)
        return 0;
    ca_rect box = {0, 0, w, h};
    /* Reused image buffer: transparent texels must not retain old pixels. */
    ca.clear(ctx, box);
    if (tinted) {
        ca.clip_mask(ctx, box, key.image);
        ca.fill_color(ctx, key.tint[0], key.tint[1], key.tint[2], key.tint[3]);
        ca.fill(ctx, box);
    } else
        ca.draw_image(ctx, box, key.image);
    ca.ctx_release(ctx);
    return 1;
}

enum {
    SURFACE_BGRA = 0x42475241u, /* 'BGRA' */
    SURFACE_BGRX = 0x42475258u, /* 'BGRX' */
    SURFACE_RGBA = 0x52474241u, /* 'RGBA' */
    SURFACE_W30R = 0x77333072u, /* 'w30r': BGR10_XR, one plane */
    SURFACE_B3A8 = 0x62336138u, /* 'b3a8': BGR10_XR plane + A8 plane */
    SURFACE_420V = 0x34323076u, /* '420v': NV12 limited range, 2 planes */
    SURFACE_420F = 0x34323066u, /* '420f': NV12 full range, 2 planes */
};

/* WebKit picks ContentsFormat::RGBA10 when the UI process reports an
 * extended-color screen (23G90 WebCore::screenContentsFormats 0x1a1241464;
 * our MobileGestalt answers HasExtendedColorDisplay=1), so its tiles are
 * 'w30r' (opaque) or 'b3a8' (transparent), not BGRA. */
static int surface_format_supported(void *surface) {
    uint32_t fmt = ca.format(surface);
    size_t planes = ca.planes(surface);
    if (ca.compression(surface, 0) != 0)
        return 0;
    if (fmt == SURFACE_420V || fmt == SURFACE_420F)
        return planes == 2 && ca.compression(surface, 1) == 0;
    if (ca.bpe(surface, 0) != 4)
        return 0;
    if (fmt == SURFACE_BGRA || fmt == SURFACE_BGRX || fmt == SURFACE_RGBA || fmt == SURFACE_W30R)
        return planes <= 1;
    return fmt == SURFACE_B3A8 && planes == 2 && ca.compression(surface, 1) == 0 && ca.bpe(surface, 1) == 1 &&
           ca.sw(surface, 1) == ca.sw(surface, 0) && ca.sh(surface, 1) == ca.sh(surface, 0);
}

/* Extended-range 10-bit (Metal BGR10_XR): 384 is 0.0 and 894 is 1.0. Out of
 * range values (wide gamut, extended sRGB) are clamped to the 8-bit scene. */
static unsigned char xr10_to_8(uint32_t v) {
    if (v <= 384)
        return 0;
    v = ((v - 384) * 255 + 255) / 510;
    return v > 255 ? 255 : (unsigned char)v;
}

static int plane_fits(size_t pitch, size_t off, size_t size, size_t row, uint32_t h) {
    return pitch >= row && off <= size && row <= size - off &&
           (h <= 1 || pitch <= (size - off - row) / (h - 1));
}

/* One line per (format, outcome) per process: which IOSurface tile formats
 * (WebKit 'b3a8'/'w30r', video, app surfaces) reach the fast path. */
static void surface_detail(void *surface, const char *err) {
    static unsigned logged;
    uint32_t fmt = ca.format(surface);
    unsigned kind = fmt == SURFACE_BGRA ? 0 : fmt == SURFACE_BGRX ? 1 : fmt == SURFACE_RGBA ? 2 :
                    fmt == SURFACE_W30R ? 3 : fmt == SURFACE_B3A8 ? 4 :
                    fmt == SURFACE_420V ? 5 : fmt == SURFACE_420F ? 6 : 7;
    unsigned bit = 1u << (2 * kind + !!err);
    if (logged & bit)
        return;
    logged |= bit;
    char line[160];
    size_t pos = 0;
    static const char prefix[] = "[ca-layers] surface fmt=";
    for (const char *s = prefix; *s; ++s)
        line[pos++] = *s;
    for (int shift = 24; shift >= 0; shift -= 8) {
        char c = (char)(fmt >> shift);
        line[pos++] = c >= 0x21 && c < 0x7f ? c : '?';
    }
    static const char mid[] = " planes=";
    for (const char *s = mid; *s; ++s)
        line[pos++] = *s;
    size_t planes = ca.planes(surface);
    line[pos++] = (char)('0' + (planes < 9 ? planes : 9));
    static const char res[] = " result=";
    for (const char *s = res; *s; ++s)
        line[pos++] = *s;
    for (const char *s = err ? err : "accepted"; *s && pos + 1 < sizeof(line); ++s)
        line[pos++] = *s;
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static inline unsigned char clamp_u8_i(int v) {
    return (unsigned char)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static int surface_pixels_nv12(void *surface, uint32_t w, uint32_t h, uint32_t fmt) {
    size_t y_pitch = ca.stride(surface, 0), uv_pitch = ca.stride(surface, 1);
    size_t y_off = ca.offset(surface, 0), uv_off = ca.offset(surface, 1);
    size_t size = ca.alloc_size(surface);
    const unsigned char *yp = ca.plane(surface, 0), *uvp = ca.plane(surface, 1);
    size_t cw = ((size_t)w + 1u) & ~(size_t)1u, ch = ((size_t)h + 1u) / 2u;
    size_t row = (size_t)w * 4u;
    if (!yp || !uvp || !plane_fits(y_pitch, y_off, size, w, h) ||
        !plane_fits(uv_pitch, uv_off, size, cw, (uint32_t)ch) || !reserve_pixels(row * h))
        return 0;
    int full = (fmt == SURFACE_420F);
    int bt709 = (h >= 720u);
    int y_sub = full ? 0 : 16;
    int cy = full ? 256 : 298;
    int crv = full ? (bt709 ? 403 : 359) : (bt709 ? 459 : 409);
    int cgu = full ? (bt709 ? 48 : 88) : (bt709 ? 55 : 100);
    int cgv = full ? (bt709 ? 120 : 183) : (bt709 ? 136 : 208);
    int cbu = full ? (bt709 ? 475 : 454) : (bt709 ? 541 : 516);
    for (uint32_t j = 0; j < h; ++j) {
        const unsigned char *yr = yp + (size_t)j * y_pitch;
        const unsigned char *uvr = uvp + (size_t)(j >> 1) * uv_pitch;
        unsigned char *dst = (unsigned char *)pixel_buf + (size_t)j * row;
        for (uint32_t i = 0; i < w; ++i) {
            int yv = (int)yr[i] - y_sub;
            if (yv < 0) yv = 0;
            int u = (int)uvr[i & ~1u] - 128;
            int v = (int)uvr[(i & ~1u) + 1u] - 128;
            int yt = cy * yv + 128;
            dst[4 * i + 0] = clamp_u8_i((yt + cbu * u) >> 8);
            dst[4 * i + 1] = clamp_u8_i((yt - cgu * u - cgv * v) >> 8);
            dst[4 * i + 2] = clamp_u8_i((yt + crv * v) >> 8);
            dst[4 * i + 3] = 0xffu;
        }
    }
    return 1;
}

static int surface_pixels(void *surface, uint32_t w, uint32_t h) {
    uint32_t fmt = ca.format ? ca.format(surface) : SURFACE_BGRA;
    if (fmt == SURFACE_420V || fmt == SURFACE_420F)
        return surface_pixels_nv12(surface, w, h, fmt);
    size_t row = (size_t)w * 4, pitch = ca.stride(surface, 0), off = ca.offset(surface, 0),
           size = ca.alloc_size(surface);
    const unsigned char *p = ca.plane(surface, 0), *alpha = NULL;
    size_t alpha_pitch = 0;
    if (!p || !plane_fits(pitch, off, size, row, h))
        return 0;
    if (fmt == SURFACE_B3A8) {
        alpha = ca.plane(surface, 1);
        alpha_pitch = ca.stride(surface, 1);
        if (!alpha || !plane_fits(alpha_pitch, ca.offset(surface, 1), size, w, h))
            return 0;
    }
    if (!reserve_pixels(row * h))
        return 0;
    for (uint32_t i = 0; i < h; ++i) {
        const unsigned char *src = p + i * pitch;
        unsigned char *dst = (unsigned char *)pixel_buf + i * row;
        if (fmt == SURFACE_BGRA) {
            memcpy(dst, src, row);
        } else if (fmt == SURFACE_BGRX) { /* BGRX -> BGRA opaque */
            for (uint32_t x = 0; x < w; ++x) {
                dst[4 * x + 0] = src[4 * x + 0];
                dst[4 * x + 1] = src[4 * x + 1];
                dst[4 * x + 2] = src[4 * x + 2];
                dst[4 * x + 3] = 0xffu;
            }
        } else if (fmt == SURFACE_W30R || fmt == SURFACE_B3A8) {
            const unsigned char *a = alpha ? alpha + i * alpha_pitch : NULL;
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t v = (uint32_t)src[4 * x] | (uint32_t)src[4 * x + 1] << 8 |
                             (uint32_t)src[4 * x + 2] << 16 | (uint32_t)src[4 * x + 3] << 24;
                unsigned char ax = a ? a[x] : 0xffu;
                unsigned char b = xr10_to_8(v & 0x3ffu), g = xr10_to_8(v >> 10 & 0x3ffu),
                              r = xr10_to_8(v >> 20 & 0x3ffu);
                /* Premultiplied: a color channel never exceeds its alpha. */
                dst[4 * x + 0] = b < ax ? b : ax;
                dst[4 * x + 1] = g < ax ? g : ax;
                dst[4 * x + 2] = r < ax ? r : ax;
                dst[4 * x + 3] = ax;
            }
        } else { /* RGBA -> BGRA */
            for (uint32_t x = 0; x < w; ++x) {
                dst[4 * x + 0] = src[4 * x + 2];
                dst[4 * x + 1] = src[4 * x + 1];
                dst[4 * x + 2] = src[4 * x + 0];
                dst[4 * x + 3] = src[4 * x + 3];
            }
        }
    }
    return 1;
}

static void drop_entry(ca_texture_entry *e) {
    if (e->key.image)
        ca.release(e->key.image);
    if (e->key.surface)
        ca.release(e->key.surface);
    if (e->key.path)
        ca.release(e->key.path);
    *e = (ca_texture_entry){0};
}

static void drop_bitmap(ca_layer_bitmap *t) {
    if (t->mask)
        ca.release(t->mask);
    if (t->layer)
        ca.release(t->layer);
    if (t->pixels)
        sys_munmap(t->pixels, t->bytes);
    *t = (ca_layer_bitmap){0};
}

static void drop_alpha_entry(ca_alpha_entry *e) {
    for (uint32_t i = 0; i < e->ref_count; ++i)
        if (e->refs[i])
            ca.release(e->refs[i]);
    for (uint32_t i = 0; i < e->path_count; ++i)
        if (e->paths[i])
            ca.release(e->paths[i]);
    *e = (ca_alpha_entry){0};
}

static void clear_raster_reuse(void);

static void reset_session(void) {
    ca_submit_sync();
    __atomic_store_n(&g_submit.error, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_submit.need_reconfig, 0u, __ATOMIC_RELEASE);
    clear_upload_queue();
    if (upload_arena) {
        sys_munmap(upload_arena, UPLOAD_ARENA_SIZE);
        upload_arena = NULL;
        upload_arena_used = 0;
    }
    frame_uploads.total = frame_uploads.failed = frame_uploads.active = 0;
    deferred_release_count = 0;
    ca_layer_disconnect();
    connected = 0;
    scanout_configured = 0;
    redraw_required = 0;
    hold_until_ns = 0;
    matrix_count = 0;   /* op21 has session lifetime, no standalone release */
    vibrant_solid_tex = 0;
    material_count = 0; /* op22 has session lifetime, no standalone release */
    clear_class_caches();
    clear_color_cache();
    for (unsigned i = 0; i < CA_TEXTURE_LIMIT; ++i)
        if (cache.entry[i].handle)
            drop_entry(&cache.entry[i]);
    resident_textures = 0;
    for (unsigned i = 0; i < BITMAPS; ++i)
        drop_bitmap(&bitmaps[i]);
    for (unsigned i = 0; i < RASTER_SLOTS; ++i)
        drop_bitmap(&raster_cache[i]);
    clear_raster_reuse();
    for (unsigned i = 0; i < ALPHA_CACHE_SLOTS; ++i)
        if (alpha_cache[i].handle || alpha_cache[i].empty || alpha_cache[i].ref_count || alpha_cache[i].path_count)
            drop_alpha_entry(&alpha_cache[i]);
    last = (IWLayerScene){0};
}

/* 23G90 -[CALayer _renderForegroundInContext:] (0x184003264) and
 * create_tinted_contents(..., true) (0x184192040): kCALayerContentsSwizzleAAAA
 * splats source alpha across RGB before contentsMultiplyColor is applied. */
static void swizzle_aaaa_bgra(uint8_t *pixels, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = pixels[4 * i + 3];
        pixels[4 * i + 0] = a;
        pixels[4 * i + 1] = a;
        pixels[4 * i + 2] = a;
    }
}

/* Source RGB already includes source alpha. A straight CA multiply color
 * changes output alpha too: C'premul = Cpremul * Cm * Am, A' = A * Am.
 * Bake this only on cache miss; geometry-only ticks never visit pixel data. */
static void multiply_bgra(uint8_t *pixels, size_t count, const float rgba[4]) {
    if (rgba[0] == 1 && rgba[1] == 1 && rgba[2] == 1 && rgba[3] == 1)
        return;
    const float a = rgba[3];
    const float factor[4] = {rgba[2] * a, rgba[1] * a, rgba[0] * a, a};
    for (size_t i = 0; i < count; ++i) {
        for (unsigned c = 0; c < 4; ++c)
            pixels[4 * i + c] = (uint8_t)(pixels[4 * i + c] * factor[c] + .5f);
    }
}

static int path_pixels(ca_texture_key key, uint32_t w, uint32_t h) {
    if (!reserve_pixels((size_t)w * h * 4))
        return 0;
    void *ctx = ca.bitmap(pixel_buf, w, h, 8, 4 * w, ca.rgb, 0x2002);
    if (!ctx)
        return 0;
    ca.clear(ctx, (ca_rect){0, 0, w, h});
    ca.translate(ctx, 0, h);
    double sx = key.path_scale, sy = key.path_scale;
    if (key.continuous_radius && !key.coverage) {
        sx = w / key.path_box.w;
        sy = h / key.path_box.h;
    }
    ca.scale_ctm(ctx, sx, -sy);
    if (!key.coverage)
        ca.translate(ctx, -key.path_box.x, -key.path_box.y);
    ca.fill_color(ctx, key.tint[0], key.tint[1], key.tint[2], key.tint[3]);
    void *path = key.path;
    if (key.continuous_radius)
        path = ca.continuous_path(key.path_box, key.continuous_radius, key.continuous_radius, NULL);
    if (!path) {
        ca.ctx_release(ctx);
        return 0;
    }
    ca.add_path(ctx, path);
    ca.draw_path(ctx, key.path_even_odd ? 1 : 0); /* kCGPathEOFill / kCGPathFill */
    if (key.continuous_radius)
        ca.release(path);
    ca.ctx_release(ctx);
    return 1;
}

static int border_pixels(ca_texture_key key, uint32_t w, uint32_t h) {
    if (!reserve_pixels((size_t)w * h * 4))
        return 0;
    double half = key.border_width * 0.5;
    ca_rect r = {key.path_box.x + half, key.path_box.y + half, key.path_box.w - key.border_width,
                 key.path_box.h - key.border_width};
    void *path = key.border_radius > 0 && key.border_continuous
                     ? ca.continuous_path(r, key.border_radius, key.border_radius, NULL)
                     : ca.rounded_path(r, key.border_radius, key.border_radius, NULL);
    if (!path)
        return 0;
    void *ctx = ca.bitmap(pixel_buf, w, h, 8, 4 * w, ca.rgb, 0x2002);
    if (!ctx) {
        ca.release(path);
        return 0;
    }
    ca.clear(ctx, (ca_rect){0, 0, w, h});
    ca.translate(ctx, 0, h);
    ca.scale_ctm(ctx, key.path_scale, -key.path_scale);
    ca.stroke_color(ctx, key.tint[0], key.tint[1], key.tint[2], key.tint[3]);
    ca.line_width(ctx, key.border_width);
    ca.add_path(ctx, path);
    ca.draw_path(ctx, 2); /* kCGPathStroke */
    ca.release(path);
    ca.ctx_release(ctx);
    return 1;
}

static int backing_extent(size_t w, size_t h) {
    return w && h && w <= IW_SCENE_MAX_DIM && h <= IW_SCENE_MAX_DIM && w * h <= (16u << 20) / 4u;
}

static void lru_resident_usage(unsigned *out_handles, size_t *out_bytes) {
    unsigned handles = 0;
    size_t bytes = 0;
    if (resident_textures) {
        for (unsigned i = 0; i < CA_TEXTURE_LIMIT; ++i) {
            const ca_texture_entry *e = &cache.entry[i];
            if (e->handle) {
                ++handles;
                bytes += (size_t)e->key.width * e->key.height * 4;
            }
        }
    }
    for (unsigned i = 0; i < BITMAPS; ++i) {
        const ca_layer_bitmap *e = &bitmaps[i];
        if (e->handle) {
            ++handles;
            bytes += (size_t)e->w * e->h * 4;
        }
    }
    for (unsigned i = 0; i < RASTER_SLOTS; ++i) {
        const ca_layer_bitmap *e = &raster_cache[i];
        if (e->handle) {
            ++handles;
            bytes += (size_t)e->w * e->h * 4;
        }
    }
    for (unsigned i = 0; i < ALPHA_CACHE_SLOTS; ++i) {
        const ca_alpha_entry *e = &alpha_cache[i];
        if (e->handle) {
            ++handles;
            bytes += (size_t)e->width * e->height * 4;
        }
    }
    *out_handles = handles;
    *out_bytes = bytes;
}

/* Evict the single oldest unseen entry (seen != cache.epoch). When cache_only
 * is set, restrict eviction to cache.entry[] so ca_texture_find() regains a slot. */
static int lru_evict_one(int cache_only, uint32_t *out_handle, size_t *out_bytes) {
    int pool = -1; /* 0 = cache, 1 = bitmaps, 2 = raster, 3 = alpha */
    unsigned idx = 0;
    uint32_t best_age = 0;
    for (unsigned i = 0; i < CA_TEXTURE_LIMIT; ++i) {
        const ca_texture_entry *e = &cache.entry[i];
        if (!e->handle || e->seen == cache.epoch)
            continue;
        uint32_t age = (uint32_t)(cache.epoch - e->seen);
        if (pool < 0 || age > best_age) {
            pool = 0;
            idx = i;
            best_age = age;
        }
    }
    if (!cache_only) {
        for (unsigned i = 0; i < BITMAPS; ++i) {
            const ca_layer_bitmap *e = &bitmaps[i];
            if (!e->handle || e->seen == cache.epoch)
                continue;
            uint32_t age = (uint32_t)(cache.epoch - e->seen);
            if (pool < 0 || age > best_age) {
                pool = 1;
                idx = i;
                best_age = age;
            }
        }
        for (unsigned i = 0; i < RASTER_SLOTS; ++i) {
            const ca_layer_bitmap *e = &raster_cache[i];
            if (!e->handle || e->seen == cache.epoch)
                continue;
            uint32_t age = (uint32_t)(cache.epoch - e->seen);
            if (pool < 0 || age > best_age) {
                pool = 2;
                idx = i;
                best_age = age;
            }
        }
        for (unsigned i = 0; i < ALPHA_CACHE_SLOTS; ++i) {
            const ca_alpha_entry *e = &alpha_cache[i];
            if (!e->handle || e->seen == cache.epoch)
                continue;
            uint32_t age = (uint32_t)(cache.epoch - e->seen);
            if (pool < 0 || age > best_age) {
                pool = 3;
                idx = i;
                best_age = age;
            }
        }
    }
    if (pool < 0)
        return 0;
    if (pool == 0) {
        ca_texture_entry *e = &cache.entry[idx];
        *out_handle = e->handle;
        *out_bytes = (size_t)e->key.width * e->key.height * 4;
        drop_entry(e);
        --resident_textures;
        ca_texture_close_hole(&cache, idx);
    } else if (pool == 1) {
        ca_layer_bitmap *e = &bitmaps[idx];
        *out_handle = e->handle;
        *out_bytes = (size_t)e->w * e->h * 4;
        drop_bitmap(e);
    } else if (pool == 2) {
        ca_layer_bitmap *e = &raster_cache[idx];
        *out_handle = e->handle;
        *out_bytes = (size_t)e->w * e->h * 4;
        drop_bitmap(e);
    } else {
        ca_alpha_entry *e = &alpha_cache[idx];
        *out_handle = e->handle;
        *out_bytes = (size_t)e->width * e->height * 4;
        drop_alpha_entry(e);
    }
    return 1;
}

/* Invalidate resident IOSurface cache entries from prior frames whose seed no
 * longer matches the live IOSurface (same IOSurfaceRef or same IOSurfaceGetID).
 * Entries used in the current epoch (seen == cache.epoch) are never disturbed. */
static unsigned invalidate_stale_surface_entries(void *surface, uint32_t sid, uint32_t live_seed,
                                                 uint32_t *immediate_out, size_t immediate_cap,
                                                 size_t *immediate_count, const char **err_out) {
    unsigned invalidated = 0;
    for (unsigned i = 0; i < CA_TEXTURE_LIMIT;) {
        ca_texture_entry *e = &cache.entry[i];
        if (!e->handle || !e->key.surface || e->seen == cache.epoch || e->key.seed == live_seed ||
            (e->key.surface != surface && (!sid || !ca.surface_id || ca.surface_id(e->key.surface) != sid))) {
            ++i;
            continue;
        }
        uint32_t old_handle = e->handle;
        drop_entry(e);
        --resident_textures;
        ca_texture_close_hole(&cache, i);
        ++invalidated;
        if (frame_uploads.active && deferred_release_count < CA_SUBMIT_MAX_RELEASES) {
            deferred_releases[deferred_release_count++] = old_handle;
        } else if (*immediate_count < immediate_cap) {
            immediate_out[(*immediate_count)++] = old_handle;
        } else if (!release_texture(old_handle) && !*err_out) {
            *err_out = "helper-release";
        }
    }
    return invalidated;
}

static const char *texture(ca_texture_key key, int tinted, size_t w, size_t h, uint32_t *out) {
    /* Bound per-image conversion as well as the packed IW_TEXTURE packet. */
    if (!backing_extent(w, h))
        return "image-extent";
    key.width = (uint32_t)w;
    key.height = (uint32_t)h;
    int surface_locked = 0;
    ca_texture_entry *e = NULL;
    if (key.surface) {
        if (ca.get_seed) {
            key.seed = ca.get_seed(key.surface);
            e = ca_texture_find(&cache, &key);
            if (e && e->handle) {
                ++hits;
                e->seen = cache.epoch;
                *out = e->handle;
                return NULL;
            }
        }
        uint32_t lock_seed = key.seed;
        if (ca.lock(key.surface, 1, &lock_seed))
            return "surface-lock";
        surface_locked = 1;
        if (ca.get_seed) {
            uint32_t live_seed = ca.get_seed(key.surface);
            key.seed = live_seed != key.seed ? live_seed : lock_seed;
        } else {
            key.seed = lock_seed;
        }
    }
    e = ca_texture_find(&cache, &key);
    const char *err = NULL;
    uint32_t stale_handles[16];
    size_t stale_count = 0;
    if (!e || !e->handle) {
        if (key.surface) {
            uint32_t sid = ca.surface_id ? ca.surface_id(key.surface) : 0;
            unsigned invalidated = invalidate_stale_surface_entries(
                key.surface, sid, key.seed, stale_handles,
                sizeof(stale_handles) / sizeof(stale_handles[0]), &stale_count, &err);
            if (invalidated) {
                redraw_required = 1;
                if (!err)
                    e = ca_texture_find(&cache, &key);
            }
        }
        size_t need_bytes = (size_t)w * h * 4;
        unsigned handles = 0;
        size_t bytes = 0;
        lru_resident_usage(&handles, &bytes);
        int evicted = 0;
        while (!err && (!e || handles >= CA_LRU_MAX_TEXTURES || bytes + need_bytes > CA_LRU_MAX_BYTES)) {
            uint32_t vh = 0;
            size_t vb = 0;
            if (!lru_evict_one(!e, &vh, &vb))
                break;
            evicted = 1;
            if (!release_texture(vh)) {
                err = "helper-release";
                break;
            }
            if (handles)
                --handles;
            bytes = bytes >= vb ? bytes - vb : 0;
            if (!e)
                e = ca_texture_find(&cache, &key);
        }
        if (!err && evicted)
            e = ca_texture_find(&cache, &key);
        if (!err && !e)
            err = "texture-limit";
    }
    void *snapshot = NULL;
    if (!err && !e->handle) {
        /* 23G90 CGPathCreateCopy (0x184317b50) allocates a new object even
         * for an unchanged path. Compare the live path to the cached snapshot
         * first; copy only a miss, before drawing, so mutable paths stay safe. */
        if (key.path && !(key.path = snapshot = ca.copy_path(key.path))) {
            err = "shape-copy";
        } else {
            int ok;
            int prof = CA_PROF_ENTER(CA_PROF_ST_PIX);
            if (key.border_width > 0)
                ok = border_pixels(key, w, h);
            else if (key.path || key.continuous_radius)
                ok = path_pixels(key, w, h);
            else if (key.surface)
                ok = surface_pixels(key.surface, w, h);
            else
                ok = image_pixels(key, tinted, w, h);
            CA_PROF_LEAVE(prof);
            if (!ok)
                err = "image-read";
        }
    }
    if (surface_locked && ca.unlock(key.surface, 1, NULL))
        err = "surface-unlock";
    if (err) {
        for (size_t i = 0; i < stale_count; ++i)
            (void)release_texture(stale_handles[i]);
        if (snapshot)
            ca.release(snapshot);
        return err;
    }
    if (!e->handle) {
        uint32_t handle;
        if (key.swizzle_aaaa)
            swizzle_aaaa_bgra(pixel_buf, w * h);
        multiply_bgra(pixel_buf, w * h, key.multiply);
        if (!upload_texture(w, h, pixel_buf, &handle)) {
            for (size_t i = 0; i < stale_count; ++i)
                (void)release_texture(stale_handles[i]);
            if (snapshot)
                ca.release(snapshot);
            return "helper-texture";
        }
        e->key = key;
        if (key.image)
            ca.retain(key.image);
        if (key.surface)
            ca.retain(key.surface);
        e->handle = handle;
        ++resident_textures;
        ++uploads;
        for (size_t i = 0; i < stale_count; ++i) {
            if (!release_texture(stale_handles[i])) {
                e->seen = cache.epoch;
                return "helper-release";
            }
        }
    } else {
        ++hits;
    }
    e->seen = cache.epoch;
    *out = e->handle;
    return NULL;
}

static int place_image(const char *gravity, double rw, double rh, ca_rect *box) {
    double x=.5, y=.5;
    if (equal(gravity,"resizeAspect") || equal(gravity,"resizeAspectFill")) {
        double fit=equal(gravity,"resizeAspect") ? (rw>rh ? rw : rh) : (rw<rh ? rw : rh);
        rw/=fit; rh/=fit;
    } else if (equal(gravity,"left")) x=0;
    else if (equal(gravity,"right")) x=1;
    /* CA gravity names are y-up (compute_gravity_transform puts "top" at
     * bounds.maxY), so on iOS "top" is the visual bottom; UIKit maps
     * UIViewContentModeTop to kCAGravityBottom. */
    else if (equal(gravity,"top")) y=1;
    else if (equal(gravity,"bottom")) y=0;
    else if (equal(gravity,"topLeft")) { x=0; y=1; }
    else if (equal(gravity,"topRight")) x=y=1;
    else if (equal(gravity,"bottomLeft")) x=y=0;
    else if (equal(gravity,"bottomRight")) { x=1; y=0; }
    else if (!equal(gravity,"center")) return 0;
    *box=(ca_rect){(1-rw)*x,(1-rh)*y,rw,rh};
    return 1;
}

static double pixel_floor(double value) {
    int64_t integral = (int64_t)value;
    return (double)integral > value ? (double)(integral - 1) : (double)integral;
}

static double pixel_ceil(double value) { return -pixel_floor(-value); }
static double fabs_d(double value) { return value < 0 ? -value : value; }

/* Freestanding exp(-x) for x >= 0 (max error < 1e-10; no libm dependency). */
static double exp_neg(double x) {
    if (x <= 0.0)
        return 1.0;
    if (x > 40.0)
        return 0.0;
    const double inv_ln2 = 1.44269504088896340736;
    const double ln2 = 0.693147180559945309417;
    int k = (int)(x * inv_ln2 + 0.5);
    double r = -(x - (double)k * ln2); /* |r| <= 0.347 */
    double p = 1.0 + r * (1.0 + r * (0.5 + r * (1.0 / 6.0 + r * (1.0 / 24.0 +
               r * (1.0 / 120.0 + r * (1.0 / 720.0 + r * (1.0 / 5040.0)))))));
    for (int i = 0; i < k; ++i)
        p *= 0.5;
    return p;
}

typedef struct {
    uint64_t h1, h2;
} ca_digest;

static ca_digest digest_init(uint64_t seed) {
    return (ca_digest){14695981039346656037ull ^ seed, 1099511628211ull ^ (seed * 0x9e3779b97f4a7c15ull)};
}

static void digest_u64(ca_digest *d, uint64_t v) {
    d->h1 = (d->h1 ^ v) * 1099511628211ull;
    d->h2 = (d->h2 ^ (v + 0x9e3779b97f4a7c15ull + (d->h1 >> 17))) * 0xff51afd7ed558ccdull;
    d->h1 ^= d->h1 >> 31;
    d->h2 ^= d->h2 >> 33;
}

static void digest_f64(ca_digest *d, double v) {
    if (v == 0.0)
        v = 0.0;
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    digest_u64(d, bits);
}

static void digest_f32(ca_digest *d, float v) {
    if (v == 0.0f)
        v = 0.0f;
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    digest_u64(d, bits);
}

static void digest_rect(ca_digest *d, ca_rect r) {
    digest_f64(d, r.x);
    digest_f64(d, r.y);
    digest_f64(d, r.w);
    digest_f64(d, r.h);
}

static ca_alpha_entry *alpha_cache_find(uint32_t kind, ca_digest d, uint32_t w, uint32_t h,
                                        void *const *refs, uint32_t ref_count,
                                        void *const *paths, uint32_t path_count) {
    for (unsigned i = 0; i < ALPHA_CACHE_SLOTS; ++i) {
        ca_alpha_entry *e = &alpha_cache[i];
        if ((!e->handle && !e->empty) || e->kind != kind || e->h1 != d.h1 || e->h2 != d.h2 ||
            e->width != w || e->height != h || e->ref_count != ref_count || e->path_count != path_count)
            continue;
        int match = 1;
        for (uint32_t k = 0; k < ref_count; ++k) {
            if (e->refs[k] != refs[k]) {
                match = 0;
                break;
            }
        }
        for (uint32_t k = 0; match && k < path_count; ++k) {
            if (e->paths[k] != paths[k] &&
                (!e->paths[k] || !paths[k] || !cache.paths_equal || !cache.paths_equal(e->paths[k], paths[k]))) {
                match = 0;
                break;
            }
        }
        if (match)
            return e;
    }
    return NULL;
}

/* Reserve a free or older-epoch LRU slot before uploading so no GPU handle is
 * leaked if the cache is exhausted within the current frame. */
static const char *alpha_cache_reserve(ca_alpha_entry **out_slot, const char *limit_err) {
    ca_alpha_entry *victim = NULL;
    for (unsigned i = 0; i < ALPHA_CACHE_SLOTS; ++i) {
        ca_alpha_entry *e = &alpha_cache[i];
        if (!e->handle && !e->empty) {
            *out_slot = e;
            return NULL;
        }
        if (e->seen != cache.epoch &&
            (!victim || (int32_t)(e->seen - victim->seen) < 0))
            victim = e;
    }
    if (!victim)
        return limit_err;
    if (victim->handle && !release_texture(victim->handle))
        return "helper-release";
    drop_alpha_entry(victim);
    *out_slot = victim;
    return NULL;
}

static int alpha_cache_commit(ca_alpha_entry *slot, uint32_t kind, ca_digest d, uint32_t w, uint32_t h,
                              void *const *refs, uint32_t ref_count,
                              void *const *paths, uint32_t path_count, uint32_t handle, uint32_t empty) {
    void *copied[ALPHA_MAX_PATHS];
    for (uint32_t k = 0; k < path_count; ++k) {
        copied[k] = ca.copy_path ? ca.copy_path(paths[k]) : NULL;
        if (!copied[k]) {
            for (uint32_t j = 0; j < k; ++j)
                ca.release(copied[j]);
            return 0;
        }
    }
    *slot = (ca_alpha_entry){
        .h1 = d.h1,
        .h2 = d.h2,
        .width = w,
        .height = h,
        .kind = kind,
        .ref_count = ref_count,
        .path_count = path_count,
        .handle = handle,
        .empty = empty,
        .seen = cache.epoch,
    };
    for (uint32_t k = 0; k < ref_count; ++k)
        slot->refs[k] = ca.retain(refs[k]);
    for (uint32_t k = 0; k < path_count; ++k)
        slot->paths[k] = copied[k];
    return 1;
}

typedef struct {
    double p0, p1, u0, u1;
} ca_cap_slice;

static unsigned cap_nine_axis(double a0, double a1, double src_len, double uv0, double uv1, double c0, double c1,
                              ca_cap_slice out[3]) {
    if (!(a1 > a0))
        return 0;
    if ((c0 <= 0.0 && c1 >= 1.0) || (a1 - a0) == src_len) {
        out[0] = (ca_cap_slice){a0, a1, uv0, uv1};
        return 1;
    }
    double p1 = a0 + src_len * c0;
    double p2 = a1 - src_len * (1.0 - c1);
    double q1 = p1 < a0 ? a0 : p1 > a1 ? a1 : p1;
    double q2 = p2 < a0 ? a0 : p2 > a1 ? a1 : p2;
    if (q1 > q2) {
        double mid = 0.5 * (q1 + q2);
        q1 = q2 = mid;
    }
    double uv_span = uv1 - uv0;
    double pts[4] = {a0, q1, q2, a1};
    double uvs[4] = {uv0, uv0 + uv_span * c0, uv0 + uv_span * c1, uv1};
    unsigned n = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (pts[i + 1] > pts[i])
            out[n++] = (ca_cap_slice){pts[i], pts[i + 1], uvs[i], uvs[i + 1]};
    }
    return n;
}

/* Rasterize a nine-slice or animated contents layer with a non-identity
 * CALayer.contentsTransform into a tight BGRA8 texture at output DPI.
 * Matches 23G90 -[CALayer _renderForegroundInContext:] (0x184003190..7dc)
 * and CA::Render::Layer (0x183f10834..968): gravity first, then contentsTransform
 * in top-down layer bounds coordinates. */
static const char *transformed_contents_texture(const ca_node *n, ca_paint *p, ca_texture_key key, int tinted,
                                                size_t img_w, size_t img_h, ca_affine ct, int is_nine) {
    const char *ct_err = is_nine ? "nine-slice-contents-transform" : "contents-transform";
    if (!key.image || !ca.concat_ctm || !ca.save_gstate || !ca.restore_gstate || !ca.clip_rect)
        return ct_err;
    if (!(n->bounds.w > 0 && n->bounds.h > 0))
        return "texture-geometry";
    double gx0 = n->bounds.x + n->bounds.w * p->image_box.x;
    double gy0 = n->bounds.y + n->bounds.h * p->image_box.y;
    double gw = n->bounds.w * p->image_box.w;
    double gh = n->bounds.h * p->image_box.h;
    if (!(gw > 0 && gh > 0))
        return NULL;
    /* Transform the 4 corners of the gravity box through contentsTransform. */
    const double cx[4] = {gx0, gx0 + gw, gx0, gx0 + gw};
    const double cy[4] = {gy0, gy0, gy0 + gh, gy0 + gh};
    double min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    for (unsigned i = 0; i < 4; ++i) {
        double tx = ct.a * cx[i] + ct.c * cy[i] + ct.tx;
        double ty = ct.b * cx[i] + ct.d * cy[i] + ct.ty;
        if (!__builtin_isfinite(tx) || !__builtin_isfinite(ty))
            return ct_err;
        if (!i || tx < min_x) min_x = tx;
        if (!i || tx > max_x) max_x = tx;
        if (!i || ty < min_y) min_y = ty;
        if (!i || ty > max_y) max_y = ty;
    }
    /* Contents overflow bounds unless masksToBounds; an unclipped image too
     * large to rasterize whole is cut to the visible output region instead. */
    ca_rect limit = n->bounds;
    if (!n->clips && !n->continuous_clip) {
        double sx0 = p->target_box.w > 0 ? p->target_box.w / n->bounds.w : p->backing_scale;
        double sy0 = p->target_box.h > 0 ? p->target_box.h / n->bounds.h : p->backing_scale;
        double ww = (max_x - min_x) * sx0, hh = (max_y - min_y) * sy0;
        limit = (ca_rect){min_x, min_y, max_x - min_x, max_y - min_y};
        if (!(ww <= IW_SCENE_MAX_DIM && hh <= IW_SCENE_MAX_DIM && ww * hh * 4 <= ALPHA_MAX_BYTES) &&
            p->visible.w > 0 && p->visible.h > 0)
            limit = p->visible;
    }
    double rx0 = min_x > limit.x ? min_x : limit.x;
    double ry0 = min_y > limit.y ? min_y : limit.y;
    double rx1 = max_x < limit.x + limit.w ? max_x : limit.x + limit.w;
    double ry1 = max_y < limit.y + limit.h ? max_y : limit.y + limit.h;
    ca_rect rrect = {rx0, ry0, rx1 > rx0 ? rx1 - rx0 : 0.0, ry1 > ry0 ? ry1 - ry0 : 0.0};
    if (!(rrect.w > 0 && rrect.h > 0)) {
        p->nine_slice = 0;
        p->texture = 0;
        return NULL;
    }
    double sx = p->target_box.w > 0 ? p->target_box.w / n->bounds.w : p->backing_scale;
    double sy = p->target_box.h > 0 ? p->target_box.h / n->bounds.h : p->backing_scale;
    if (!(sx > 0 && sy > 0) || !__builtin_isfinite(sx) || !__builtin_isfinite(sy))
        return ct_err;
    double raw_w = rrect.w * sx, raw_h = rrect.h * sy;
    if (!__builtin_isfinite(raw_w) || !__builtin_isfinite(raw_h) ||
        raw_w > IW_SCENE_MAX_DIM || raw_h > IW_SCENE_MAX_DIM)
        return ct_err;
    double dw = pixel_ceil(raw_w), dh = pixel_ceil(raw_h);
    if (dw < 1.0) dw = 1.0;
    if (dh < 1.0) dh = 1.0;
    if (dw > IW_SCENE_MAX_DIM || dh > IW_SCENE_MAX_DIM)
        return ct_err;
    uint32_t pw = (uint32_t)dw, ph = (uint32_t)dh;
    if (!backing_extent(pw, ph) || (size_t)pw * ph * 4 > ALPHA_MAX_BYTES)
        return ct_err;
    ca_rect uv = p->uv;
    ca_rect center = p->center;
    double src_w = p->content_w, src_h = p->content_h;
    p->image_box = (ca_rect){(rrect.x - n->bounds.x) / n->bounds.w, (rrect.y - n->bounds.y) / n->bounds.h,
                             rrect.w / n->bounds.w, rrect.h / n->bounds.h};
    p->uv = (ca_rect){0, 0, 1, 1};
    p->nine_slice = 0;
    if (validate_only) {
        p->texture = 1;
        return NULL;
    }
    ca_digest d = digest_init(3u);
    digest_u64(&d, (uint64_t)is_nine);
    digest_u64(&d, (uint64_t)tinted);
    digest_u64(&d, (uint64_t)key.swizzle_aaaa);
    digest_u64(&d, (uint64_t)img_w);
    digest_u64(&d, (uint64_t)img_h);
    for (unsigned i = 0; i < 4; ++i) {
        digest_f32(&d, key.tint[i]);
        digest_f32(&d, key.multiply[i]);
    }
    digest_rect(&d, uv);
    if (is_nine) {
        digest_rect(&d, center);
        digest_f64(&d, src_w);
        digest_f64(&d, src_h);
    }
    digest_rect(&d, (ca_rect){gx0, gy0, gw, gh});
    digest_rect(&d, rrect);
    digest_f64(&d, ct.a);
    digest_f64(&d, ct.b);
    digest_f64(&d, ct.c);
    digest_f64(&d, ct.d);
    digest_f64(&d, ct.tx);
    digest_f64(&d, ct.ty);
    void *refs[1] = {key.image};
    ca_alpha_entry *e = alpha_cache_find(3u, d, pw, ph, refs, 1u, NULL, 0u);
    if (e) {
        e->seen = cache.epoch;
        p->texture = e->handle;
        if (e->handle)
            ++hits;
        return NULL;
    }
    ca_alpha_entry *slot = NULL;
    const char *rerr = alpha_cache_reserve(&slot, ct_err);
    if (rerr)
        return rerr;
    size_t bytes = (size_t)pw * ph * 4;
    if (!reserve_pixels(bytes))
        return "image-read";
    void *ctx = ca.bitmap(pixel_buf, pw, ph, 8, (size_t)pw * 4, ca.rgb, 0x2002);
    if (!ctx)
        return "image-read";
    ca.clear(ctx, (ca_rect){0, 0, pw, ph});
    ca.translate(ctx, 0, (double)ph);
    ca.scale_ctm(ctx, (double)pw / rrect.w, -(double)ph / rrect.h);
    ca.translate(ctx, -rrect.x, -rrect.y);
    ca.concat_ctm(ctx, ct);
    ca_cap_slice xs[3], ys[3];
    unsigned nx, ny;
    if (is_nine) {
        nx = cap_nine_axis(gx0, gx0 + gw, src_w, uv.x, uv.x + uv.w, center.x, center.x + center.w, xs);
        ny = cap_nine_axis(gy0, gy0 + gh, src_h, uv.y, uv.y + uv.h, center.y, center.y + center.h, ys);
    } else {
        xs[0] = (ca_cap_slice){gx0, gx0 + gw, uv.x, uv.x + uv.w};
        ys[0] = (ca_cap_slice){gy0, gy0 + gh, uv.y, uv.y + uv.h};
        nx = ny = 1;
    }
    for (unsigned r = 0; r < ny; ++r) {
        for (unsigned c = 0; c < nx; ++c) {
            double sw = xs[c].p1 - xs[c].p0, sh = ys[r].p1 - ys[r].p0;
            double uw = xs[c].u1 - xs[c].u0, vh = ys[r].u1 - ys[r].u0;
            if (!(sw > 0 && sh > 0 && uw > 0 && vh > 0))
                continue;
            ca.save_gstate(ctx);
            ca.clip_rect(ctx, (ca_rect){xs[c].p0, ys[r].p0, sw, sh});
            ca.translate(ctx, xs[c].p0, ys[r].p1);
            ca.scale_ctm(ctx, 1.0, -1.0);
            double fw = sw / uw, fx = -xs[c].u0 * fw;
            double fh = sh / vh, fy = -(1.0 - ys[r].u1) * fh;
            ca_rect full = {fx, fy, fw, fh};
            if (tinted) {
                ca.clip_mask(ctx, full, key.image);
                ca.fill_color(ctx, key.tint[0], key.tint[1], key.tint[2], key.tint[3]);
                ca.fill(ctx, full);
            } else {
                ca.draw_image(ctx, full, key.image);
            }
            ca.restore_gstate(ctx);
        }
    }
    ca.ctx_release(ctx);
    if (key.swizzle_aaaa)
        swizzle_aaaa_bgra(pixel_buf, (size_t)pw * ph);
    multiply_bgra(pixel_buf, (size_t)pw * ph, key.multiply);
    uint32_t handle = 0;
    if (!upload_texture(pw, ph, pixel_buf, &handle))
        return "helper-texture";
    alpha_cache_commit(slot, 3u, d, pw, ph, refs, 1u, NULL, 0u, handle, 0u);
    ++uploads;
    p->texture = handle;
    return NULL;
}

static const char *gravity(void *layer, ca_rect bounds, double w, double h, ca_paint *p, int *saw_nine,
                           int check_ct, ca_affine *out_ct, int *has_ct) {
    ca_rect uv = GET(ca_rect, layer, rect), center = GET(ca_rect, layer, center);
    if (uv.x < 0 || uv.y < 0 || !(uv.w > 0 && uv.h > 0) || uv.x + uv.w > 1 || uv.y + uv.h > 1)
        return "contents-rect";
    p->uv = uv;
    int nine = center.x != 0 || center.y != 0 || center.w != 1 || center.h != 1;
    if (saw_nine)
        *saw_nine = nine;
    if (has_ct)
        *has_ct = 0;
    void *gobj = GET(void *, layer, gravity);
    int resize = ca.gravity_resize && gobj == ca.gravity_resize;
    const char *g = NULL;
    if (!resize) {
        g = str(gobj);
        resize = equal(g, "resize");
    }
    double scale = 1.0;
    if (!resize || nine) {
        scale = GET(double, layer, scale);
        if (!(scale > 0) || !__builtin_isfinite(scale))
            return "contents-scale";
    }
    if (!resize) {
        if (!(bounds.w > 0 && bounds.h > 0))
            return "texture-geometry";
        double rw = w * uv.w / scale / bounds.w, rh = h * uv.h / scale / bounds.h;
        if (!(rw > 0 && rh > 0) || !__builtin_isfinite(rw) || !__builtin_isfinite(rh))
            return "texture-geometry";
        if (!place_image(g, rw, rh, &p->image_box))
            return "contents-gravity";
    }
    if ((nine || check_ct || out_ct) && sel.contentsTransform) {
        ca_affine ct = GET(ca_affine, layer, contentsTransform);
        int id = (ct.a == 1 && !ct.b && !ct.c && ct.d == 1 && !ct.tx && !ct.ty);
        if (!id) {
            if (!__builtin_isfinite(ct.a) || !__builtin_isfinite(ct.b) || !__builtin_isfinite(ct.c) ||
                !__builtin_isfinite(ct.d) || !__builtin_isfinite(ct.tx) || !__builtin_isfinite(ct.ty) ||
                fabs_d(ct.a * ct.d - ct.b * ct.c) <= 1e-12)
                return nine ? "nine-slice-contents-transform" : "contents-transform";
            if (out_ct)
                *out_ct = ct;
            if (has_ct)
                *has_ct = 1;
        }
    }
    if (!nine)
        return NULL;
    if (!(center.x >= 0 && center.y >= 0 && center.w >= 0 && center.h >= 0 &&
          center.x + center.w <= 1.0 && center.y + center.h <= 1.0))
        return "nine-slice-center";
    void *scaling = GET(void *, layer, contentsScaling);
    if (scaling) {
        const char *sc = is_kind(scaling, ca.string_class) ? str(scaling) : NULL;
        if (equal(sc, "repeat"))
            return "nine-slice-repeat";
        if (!equal(sc, "stretch"))
            return "contents-scaling";
    }
    double x0 = center.x, x1 = center.x + center.w;
    double y0 = center.y, y1 = center.y + center.h;
    if ((x1 <= x0 || y1 <= y0) && !GET(unsigned char, layer, literalContentsCenter)) {
        /* 23G90 CA::OGL::ContentsGeometry (0x183f154a8..4ec): expand a
         * zero-width/height contentsCenter by +/-0.5 texel so linear
         * stretching samples the seam texel. */
        if (x1 <= x0) {
            double hx = 0.5 / (w * uv.w);
            x0 = x0 > hx ? x0 - hx : 0.0;
            x1 = x1 + hx < 1.0 ? x1 + hx : 1.0;
        }
        if (y1 <= y0) {
            double hy = 0.5 / (h * uv.h);
            y0 = y0 > hy ? y0 - hy : 0.0;
            y1 = y1 + hy < 1.0 ? y1 + hy : 1.0;
        }
    }
    p->center = (ca_rect){x0, y0, x1 - x0, y1 - y0};
    p->content_w = w * uv.w / scale;
    p->content_h = h * uv.h / scale;
    p->nine_slice = 1;
    return NULL;
}

static ca_layer_bitmap *bitmap_slot(int mask, void *layer) {
    unsigned base = mask ? TEXT_BITMAPS : 0, count = mask ? MASK_BITMAPS : TEXT_BITMAPS;
    unsigned home = bitmap_hash(layer);
    ca_layer_bitmap *empty = NULL, *victim = NULL;
    uint32_t best_age = 0;
    for (unsigned i = 0; i < count; ++i) {
        ca_layer_bitmap *b = &bitmaps[base + (home + i) % count];
        if (b->layer == layer)
            return b;
        if (!empty && !b->layer)
            empty = b;
        else if (b->layer && b->seen != cache.epoch) {
            uint32_t age = (uint32_t)(cache.epoch - b->seen);
            if (!victim || age > best_age) {
                victim = b;
                best_age = age;
            }
        }
    }
    return empty ? empty : victim;
}

static const char *remember_bitmap(int mask, ca_layer_bitmap *entry, void *layer, uint32_t w, uint32_t h, ca_paint *p) {
    size_t bytes = (size_t)w * h * 4;
    unsigned base = mask ? TEXT_BITMAPS : 0, end = mask ? BITMAPS : TEXT_BITMAPS;
    size_t other_bytes = 0;
    for (unsigned i = base; i < end; ++i) {
        if (&bitmaps[i] != entry)
            other_bytes += bitmaps[i].bytes;
    }
    while (entry && other_bytes + bytes > (4u << 20)) {
        ca_layer_bitmap *victim = NULL;
        uint32_t best_age = 0;
        for (unsigned i = base; i < end; ++i) {
            ca_layer_bitmap *b = &bitmaps[i];
            if (b == entry || !b->layer || b->seen == cache.epoch)
                continue;
            uint32_t age = (uint32_t)(cache.epoch - b->seen);
            if (!victim || age > best_age) {
                victim = b;
                best_age = age;
            }
        }
        if (!victim)
            break;
        if (victim->handle && !release_texture(victim->handle))
            return "helper-release";
        other_bytes -= victim->bytes;
        drop_bitmap(victim);
    }
    if (!entry || other_bytes + bytes > (4u << 20))
        return mask ? "drawing-mask-limit" : "text-backing-limit";
    if (entry->layer == layer && entry->pixels && entry->w == w && entry->h == h &&
        !memcmp(entry->pixels, pixel_buf, bytes)) {
        entry->seen = cache.epoch;
        p->texture = entry->handle;
        if (p->texture)
            ++hits;
        return NULL;
    }
    if (entry->handle && !release_texture(entry->handle))
        return "helper-release";
    drop_bitmap(entry);
    uint8_t *copy = sys_mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)copy >= (uintptr_t)-4095)
        return mask ? "drawing-mask-allocation" : "text-backing-allocation";
    memcpy(copy, pixel_buf, bytes);
    size_t painted = 0;
    for (size_t i = 3; i < bytes; i += 4)
        painted += copy[i] != 0;
    uint32_t handle = 0;
    if (painted && !upload_texture(w, h, copy, &handle)) {
        sys_munmap(copy, bytes);
        return mask ? "helper-drawing-mask" : "helper-text-backing";
    }
    if (handle)
        ++uploads;
    if (!mask && !logged_text_draw) {
        const char nonempty[] = "[ca-layers] native-text raster=drawInContext coverage=nonempty\n";
        const char clear[] = "[ca-layers] native-text raster=drawInContext coverage=transparent\n";
        if (painted)
            sys_write(2, nonempty, sizeof(nonempty) - 1);
        else
            sys_write(2, clear, sizeof(clear) - 1);
        logged_text_draw = 1;
    }
    *entry = (ca_layer_bitmap){.layer = ca.retain(layer),
                               .pixels = copy,
                               .bytes = bytes,
                               .w = w,
                               .h = h,
                               .handle = handle,
                               .seen = cache.epoch};
    p->texture = handle;
    return NULL;
}

static const char *remember_text(void *layer, uint32_t w, uint32_t h, ca_paint *p) {
    return remember_bitmap(0, bitmap_slot(0, layer), layer, w, h, p);
}

static int draw_own_layer(void *layer, ca_rect bounds, double scale, uint32_t w, uint32_t h) {
    void *ctx = ca.bitmap(pixel_buf, w, h, 8, w * 4, ca.rgb, 0x2002);
    if (!ctx)
        return 0;
    ca.clear(ctx, (ca_rect){0, 0, w, h});
    ca.translate(ctx, 0, h);
    ca.scale_ctm(ctx, scale, -scale);
    ca.translate(ctx, -bounds.x, -bounds.y);
    int prof = CA_PROF_ENTER(CA_PROF_ST_RASTER);
    ((void (*)(void *, void *, void *))ca.msg)(layer, sel.drawSelf, ctx);
    CA_PROF_LEAVE(prof);
    ca.ctx_release(ctx);
    return 1;
}

/* Accept only the content CALayer itself paints, never render its sublayers.
 * The real implementation handles tiling, ghost regions and preexisting clip
 * paths; visible _UITileLayer children are independently visited in order. */
static const char *text_bitmap(void *layer, const ca_node *n, ca_paint *p, const float mult[4]) {
    double scale = GET(double, layer, scale);
    if (!(scale > 0 && scale <= 8))
        return "text-backing-scale";
    double dw = n->bounds.w * scale, dh = n->bounds.h * scale;
    if (!(dw > 0 && dh > 0 && dw <= 2048 && dh <= 1024))
        return "text-backing-extent";
    uint32_t w = (uint32_t)dw, h = (uint32_t)dh;
    if (w < dw)
        ++w;
    if (h < dh)
        ++h;
    size_t bytes = (size_t)w * h * 4;
    if (bytes > (1u << 20) || (w >= scene.header.width && h >= scene.header.height))
        return "text-backing-extent";
    const char *err = gravity(layer, n->bounds, w, h, p, NULL, 0, NULL, NULL);
    if (err)
        return err;
    if (p->nine_slice)
        return "nine-slice";
    if (validate_only) {
        p->texture = 1;
        return NULL;
    }
    if (!reserve_pixels(bytes))
        return "text-backing-allocation";
    if (!draw_own_layer(layer, n->bounds, scale, w, h))
        return "text-backing-context";
    multiply_bgra(pixel_buf, (size_t)w * h, mult);
    return remember_text(layer, w, h, p);
}

/* A CG mask's samples may be inverted by its decode array. Ask CG for
 * coverage, without manufacturing any RGB for the source. A clear mask
 * always clears old paint; a covered sample needs matching native paint. */
static const char *check_drawing_coverage(void *image, uint32_t w, uint32_t h) {
    size_t count = (size_t)w * h;
    uint8_t *paint = pixel_buf, *coverage = paint + 4 * count;
    void *ctx = ca.bitmap(coverage, w, h, 8, w, NULL, 7); /* kCGImageAlphaOnly */
    if (!ctx)
        return "drawing-mask-coverage-context";
    ca_rect box = {0, 0, w, h};
    ca.clear(ctx, box);
    ca.clip_mask(ctx, box, image);
    ca.fill_color(ctx, 0, 0, 0, 1); /* only alpha is stored in this context */
    ca.fill(ctx, box);
    ca.ctx_release(ctx);
    for (size_t i = 0; i < count; ++i, paint += 4) {
        if (!coverage[i])
            paint[0] = paint[1] = paint[2] = paint[3] = 0;
        else if (coverage[i] != paint[3])
            return "drawing-mask-coverage";
    }
    return NULL;
}

static int observe_drawing(void *cls) {
    if (drawing_damage.cls)
        return cls == drawing_damage.cls && drawing_damage.installed;
    if (!cls || !ca.add_method || !ca.superclass || !ca.instance_method || !ca.method_types || !ca.msg_super ||
        cls != ca.get_class(cg_drawing_layer))
        return 0;
    drawing_damage.cls = cls;
    void *superclass = ca.superclass(cls);
    void *method = ca.instance_method(superclass, sel.damage);
    const char *types = method ? ca.method_types(method) : NULL;
    if (!types)
        return 0;
    drawing_damage.superclass = superclass;
    drawing_damage.forward = ca.msg_super;
    /* class_addMethod never replaces a class's own implementation. If the
     * runtime can't install the observer, retain exact byte comparisons. */
    drawing_damage.installed = ca.add_method(cls, sel.damage, drawing_invalidated, types);
    return drawing_damage.installed;
}

/* The non-nine-slice 23G90 CALayer foreground path at 0x184003300 clips
 * the original CG mask and fills with contentsMultiplyColor itself. That
 * color is the paint, not a second multiplier on the newly tinted pixels. */
static const char *drawing_mask(void *layer, const ca_node *n, ca_paint *p, ca_texture_key key,
                                size_t w, size_t h, double scale, ca_affine transform, int has_color) {
    if (transform.a != 1 || transform.b || transform.c || transform.d != 1 || transform.tx || transform.ty)
        return "drawing-mask-contents-transform";
    if (!(scale > 0 && scale <= 8))
        return "drawing-mask-scale";
    if (!w || !h || w > 2048 || h > 1024 || w * h > (1u << 18) ||
        (w >= scene.header.width && h >= scene.header.height))
        return "drawing-mask-extent";
    if (!has_color) {
        if (key.swizzle_aaaa)
            return "contents-swizzle";
        double dw = n->bounds.w * scale, dh = n->bounds.h * scale;
        /* A model draw can stand in for this backing only in its native
         * coordinate system. Allow integral-pixel rounding at the edges. */
        if (n->count || !(dw > w - 1.0 && dw < w + 1.0 && dh > h - 1.0 && dh < h + 1.0) ||
            (n->bounds.w * p->backing_scale >= scene.header.width &&
             n->bounds.h * p->backing_scale >= scene.header.height))
            return "drawing-mask-bounds";
    }
    if (validate_only) {
        p->texture = 1;
        return NULL;
    }
    if (has_color) {
        key.swizzle_aaaa = 0; /* CGContextClipToMask+fill already tints by coverage; never splat RGB back */
        for (unsigned i = 0; i < 4; ++i) {
            key.tint[i] = key.multiply[i];
            key.multiply[i] = 1;
        }
        return texture(key, 1, w, h, &p->texture);
    }
    ca_layer_bitmap *b = bitmap_slot(1, layer);
    if (!b)
        return "drawing-mask-limit";
    float fm[4];
    for (unsigned i = 0; i < 4; ++i)
        fm[i] = key.multiply[i] == 0.0f ? 0.0f : key.multiply[i];
    int observed = observe_drawing(n->cls);
    uint64_t gen = __atomic_load_n(&drawing_damage.generation[bitmap_hash(layer) % DAMAGE_LANES], __ATOMIC_ACQUIRE);
    if (observed && b->layer == layer && b->mask == key.image && b->generation == gen && b->w == w && b->h == h &&
        b->scale == scale && !memcmp(&b->bounds, &n->bounds, sizeof(b->bounds)) &&
        !memcmp(b->filter_mult, fm, sizeof(fm))) {
        b->seen = cache.epoch;
        p->texture = b->handle; /* zero is a validated transparent mask */
        hits += !!b->handle;
        return NULL;
    }
    if (!reserve_pixels(w * h * 5))
        return "drawing-mask-allocation";
    /* drawInContext: may replace layer.contents; keep key.image alive across it. */
    void *held_img = ca.retain(key.image);
    if (!draw_own_layer(layer, n->bounds, scale, (uint32_t)w, (uint32_t)h)) {
        ca.release(held_img);
        return "drawing-mask-context";
    }
    const char *err = check_drawing_coverage(held_img, (uint32_t)w, (uint32_t)h);
    if (!err)
        multiply_bgra(pixel_buf, w * h, fm);
    if (!err)
        err = remember_bitmap(1, b, layer, (uint32_t)w, (uint32_t)h, p);
    if (!err && observed) {
        if (b->mask != held_img) {
            if (b->mask)
                ca.release(b->mask);
            b->mask = ca.retain(held_img);
        }
        b->generation = gen;
        b->bounds = n->bounds;
        b->scale = scale;
        memcpy(b->filter_mult, fm, sizeof(fm));
    }
    ca.release(held_img);
    return err;
}

/* CGImageAlphaInfo: 1=PremultipliedLast, 2=PremultipliedFirst,
 * 3=Last, 4=First, 7=Only; 0=None, 5=NoneSkipLast, 6=NoneSkipFirst. */
static int image_has_alpha(void *image) {
    if (ca.is_mask(image))
        return 1;
    if (!ca.alpha_info)
        return 0;
    uint32_t info = ca.alpha_info(image);
    return info == 1 || info == 2 || info == 3 || info == 4 || info == 7;
}

static int local_raster_tree(void *l, unsigned depth, unsigned *nodes, int local_subtransform,
                             int *has_custom_copy_init);
static const char nonlocal_paint[] = "nonlocal-layer";

/* 23G90 CAImageQueue consumer (QuartzCore _CAImageQueueCopyDisplayedIOSurface
 * 0x1841a4258 / _CAImageQueueCollect 0x183fe8b00). Without CARenderServer,
 * promote the due slot to 0x11111111 (displayed) and mark older slots 0x22222222
 * (consumed) so CAImageQueueCollect frees them back to AVPlayer / AVSBDL. */
static void *image_queue_acquire_surface(void *iq, int consume, int *has_future_out) {
    if (has_future_out) *has_future_out = 0;
    if (!iq) return NULL;
#ifndef CA_LAYER_CAPTURE_TEST
    if (ca.iosurface_lookup) {
        void *meta = *(void *const *)((const char *)iq + 0x30);
        uint32_t count = *(const uint32_t *)((const char *)iq + 0x28);
        if (meta && count > 0 && count <= 256) {
            char *shm = *(char *const *)((const char *)meta + 0x18);
            if (shm) {
                double now = ca.media_time ? ca.media_time() : 0.0;
                int due_idx = -1, disp_idx = -1, early_idx = -1;
                uint32_t due_seq = 0, disp_seq = 0, early_seq = 0;
                uint32_t due_sid = 0, disp_sid = 0, early_sid = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    char *slot = shm + 0x1d8 + (size_t)i * 0xa0;
                    uint32_t occ = __atomic_load_n((uint32_t *)(slot + 0x44), __ATOMIC_ACQUIRE);
                    if (!occ) continue;
                    uint32_t sid = __atomic_load_n((uint32_t *)(slot + 0x38), __ATOMIC_RELAXED);
                    uint32_t st = __atomic_load_n((uint32_t *)(slot + 0x3c), __ATOMIC_ACQUIRE);
                    uint32_t seq = __atomic_load_n((uint32_t *)(slot + 0x64), __ATOMIC_RELAXED);
                    if (!sid || st == 0x22222222u || st == 0x33333333u) continue;
                    double t = *(const double *)slot;
                    if (st == 0x11111111u && (disp_idx < 0 || (int32_t)(seq - disp_seq) > 0)) {
                        disp_idx = (int)i; disp_seq = seq; disp_sid = sid;
                    }
                    if ((t == 0.0 || now == 0.0 || t <= now + 0.008) &&
                        (due_idx < 0 || (int32_t)(seq - due_seq) > 0)) {
                        due_idx = (int)i; due_seq = seq; due_sid = sid;
                    }
                    if (early_idx < 0 || (int32_t)(seq - early_seq) < 0) {
                        early_idx = (int)i; early_seq = seq; early_sid = sid;
                    }
                }
                int chosen = due_idx >= 0 ? due_idx : (disp_idx >= 0 ? disp_idx : early_idx);
                if (chosen < 0) return NULL;
                uint32_t chosen_seq = due_idx >= 0 ? due_seq : (disp_idx >= 0 ? disp_seq : early_seq);
                uint32_t chosen_sid = due_idx >= 0 ? due_sid : (disp_idx >= 0 ? disp_sid : early_sid);
                for (uint32_t i = 0; i < count; ++i) {
                    char *slot = shm + 0x1d8 + (size_t)i * 0xa0;
                    uint32_t occ = __atomic_load_n((uint32_t *)(slot + 0x44), __ATOMIC_ACQUIRE);
                    if (!occ) continue;
                    uint32_t st = __atomic_load_n((uint32_t *)(slot + 0x3c), __ATOMIC_ACQUIRE);
                    uint32_t seq = __atomic_load_n((uint32_t *)(slot + 0x64), __ATOMIC_RELAXED);
                    if (consume) {
                        if ((int)i == chosen) {
                            __atomic_store_n((uint32_t *)(slot + 0x3c), 0x11111111u, __ATOMIC_RELEASE);
                        } else if ((st == 0u || st == 0x11111111u) && (int32_t)(seq - chosen_seq) < 0) {
                            __atomic_store_n((uint32_t *)(slot + 0x3c), 0x22222222u, __ATOMIC_RELEASE);
                        }
                    }
                    if (st == 0u && (int32_t)(seq - chosen_seq) > 0 && has_future_out)
                        *has_future_out = 1;
                }
                if (consume && now > 0.0)
                    *(double *)(shm + 0x88) = now;
                return ca.iosurface_lookup(chosen_sid);
            }
        }
    }
#endif
    (void)consume;
    return ca.image_queue_copy_last ? ca.image_queue_copy_last(iq) : NULL;
}

static const char *read_contents(void *layer, void *csrc, const ca_node *n, unsigned cls_flags, void *contents,
                                 ca_paint *p, int coverage_only, const float filter_mult[4]) {
    ca_texture_key key = {.tint = {-1, -1, -1, -1}, .multiply = {1, 1, 1, 1}};
    void *multiply = GET(void *, csrc, mult);
    if (!read_color(multiply, key.multiply))
        return "contents-multiply-color";
    if (!logged_multiply &&
        (key.multiply[0] != 1 || key.multiply[1] != 1 || key.multiply[2] != 1 || key.multiply[3] != 1)) {
        multiply_detail(layer, key.multiply);
        logged_multiply = 1;
    }
    for (unsigned i = 0; i < 4; ++i)
        key.multiply[i] *= filter_mult[i];
    void *swizzle = GET(void *, csrc, swizzle);
    int swizzle_mode = 0; /* 0 = RGBA/none, 1 = AAAA, 2 = unknown */
    if (swizzle) {
        const char *sw = is_kind(swizzle, ca.string_class) ? str(swizzle) : NULL;
        if (equal(sw, "AAAA"))
            swizzle_mode = 1;
        else if (!equal(sw, "RGBA"))
            swizzle_mode = 2;
    }
    key.swizzle_aaaa = (uint8_t)(swizzle_mode == 1);
    void *own_image = NULL, *own_tint = NULL, *own_surface = NULL, *tint = NULL;
    const char *err = NULL;
    int proxy = 0;
    size_t type = ca.type_id(contents);
    if (type && type == cg_tid()) {
        key.image = contents;
    } else if (type && type == back_tid()) {
        /* 23G90 0x18408f16c..1a4: both front buffer representations
         * populate the store's cached CGImage (+0x1b0). Retain that
         * immutable generation; the store itself outlives pixel updates. */
        key.image = own_image = ca.back_image(contents);
        tint = own_tint = ca.back_tint(contents);
        ++backings;
    } else if (type && type == surface_tid()) {
        key.surface = contents;
    } else if (type && type == ca_surface_tid()) {
        key.surface = own_surface = ca.ca_surface(contents);
    } else if (type && type == image_queue_tid()) {
        int has_future = 0;
        key.surface = own_surface = image_queue_acquire_surface(contents, !validate_only, &has_future);
        if (has_future)
            redraw_required = 1;
        if (!key.surface)
            return NULL;
    } else if (is_kind(contents, ca.tinted)) {
        key.image = GET(void *, contents, image);
        tint = GET(void *, contents, tint);
        ++tinted_images;
    } else {
        find_proxy_image();
        if (ca.proxy_image && GET(void *, contents, cls) == ca.proxy_image) {
            proxy = 1;
            key.image = own_image = ca.load_weak((void **)((char *)contents + ca.proxy_image_offset));
        } else {
            if (!logged_contents_type) {
                contents_type_detail(layer, n, contents, type, swizzle_mode, !!multiply);
                logged_contents_type = 1;
            }
            return "contents-type";
        }
    }
    size_t w = 0, h = 0;
    int native_mask = 0, is_mask = 0;
    if (key.image && (key.image == contents || ca.type_id(key.image) == cg_tid())) {
        w = ca.iw(key.image);
        h = ca.ih(key.image);
        is_mask = !!ca.is_mask(key.image);
        if (!tint && is_mask) {
            if (coverage_only) {
                /* For vibrant coverage ONLY, the native CGImage mask is the source
                 * of alpha. QuartzCore applies the color matrix to the already drawn
                 * scene; the RGB of this texture must never become a glyph tint. */
                key.swizzle_aaaa = 0;
                for (unsigned i = 0; i < 4; ++i)
                    key.tint[i] = 1;
            } else {
                int is_drawing, is_image;
                if (cls_flags & CA_CLS_NAME_CACHED) {
                    is_drawing = !!(cls_flags & CA_CLS_DRAWING_MASK);
                    is_image = !!(cls_flags & CA_CLS_IMAGE_LAYER) && !!multiply;
                } else {
                    const char *lname = ca.class_name(layer);
                    is_drawing = equal(lname, cg_drawing_layer) || equal(lname, kb_key_view_layer);
                    is_image =
                        (equal(lname, swiftui_image_layer) || equal(lname, swiftui_image_layer_mangled)) &&
                        !!multiply;
                }
                native_mask = (is_drawing || is_image) &&
                              (key.image == contents || own_image || GET(void *, contents, cls) == ca.tinted);
                if (!native_mask)
                    err = "untinted-image-mask";
            }
        } else if (coverage_only && !image_has_alpha(key.image))
            err = "vibrant-non-alpha";
        ++images;
    } else if (coverage_only && key.surface) {
        err = "vibrant-detached";
    } else if (key.surface && surface_format_supported(key.surface)) {
        w = ca.sw(key.surface, 0);
        h = ca.sh(key.surface, 0);
        ++surfaces;
        surface_detail(key.surface, NULL);
    } else {
        err = proxy ? "proxy-image" : key.surface ? "surface-format" : "backing-image";
        if (key.surface)
            surface_detail(key.surface, err);
    }
    if (!err && swizzle_mode == 2)
        err = "contents-swizzle";
    if (!err && tint && !read_color(tint, key.tint))
        err = "image-tint";
    size_t tex_w = w, tex_h = h;
    if (!err && !backing_extent(w, h)) {
        if (key.image && !key.surface && n->allow_raster && !native_mask &&
            w > 0 && h > 0 && w <= 16384 && h <= 16384) {
            /* Downscale oversized CGImage banners (e.g. DuckDuckGo 4098x1212
             * onboarding illustration, 2 px over 4096) to fit IW_SCENE_MAX_DIM
             * and the 16 MiB upload cap instead of freezing the screen. */
            double s = 1.0;
            if ((double)w > (double)IW_SCENE_MAX_DIM)
                s = (double)IW_SCENE_MAX_DIM / (double)w;
            if ((double)h * s > (double)IW_SCENE_MAX_DIM)
                s = (double)IW_SCENE_MAX_DIM / (double)h;
            double max_px = (double)((16u << 20) / 4u);
            if ((double)w * s * (double)h * s > max_px) {
                /* Shrink gently by 1/sqrt(ratio) via binary search (freestanding). */
                double lo = 0.0, hi = s;
                for (unsigned it = 0; it < 24; ++it) {
                    double mid = 0.5 * (lo + hi);
                    if ((double)w * mid * (double)h * mid <= max_px) lo = mid;
                    else hi = mid;
                }
                s = lo;
            }
            tex_w = (size_t)((double)w * s);
            tex_h = (size_t)((double)h * s);
            if (tex_w < 1) tex_w = 1;
            if (tex_h < 1) tex_h = 1;
            if (tex_w > IW_SCENE_MAX_DIM) tex_w = IW_SCENE_MAX_DIM;
            if (tex_h > IW_SCENE_MAX_DIM) tex_h = IW_SCENE_MAX_DIM;
            if (!backing_extent(tex_w, tex_h))
                err = "image-extent";
        } else {
            err = "image-extent";
        }
    }
    int saw_nine = 0, has_ct = 0;
    ca_affine ct = {1, 0, 0, 1, 0, 0};
    if (!err)
        err = gravity(csrc, n->bounds, w, h, p, &saw_nine, csrc != layer, &ct, &has_ct);
    if (!err && (tex_w != w || tex_h != h) && (p->nine_slice || has_ct))
        err = "image-extent";
    if (!logged_label &&
        (delegate_is_label(GET(void *, layer, delegate)) ||
         ((!(cls_flags & CA_CLS_COMPUTED) || (cls_flags & CA_CLS_TEXT)) && is_kind(layer, ca.label_content)))) {
        image_detail(layer, w, h, p->image_box);
        logged_label = 1;
    }
    if (native_mask) {
        double scale = GET(double, csrc, scale);
        if (!err && p->nine_slice)
            err = "nine-slice";
        if (!err && !multiply && csrc != layer)
            err = "presentation-animation";
        if (!err)
            err = drawing_mask(layer, n, p, key, w, h, scale, GET(ca_affine, csrc, contentsTransform),
                               !!multiply);
        unsigned kind = proxy ? 3 : key.image == contents ? 0 : own_image ? 1 : 2;
        drawing_mask_detail(kind, key.image, w, h, scale, !!multiply,
                            err ? err : validate_only ? "preflight" : p->texture ? "texture" : "empty");
    } else {
        if (!err && has_ct)
            err = transformed_contents_texture(n, p, key, tint != NULL || (coverage_only && key.image && is_mask),
                                               w, h, ct, p->nine_slice);
        else if (!err && validate_only)
            p->texture = 1; /* placeholder handle for geometry validation; never sent */
        else if (!err)
            err = texture(key, tint != NULL || (coverage_only && key.image && is_mask), tex_w, tex_h, &p->texture);
        if (proxy)
            proxy_image_detail(swizzle_mode, is_mask, !!multiply, w, h, layer,
                               err ? err : validate_only ? "preflight" : p->texture ? "texture" : "empty");
        if (saw_nine)
            nine_slice_detail(layer, n, w, h,
                              err ? err : validate_only ? "preflight" : p->texture ? "texture" : "empty");
    }
    if (err) {
        void *cls = n->cls ? n->cls : GET(void *, layer, cls);
        if ((cls == ca.text_tiler || cls == ca.text_tile) && !logged_text_tile) {
            text_tile_detail(layer, contents, key.image, key.surface, tint, n);
            logged_text_tile = 1;
        }
        /* A search field, field editor, or _UILabelLayer can attach an empty
         * CABackingStore before drawing or creating child content/tile layers.
         * Use the bounded native leaf draw only when child/tile lists are empty. */
        int field_editor = cls == ca.base_layer && ca.field_editor &&
                           is_kind(GET(void *, layer, delegate), ca.field_editor);
        int label_layer = ca.label_layer && cls == ca.label_layer && ca.label &&
                          is_kind(GET(void *, layer, delegate), ca.label);
        if (csrc == layer && !coverage_only && !swizzle_mode && equal(err, "backing-image") &&
            ca.type_id(contents) == back_tid() && !key.image && !tint) {
            if ((field_editor || label_layer) && n->count) {
                /* Container field editor or _UILabelLayer with child text/content
                 * sublayers and an unallocated CABackingStore: nothing to paint on the parent. */
                err = NULL;
            } else if (!n->count && (cls == ca.text_tiler || field_editor || label_layer)) {
                void *tiles = cls == ca.text_tiler ? GET(void *, layer, textTiles) : NULL;
                if (!(tiles && GET(size_t, tiles, count)))
                    err = text_bitmap(layer, n, p, key.multiply);
            } else if (n->allow_raster && n->count) {
                /* SpeedTest's UISearchBar has no front image of its own.
                 * Its CABackdropLayer child needs the destination already
                 * on the GPU. Keep the native children instead of trying to
                 * render that entire subtree into an isolated CGContext. */
                unsigned nodes = 0;
                raster_why = NULL;
                if (!local_raster_tree(layer, 0, &nodes, 0, NULL) && raster_why == nonlocal_paint)
                    err = NULL;
            }
        }
    }
    if (own_image)
        ca.release(own_image);
    if (own_tint)
        ca.release(own_tint);
    if (own_surface)
        ca.release(own_surface);
    return err;
}

/* CAShapeLayer is a CA renderer primitive, not an implicit image of its
 * children. Only exact CAShapeLayer and the initializer-only SwiftUI subclass
 * pinned below are accepted. Rasterize a bounded native fill in path space. */
static const char *read_shape(void *layer, const ca_node *n, ca_paint *p, const float filter_mult[4],
                              int coverage_only) {
    if (!logged_shape) {
        shape_detail(layer);
        logged_shape = 1;
    }
    void *ssrc = (n && n->shape_pose) ? n->shape_pose : layer;
    void *path = GET(void *, ssrc, path);
    if (!path || ca.path_empty(path))
        return NULL;
    size_t elements = ca.path_elements(path);
    if (elements > 65536)
        return "shape-elements";
    void *stroke = GET(void *, ssrc, strokeColor);
    if (stroke) {
        float c[4] = {0};
        if (!read_color(stroke, c))
            return "shape-stroke-color";
        if (c[3] > 0 && GET(double, ssrc, lineWidth) > 0 && !in_keyboard_window(layer)) {
            int active_stroke = 1;
            if (sel.strokeStart && sel.strokeEnd) {
                double s0 = GET(double, ssrc, strokeStart);
                double s1 = GET(double, ssrc, strokeEnd);
                if (!__builtin_isfinite(s0) || !__builtin_isfinite(s1))
                    return "shape-active-stroke";
                if (s0 < 0.0) s0 = 0.0;
                if (s0 > 1.0) s0 = 1.0;
                if (s1 < 0.0) s1 = 0.0;
                if (s1 > 1.0) s1 = 1.0;
                if (s1 <= s0)
                    active_stroke = 0;
            }
            if (active_stroke)
                return "shape-active-stroke";
        }
    }
    void *fill = GET(void *, ssrc, fillColor);
    if (!fill)
        return NULL;
    ca_texture_key key = {.path = path, .path_elements = (uint32_t)elements, .multiply = {1, 1, 1, 1}};
    if (!read_color(fill, key.tint))
        return "shape-fill-color";
    for (unsigned c = 0; c < 4; ++c)
        key.tint[c] *= filter_mult[c];
    if (!key.tint[3])
        return NULL;
    const char *rule = str(GET(void *, ssrc, fillRule));
    if (equal(rule, "even-odd"))
        key.path_even_odd = 1;
    else if (!equal(rule, "non-zero"))
        return "shape-fill-rule";
    ca_rect box;
    int rect = ca.path_rect(path, &box);
    if (!rect)
        box = ca.path_bounds(path);
    if (!__builtin_isfinite(box.x) || !__builtin_isfinite(box.y) || !__builtin_isfinite(box.w) ||
        !__builtin_isfinite(box.h) || box.w < 0 || box.h < 0)
        return "shape-path-bounds";
    if (!box.w || !box.h)
        return NULL;
    /* Only the inherited output mask limits an overflowing symbol. Its
     * own nominal CALayer bounds may even be empty. */
    ca_rect visible = p->visible;
    if (box.x >= visible.x + visible.w || box.y >= visible.y + visible.h || box.x + box.w <= visible.x ||
        box.y + box.h <= visible.y)
        return NULL;
    if (rect) {
        p->shape_box = box;
        if (coverage_only) {
            if (validate_only) {
                p->texture = 1;
            } else {
                if (!vibrant_solid_tex) {
                    static const uint8_t white[4] = {255, 255, 255, 255};
                    if (!upload_texture(1, 1, white, &vibrant_solid_tex) || !vibrant_solid_tex)
                        return "helper-texture";
                }
                p->texture = vibrant_solid_tex;
            }
            p->uv = (ca_rect){0, 0, 1, 1};
            p->vibrant_alpha = key.tint[3];
            return NULL;
        }
        for (unsigned c = 0; c < 4; ++c)
            p->shape_rgba[c] = key.tint[c];
        return NULL;
    }
    if (coverage_only) {
        p->vibrant_alpha = key.tint[3];
        for (unsigned c = 0; c < 4; ++c)
            key.tint[c] = 1.0f;
    }
    key.path_scale = GET(double, layer, scale);
    if (!(key.path_scale > 0 && key.path_scale <= 8))
        return "shape-scale";
    ca_rect rbox = box;
    double left = rbox.x * key.path_scale, top = rbox.y * key.path_scale;
    double right = (rbox.x + rbox.w) * key.path_scale, bottom = (rbox.y + rbox.h) * key.path_scale;
    int fits = (left >= -16777216 && top >= -16777216 && right <= 16777216 && bottom <= 16777216);
    double width = 0, height = 0;
    if (fits) {
        left = pixel_floor(left);
        top = pixel_floor(top);
        width = -pixel_floor(-right) - left;
        height = -pixel_floor(-bottom) - top;
        if (width > IW_SCENE_MAX_DIM || height > IW_SCENE_MAX_DIM ||
            !backing_extent((size_t)width, (size_t)height))
            fits = 0;
    }
    if (!fits) {
        /* Large shapes (e.g. DuckDuckGo 940x940 pt circular splash/ripple) exceed
         * the 16 MiB backing cap unclipped. Clip rasterization to the visible
         * viewport in local path space so CGContextTranslateCTM covers only the
         * visible pixels accurately; downsample only if even the viewport exceeds
         * the texture cap. */
        double vx0 = visible.x, vy0 = visible.y;
        double vx1 = visible.x + visible.w, vy1 = visible.y + visible.h;
        double bx0 = box.x > vx0 ? box.x : vx0;
        double by0 = box.y > vy0 ? box.y : vy0;
        double bx1 = (box.x + box.w) < vx1 ? (box.x + box.w) : vx1;
        double by1 = (box.y + box.h) < vy1 ? (box.y + box.h) : vy1;
        if (!(__builtin_isfinite(bx0) && __builtin_isfinite(by0) && __builtin_isfinite(bx1) &&
              __builtin_isfinite(by1) && bx1 > bx0 && by1 > by0))
            return NULL;
        rbox = (ca_rect){bx0, by0, bx1 - bx0, by1 - by0};
        for (unsigned ds = 0; ds < 4 && !fits; ++ds) {
            if (ds)
                key.path_scale *= 0.5;
            left = rbox.x * key.path_scale;
            top = rbox.y * key.path_scale;
            right = (rbox.x + rbox.w) * key.path_scale;
            bottom = (rbox.y + rbox.h) * key.path_scale;
            if (!(left >= -16777216 && top >= -16777216 && right <= 16777216 && bottom <= 16777216))
                continue;
            left = pixel_floor(left);
            top = pixel_floor(top);
            width = -pixel_floor(-right) - left;
            height = -pixel_floor(-bottom) - top;
            if (width > 0 && height > 0 && width <= IW_SCENE_MAX_DIM && height <= IW_SCENE_MAX_DIM &&
                backing_extent((size_t)width, (size_t)height))
                fits = 1;
        }
        if (!fits)
            return "shape-extent";
    }
    key.path_box = (ca_rect){left / key.path_scale, top / key.path_scale, width / key.path_scale,
                             height / key.path_scale};
    p->shape_box = key.path_box;
    if (validate_only) {
        p->texture = 1;
        return NULL;
    }
    return texture(key, 0, (size_t)width, (size_t)height, &p->texture);
}

static int decode_matrix(void *value, ca_color_matrix *matrix) {
    if (!is_kind(value, ca.value_class) ||
        !equal(GET(const char *, value, objcType), "{CAColorMatrix=ffffffffffffffffffff}"))
        return 0;
    *matrix = GET(ca_color_matrix, value, matrixValue);
    for (unsigned i = 0; i < 20; ++i)
        if (!__builtin_isfinite(matrix->coeff[i]))
            return 0;
    return 1;
}

/* Concatenate M*S before the GPU's premultiplied clamp. 23G90
 * CAColorMatrixMakeSaturation uses .7873 for red's diagonal (material.frag).
 * M is row-major RGBA + bias; S leaves alpha and the affine bias unchanged. */
static void fold_saturation(ca_color_matrix *m, float s) {
    if (s == 1)
        return;
    const double luma[] = {.2126, .7152, .0722};
    const double slope[] = {.7873, .2848, .9278};
    for (unsigned row = 0; row < 4; ++row) {
        float *rgb = &m->coeff[row * 5];
        double sum = (double)rgb[0] + rgb[1] + rgb[2];
        for (unsigned c = 0; c < 3; ++c)
            rgb[c] = (sum - rgb[c]) * (1.0 - s) * luma[c] + rgb[c] * (luma[c] + s * slope[c]);
    }
}

static int is_detached_or_hosted(void *layer, void *cls) {
    if (cls == ca.window_layer || cls == ca.ca_window_layer)
        return 1;
    if ((ca.layer_host && is_kind(layer, ca.layer_host)) ||
        (ca.portal_layer && is_kind(layer, ca.portal_layer)) || is_kind(layer, ca.metal))
        return 1;
    void *parent = GET(void *, layer, parent);
    if (!parent)
        return 1;
    for (unsigned step = 0; parent; ++step) {
        if (step >= 64)
            return 1;
        if ((ca.layer_host && is_kind(parent, ca.layer_host)) ||
            (ca.portal_layer && is_kind(parent, ca.portal_layer)) || is_kind(parent, ca.metal))
            return 1;
        parent = GET(void *, parent, parent);
    }
    return 0;
}

static const char *register_vibrant(const ca_color_matrix *matrix, uint32_t *handle) {
    for (unsigned i = 0; i < 20; ++i)
        if (!__builtin_isfinite(matrix->coeff[i]))
            return "vibrant-input-matrix";
    if (validate_only) {
        *handle = 1;
        return NULL;
    }
    for (unsigned i = 0; i < matrix_count; ++i) {
        if (!memcmp(&matrix_cache[i].matrix, matrix, sizeof(*matrix))) {
            *handle = matrix_cache[i].handle;
            return NULL;
        }
    }
    if (matrix_count >= IW_SCENE_MAX_MATRICES)
        return "vibrant-matrix-limit";
    uint32_t id = 0;
    ca_submit_sync();
    if (!ca_layer_register_matrix(matrix->coeff, &id) || !id || id > IW_SCENE_MAX_MATRIX_HANDLE)
        return "helper-vibrant-matrix";
    matrix_cache[matrix_count].matrix = *matrix;
    matrix_cache[matrix_count].handle = id;
    ++matrix_count;
    *handle = id;
    return NULL;
}

static float canon_zero(float v) { return v == 0.0f ? 0.0f : v; }

static float quantize_32nd(float v) {
    float scaled = v * 32.0f;
    int q = scaled >= 0.0f ? (int)(scaled + 0.5f) : (int)(scaled - 0.5f);
    return canon_zero((float)q * (1.0f / 32.0f));
}

/* Shared opaque coverage for matrices applied across the backdrop rect. */
static const char *solid_coverage(uint32_t *texture) {
    if (validate_only) {
        *texture = 1;
        return NULL;
    }
    if (!vibrant_solid_tex) {
        static const uint8_t white[4] = {255, 255, 255, 255};
        if (!upload_texture(1, 1, white, &vibrant_solid_tex) || !vibrant_solid_tex)
            return "helper-texture";
    }
    *texture = vibrant_solid_tex;
    return NULL;
}

static uint32_t unit_texture(void) {
    uint32_t t = 0;
    return solid_coverage(&t) ? 0 : t;
}
/* GPU group opacity (full-coverage clip group) instead of a CPU subtree
 * raster; IOSWINE_CA_GROUP_OPACITY=0 restores the raster fallback. */
static int group_opacity_gpu = -1;
static int group_opacity_enabled(void) {
    if (group_opacity_gpu < 0)
        group_opacity_gpu = !equal(lsk_getenv("IOSWINE_CA_GROUP_OPACITY"), "0");
    return group_opacity_gpu;
}

static const char *register_material(const IWBackdropMaterial *mat, uint32_t *handle) {
    IWBackdropMaterial canon = {
        .flags = mat->flags,
        .luma_values = {0, 0, 0, 0},
        .luma_amount = 0.0f,
        .saturation = 1.0f,
        .brightness = 0.0f,
    };
    const uint32_t allowed = IW_MAT_LUMA_CURVE | IW_MAT_SATURATE | IW_MAT_BRIGHTNESS;
    if (!canon.flags || (canon.flags & ~allowed))
        return "backdrop-material-flags";
    if (canon.flags & IW_MAT_LUMA_CURVE) {
        for (unsigned i = 0; i < 4; ++i) {
            if (!(mat->luma_values[i] >= -4.0f && mat->luma_values[i] <= 4.0f))
                return "backdrop-luma-values";
            canon.luma_values[i] = canon_zero(mat->luma_values[i]);
        }
        if (!(mat->luma_amount >= 0.0f && mat->luma_amount <= 1.0f))
            return "backdrop-luma-amount";
        canon.luma_amount = canon_zero(mat->luma_amount);
    }
    if (canon.flags & IW_MAT_SATURATE) {
        if (!(mat->saturation >= 0.0f && mat->saturation <= 4.0f))
            return "blur-saturation";
        canon.saturation = canon_zero(mat->saturation);
    }
    if (canon.flags & IW_MAT_BRIGHTNESS) {
        if (!(mat->brightness >= -1.0f && mat->brightness <= 1.0f))
            return "backdrop-brightness";
        canon.brightness = canon_zero(mat->brightness);
    }
    if (validate_only) {
        *handle = 1;
        return NULL;
    }
    for (unsigned i = 0; i < material_count; ++i) {
        if (!memcmp(&material_cache[i].material, &canon, sizeof(canon))) {
            *handle = material_cache[i].handle;
            return NULL;
        }
    }
    if (material_count >= IW_SCENE_MAX_MATERIALS)
        return "backdrop-material-limit";
    uint32_t id = 0;
    ca_submit_sync();
    if (!ca_layer_register_material(&canon, &id) || !id || id > IW_SCENE_MAX_MATERIAL_HANDLE)
        return "helper-backdrop-material";
    material_cache[material_count].material = canon;
    material_cache[material_count].handle = id;
    ++material_count;
    *handle = id;
    return NULL;
}

/* 23G90 -[CALayer _renderBorderInContext:] (0x184004634..47bc) strokes
 * CGRectInset(bounds, w/2, w/2) with line width w, cornerRadius - w/2 and
 * the layer's continuous-corner flag through CA_CGContextAddRoundRect. It
 * ignores maskedCorners and cornerRadii, so only shapes on which that agrees
 * with the render server are accepted. The border is rasterized at the
 * output pixel phase like a continuous clip and drawn above the subtree. */
static const char *read_border(void *layer, const ca_node *n, ca_paint *p, const float filter_mult[4]) {
    if (!(n->border_width > 0) || !n->border_color)
        return NULL;
    float rgba[4];
    if (!read_color(n->border_color, rgba))
        return "border-color";
    for (unsigned c = 0; c < 4; ++c)
        rgba[c] *= filter_mult[c];
    if (!(rgba[3] > 0))
        return NULL;
    double w = n->border_width;
    if (!GET(unsigned, layer, edgeAA))
        return "border-antialiasing";
    if (GET(double, layer, borderOffset) != 0)
        return "border-offset";
    if (n->unsupported_stroke_corners)
        return "border-shape";
    double radius = n->stroke_corner_radius;
    ca_rect b = n->bounds;
    double rw = b.w - w, rh = b.h - w;
    if (!(rw > 0 && rh > 0))
        return "border-extent";
    radius -= w * 0.5;
    double max_radius = (rw < rh ? rw : rh) * 0.5;
    radius = radius < 0 ? 0 : radius > max_radius ? max_radius : radius;
    ca_rect d = p->target_box;
    if (n->allow_raster) {
        /* Live mode (Astra #6): rasterize static borders at stable local scale
         * with zero world-pixel phase so scrolling and 1.00->0.92 scaling reuse
         * the cached texture 100%, mapping ceil padding onto target_box cleanly. */
        if (!(d.w > 0 && d.h > 0 && b.w > 0 && b.h > 0))
            return "border-extent";
        double local_scale = stable_layer_scale(layer, p->backing_scale);
        double pw = pixel_ceil(b.w * local_scale), ph = pixel_ceil(b.h * local_scale);
        if ((!(pw > 0 && ph > 0 && pw <= IW_SCENE_MAX_DIM && ph <= IW_SCENE_MAX_DIM) ||
             !backing_extent((size_t)pw, (size_t)ph)) &&
            local_scale != p->backing_scale) {
            local_scale = p->backing_scale;
            pw = pixel_ceil(b.w * local_scale);
            ph = pixel_ceil(b.h * local_scale);
        }
        if (!(local_scale > 0 && local_scale <= 8) ||
            !(pw > 0 && ph > 0 && pw <= IW_SCENE_MAX_DIM && ph <= IW_SCENE_MAX_DIM) ||
            !backing_extent((size_t)pw, (size_t)ph))
            return "border-extent";
        double bw_box = pw * (d.w / (b.w * local_scale));
        double bh_box = ph * (d.h / (b.h * local_scale));
        if (!__builtin_isfinite(bw_box) || !__builtin_isfinite(bh_box) || !(bw_box > 0 && bh_box > 0))
            return "border-geometry";
        ca_texture_key key = {.path_box = {0, 0, b.w, b.h},
                              .path_scale = local_scale, .border_width = w, .border_radius = radius,
                              .border_continuous = n->stroke_continuous, .multiply = {1, 1, 1, 1}};
        for (unsigned c = 0; c < 4; ++c)
            key.tint[c] = rgba[c];
        p->border_box = (ca_rect){d.x, d.y, bw_box, bh_box};
        if (validate_only) {
            p->border_texture = 1;
            return NULL;
        }
        return texture(key, 0, (size_t)pw, (size_t)ph, &p->border_texture);
    }
    double scale = p->backing_scale;
    double ex = d.w - b.w * scale, ey = d.h - b.h * scale;
    double tol = 1e-6 * (1 + d.w + d.h);
    if (!(ex <= tol && ex >= -tol && ey <= tol && ey >= -tol))
        return "border-scale";
    double x = pixel_floor(d.x), y = pixel_floor(d.y);
    double pw = -pixel_floor(-(d.x + d.w)) - x, ph = -pixel_floor(-(d.y + d.h)) - y;
    if (!(pw > 0 && ph > 0 && pw <= IW_SCENE_MAX_DIM && ph <= IW_SCENE_MAX_DIM) ||
        !backing_extent((size_t)pw, (size_t)ph))
        return "border-extent";
    ca_texture_key key = {.path_box = {(d.x - x) / scale, (d.y - y) / scale, b.w, b.h},
                          .path_scale = scale, .border_width = w, .border_radius = radius,
                          .border_continuous = n->stroke_continuous, .multiply = {1, 1, 1, 1}};
    for (unsigned c = 0; c < 4; ++c)
        key.tint[c] = rgba[c];
    p->border_box = (ca_rect){x, y, pw, ph};
    if (validate_only) {
        p->border_texture = 1;
        return NULL;
    }
    return texture(key, 0, (size_t)pw, (size_t)ph, &p->border_texture);
}

/* Bounded single-pass alpha silhouette plan shared by layer-alpha shadows and
 * CALayer.mask rasterization. Captures all geometry, refs, and paths once so
 * drawing never re-queries ObjC or risks state drift between digest and draw. */
enum {
    ALPHA_OP_PUSH_XFORM = 1,
    ALPHA_OP_PUSH_CLIP = 2,
    ALPHA_OP_POP = 3,
    ALPHA_OP_FILL = 4,
    ALPHA_OP_BORDER = 5,
    ALPHA_OP_SHAPE = 6,
    ALPHA_OP_IMAGE = 7,
    ALPHA_MAX_OPS = ALPHA_MAX_NODES * 7,
};
typedef struct {
    unsigned kind;
    ca_rect r, uv;
    double tx, ty, sx, sy, bx, by;
    double radius, line_width, alpha;
    unsigned corner_mask;
    int continuous, even_odd, is_mask;
    void *ptr; /* CGPathRef for SHAPE, CGImageRef for IMAGE */
    double stroke_alpha;
} ca_alpha_op;

typedef struct {
    ca_digest digest;
    ca_rect bbox;
    int has_bbox;
    unsigned nodes, op_count;
    uint32_t ref_count, path_count, owned_count;
    void *refs[ALPHA_MAX_REFS];
    void *paths[ALPHA_MAX_PATHS];
    void *owned_refs[ALPHA_MAX_REFS];
    ca_alpha_op ops[ALPHA_MAX_OPS];
} ca_alpha_plan;
static ca_alpha_plan alpha_plan;
/* Set by read_shadow's fallback: an opaque root's silhouette is its own
 * (rounded) bounds; its unclipped subtree is not walked. */
static int alpha_root_bounds_only;

static void alpha_plan_release_owned(ca_alpha_plan *plan) {
    for (uint32_t i = 0; i < plan->ref_count; ++i)
        if (plan->refs[i])
            ca.release(plan->refs[i]);
    plan->ref_count = 0;
    for (uint32_t i = 0; i < plan->path_count; ++i)
        if (plan->paths[i])
            ca.release(plan->paths[i]);
    plan->path_count = 0;
    for (uint32_t i = 0; i < plan->owned_count; ++i)
        if (plan->owned_refs[i])
            ca.release(plan->owned_refs[i]);
    plan->owned_count = 0;
}

static int alpha_plan_push_op(ca_alpha_plan *plan, ca_alpha_op op) {
    if (plan->op_count >= ALPHA_MAX_OPS)
        return 0;
    plan->ops[plan->op_count++] = op;
    return 1;
}

static int alpha_plan_add_ref(ca_alpha_plan *plan, void *ref, uint32_t *out_idx) {
    for (uint32_t i = 0; i < plan->ref_count; ++i) {
        if (plan->refs[i] == ref) {
            *out_idx = i;
            return 1;
        }
    }
    if (plan->ref_count >= ALPHA_MAX_REFS)
        return 0;
    *out_idx = plan->ref_count;
    plan->refs[plan->ref_count++] = ca.retain(ref);
    return 1;
}

static int alpha_plan_add_path(ca_alpha_plan *plan, void *path, uint32_t *out_idx) {
    for (uint32_t i = 0; i < plan->path_count; ++i) {
        if (plan->paths[i] == path || (cache.paths_equal && cache.paths_equal(plan->paths[i], path))) {
            *out_idx = i;
            return 1;
        }
    }
    if (plan->path_count >= ALPHA_MAX_PATHS || !ca.copy_path)
        return 0;
    void *snap = ca.copy_path(path);
    if (!snap)
        return 0;
    *out_idx = plan->path_count;
    plan->paths[plan->path_count++] = snap;
    return 1;
}

static int alpha_rect_intersect(ca_rect a, ca_rect b, ca_rect *out) {
    double x0 = a.x > b.x ? a.x : b.x;
    double y0 = a.y > b.y ? a.y : b.y;
    double x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    double y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    if (!(x1 > x0 && y1 > y0))
        return 0;
    *out = (ca_rect){x0, y0, x1 - x0, y1 - y0};
    return 1;
}

static void alpha_plan_add_bbox(ca_alpha_plan *plan, ca_rect r, int has_clip, ca_rect clip) {
    if (!(r.w > 0 && r.h > 0))
        return;
    if (has_clip && !alpha_rect_intersect(r, clip, &r))
        return;
    if (!plan->has_bbox) {
        plan->bbox = r;
        plan->has_bbox = 1;
        return;
    }
    double x0 = plan->bbox.x < r.x ? plan->bbox.x : r.x;
    double y0 = plan->bbox.y < r.y ? plan->bbox.y : r.y;
    double x1 = (plan->bbox.x + plan->bbox.w) > (r.x + r.w) ? (plan->bbox.x + plan->bbox.w) : (r.x + r.w);
    double y1 = (plan->bbox.y + plan->bbox.h) > (r.y + r.h) ? (plan->bbox.y + plan->bbox.h) : (r.y + r.h);
    plan->bbox = (ca_rect){x0, y0, x1 - x0, y1 - y0};
}

static ca_rect extend_alpha_rect(ca_rect m, double r, unsigned cmask) {
    double ext = r + 1.0;
    if (!(cmask & 5u)) {
        m.x -= ext;
        m.w += ext;
    }
    if (!(cmask & 10u))
        m.w += ext;
    if (!(cmask & 3u)) {
        m.y -= ext;
        m.h += ext;
    }
    if (!(cmask & 12u))
        m.h += ext;
    return m;
}

static int read_alpha_corners(void *layer, ca_rect bounds, double *out_radius, unsigned *out_cmask,
                              int *out_continuous) {
    *out_radius = 0.0;
    *out_cmask = 0;
    *out_continuous = 0;
    if (GET(void *, layer, cornerContents))
        return 0;
    int uses_radii = !!GET(unsigned char, layer, usesCornerRadii);
    double common = 0.0;
    unsigned cmask = 0;
    int continuous = 0;
    if (uses_radii) {
        ca_corner_radii r = GET(ca_corner_radii, layer, cornerRadii);
        const double pairs[4][2] = {{r.tl_w, r.tl_h}, {r.tr_w, r.tr_h}, {r.bl_w, r.bl_h}, {r.br_w, r.br_h}};
        for (unsigned i = 0; i < 4; ++i) {
            double w = pairs[i][0], h = pairs[i][1];
            if (!__builtin_isfinite(w) || !__builtin_isfinite(h) || w < 0 || h < 0)
                return 0;
            if (w == 0 || h == 0)
                continue;
            if (w != h)
                return 0;
            cmask |= 1u << i;
            if (common == 0.0)
                common = w;
            else if (w != common)
                return 0;
        }
        if (cmask) {
            if (!representable_corner_mask(cmask))
                return 0;
            const char *curve = str(GET(void *, layer, cornerCurve));
            if (!equal(curve, "circular") && !equal(curve, "continuous"))
                return 0;
            /* 23G90 renders _usesCornerRadii with circular arcs. */
            continuous = 0;
        }
    } else {
        double raw = GET(double, layer, radius);
        uint64_t raw_bits;
        memcpy(&raw_bits, &raw, sizeof(raw_bits));
        if (raw_bits == 0x7ffc000000000000ULL) {
            if (!__builtin_isfinite(bounds.w) || !__builtin_isfinite(bounds.h) || bounds.w < 0 || bounds.h < 0)
                return 0;
            raw = (bounds.w < bounds.h ? bounds.w : bounds.h) * 0.5;
        }
        if (!__builtin_isfinite(raw) || raw < 0)
            return 0;
        if (raw > 0) {
            size_t raw_mask = GET(size_t, layer, corners);
            if (!raw_mask)
                return 1;
            if (raw_mask > 15u || !representable_corner_mask((unsigned)raw_mask))
                return 0;
            cmask = (unsigned)raw_mask;
            const char *curve = str(GET(void *, layer, cornerCurve));
            if (equal(curve, "circular"))
                continuous = 0;
            else if (equal(curve, "continuous"))
                continuous = 1;
            else
                return 0;
            common = raw;
        }
    }
    if (!cmask)
        return 1;
    double max_rx = ((cmask & 5u) && (cmask & 10u)) ? bounds.w * 0.5 : bounds.w;
    double max_ry = ((cmask & 3u) && (cmask & 12u)) ? bounds.h * 0.5 : bounds.h;
    double max_r = max_rx < max_ry ? max_rx : max_ry;
    if (max_r < 0)
        max_r = 0;
    if (common > max_r)
        common = max_r;
    *out_radius = common;
    *out_cmask = cmask;
    *out_continuous = continuous;
    return 1;
}

static int alpha_inspect_node(ca_alpha_plan *plan, void *layer, const ca_node *root_node, int is_child,
                              double tx, double ty, double sx, double sy, int has_clip, ca_rect clip,
                              double eff_opacity, unsigned depth);

/* The root of a cutout silhouette carries its own destOut/destIn operator. */
static int alpha_root_any_composite;
/* Source line of the last alpha_inspect refusal, for the mask/shadow fallback log. */
static int alpha_why_line;
static void *alpha_why_layer;
#define ALPHA_NO() do { alpha_why_line = __LINE__; alpha_why_layer = layer; return 0; } while (0)
static int alpha_inspect_node_owned(ca_alpha_plan *plan, void *layer, const ca_node *root_node, int is_child,
                                    double tx, double ty, double sx, double sy, int has_clip, ca_rect clip,
                                    double eff_opacity, unsigned depth, void **out_owned_subs) {
    if (!layer || depth >= ALPHA_MAX_DEPTH || ++plan->nodes > ALPHA_MAX_NODES)
        ALPHA_NO();
    if (is_child && GET(unsigned char, layer, hidden))
        return 1;
    if (is_child) {
        void *keys = GET(void *, layer, animations);
        if (keys && GET(size_t, keys, count))
            ALPHA_NO();
    }
    double node_opacity = is_child ? (double)GET(float, layer, opacity) : 1.0;
    if (!__builtin_isfinite(node_opacity) || node_opacity < 0.0 || node_opacity > 1.0)
        ALPHA_NO();
    if (node_opacity == 0.0)
        return 1;
    eff_opacity *= node_opacity;
    if (GET(unsigned char, layer, flipped))
        ALPHA_NO();
    if (is_child && GET(void *, layer, mask))
        ALPHA_NO();
    if (!(depth == 0 && alpha_root_any_composite) && !source_over(GET(void *, layer, composite), layer))
        ALPHA_NO();
    if (has_enabled_filters(GET(void *, layer, bgFilters)))
        ALPHA_NO();
    float fmult_a = 1.0f;
    void *filters = GET(void *, layer, filters);
    size_t nf = filters ? GET(size_t, filters, count) : 0;
    if (nf > 64)
        ALPHA_NO();
    size_t enabled_nf = 0;
    for (size_t i = 0; i < nf; ++i) {
        void *f = child_at(filters, i);
        if (!is_kind(f, ca.filter_class))
            ALPHA_NO();
        if (GET(unsigned char, f, enabled))
            ++enabled_nf;
    }
    for (size_t i = 0; i < nf; ++i) {
        void *f = child_at(filters, i);
        if (!GET(unsigned char, f, enabled))
            continue;
        if (enabled_nf == 1 && equal(filter_type(f), "multiplyColor") && ca.color_key) {
            void *col = ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.color_key);
            float mc[4] = {0};
            if (!col || (ca.cg_color_tid && ca.type_id(col) != ca.cg_color_tid) || !read_color(col, mc))
                ALPHA_NO();
            fmult_a = mc[3];
        } else {
            ALPHA_NO();
        }
    }
    eff_opacity *= (double)fmult_a;
    if (eff_opacity <= 0.0)
        return 1;

    ca_rect bounds = (!is_child && root_node) ? root_node->bounds : GET(ca_rect, layer, bounds);
    ca_rect frame = is_child ? GET(ca_rect, layer, frame) : (ca_rect){0, 0, bounds.w, bounds.h};
    if (!__builtin_isfinite(bounds.x) || !__builtin_isfinite(bounds.y) || !__builtin_isfinite(bounds.w) ||
        !__builtin_isfinite(bounds.h) || bounds.w < 0 || bounds.h < 0 ||
        !__builtin_isfinite(frame.x) || !__builtin_isfinite(frame.y) || !__builtin_isfinite(frame.w) ||
        !__builtin_isfinite(frame.h) || frame.w < 0 || frame.h < 0)
        ALPHA_NO();
    double local_sx = 1.0, local_sy = 1.0;
    if (is_child) {
        ca_transform t = GET(ca_transform, layer, transform);
        if (!diag_transform(t, 0))
            ALPHA_NO();
        local_sx = t.cell[0];
        local_sy = t.cell[5];
    }
    double node_sx = sx * local_sx, node_sy = sy * local_sy;
    double node_tx = is_child ? (tx + frame.x * sx - bounds.x * node_sx) : tx;
    double node_ty = is_child ? (ty + frame.y * sy - bounds.y * node_sy) : ty;

    void *cls = GET(void *, layer, cls);
    uint32_t aflags = lookup_class_flags(cls);
    int is_shape = (aflags & CA_CLS_COMPUTED) ? !!(aflags & CA_CLS_NATIVE_SHAPE)
                                              : is_supported_shape_layer(layer, cls);
    if (!is_shape &&
        ((aflags & CA_CLS_COMPUTED)
             ? !!(aflags & (CA_CLS_BACKDROP | CA_CLS_SPECIAL | CA_CLS_ANY_SHAPE | CA_CLS_PORTAL))
             : (is_kind(layer, ca.backdrop) || is_kind(layer, ca.tiles) || is_kind(layer, ca.transform_layer) ||
                is_kind(layer, ca.metal) || is_kind(layer, ca.shape_layer) ||
                (cls != ca.window_layer && cls != ca.ca_window_layer && GET(unsigned char, cls, special)))))
        ALPHA_NO();

    int clips = !!GET(unsigned char, layer, clips);
    double radius = 0.0;
    unsigned cmask = 0;
    int continuous = 0;
    if (!read_alpha_corners(layer, bounds, &radius, &cmask, &continuous))
        ALPHA_NO();
    if (radius > 0 && node_sx != node_sy)
        ALPHA_NO();

    /* Record node transform in digest & op stream. */
    digest_u64(&plan->digest, 0xA1u);
    digest_f64(&plan->digest, eff_opacity);
    digest_rect(&plan->digest, bounds);
    if (is_child) {
        digest_rect(&plan->digest, frame);
        digest_f64(&plan->digest, local_sx);
        digest_f64(&plan->digest, local_sy);
    }
    digest_u64(&plan->digest, (uint64_t)clips);
    digest_f64(&plan->digest, radius);
    digest_u64(&plan->digest, (uint64_t)cmask);
    digest_u64(&plan->digest, (uint64_t)continuous);

    if (is_child) {
        if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_PUSH_XFORM,
                                                    .tx = frame.x, .ty = frame.y,
                                                    .sx = local_sx, .sy = local_sy,
                                                    .bx = bounds.x, .by = bounds.y}))
            ALPHA_NO();
    }

    ca_rect node_root_rect = {node_tx + bounds.x * node_sx, node_ty + bounds.y * node_sy,
                              bounds.w * node_sx, bounds.h * node_sy};
    /* Background fill. */
    int opaque_fill = 0;
    void *bg = (!is_child && root_node && root_node->has_bg) ? root_node->bg : GET(void *, layer, bg);
    if (bg) {
        float bgc[4] = {0};
        if (!read_color(bg, bgc))
            ALPHA_NO();
        if (bgc[3] > 0.0f && bounds.w > 0 && bounds.h > 0) {
            double a = (double)bgc[3] * eff_opacity;
            if (a >= 1.0)
                opaque_fill = 1;
            digest_u64(&plan->digest, 0xB2u);
            digest_f64(&plan->digest, a);
            alpha_plan_add_bbox(plan, node_root_rect, has_clip, clip);
            if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_FILL, .r = bounds,
                                                        .radius = radius, .corner_mask = cmask,
                                                        .continuous = continuous, .alpha = a}))
                ALPHA_NO();
        }
    }

    int saturated_clip = has_clip && opaque_fill && radius == 0.0 &&
                         node_root_rect.x <= clip.x && node_root_rect.y <= clip.y &&
                         node_root_rect.x + node_root_rect.w >= clip.x + clip.w &&
                         node_root_rect.y + node_root_rect.h >= clip.y + clip.h;
    int child_has_clip = has_clip;
    ca_rect child_clip = clip;
    int skip_clipped = (clips && opaque_fill) || saturated_clip || (!is_child && opaque_fill && alpha_root_bounds_only);
    int pushed_clip = 0;
    if (clips && !skip_clipped) {
        if (!has_clip) {
            child_has_clip = 1;
            child_clip = node_root_rect;
        } else if (!alpha_rect_intersect(clip, node_root_rect, &child_clip)) {
            skip_clipped = 1;
        }
        if (!skip_clipped) {
            if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_PUSH_CLIP, .r = bounds,
                                                        .radius = radius, .corner_mask = cmask,
                                                        .continuous = continuous}))
                ALPHA_NO();
            pushed_clip = 1;
        }
    }

    if (!skip_clipped) {
        /* Copy sublayers lazily only if displayIfNeeded will run and may mutate layer.sublayers. */
        void *subs = GET(void *, layer, subs);
        size_t nsubs = subs ? GET(size_t, subs, count) : 0;
        if (nsubs && sel.copy && !is_shape && GET(unsigned char, layer, needsDisplay)) {
            subs = GET(void *, subs, copy);
            if (!subs)
                ALPHA_NO();
            *out_owned_subs = subs;
            nsubs = GET(size_t, subs, count);
        }
        double sub_sx = 1.0, sub_sy = 1.0, sub_tx = 0.0, sub_ty = 0.0;
        double sub_ox = 0.0, sub_oy = 0.0;
        int has_sub_xform = 0;
        if (nsubs) {
            ca_transform sub = GET(ca_transform, layer, subTransform);
            if (!diag_transform(sub, 1)) {
                int needs_flat = 0;
                if (!planar_2d_subtransform(sub, &sub_sx, &sub_sy, &sub_tx, &sub_ty, &needs_flat) ||
                    (needs_flat && !flat_2d_children(subs, nsubs)))
                    ALPHA_NO();
                if (sub_sx != 1.0 || sub_sy != 1.0 || sub_tx != 0.0 || sub_ty != 0.0) {
                    ca_point ap = {0.5, 0.5};
                    if (sel.anchorPoint) {
                        ap = GET(ca_point, layer, anchorPoint);
                        if (!__builtin_isfinite(ap.x) || !__builtin_isfinite(ap.y))
                            ALPHA_NO();
                    }
                    double px = bounds.x + bounds.w * ap.x, py = bounds.y + bounds.h * ap.y;
                    sub_ox = sub_tx + (1.0 - sub_sx) * px;
                    sub_oy = sub_ty + (1.0 - sub_sy) * py;
                    if (!__builtin_isfinite(sub_ox) || !__builtin_isfinite(sub_oy))
                        ALPHA_NO();
                    has_sub_xform = 1;
                }
            }
        }
        if (is_shape) {
            if (GET(void *, layer, contents))
                ALPHA_NO();
            void *path = GET(void *, layer, path);
            if (path && !ca.path_empty(path)) {
                size_t elems = ca.path_elements(path);
                if (elems > 65536)
                    ALPHA_NO();
                double fill_a = 0.0, stroke_a = 0.0, lw = 0.0;
                int even_odd = 0;
                void *fill = GET(void *, layer, fillColor);
                if (fill) {
                    float fc[4] = {0};
                    if (!read_color(fill, fc))
                        ALPHA_NO();
                    fill_a = (double)fc[3] * eff_opacity;
                    const char *rule = str(GET(void *, layer, fillRule));
                    if (equal(rule, "even-odd"))
                        even_odd = 1;
                    else if (!equal(rule, "non-zero"))
                        ALPHA_NO();
                }
                void *stroke = GET(void *, layer, strokeColor);
                if (stroke) {
                    float sc[4] = {0};
                    if (!read_color(stroke, sc))
                        ALPHA_NO();
                    lw = GET(double, layer, lineWidth);
                    if (!__builtin_isfinite(lw) || lw < 0)
                        ALPHA_NO();
                    if (sc[3] > 0.0f && lw > 0.0)
                        stroke_a = (double)sc[3] * eff_opacity;
                }
                if (fill_a > 0.0 || stroke_a > 0.0) {
                    ca_rect pb = ca.path_bounds(path);
                    if (!__builtin_isfinite(pb.x) || !__builtin_isfinite(pb.y) ||
                        !__builtin_isfinite(pb.w) || !__builtin_isfinite(pb.h) || pb.w < 0 || pb.h < 0)
                        ALPHA_NO();
                    double pad = stroke_a > 0.0 ? lw * 0.5 : 0.0;
                    ca_rect pr = {node_tx + (pb.x - pad) * node_sx, node_ty + (pb.y - pad) * node_sy,
                                  (pb.w + 2.0 * pad) * node_sx, (pb.h + 2.0 * pad) * node_sy};
                    uint32_t pidx = 0;
                    if (!alpha_plan_add_path(plan, path, &pidx))
                        ALPHA_NO();
                    digest_u64(&plan->digest, 0xC3u);
                    digest_u64(&plan->digest, pidx);
                    digest_u64(&plan->digest, (uint64_t)elems);
                    digest_u64(&plan->digest, (uint64_t)even_odd);
                    digest_f64(&plan->digest, fill_a);
                    digest_f64(&plan->digest, stroke_a);
                    digest_f64(&plan->digest, lw);
                    alpha_plan_add_bbox(plan, pr, child_has_clip, child_clip);
                    if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_SHAPE, .ptr = plan->paths[pidx],
                                                                .alpha = fill_a, .stroke_alpha = stroke_a,
                                                                .line_width = lw, .even_odd = even_odd}))
                        ALPHA_NO();
                }
            }
        } else {
            void *csrc = (!is_child && root_node && root_node->content_pose) ? root_node->content_pose : layer;
            if (csrc == layer && GET(unsigned char, layer, needsDisplay))
                GET(void, layer, display);
            void *contents = GET(void *, csrc, contents);
            if (contents) {
                void *img = NULL, *own_img = NULL, *tint = NULL, *own_tint = NULL;
                size_t tid = ca.type_id(contents);
                if (tid && tid == cg_tid()) {
                    img = contents;
                } else if (tid && tid == back_tid()) {
                    img = own_img = ca.back_image(contents);
                    tint = own_tint = ca.back_tint(contents);
                } else if (is_kind(contents, ca.tinted)) {
                    img = GET(void *, contents, image);
                    tint = GET(void *, contents, tint);
                } else {
                    find_proxy_image();
                    if (ca.proxy_image && GET(void *, contents, cls) == ca.proxy_image)
                        img = own_img = ca.load_weak((void **)((char *)contents + ca.proxy_image_offset));
                    else
                        ALPHA_NO();
                }
                float tint_a = 1.0f;
                int has_tint = tint != NULL;
                if (tint) {
                    float tc[4] = {0};
                    int ok = read_color(tint, tc);
                    if (own_tint)
                        ca.release(own_tint);
                    if (!ok) {
                        if (own_img) ca.release(own_img);
                        ALPHA_NO();
                    }
                    tint_a = tc[3];
                } else if (own_tint) {
                    ca.release(own_tint);
                }
                if (own_img) {
                    if (plan->owned_count >= ALPHA_MAX_REFS) {
                        ca.release(own_img);
                        ALPHA_NO();
                    }
                    plan->owned_refs[plan->owned_count++] = own_img;
                }
                if (!img || ca.type_id(img) != cg_tid())
                    ALPHA_NO();
                size_t iw = ca.iw(img), ih = ca.ih(img);
                if (!backing_extent(iw, ih))
                    ALPHA_NO();
                int is_mask = !!ca.is_mask(img);
                float mc[4] = {1, 1, 1, 1};
                void *mult = GET(void *, csrc, mult);
                if (!read_color(mult, mc))
                    ALPHA_NO();
                double img_a = eff_opacity * (double)mc[3] * (has_tint ? (double)tint_a : 1.0);
                if (is_mask && !has_tint && !mult && !equal(ca.class_name(layer), cg_drawing_layer))
                    ALPHA_NO();
                ca_paint tmp_p = {.uv = {0, 0, 1, 1}, .image_box = {0, 0, 1, 1}};
                int saw_nine = 0, has_ct = 0;
                if (gravity(csrc, bounds, (double)iw, (double)ih, &tmp_p, &saw_nine, 1, NULL, &has_ct) ||
                    saw_nine || has_ct)
                    ALPHA_NO();
                if (img_a > 0.0 && bounds.w > 0 && bounds.h > 0) {
                    ca_rect idst = {bounds.x + bounds.w * tmp_p.image_box.x,
                                    bounds.y + bounds.h * tmp_p.image_box.y,
                                    bounds.w * tmp_p.image_box.w,
                                    bounds.h * tmp_p.image_box.h};
                    ca_rect iroot = {node_tx + idst.x * node_sx, node_ty + idst.y * node_sy,
                                     idst.w * node_sx, idst.h * node_sy};
                    ca_rect iclip;
                    if (alpha_rect_intersect(iroot, node_root_rect, &iclip)) {
                        uint32_t ridx = 0;
                        if (!alpha_plan_add_ref(plan, img, &ridx))
                            ALPHA_NO();
                        digest_u64(&plan->digest, 0xD4u);
                        digest_u64(&plan->digest, ridx);
                        digest_u64(&plan->digest, (uint64_t)iw);
                        digest_u64(&plan->digest, (uint64_t)ih);
                        digest_u64(&plan->digest, (uint64_t)is_mask);
                        digest_f64(&plan->digest, img_a);
                        digest_rect(&plan->digest, tmp_p.uv);
                        digest_rect(&plan->digest, idst);
                        alpha_plan_add_bbox(plan, iclip, child_has_clip, child_clip);
                        if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_IMAGE, .ptr = img,
                                                                    .r = idst, .uv = tmp_p.uv,
                                                                    .alpha = img_a, .is_mask = is_mask}))
                            ALPHA_NO();
                    }
                }
            }
        }
        /* Recurse on sublayers. */
        if (nsubs > ALPHA_MAX_NODES)
            ALPHA_NO();
        double child_tx = node_tx, child_ty = node_ty, child_sx = node_sx, child_sy = node_sy;
        if (has_sub_xform) {
            digest_u64(&plan->digest, 0x5B7Fu);
            digest_f64(&plan->digest, sub_sx);
            digest_f64(&plan->digest, sub_sy);
            digest_f64(&plan->digest, sub_ox);
            digest_f64(&plan->digest, sub_oy);
            if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_PUSH_XFORM,
                                                        .tx = sub_ox, .ty = sub_oy,
                                                        .sx = sub_sx, .sy = sub_sy,
                                                        .bx = 0.0, .by = 0.0}))
                ALPHA_NO();
            child_tx += sub_ox * node_sx;
            child_ty += sub_oy * node_sy;
            child_sx *= sub_sx;
            child_sy *= sub_sy;
        }
        for (size_t i = 0; i < nsubs; ++i) {
            void *ch = child_at(subs, i);
            int res = alpha_inspect_node(plan, ch, NULL, 1, child_tx, child_ty, child_sx, child_sy,
                                         child_has_clip, child_clip, eff_opacity, depth + 1);
            if (!res)
                ALPHA_NO();
            if (res == 2)
                break;
        }
        if (has_sub_xform) {
            if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_POP}))
                ALPHA_NO();
        }
    }

    if (pushed_clip) {
        if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_POP}))
            ALPHA_NO();
    }

    /* CALayer border is stroked above contents & sublayers, outside own masksToBounds. */
    double bw = GET(double, layer, border);
    if (bw > 0) {
        if (!__builtin_isfinite(bw))
            ALPHA_NO();
        if (radius > 0 && cmask != 15u)
            ALPHA_NO();
        void *bc = GET(void *, layer, borderColor);
        if (bc) {
            float brgba[4] = {0};
            if (!read_color(bc, brgba))
                ALPHA_NO();
            if (brgba[3] > 0.0f && bounds.w > bw && bounds.h > bw) {
                double ba = (double)brgba[3] * eff_opacity;
                double br = radius > bw * 0.5 ? radius - bw * 0.5 : 0.0;
                digest_u64(&plan->digest, 0xE5u);
                digest_f64(&plan->digest, bw);
                digest_f64(&plan->digest, ba);
                digest_f64(&plan->digest, br);
                alpha_plan_add_bbox(plan, node_root_rect, has_clip, clip);
                if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_BORDER, .r = bounds,
                                                            .line_width = bw, .radius = br,
                                                            .continuous = continuous, .alpha = ba}))
                    ALPHA_NO();
            }
        }
    }

    if (is_child) {
        if (!alpha_plan_push_op(plan, (ca_alpha_op){.kind = ALPHA_OP_POP}))
            ALPHA_NO();
    }
    return saturated_clip ? 2 : 1;
}

#undef ALPHA_NO

static int alpha_inspect_node(ca_alpha_plan *plan, void *layer, const ca_node *root_node, int is_child,
                              double tx, double ty, double sx, double sy, int has_clip, ca_rect clip,
                              double eff_opacity, unsigned depth) {
    void *owned_subs = NULL;
    int ok = alpha_inspect_node_owned(plan, layer, root_node, is_child, tx, ty, sx, sy, has_clip, clip,
                                      eff_opacity, depth, &owned_subs);
    if (owned_subs && ca.release)
        ca.release(owned_subs);
    return ok;
}

static int alpha_draw_plan(const ca_alpha_plan *plan, uint8_t *alpha_buf, uint32_t w, uint32_t h,
                           double scale, double ox_local, double oy_local,
                           int clip_cont, ca_rect clip_bounds, double clip_radius) {
    void *ctx = ca.bitmap(alpha_buf, w, h, 8, w, NULL, 7); /* kCGImageAlphaOnly */
    if (!ctx)
        return 0;
    ca.clear(ctx, (ca_rect){0, 0, w, h});
    ca.translate(ctx, 0, (double)h);
    ca.scale_ctm(ctx, scale, -scale);
    ca.translate(ctx, ox_local, oy_local);
    if (clip_cont && clip_radius > 0 && clip_bounds.w > 0 && clip_bounds.h > 0) {
        void *cpath = ca.continuous_path(clip_bounds, clip_radius, clip_radius, NULL);
        if (!cpath) {
            ca.ctx_release(ctx);
            return 0;
        }
        ca.add_path(ctx, cpath);
        ca.clip(ctx);
        ca.release(cpath);
    }
    int ok = 1;
    for (unsigned i = 0; ok && i < plan->op_count; ++i) {
        const ca_alpha_op *op = &plan->ops[i];
        switch (op->kind) {
        case ALPHA_OP_PUSH_XFORM:
            ca.save_gstate(ctx);
            ca.translate(ctx, op->tx, op->ty);
            ca.scale_ctm(ctx, op->sx, op->sy);
            ca.translate(ctx, -op->bx, -op->by);
            break;
        case ALPHA_OP_PUSH_CLIP:
            ca.save_gstate(ctx);
            if (op->radius > 0) {
                unsigned cmask = op->corner_mask ? op->corner_mask : 15u;
                ca_rect pr = op->r;
                if (cmask != 15u) {
                    ca.clip_rect(ctx, op->r);
                    pr = extend_alpha_rect(op->r, op->radius, cmask);
                }
                void *cp = op->continuous
                               ? ca.continuous_path(pr, op->radius, op->radius, NULL)
                               : ca.rounded_path(pr, op->radius, op->radius, NULL);
                if (!cp) {
                    ok = 0;
                    break;
                }
                ca.add_path(ctx, cp);
                ca.clip(ctx);
                ca.release(cp);
            } else {
                ca.clip_rect(ctx, op->r);
            }
            break;
        case ALPHA_OP_POP:
            ca.restore_gstate(ctx);
            break;
        case ALPHA_OP_FILL:
            ca.fill_color(ctx, 0, 0, 0, op->alpha);
            if (op->radius > 0) {
                unsigned cmask = op->corner_mask ? op->corner_mask : 15u;
                ca_rect pr = op->r;
                if (cmask != 15u) {
                    ca.save_gstate(ctx);
                    ca.clip_rect(ctx, op->r);
                    pr = extend_alpha_rect(op->r, op->radius, cmask);
                }
                void *fp = op->continuous
                               ? ca.continuous_path(pr, op->radius, op->radius, NULL)
                               : ca.rounded_path(pr, op->radius, op->radius, NULL);
                if (!fp) {
                    if (cmask != 15u)
                        ca.restore_gstate(ctx);
                    ok = 0;
                    break;
                }
                ca.add_path(ctx, fp);
                ca.draw_path(ctx, 0);
                ca.release(fp);
                if (cmask != 15u)
                    ca.restore_gstate(ctx);
            } else {
                ca.fill(ctx, op->r);
            }
            break;
        case ALPHA_OP_BORDER: {
            double half = op->line_width * 0.5;
            ca_rect br = {op->r.x + half, op->r.y + half, op->r.w - op->line_width, op->r.h - op->line_width};
            void *bp = op->radius > 0 && op->continuous
                           ? ca.continuous_path(br, op->radius, op->radius, NULL)
                           : ca.rounded_path(br, op->radius, op->radius, NULL);
            if (!bp) {
                ok = 0;
                break;
            }
            ca.stroke_color(ctx, 0, 0, 0, op->alpha);
            ca.line_width(ctx, op->line_width);
            ca.add_path(ctx, bp);
            ca.draw_path(ctx, 2);
            ca.release(bp);
            break;
        }
        case ALPHA_OP_SHAPE:
            if (op->alpha > 0.0) {
                ca.fill_color(ctx, 0, 0, 0, op->alpha);
                ca.add_path(ctx, op->ptr);
                ca.draw_path(ctx, op->even_odd ? 1 : 0);
            }
            if (op->stroke_alpha > 0.0 && op->line_width > 0.0) {
                ca.stroke_color(ctx, 0, 0, 0, op->stroke_alpha);
                ca.line_width(ctx, op->line_width);
                ca.add_path(ctx, op->ptr);
                ca.draw_path(ctx, 2);
            }
            break;
        case ALPHA_OP_IMAGE: {
            ca.save_gstate(ctx);
            ca.clip_rect(ctx, op->r);
            ca.translate(ctx, op->r.x, op->r.y + op->r.h);
            ca.scale_ctm(ctx, 1.0, -1.0);
            double fw = op->r.w / op->uv.w, fx = -op->uv.x * fw;
            double fh = op->r.h / op->uv.h, fy = -(1.0 - (op->uv.y + op->uv.h)) * fh;
            ca_rect full = {fx, fy, fw, fh};
            if (op->is_mask) {
                ca.clip_mask(ctx, full, op->ptr);
                ca.fill_color(ctx, 0, 0, 0, op->alpha);
                ca.fill(ctx, full);
            } else {
                ca.set_alpha(ctx, op->alpha);
                ca.draw_image(ctx, full, op->ptr);
            }
            ca.restore_gstate(ctx);
            break;
        }
        }
    }
    ca.ctx_release(ctx);
    return ok;
}

static double sqrt_d(double x) {
    if (!(x > 0.0))
        return 0.0;
    double g = x >= 1.0 ? x * 0.5 : 1.0;
    for (int i = 0; i < 12; ++i)
        g = 0.5 * (g + x / g);
    return g;
}

static void box_blur_h(const float *src, float *dst, int w, int h, int r) {
    float inv = 1.0f / (float)(2 * r + 1);
    for (int y = 0; y < h; ++y) {
        const float *srow = src + (size_t)y * (size_t)w;
        float *drow = dst + (size_t)y * (size_t)w;
        double sum = 0.0;
        int init_end = r < w ? r : w - 1;
        for (int k = 0; k <= init_end; ++k)
            sum += srow[k];
        for (int x = 0; x < w; ++x) {
            drow[x] = (float)(sum * inv);
            int sub_x = x - r;
            int add_x = x + r + 1;
            if (sub_x >= 0)
                sum -= srow[sub_x];
            if (add_x < w)
                sum += srow[add_x];
        }
    }
}

static void box_blur_v(const float *src, float *dst, int w, int h, int r) {
    float inv = 1.0f / (float)(2 * r + 1);
    for (int x0 = 0; x0 < w; x0 += 64) {
        int cnt = x0 + 64 < w ? 64 : w - x0;
        double col_sum[64];
        for (int j = 0; j < cnt; ++j)
            col_sum[j] = 0.0;
        int init_end = r < h ? r : h - 1;
        for (int k = 0; k <= init_end; ++k) {
            const float *row = src + (size_t)k * (size_t)w + x0;
            for (int j = 0; j < cnt; ++j)
                col_sum[j] += row[j];
        }
        for (int y = 0; y < h; ++y) {
            float *drow = dst + (size_t)y * (size_t)w + x0;
            for (int j = 0; j < cnt; ++j)
                drow[j] = (float)(col_sum[j] * inv);
            int sub_y = y - r;
            int add_y = y + r + 1;
            if (sub_y >= 0) {
                const float *srow = src + (size_t)sub_y * (size_t)w + x0;
                for (int j = 0; j < cnt; ++j)
                    col_sum[j] -= srow[j];
            }
            if (add_y < h) {
                const float *arow = src + (size_t)add_y * (size_t)w + x0;
                for (int j = 0; j < cnt; ++j)
                    col_sum[j] += arow[j];
            }
        }
    }
}

static void blur_and_tint_shadow(const uint8_t *alpha_src, float *buf_a, float *buf_b, uint8_t *bgra,
                                 uint32_t w, uint32_t h, double sigma, const float srgba[4]) {
    const float sb = srgba[2], sg = srgba[1], sr = srgba[0], sa = srgba[3];
    size_t n = (size_t)w * h;
    if (!(sigma > 0.0)) {
        for (size_t i = 0; i < n; ++i) {
            float a_out = ((float)alpha_src[i] / 255.0f) * sa;
            uint8_t a8 = (uint8_t)(a_out * 255.0f + 0.5f);
            uint8_t b8 = (uint8_t)(sb * a_out * 255.0f + 0.5f);
            uint8_t g8 = (uint8_t)(sg * a_out * 255.0f + 0.5f);
            uint8_t r8 = (uint8_t)(sr * a_out * 255.0f + 0.5f);
            bgra[4 * i + 0] = b8 <= a8 ? b8 : a8;
            bgra[4 * i + 1] = g8 <= a8 ? g8 : a8;
            bgra[4 * i + 2] = r8 <= a8 ? r8 : a8;
            bgra[4 * i + 3] = a8;
        }
        return;
    }
    const int iw = (int)w, ih = (int)h;
    const float inv255 = 1.0f / 255.0f;
    if (sigma <= 1.0) {
        /* Tiny kernel (rad <= 3): exact separable Gaussian is O(1) and exact. */
        int rad = (int)pixel_ceil(3.0 * sigma);
        if (rad < 1) rad = 1;
        if (rad > 3) rad = 3;
        float k[4];
        double inv2s2 = 0.5 / (sigma * sigma);
        double sum = 1.0;
        k[0] = 1.0f;
        for (int r = 1; r <= rad; ++r) {
            double weight = exp_neg((double)(r * r) * inv2s2);
            k[r] = (float)weight;
            sum += 2.0 * weight;
        }
        float inv_sum = (float)(1.0 / sum);
        for (int r = 0; r <= rad; ++r)
            k[r] *= inv_sum;
        for (int y = 0; y < ih; ++y) {
            const uint8_t *srow = alpha_src + (size_t)y * w;
            float *trow = buf_b + (size_t)y * w;
            for (int x = 0; x < iw; ++x) {
                float acc = k[0] * (float)srow[x];
                for (int r = 1; r <= rad; ++r) {
                    float lv = x - r >= 0 ? (float)srow[x - r] : 0.0f;
                    float rv = x + r < iw ? (float)srow[x + r] : 0.0f;
                    acc += k[r] * (lv + rv);
                }
                trow[x] = acc;
            }
        }
        for (int y = 0; y < ih; ++y) {
            float *drow = buf_a + (size_t)y * w;
            for (int x = 0; x < iw; ++x) {
                float acc = k[0] * buf_b[(size_t)y * w + (size_t)x];
                for (int r = 1; r <= rad; ++r) {
                    float tv = y - r >= 0 ? buf_b[(size_t)(y - r) * w + (size_t)x] : 0.0f;
                    float bv = y + r < ih ? buf_b[(size_t)(y + r) * w + (size_t)x] : 0.0f;
                    acc += k[r] * (tv + bv);
                }
                drow[x] = acc;
            }
        }
    } else {
        /* O(1)-radius 3-pass sliding box blur approximating Gaussian(sigma). */
        double w_ideal = sqrt_d(4.0 * sigma * sigma + 1.0);
        int wl = (int)pixel_floor(w_ideal);
        if ((wl & 1) == 0)
            wl -= 1;
        if (wl < 1)
            wl = 1;
        int wu = wl + 2;
        double m_ideal = (12.0 * sigma * sigma - 3.0 * (double)wl * wl - 12.0 * wl - 9.0) /
                         (-4.0 * wl - 4.0);
        int m = (int)pixel_floor(m_ideal + 0.5);
        if (m < 0) m = 0;
        if (m > 3) m = 3;
        int radii[3];
        for (int p = 0; p < 3; ++p) {
            int bw = p < m ? wl : wu;
            radii[p] = (bw - 1) / 2;
            if (radii[p] > 128) radii[p] = 128;
        }
        for (size_t i = 0; i < n; ++i)
            buf_a[i] = (float)alpha_src[i];
        for (int p = 0; p < 3; ++p) {
            if (radii[p] > 0) {
                box_blur_h(buf_a, buf_b, iw, ih, radii[p]);
                box_blur_v(buf_b, buf_a, iw, ih, radii[p]);
            }
        }
    }
    for (size_t i = 0; i < n; ++i) {
        float a_out = (buf_a[i] * inv255) * sa;
        if (a_out > 1.0f) a_out = 1.0f;
        if (a_out < 0.0f) a_out = 0.0f;
        uint8_t a8 = (uint8_t)(a_out * 255.0f + 0.5f);
        uint8_t b8 = (uint8_t)(sb * a_out * 255.0f + 0.5f);
        uint8_t g8 = (uint8_t)(sg * a_out * 255.0f + 0.5f);
        uint8_t r8 = (uint8_t)(sr * a_out * 255.0f + 0.5f);
        bgra[4 * i + 0] = b8 <= a8 ? b8 : a8;
        bgra[4 * i + 1] = g8 <= a8 ? g8 : a8;
        bgra[4 * i + 2] = r8 <= a8 ? r8 : a8;
        bgra[4 * i + 3] = a8;
    }
}

static const char *read_shadow(void *layer, const ca_node *n, ca_paint *p) {
    double target_scale = p->backing_scale;
    if (!(target_scale > 0 && target_scale <= 8))
        return "shadow";
    double scale = n->allow_raster ? stable_layer_scale(layer, target_scale) : target_scale;
    double sigma_px = n->shadow_radius * scale;
    if (!__builtin_isfinite(sigma_px) || sigma_px > 128.0) {
        if (scale != target_scale) {
            scale = target_scale;
            sigma_px = n->shadow_radius * scale;
        }
        if (!__builtin_isfinite(sigma_px) || sigma_px > 128.0)
            return "shadow";
    }
    alpha_plan = (ca_alpha_plan){.digest = digest_init(1u)};
    const char *err = NULL;
    if (n->shadow_path) {
        size_t elems = ca.path_elements(n->shadow_path);
        if (elems > 65536)
            return "shadow";
        ca_rect pb = ca.path_bounds(n->shadow_path);
        if (!__builtin_isfinite(pb.x) || !__builtin_isfinite(pb.y) ||
            !__builtin_isfinite(pb.w) || !__builtin_isfinite(pb.h) || pb.w < 0 || pb.h < 0)
            return "shadow";
        if (!(pb.w > 0 && pb.h > 0))
            return NULL;
        uint32_t pidx = 0;
        if (!alpha_plan_add_path(&alpha_plan, n->shadow_path, &pidx))
            return "shadow";
        digest_u64(&alpha_plan.digest, 0x5A01u);
        digest_u64(&alpha_plan.digest, (uint64_t)elems);
        alpha_plan.bbox = pb;
        alpha_plan.has_bbox = 1;
        alpha_plan_push_op(&alpha_plan, (ca_alpha_op){.kind = ALPHA_OP_SHAPE, .ptr = alpha_plan.paths[pidx],
                                                      .alpha = 1.0, .even_odd = 0});
    } else {
        if (!alpha_inspect_node(&alpha_plan, layer, n, 0, 0.0, 0.0, 1.0, 1.0, 0, (ca_rect){0}, 1.0, 0)) {
            alpha_plan_release_owned(&alpha_plan);
            /* A full-screen opaque container (Reddit's UILayoutContainerView
             * side shadow) declined every frame because its whole live subtree
             * cannot be planned. Its opaque background already defines the
             * silhouette inside its bounds; only children drawn outside the
             * unclipped bounds are lost from the shadow. */
            alpha_plan = (ca_alpha_plan){.digest = digest_init(2u)};
            alpha_root_bounds_only = 1;
            int ok = alpha_inspect_node(&alpha_plan, layer, n, 0, 0.0, 0.0, 1.0, 1.0, 0, (ca_rect){0}, 1.0, 0);
            alpha_root_bounds_only = 0;
            if (!ok || !alpha_plan.has_bbox || alpha_plan.op_count == 0 ||
                alpha_plan.ops[0].kind != ALPHA_OP_FILL || alpha_plan.ops[0].alpha < 1.0) {
                alpha_plan_release_owned(&alpha_plan);
                return "shadow";
            }
        }
        if (!alpha_plan.has_bbox) {
            alpha_plan_release_owned(&alpha_plan);
            return NULL;
        }
    }
    ca_rect sil = alpha_plan.bbox;
    double pad_px = n->shadow_radius > 0 ? pixel_ceil(3.0 * sigma_px) : 0.0;
    double pad_pt = pad_px / scale;
    ca_rect sbox_local = {sil.x + n->shadow_ox - pad_pt, sil.y + n->shadow_oy - pad_pt,
                          sil.w + 2.0 * pad_pt, sil.h + 2.0 * pad_pt};
    ca_rect vis_hit;
    if (!alpha_rect_intersect(sbox_local, p->visible, &vis_hit)) {
        alpha_plan_release_owned(&alpha_plan);
        return NULL;
    }
    /* Anchor the texture to the silhouette at stable scale, not the output pixel
     * grid or animating ancestor scale: fractional moves, shadowOpacity animations,
     * and 1.00->0.92 sheet-background scale animations reuse the same bitmap. */
    double full_w = 0.0, full_h = 0.0, tw_d = 0.0, th_d = 0.0;
    unsigned ds = 1;
    for (int attempt = 0; attempt < 2; ++attempt) {
        sigma_px = n->shadow_radius * scale;
        pad_px = n->shadow_radius > 0 ? pixel_ceil(3.0 * sigma_px) : 0.0;
        pad_pt = pad_px / scale;
        full_w = pixel_ceil(sil.w * scale + 2.0 * pad_px);
        full_h = pixel_ceil(sil.h * scale + 2.0 * pad_px);
        ds = 1;
        if (sigma_px >= 12.0 && full_w * full_h > 262144.0)
            ds = 4;
        else if (sigma_px >= 2.0 && full_w * full_h > 1048576.0)
            ds = 4;
        else if (sigma_px >= 6.0 && full_w * full_h > 262144.0)
            ds = 2;
        if (ds > 1) {
            full_w = pixel_ceil(full_w / (double)ds) * (double)ds;
            full_h = pixel_ceil(full_h / (double)ds) * (double)ds;
        }
        tw_d = full_w / (double)ds;
        th_d = full_h / (double)ds;
        if (tw_d > 0 && th_d > 0 && tw_d <= IW_SCENE_MAX_DIM && th_d <= IW_SCENE_MAX_DIM &&
            (size_t)tw_d * (size_t)th_d <= (ALPHA_MAX_BYTES / 4u))
            break;
        if (scale == target_scale || attempt == 1) {
            alpha_plan_release_owned(&alpha_plan);
            return "shadow";
        }
        scale = target_scale;
        if (!__builtin_isfinite(n->shadow_radius * scale) || n->shadow_radius * scale > 128.0) {
            alpha_plan_release_owned(&alpha_plan);
            return "shadow";
        }
    }
    double origin_x = p->target_box.x - n->bounds.x * target_scale;
    double origin_y = p->target_box.y - n->bounds.y * target_scale;
    double scale_ratio = target_scale / scale;
    double rx0 = origin_x + (sil.x + n->shadow_ox - pad_pt) * target_scale;
    double ry0 = origin_y + (sil.y + n->shadow_oy - pad_pt) * target_scale;
    double box_w = full_w * scale_ratio;
    double box_h = full_h * scale_ratio;
    double rx1 = rx0 + box_w, ry1 = ry0 + box_h;
    if (!(rx0 >= -16777216.0 && rx0 <= 16777216.0 && ry0 >= -16777216.0 && ry0 <= 16777216.0 &&
          rx1 >= -16777216.0 && rx1 <= 16777216.0 && ry1 >= -16777216.0 && ry1 <= 16777216.0 &&
          box_w > 0 && box_h > 0)) {
        alpha_plan_release_owned(&alpha_plan);
        return "shadow";
    }
    uint32_t tex_w = (uint32_t)tw_d, tex_h = (uint32_t)th_d;
    p->shadow_box = (ca_rect){rx0, ry0, box_w, box_h};
    p->shadow_alpha = n->shadow_rgba[3];
    p->has_shadow_alpha = 1;
    if (validate_only) {
        p->shadow_texture = 1;
        alpha_plan_release_owned(&alpha_plan);
        return NULL;
    }
    double ox_local = pad_px / scale - sil.x;
    double oy_local = pad_px / scale - sil.y;
    const float unit_rgba[4] = {n->shadow_rgba[0], n->shadow_rgba[1], n->shadow_rgba[2], 1.0f};
    for (unsigned c = 0; c < 4; ++c)
        digest_f32(&alpha_plan.digest, unit_rgba[c]);
    digest_f64(&alpha_plan.digest, n->shadow_radius);
    digest_f64(&alpha_plan.digest, scale);
    digest_u64(&alpha_plan.digest, ds);
    digest_f64(&alpha_plan.digest, ox_local);
    digest_f64(&alpha_plan.digest, oy_local);
    ca_alpha_entry *e = alpha_cache_find(1u, alpha_plan.digest, tex_w, tex_h,
                                         alpha_plan.refs, alpha_plan.ref_count,
                                         alpha_plan.paths, alpha_plan.path_count);
    if (e) {
        e->seen = cache.epoch;
        p->shadow_texture = e->empty ? 0u : e->handle;
        if (e->handle)
            ++hits;
        alpha_plan_release_owned(&alpha_plan);
        return NULL;
    }
    ca_alpha_entry *slot = NULL;
    if ((err = alpha_cache_reserve(&slot, "shadow"))) {
        alpha_plan_release_owned(&alpha_plan);
        return err;
    }
    size_t count = (size_t)tex_w * tex_h;
    size_t bgra_bytes = count * 4;
    size_t alpha_off = bgra_bytes;
    size_t tmp_off = (alpha_off + count + 15u) & ~(size_t)15u;
    size_t need = tmp_off + (n->shadow_radius > 0 ? count * 2u * sizeof(float) : 0);
    if (!reserve_pixels(need)) {
        alpha_plan_release_owned(&alpha_plan);
        return "shadow";
    }
    uint8_t *bgra = (uint8_t *)pixel_buf;
    uint8_t *alpha_src = bgra + alpha_off;
    float *blur_a = n->shadow_radius > 0 ? (float *)(bgra + tmp_off) : NULL;
    float *blur_b = n->shadow_radius > 0 ? blur_a + count : NULL;
    if (!alpha_draw_plan(&alpha_plan, alpha_src, tex_w, tex_h, scale / (double)ds, ox_local, oy_local,
                         0, (ca_rect){0}, 0.0)) {
        alpha_plan_release_owned(&alpha_plan);
        return "shadow";
    }
    size_t nonzero = 0;
    for (size_t i = 0; i < count; ++i)
        nonzero += alpha_src[i] != 0;
    uint32_t handle = 0;
    if (nonzero) {
        blur_and_tint_shadow(alpha_src, blur_a, blur_b, bgra, tex_w, tex_h, sigma_px / (double)ds, unit_rgba);
        if (!upload_texture(tex_w, tex_h, bgra, &handle)) {
            alpha_plan_release_owned(&alpha_plan);
            return "helper-shadow";
        }
        ++uploads;
    }
    if (!alpha_cache_commit(slot, 1u, alpha_plan.digest, tex_w, tex_h,
                            alpha_plan.refs, alpha_plan.ref_count,
                            alpha_plan.paths, alpha_plan.path_count, handle, nonzero == 0)) {
        if (handle)
            (void)release_texture(handle);
        alpha_plan_release_owned(&alpha_plan);
        return "shadow";
    }
    if (!logged_shadow) {
        native_shadow_detail(layer, n, tex_w, tex_h, ds);
        logged_shadow = 1;
    }
    p->shadow_texture = handle;
    alpha_plan_release_owned(&alpha_plan);
    return NULL;
}

/* destOut/destIn cutout (ca_scene.cutout_coverage): the cutout layer's alpha
 * in target pixels over `area` (whole pixels), inverted for destOut. The
 * scene wraps the parent's already painted content in a clip group with this
 * coverage, so END_CLIP keeps painted * k + saved * (1 - k): destOut
 * (k = 1 - a) and destIn (k = a) inside the parent's isolated group. */
static const char *cutout_coverage(void *layer, const ca_node *n, ca_rect area, int invert, uint32_t *texture) {
    *texture = 0;
    double scale = n->parent_sx;
    if (!(scale > 0 && scale <= 8) || n->parent_sy != scale || !(area.w >= 1 && area.h >= 1) ||
        area.w > IW_SCENE_MAX_DIM || area.h > IW_SCENE_MAX_DIM || !ca.save_gstate || !ca.restore_gstate ||
        !ca.clip || !ca.clip_rect || !ca.set_alpha)
        return "cutout";
    uint32_t tex_w = (uint32_t)area.w, tex_h = (uint32_t)area.h;
    size_t count = (size_t)tex_w * tex_h;
    if (count > ALPHA_MAX_BYTES / 4u)
        return "cutout";
    void *held = ca.retain(layer);
    alpha_plan = (ca_alpha_plan){.digest = digest_init(4u)};
    alpha_root_any_composite = 1;
    int ok = alpha_inspect_node(&alpha_plan, held, NULL, 1, 0.0, 0.0, 1.0, 1.0, 0, (ca_rect){0}, 1.0, 0);
    alpha_root_any_composite = 0;
    if (!ok) {
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held);
        return "cutout";
    }
    if (validate_only) {
        *texture = 1;
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held);
        return NULL;
    }
    double ox_local = (n->parent_x - area.x) / scale, oy_local = (n->parent_y - area.y) / scale;
    digest_f64(&alpha_plan.digest, scale);
    digest_f64(&alpha_plan.digest, ox_local);
    digest_f64(&alpha_plan.digest, oy_local);
    digest_u64(&alpha_plan.digest, (uint64_t)invert);
    ca_alpha_entry *e = alpha_cache_find(4u, alpha_plan.digest, tex_w, tex_h, alpha_plan.refs, alpha_plan.ref_count,
                                         alpha_plan.paths, alpha_plan.path_count);
    if (e) {
        e->seen = cache.epoch;
        *texture = e->handle;
        hits += !!e->handle;
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held);
        return NULL;
    }
    ca_alpha_entry *slot = NULL;
    const char *err = alpha_cache_reserve(&slot, "cutout");
    if (!err && !reserve_pixels(count * 5))
        err = "cutout";
    uint8_t *bgra = (uint8_t *)pixel_buf, *alpha_src = bgra + count * 4;
    if (!err && !alpha_plan.has_bbox) {
        for (size_t i = 0; i < count; ++i)
            alpha_src[i] = 0;
    } else if (!err && !alpha_draw_plan(&alpha_plan, alpha_src, tex_w, tex_h, scale, ox_local, oy_local, 0,
                                        (ca_rect){0}, 0.0)) {
        err = "cutout";
    }
    if (err) {
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held);
        return err;
    }
    size_t nonzero = 0;
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = invert ? (uint8_t)(255u - alpha_src[i]) : alpha_src[i];
        nonzero += a != 0;
        bgra[4 * i + 0] = bgra[4 * i + 1] = bgra[4 * i + 2] = bgra[4 * i + 3] = a;
    }
    uint32_t handle = 0;
    if (nonzero && !upload_texture(tex_w, tex_h, bgra, &handle)) {
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held);
        return "helper-cutout";
    }
    uploads += !!handle;
    if (!alpha_cache_commit(slot, 4u, alpha_plan.digest, tex_w, tex_h, alpha_plan.refs, alpha_plan.ref_count,
                            alpha_plan.paths, alpha_plan.path_count, handle, nonzero == 0)) {
        if (handle)
            (void)release_texture(handle);
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held);
        return "cutout";
    }
    *texture = handle;
    alpha_plan_release_owned(&alpha_plan);
    ca.release(held);
    return NULL;
}

/* colorMatrix ahead of gaussianBlur on a backdrop (UIKitCTS medium-detent
 * sheet froze on this decline): name why once per reason. */
static size_t milli(char *buf, size_t pos, size_t cap, double value);
static void backdrop_order_detail(void *layer, const char *why, const ca_color_matrix *m) {
    static const char *seen[8];
    static unsigned seen_count;
    if (!ca.class_name || seen_count >= 8 || validate_only)
        return;
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i] == why)
            return;
    seen[seen_count++] = why;
    char line[320];
    void *owner = GET(void *, layer, delegate);
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] backdrop-matrix-first why=");
    pos = append(line, pos, sizeof(line), why);
    pos = append(line, pos, sizeof(line), " owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    if (m) {
        pos = append(line, pos, sizeof(line), " matrix1000=");
        for (unsigned i = 0; i < 20; ++i) {
            if (i)
                pos = append(line, pos, sizeof(line), i % 5 ? "," : "/");
            pos = milli(line, pos, sizeof(line), m->coeff[i]);
        }
    }
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

/* Name each (mask class, refusing check) once: which masks still need the
 * CPU subtree raster. line= is the alpha_inspect_node_owned() source line. */
static size_t number(char *buf, size_t pos, size_t cap, unsigned value);
static void mask_refused_detail(void *layer, void *mask) {
    static struct {
        void *cls;
        int line;
    } seen[16];
    static unsigned seen_count;
    if (!ca.class_name || seen_count >= 16)
        return;
    void *cls = GET(void *, mask, cls);
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i].cls == cls && seen[i].line == alpha_why_line)
            return;
    seen[seen_count].cls = cls;
    seen[seen_count].line = alpha_why_line;
    ++seen_count;
    char line[256];
    void *owner = GET(void *, layer, delegate);
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] mask-refused owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    pos = append(line, pos, sizeof(line), " mask=");
    pos = append(line, pos, sizeof(line), ca.class_name(mask));
    pos = append(line, pos, sizeof(line), " node=");
    pos = append(line, pos, sizeof(line), alpha_why_layer ? ca.class_name(alpha_why_layer) : "none");
    pos = append(line, pos, sizeof(line), " line=");
    pos = number(line, pos, sizeof(line), (unsigned)alpha_why_line);
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static const char *read_layer_mask(void *layer, const ca_node *n, ca_paint *p) {
    if (!ca.save_gstate || !ca.restore_gstate || !ca.clip || !ca.clip_rect || !ca.set_alpha)
        return "layer-mask";
    double scale = p->backing_scale;
    if (!(scale > 0 && scale <= 8))
        return "layer-mask";
    void *held_mask = n->layer_mask ? ca.retain(n->layer_mask) : NULL;
    if (!held_mask)
        return "layer-mask";
    alpha_plan = (ca_alpha_plan){.digest = digest_init(2u)};
    alpha_why_line = 0;
    alpha_why_layer = NULL;
    if (!alpha_inspect_node(&alpha_plan, held_mask, NULL, 1, 0.0, 0.0, 1.0, 1.0, 0, (ca_rect){0}, 1.0, 0)) {
        if (!validate_only)
            mask_refused_detail(layer, held_mask);
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return "layer-mask";
    }
    if (!alpha_plan.has_bbox) {
        p->mask_empty = 1;
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return NULL;
    }
    ca_rect sil = alpha_plan.bbox;
    int clip_cont = n->continuous_clip && n->continuous_radius > 0;
    if (clip_cont) {
        if (!alpha_rect_intersect(sil, n->bounds, &sil)) {
            p->mask_empty = 1;
            alpha_plan_release_owned(&alpha_plan);
            ca.release(held_mask);
            return NULL;
        }
        digest_u64(&alpha_plan.digest, 0xC071u);
        digest_rect(&alpha_plan.digest, n->bounds);
        digest_f64(&alpha_plan.digest, n->continuous_radius);
    }
    ca_rect vis_sil;
    if (!alpha_rect_intersect(sil, p->visible, &vis_sil)) {
        p->mask_empty = 1;
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return NULL;
    }
    double origin_x = p->target_box.x - n->bounds.x * scale;
    double origin_y = p->target_box.y - n->bounds.y * scale;
    double raster_scale = scale;
    double ox_local = 0.0, oy_local = 0.0;
    uint32_t tex_w = 0, tex_h = 0;
    int use_local_mask = 0;
    if (n->allow_raster) {
        /* Live mode (Astra #3): when the full local mask silhouette fits within
         * ALPHA_MAX_BYTES / 4, rasterize at stable intrinsic scale with zero
         * fractional offset and map coverage_box to target pixels (preserving
         * scene scissor) so scrolling/scaling masks hit cache 100%. */
        double lscale = stable_layer_scale(layer, scale);
        double lw = pixel_ceil(sil.w * lscale);
        double lh = pixel_ceil(sil.h * lscale);
        if (lw > 0 && lh > 0 && lw <= IW_SCENE_MAX_DIM && lh <= IW_SCENE_MAX_DIM &&
            (size_t)lw * (size_t)lh <= (ALPHA_MAX_BYTES / 4u)) {
            double cov_x = origin_x + sil.x * scale;
            double cov_y = origin_y + sil.y * scale;
            double cov_w = (lw / lscale) * scale;
            double cov_h = (lh / lscale) * scale;
            if (cov_x >= -16777216.0 && cov_x <= 16777216.0 &&
                cov_y >= -16777216.0 && cov_y <= 16777216.0 &&
                cov_w > 0.0 && cov_w <= 16777216.0 &&
                cov_h > 0.0 && cov_h <= 16777216.0) {
                raster_scale = lscale;
                tex_w = (uint32_t)lw;
                tex_h = (uint32_t)lh;
                ox_local = -sil.x;
                oy_local = -sil.y;
                p->coverage_box = (ca_rect){cov_x, cov_y, cov_w, cov_h};
                use_local_mask = 1;
            }
        }
    }
    if (!use_local_mask) {
        double rx0 = origin_x + vis_sil.x * scale;
        double ry0 = origin_y + vis_sil.y * scale;
        double rx1 = origin_x + (vis_sil.x + vis_sil.w) * scale;
        double ry1 = origin_y + (vis_sil.y + vis_sil.h) * scale;
        if (!__builtin_isfinite(rx0) || !__builtin_isfinite(ry0) ||
            !__builtin_isfinite(rx1) || !__builtin_isfinite(ry1)) {
            alpha_plan_release_owned(&alpha_plan);
            ca.release(held_mask);
            return "layer-mask";
        }
        if (rx0 < 0.0) rx0 = 0.0;
        if (ry0 < 0.0) ry0 = 0.0;
        if (rx1 > (double)scene.header.width) rx1 = (double)scene.header.width;
        if (ry1 > (double)scene.header.height) ry1 = (double)scene.header.height;
        double px0 = pixel_floor(rx0);
        double py0 = pixel_floor(ry0);
        double px1 = pixel_ceil(rx1);
        double py1 = pixel_ceil(ry1);
        if (px0 < 0.0) px0 = 0.0;
        if (py0 < 0.0) py0 = 0.0;
        if (px1 > (double)scene.header.width) px1 = (double)scene.header.width;
        if (py1 > (double)scene.header.height) py1 = (double)scene.header.height;
        double tw_d = px1 - px0, th_d = py1 - py0;
        if (!(tw_d > 0 && th_d > 0)) {
            p->mask_empty = 1;
            alpha_plan_release_owned(&alpha_plan);
            ca.release(held_mask);
            return NULL;
        }
        if (tw_d > IW_SCENE_MAX_DIM || th_d > IW_SCENE_MAX_DIM) {
            alpha_plan_release_owned(&alpha_plan);
            ca.release(held_mask);
            return "layer-mask";
        }
        tex_w = (uint32_t)tw_d;
        tex_h = (uint32_t)th_d;
        if ((size_t)tex_w * tex_h > (ALPHA_MAX_BYTES / 4u)) {
            alpha_plan_release_owned(&alpha_plan);
            ca.release(held_mask);
            return "layer-mask";
        }
        p->coverage_box = (ca_rect){px0, py0, tw_d, th_d};
        ox_local = (origin_x - px0) / scale;
        oy_local = (origin_y - py0) / scale;
    }
    if (validate_only) {
        p->coverage_texture = 1;
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return NULL;
    }
    digest_f64(&alpha_plan.digest, raster_scale);
    digest_f64(&alpha_plan.digest, ox_local);
    digest_f64(&alpha_plan.digest, oy_local);
    ca_alpha_entry *e = alpha_cache_find(2u, alpha_plan.digest, tex_w, tex_h,
                                         alpha_plan.refs, alpha_plan.ref_count,
                                         alpha_plan.paths, alpha_plan.path_count);
    if (e) {
        e->seen = cache.epoch;
        if (e->empty) {
            p->mask_empty = 1;
        } else {
            p->coverage_texture = e->handle;
            ++hits;
        }
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return NULL;
    }
    ca_alpha_entry *slot = NULL;
    const char *err = alpha_cache_reserve(&slot, "layer-mask");
    if (err) {
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return err;
    }
    size_t count = (size_t)tex_w * tex_h;
    size_t need = count * 5;
    if (!reserve_pixels(need)) {
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return "layer-mask";
    }
    uint8_t *bgra = (uint8_t *)pixel_buf;
    uint8_t *alpha_src = bgra + count * 4;
    if (!alpha_draw_plan(&alpha_plan, alpha_src, tex_w, tex_h, raster_scale, ox_local, oy_local,
                         clip_cont, n->bounds, n->continuous_radius)) {
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return "layer-mask";
    }
    size_t nonzero = 0;
    for (size_t i = 0; i < count; ++i) {
        uint8_t a = alpha_src[i];
        nonzero += a != 0;
        bgra[4 * i + 0] = a;
        bgra[4 * i + 1] = a;
        bgra[4 * i + 2] = a;
        bgra[4 * i + 3] = a;
    }
    uint32_t handle = 0;
    if (nonzero) {
        if (!upload_texture(tex_w, tex_h, bgra, &handle)) {
            alpha_plan_release_owned(&alpha_plan);
            ca.release(held_mask);
            return "helper-layer-mask";
        }
        ++uploads;
    }
    if (!alpha_cache_commit(slot, 2u, alpha_plan.digest, tex_w, tex_h,
                            alpha_plan.refs, alpha_plan.ref_count,
                            alpha_plan.paths, alpha_plan.path_count, handle, nonzero == 0)) {
        if (handle)
            (void)release_texture(handle);
        alpha_plan_release_owned(&alpha_plan);
        ca.release(held_mask);
        return "layer-mask";
    }
    if (!logged_mask) {
        native_mask_detail(layer, held_mask, tex_w, tex_h, 0);
        logged_mask = 1;
    }
    if (nonzero)
        p->coverage_texture = handle;
    else
        p->mask_empty = 1;
    alpha_plan_release_owned(&alpha_plan);
    ca.release(held_mask);
    return NULL;
}

/* Native CAGradientLayer (axial and radial). renderInContext: of a gradient
 * card costs milliseconds per tick, and an animated one (skeleton shimmer:
 * locations/startPoint animations) re-rasters every tick on the main thread.
 * Startpoint/endPoint are in the unit space of bounds with (0,0) at the top
 * left; stops interpolate straight RGBA like CGGradient (a clear-to-white
 * gradient goes through translucent grey) and extend past both ends. An
 * axis-aligned axial gradient is a 1-pixel-thick texture across the device
 * pixels of its axis; any other gradient is smooth, so a coarse texture
 * stretched by the GPU's bilinear filter reproduces it. Like the background,
 * the gradient follows the layer's rounded corners. */
enum { GRADIENT_STOPS = 32, GRADIENT_CACHE = 16, GRADIENT_AXIS_MAX = 2048, GRADIENT_2D_MAX = 128 };
static struct {
    ca_digest key;
    int slot;
    uint64_t serial;
} gradient_cache[GRADIENT_CACHE];
static unsigned gradient_next;
static int logged_gradient;
static int native_gradient_off; /* IOSWINE_NATIVE_GRADIENT=0, read once per capture tick */
static const char *cache_subtree(uint32_t w, uint32_t h, uint32_t *texture);
static size_t append(char *buf, size_t pos, size_t cap, const char *s);
static size_t number(char *buf, size_t pos, size_t cap, unsigned value);

static void gradient_color(const float rgba[][4], const double *loc, size_t n, double t, float out[4]) {
    size_t i = 0;
    if (t <= loc[0]) {
        i = 0;
    } else if (t >= loc[n - 1]) {
        i = n - 1;
    } else {
        while (i + 1 < n && loc[i + 1] < t)
            ++i;
        double span = loc[i + 1] - loc[i];
        double f = span > 0 ? (t - loc[i]) / span : 1.0;
        for (unsigned c = 0; c < 4; ++c)
            out[c] = (float)(rgba[i][c] + (rgba[i + 1][c] - rgba[i][c]) * f);
        return;
    }
    for (unsigned c = 0; c < 4; ++c)
        out[c] = rgba[i][c];
}

static uint32_t gradient_texel(const float c[4]) {
    float a = c[3] < 0 ? 0 : c[3] > 1 ? 1 : c[3];
    uint32_t a8 = (uint32_t)(a * 255.0f + 0.5f);
    uint32_t v[3];
    for (unsigned k = 0; k < 3; ++k) {
        float x = c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k];
        v[k] = (uint32_t)(x * a * 255.0f + 0.5f);
    }
    return v[2] | v[1] << 8 | v[0] << 16 | a8 << 24;
}

static const char *read_gradient(void *layer, const ca_node *n, ca_paint *p) {
    void *g = n->shape_pose ? n->shape_pose : layer;
    const char *type = str(GET(void *, g, type));
    int radial = equal(type, "radial");
    if (type && !radial && !equal(type, "axial"))
        return "special-layer";
    void *colors = GET(void *, g, gradColors);
    size_t count = colors ? GET(size_t, colors, count) : 0;
    double W = n->bounds.w, H = n->bounds.h, scale = p->backing_scale;
    if (!count || !(W > 0) || !(H > 0))
        return NULL; /* CA paints nothing */
    if (count < 2 || count > GRADIENT_STOPS || !(scale > 0) || !__builtin_isfinite(W * scale) ||
        !__builtin_isfinite(H * scale))
        return "special-layer";
    void *locs = GET(void *, g, gradLocations);
    size_t nl = locs ? GET(size_t, locs, count) : 0;
    if (nl && nl != count)
        return "special-layer";
    float rgba[GRADIENT_STOPS][4];
    double loc[GRADIENT_STOPS];
    for (size_t i = 0; i < count; ++i) {
        void *c = child_at(colors, i);
        if (!c || !read_color(c, rgba[i]))
            return "special-layer";
        if (nl) {
            void *num = child_at(locs, i);
            loc[i] = num ? GET(double, num, number) : -1;
            if (!__builtin_isfinite(loc[i]) || (i && loc[i] < loc[i - 1]))
                return "special-layer";
        } else {
            loc[i] = (double)i / (double)(count - 1);
        }
    }
    ca_point s = GET(ca_point, g, gradStart), e = GET(ca_point, g, gradEnd);
    double sx = s.x * W, sy = s.y * H, dx = (e.x - s.x) * W, dy = (e.y - s.y) * H;
    if (!__builtin_isfinite(sx) || !__builtin_isfinite(sy) || !__builtin_isfinite(dx) || !__builtin_isfinite(dy))
        return "special-layer";
    double len2 = dx * dx + dy * dy;
    if (radial ? (dx == 0 || dy == 0) : !(len2 > 0))
        return "special-layer";
    double pw = pixel_ceil(W * scale), ph = pixel_ceil(H * scale);
    uint32_t tw, th;
    if (!radial && dy == 0) {
        tw = (uint32_t)(pw < GRADIENT_AXIS_MAX ? pw : GRADIENT_AXIS_MAX);
        th = 1;
    } else if (!radial && dx == 0) {
        tw = 1;
        th = (uint32_t)(ph < GRADIENT_AXIS_MAX ? ph : GRADIENT_AXIS_MAX);
    } else {
        tw = (uint32_t)(pw < GRADIENT_2D_MAX ? pw : GRADIENT_2D_MAX);
        th = (uint32_t)(ph < GRADIENT_2D_MAX ? ph : GRADIENT_2D_MAX);
    }
    if (!tw)
        tw = 1;
    if (!th)
        th = 1;
    ca_digest key = digest_init(0x6AD1u);
    digest_u64(&key, (uint64_t)radial << 63 | (uint64_t)tw << 32 | th);
    digest_f64(&key, W);
    digest_f64(&key, H);
    digest_f64(&key, sx);
    digest_f64(&key, sy);
    digest_f64(&key, dx);
    digest_f64(&key, dy);
    for (size_t i = 0; i < count; ++i) {
        digest_f64(&key, loc[i]);
        for (unsigned c = 0; c < 4; ++c)
            digest_f32(&key, rgba[i][c]);
    }
    p->uv = (ca_rect){0, 0, 1, 1};
    p->image_box = (ca_rect){0, 0, 1, 1};
    p->content_rounded = 1;
    if (validate_only) {
        p->texture = 1;
        return NULL;
    }
    for (unsigned i = 0; i < GRADIENT_CACHE; ++i) {
        ca_layer_bitmap *b = gradient_cache[i].slot >= 0 ? &raster_cache[gradient_cache[i].slot] : NULL;
        if (b && gradient_cache[i].key.h1 == key.h1 && gradient_cache[i].key.h2 == key.h2 && b->pixels &&
            b->handle && b->generation == gradient_cache[i].serial) {
            b->seen = cache.epoch;
            p->texture = b->handle;
            ++hits;
            return NULL;
        }
    }
    size_t bytes = (size_t)tw * th * 4;
    if (!reserve_pixels(bytes))
        return "subtree-allocation";
    int prof = CA_PROF_ENTER(CA_PROF_ST_PIX);
    uint32_t *px = pixel_buf;
    float c[4];
    for (uint32_t j = 0; j < th; ++j) {
        double y = (j + 0.5) * H / th - sy;
        for (uint32_t i = 0; i < tw; ++i) {
            double x = (i + 0.5) * W / tw - sx, t;
            if (radial) {
                double u = x / dx, v = y / dy;
                t = sqrt_d(u * u + v * v);
            } else {
                t = (x * dx + y * dy) / len2;
            }
            gradient_color((const float(*)[4])rgba, loc, count, t, c);
            px[(size_t)j * tw + i] = gradient_texel(c);
        }
    }
    CA_PROF_LEAVE(prof);
    raster_last_slot = -1;
    uint32_t texture = 0;
    const char *err = cache_subtree(tw, th, &texture);
    if (err)
        return err;
    p->texture = texture;
    if (raster_last_slot >= 0) {
        unsigned i = gradient_next++ % GRADIENT_CACHE;
        gradient_cache[i].key = key;
        gradient_cache[i].slot = raster_last_slot;
        gradient_cache[i].serial = raster_cache[raster_last_slot].generation;
    }
    if (!logged_gradient && ca.class_name) {
        logged_gradient = 1;
        char line[160];
        size_t pos = append(line, 0, sizeof(line), "[ca-layers] native-gradient type=");
        pos = append(line, pos, sizeof(line), radial ? "radial" : "axial");
        pos = append(line, pos, sizeof(line), " stops=");
        pos = number(line, pos, sizeof(line), (unsigned)count);
        pos = append(line, pos, sizeof(line), " tex=");
        pos = number(line, pos, sizeof(line), tw);
        pos = append(line, pos, sizeof(line), "x");
        pos = number(line, pos, sizeof(line), th);
        pos = append(line, pos, sizeof(line), " animated=");
        pos = number(line, pos, sizeof(line), n->shape_pose != NULL);
        line[pos++] = '\n';
        sys_write(2, line, pos);
    }
    return NULL;
}

static const char *read_paint(void *layer, const ca_node *n, ca_paint *p) {
    if (n->transform_container)
        return NULL;
    void *bg = n->has_bg ? n->bg : GET(void *, layer, bg);
    if (!read_color(bg, p->rgba))
        return "background-color";
    void *filters = NULL;
    if (n->filter_pose)
        filters = GET(void *, n->filter_pose, filters);
    if (!filters)
        filters = n->has_filters_checked ? n->filters : GET(void *, layer, filters);
    size_t raw_nf = filters ? GET(size_t, filters, count) : 0;
    void *layer_class = n->cls ? n->cls : GET(void *, layer, cls);
    unsigned cls_flags = n->cls_flags;
    if (!(cls_flags & CA_CLS_COMPUTED))
        cls_flags = lookup_class_flags(layer_class);
    int backdrop = (cls_flags & CA_CLS_COMPUTED) ? !!(cls_flags & CA_CLS_BACKDROP) : is_kind(layer, ca.backdrop);
    if (backdrop && !GET(unsigned char, layer, enabled))
        raw_nf = 0;
    if (raw_nf > 64)
        return "filter-limit";
    size_t active_nf = 0;
    int has_non_ca = 0;
    for (size_t i = 0; i < raw_nf; ++i) {
        void *f = child_at(filters, i);
        if (!is_kind(f, ca.filter_class)) {
            has_non_ca = 1;
            ++active_nf;
        } else if (GET(unsigned char, f, enabled)) {
            ++active_nf;
        }
    }
    if (backdrop && GET(unsigned char, layer, captureOnly)) {
        /* _UILumaTrackingBackdropView uses captureOnly=YES with no enabled filters
         * purely to measure luma. Treat an undecorated filterless captureOnly
         * backdrop as a clean visual no-op in live mode instead of declining. */
        if (n->allow_raster && active_nf == 0 && p->rgba[3] == 0.0f &&
            !(n->border_width > 0) && !n->has_shadow) {
            void *csrc = n->content_pose ? n->content_pose : layer;
            if (!GET(void *, csrc, contents)) {
                if (!n->continuous_clip && !p->need_layer_mask)
                    return NULL;
                raw_nf = 0; /* fall through for clip mask only; emit 0 backdrop draws */
            } else {
                return "backdrop-capture-only";
            }
        } else {
            return "backdrop-capture-only";
        }
    }
    if (backdrop && active_nf) {
        /* The context-menu blur magnifies its backdrop by a few percent
         * (zoom 0.024); under a blur that is invisible, and declining froze
         * the screen behind the menu. Larger zooms stay strict. */
        double zoom = GET(double, layer, zoom);
        if (zoom != 0 && zoom != 1) {
            int blurred = 0;
            void *zf = GET(void *, layer, filters);
            size_t zn = zf ? GET(size_t, zf, count) : 0;
            for (size_t i = 0; i < zn && i < 64; ++i) {
                void *f = child_at(zf, i);
                double r = 0;
                if (is_kind(f, ca.filter_class) && GET(unsigned char, f, enabled) &&
                    equal(filter_type(f), "gaussianBlur") && filter_number(f, ca.radius_key, &r) && r >= 2)
                    blurred = 1;
            }
            if (!(blurred && zoom > -0.05 && zoom < 0.05))
                return "backdrop-zoom";
        }
    }
    if (active_nf > 16)
        return "filter-limit";
    if (has_non_ca)
        return "non-ca-filter";
    if (p->has_mult && (n->has_shadow || n->source_atop))
        return "filter-order-or-type";
    int have_gaussian = 0, have_mult_filter = 0, folded = 0;
    int pre_stage = 0; /* 0=none, 1=luminanceCurveMap, 2=pre-colorSaturate, 3=pre-colorBrightness */
    IWBackdropMaterial mat = {.saturation = 1.0f};
    void *vibrant = NULL, *backdrop_matrix = NULL;
    ca_color_matrix matrix;
    float filter_mult[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (p->has_mult) {
        for (unsigned c = 0; c < 4; ++c)
            filter_mult[c] = p->inherit_mult[c];
    }
    int has_cont_bg = n->continuous_radius && !n->continuous_clip && p->rgba[3] > 0 &&
                      n->bounds.w > 0 && n->bounds.h > 0;
    for (size_t i = 0; i < raw_nf; ++i) {
        void *f = child_at(filters, i);
        if (!GET(unsigned char, f, enabled))
            continue;
        const char *type = filter_type(f);
        double v;
        if (!p->has_mult && backdrop && !have_gaussian && !backdrop_matrix && pre_stage < 1 &&
            equal(type, "luminanceCurveMap")) {
            void *amt = ca.amount_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.amount_key)
                                      : NULL;
            if (!amt)
                v = 1.0; /* 23G90 CA::OGL::render_luminance_curve_map (0x184015348) default */
            else if (!is_kind(amt, ca.number_class))
                return "backdrop-luma-amount";
            else
                v = GET(double, amt, number);
            if (!(v >= 0.0 && v <= 1.0))
                return "backdrop-luma-amount";
            pre_stage = 1;
            if (v > 0.0) {
                void *vals = ca.values_key
                                 ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.values_key)
                                 : NULL;
                if (!is_kind(vals, ca.array_class) || GET(size_t, vals, count) != 4)
                    return "backdrop-luma-values";
                for (size_t k = 0; k < 4; ++k) {
                    void *item = child_at(vals, k);
                    if (!is_kind(item, ca.number_class))
                        return "backdrop-luma-values";
                    double c = GET(double, item, number);
                    if (!(c >= -4.0 && c <= 4.0))
                        return "backdrop-luma-values";
                    mat.luma_values[k] = (float)c;
                }
                mat.luma_amount = (float)v;
                mat.flags |= IW_MAT_LUMA_CURVE;
            }
        } else if (!p->has_mult && backdrop && !have_gaussian && !backdrop_matrix && pre_stage < 2 &&
                   equal(type, "colorSaturate")) {
            if (!filter_number(f, ca.amount_key, &v) || !(v >= 0.0 && v <= 4.0))
                return "blur-saturation";
            pre_stage = 2;
            if (v != 1.0) {
                mat.saturation = (float)v;
                mat.flags |= IW_MAT_SATURATE;
            }
        } else if (!p->has_mult && backdrop && !have_gaussian && !backdrop_matrix && pre_stage < 3 &&
                   equal(type, "colorBrightness")) {
            if (!filter_number(f, ca.amount_key, &v) || !(v >= -1.0 && v <= 1.0))
                return "backdrop-brightness";
            pre_stage = 3;
            if (v != 0.0) {
                mat.brightness = (float)v;
                mat.flags |= IW_MAT_BRIGHTNESS;
            }
        } else if (!p->has_mult && backdrop && active_nf == 1 && equal(type, "variableBlur")) {
            /* Telegram 13.5 uses a spatially varying backdrop. Approximate a
             * single such filter with the existing uniform blur; an absent or
             * non-positive radius needs no draw. Leave other chains strict. */
            void *radius = ca.radius_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.radius_key) : NULL;
            if (!radius) continue;
            if (!is_kind(radius, ca.number_class)) return "blur-radius";
            v = GET(double, radius, number);
            if (!__builtin_isfinite(v)) return "blur-radius";
            if (v <= 0) continue;
            if (v > 256) v = 256;
            /* Leave a pixel of headroom for point-to-float rounding at 3x. */
            if (v * p->backing_scale > 127) v = 127 / p->backing_scale;
            p->sigma = (float)v;
            have_gaussian = 1;
        } else if (!p->has_mult && backdrop && !have_gaussian && equal(type, "gaussianBlur")) {
            if (!filter_number(f, ca.radius_key, &v) || !__builtin_isfinite(v))
                return "blur-radius";
            if (n->filter_pose && v < 0)
                v = 0;
            if (!(v >= 0 && v <= 256))
                return "blur-radius";
            p->sigma = (float)v;
            have_gaussian = 1;
        } else if (!p->has_mult && backdrop && have_gaussian && !pre_stage && !p->has_saturation && !backdrop_matrix &&
                   equal(type, "colorSaturate")) {
            if (!filter_number(f, ca.amount_key, &v) || !__builtin_isfinite(v))
                return "blur-saturation";
            if (n->filter_pose) {
                if (v < 0) v = 0;
                if (v > 4) v = 4;
            }
            if (!(v >= 0 && v <= 4))
                return "blur-saturation";
            p->has_saturation = 1;
            p->saturation = (float)v;
        } else if (!p->has_mult && backdrop && have_gaussian && !pre_stage && !backdrop_matrix &&
                   equal(type, "colorMatrix")) {
            if (!p->has_saturation && (n->count || n->native_shape || has_cont_bg || p->rgba[3] != 0))
                return "filter-order-or-type";
            void *value =
                ca.matrix_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.matrix_key) : NULL;
            if (!decode_matrix(value, &matrix))
                return "vibrant-input-matrix";
            if (p->has_saturation) {
                float sat = n->allow_raster ? quantize_32nd(p->saturation) : p->saturation;
                fold_saturation(&matrix, sat);
                folded = 1;
                p->has_saturation = 0;
            }
            backdrop_matrix = f;
            p->backdrop_aware = 1;
        } else if (!p->has_mult && backdrop && !have_gaussian && !pre_stage && !backdrop_matrix &&
                   equal(type, "colorMatrix")) {
            /* UIVisualEffectView (DuckDuckGo) orders colorMatrix before gaussianBlur.
             * A matrix with an identity alpha row commutes with the normalized
             * linear blur on an opaque backdrop: blur(M B + o) == M blur(B) + o.
             * Reuse the blur-then-matrix draw. Pre-stages and saturation after
             * it stay strict; a matrix without blur is M applied to B exactly. */
            if (n->count || n->native_shape || has_cont_bg || p->rgba[3] != 0) {
                backdrop_order_detail(layer, n->count ? "kids" : n->native_shape ? "shape"
                                                : has_cont_bg ? "continuous-bg" : "bg", NULL);
                return "filter-order-or-type";
            }
            void *value =
                ca.matrix_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.matrix_key) : NULL;
            if (!decode_matrix(value, &matrix))
                return "vibrant-input-matrix";
            const float *alpha_row = &matrix.coeff[15];
            if (alpha_row[0] != 0 || alpha_row[1] != 0 || alpha_row[2] != 0 || alpha_row[3] != 1 ||
                alpha_row[4] != 0) {
                backdrop_order_detail(layer, "alpha-row", &matrix);
                return "filter-order-or-type";
            }
            backdrop_matrix = f;
            p->backdrop_aware = 1;
        } else if (!p->has_mult && !backdrop && !have_mult_filter &&
                   (n->allow_raster ? active_nf == 1 : raw_nf == 1) &&
                   equal(type, "vibrantColorMatrix")) {
            /* Layer opacity o over the filtered leaf composites to
             * mix(B, M(B), a * o): the draw's inherited opacity already is a * o. */
            if (n->count || has_cont_bg)
                return "vibrant-leaf-layout";
            if (is_detached_or_hosted(layer, layer_class))
                return "vibrant-detached";
            unsigned aware = 1;
            if (!ca.aware_key || !filter_number(f, ca.aware_key, &v) || v != 1) {
                /* UIKit's popover/menu/sheet/edge shadows (-[_UIShadowView
                 * _updateShadowVisualStyling]) leave inputBackdropAware unset:
                 * the shadow image's alpha masks M(backdrop), composited over
                 * the backdrop. M's alpha row is ~0.2 on white, ~1 on black. */
                void *owner = GET(void *, layer, delegate);
                if (!(validate_only || (connected & CA_LAYER_VIBRANT_OVER)) || !ca.shadow_view ||
                    !is_kind(owner, ca.shadow_view))
                    return "vibrant-aware";
                aware = 2;
            }
            void *value =
                ca.matrix_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.matrix_key) : NULL;
            if (!decode_matrix(value, &matrix))
                return "vibrant-input-matrix";
            vibrant = f;
            p->backdrop_aware = aware;
        } else if (equal(type, "displacementMap") || (!backdrop && equal(type, "opacityPair"))) {
            /* iOS 26 UIKit Liquid Glass lens / Telegram 13.5 refraction filter:
             * non-destructive lens helper; accept cleanly as no-op in classic mode. */
            continue;
        } else if (!backdrop && !have_mult_filter && !vibrant && equal(type, "multiplyColor")) {
            if (n->has_shadow || n->source_atop || !ca.color_key)
                return "filter-order-or-type";
            float local_mult[4];
            void *col = ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.color_key);
            if (!col || (ca.cg_color_tid && ca.type_id(col) != ca.cg_color_tid) ||
                !read_color(col, local_mult))
                return "filter-multiply-color";
            if (n->count && local_mult[3] < 1.0f)
                return "filter-order-or-type";
            for (unsigned c = 0; c < 4; ++c)
                filter_mult[c] *= local_mult[c];
            if (n->count) {
                p->propagate_mult = 1;
                for (unsigned c = 0; c < 4; ++c)
                    p->child_mult[c] = local_mult[c];
            }
            have_mult_filter = 1;
        } else
            return "filter-order-or-type";
    }
    if (n->allow_raster && p->sigma > 0 && p->backing_scale > 0 &&
        p->sigma * p->backing_scale > 128.0f && p->sigma <= 256.0f) {
        /* Clamp iOS 26 thick-material backdrops (e.g. 45 pt dark edit menu
         * pill = 135 px @3x / 180 px @4x) to the 128 px GPU blur ceiling
         * instead of declining the whole frame in scanout mode. */
        p->sigma = 127.99f / p->backing_scale;
    }
    if (folded) {
        if (p->sigma * p->backing_scale > 128)
            return "blur-scale";
        const char *err = register_vibrant(&matrix, &p->folded_matrix);
        if (!err)
            err = solid_coverage(&p->folded_coverage);
        if (err)
            return err;
        backdrop_matrix = NULL; /* own background, contents and children paint above the filters */
    }
    if (have_mult_filter || p->has_mult) {
        for (unsigned c = 0; c < 4; ++c)
            p->rgba[c] *= filter_mult[c];
        if (have_mult_filter && !validate_only && !logged_mult_filter) {
            native_mult_filter_detail(layer, filter_mult);
            logged_mult_filter = 1;
        }
    }
    /* read_layer_mask / read_shadow may run displayIfNeeded, which can replace
     * layer.borderColor; retain n->border_color across them. */
    void *held_bcolor = (n->border_color && (p->need_layer_mask || n->has_shadow))
                            ? ca.retain(n->border_color)
                            : NULL;
    if (p->need_layer_mask) {
        const char *merr = read_layer_mask(layer, n, p);
        if (merr || p->mask_empty) {
            if (held_bcolor)
                ca.release(held_bcolor);
            return merr;
        }
    } else if (n->layer_mask && !validate_only && !logged_mask) {
        native_mask_detail(layer, n->layer_mask, 0, 0, 1);
        logged_mask = 1;
    }
    if (n->has_shadow) {
        const char *serr = read_shadow(layer, n, p);
        if (serr) {
            if (held_bcolor)
                ca.release(held_bcolor);
            return serr;
        }
    }
    const char *border_err = read_border(layer, n, p, filter_mult);
    if (held_bcolor)
        ca.release(held_bcolor);
    if (border_err)
        return border_err;
    if (n->continuous_radius) {
        if (!logged_corner) {
            corner_paint_detail(layer, n, p);
            logged_corner = 1;
        }
        if (n->continuous_clip && !p->need_layer_mask) {
            /* Rasterize only the path, in the output pixel grid. Moving by an
             * integer pixel reuses the same mask; fractional moves re-rasterize. */
            ca_rect d = p->target_box;
            double x = pixel_floor(d.x), y = pixel_floor(d.y);
            double w = -pixel_floor(-(d.x + d.w)) - x, h = -pixel_floor(-(d.y + d.h)) - y;
            double scale = p->backing_scale;
            ca_texture_key key = {.path_box = {(d.x - x) / scale, (d.y - y) / scale, n->bounds.w, n->bounds.h},
                                  .path_scale = scale, .continuous_radius = n->continuous_radius,
                                  .coverage = 1, .tint = {1, 1, 1, 1}, .multiply = {1, 1, 1, 1}};
            p->coverage_box = (ca_rect){x, y, w, h};
            if (n->allow_raster && n->bounds.w > 0 && n->bounds.h > 0 && d.w > 0 && d.h > 0) {
                /* Live mode (Astra #9): anchor continuous-clip mask in local pixels at
                 * stable intrinsic scale with zero phase so sliding AND 1.00->0.92
                 * scaling reuse the cached mask 100%, accounting for ceil padding. */
                double local_scale = stable_layer_scale(layer, scale);
                w = pixel_ceil(n->bounds.w * local_scale);
                h = pixel_ceil(n->bounds.h * local_scale);
                if ((!(w > 0 && h > 0 && w <= IW_SCENE_MAX_DIM && h <= IW_SCENE_MAX_DIM) ||
                     !backing_extent((size_t)w, (size_t)h)) &&
                    local_scale != scale) {
                    local_scale = scale;
                    w = pixel_ceil(n->bounds.w * local_scale);
                    h = pixel_ceil(n->bounds.h * local_scale);
                }
                if (!(w > 0 && h > 0 && w <= IW_SCENE_MAX_DIM && h <= IW_SCENE_MAX_DIM) ||
                    !backing_extent((size_t)w, (size_t)h))
                    return "continuous-clip-extent";
                key.path_box.x = key.path_box.y = 0;
                key.path_scale = local_scale;
                double cov_w = w * (d.w / (n->bounds.w * local_scale));
                double cov_h = h * (d.h / (n->bounds.h * local_scale));
                if (!__builtin_isfinite(cov_w) || !__builtin_isfinite(cov_h) || !(cov_w > 0 && cov_h > 0))
                    return "continuous-clip-extent";
                p->coverage_box = (ca_rect){d.x, d.y, cov_w, cov_h};
            } else if (!(w > 0 && h > 0 && w <= IW_SCENE_MAX_DIM && h <= IW_SCENE_MAX_DIM) ||
                       !backing_extent((size_t)w, (size_t)h)) {
                return "continuous-clip-extent";
            }
            if (validate_only)
                p->coverage_texture = 1;
            else {
                const char *err = texture(key, 0, (size_t)w, (size_t)h, &p->coverage_texture);
                if (err)
                    return err;
            }
        } else if (!n->continuous_clip && p->rgba[3] > 0 && n->bounds.w > 0 && n->bounds.h > 0) {
            double fill_scale = n->allow_raster ? stable_layer_scale(layer, p->backing_scale) : p->backing_scale;
            double w = n->bounds.w * fill_scale, h = n->bounds.h * fill_scale;
            size_t pw = (w > 0 && w <= IW_SCENE_MAX_DIM) ? (size_t)-pixel_floor(-w) : 0;
            size_t ph = (h > 0 && h <= IW_SCENE_MAX_DIM) ? (size_t)-pixel_floor(-h) : 0;
            if ((!pw || !ph || !backing_extent(pw, ph)) && fill_scale != p->backing_scale) {
                fill_scale = p->backing_scale;
                w = n->bounds.w * fill_scale;
                h = n->bounds.h * fill_scale;
                pw = (w > 0 && w <= IW_SCENE_MAX_DIM) ? (size_t)-pixel_floor(-w) : 0;
                ph = (h > 0 && h <= IW_SCENE_MAX_DIM) ? (size_t)-pixel_floor(-h) : 0;
            }
            if (!(w > 0 && h > 0 && w <= IW_SCENE_MAX_DIM && h <= IW_SCENE_MAX_DIM) ||
                !backing_extent(pw, ph))
                return "continuous-fill-extent";
            ca_texture_key key = {.path_box = {0, 0, n->bounds.w, n->bounds.h},
                                  .path_scale = fill_scale,
                                  .continuous_radius = n->continuous_radius,
                                  .multiply = {1, 1, 1, 1}};
            for (unsigned c = 0; c < 4; ++c)
                key.tint[c] = p->rgba[c];
            if (validate_only)
                p->background_texture = 1;
            else {
                const char *err = texture(key, 0, pw, ph, &p->background_texture);
                if (err)
                    return err;
            }
        }
    }
    if (p->has_saturation && !logged_blur) { filter_detail(layer); logged_blur=1; }
    if (n->native_shape) {
        if (!(cls_flags & CA_CLS_COMPUTED)) {
            uint32_t flags = CA_CLS_COMPUTED | CA_CLS_NATIVE_SHAPE | CA_CLS_ANY_SHAPE |
                             (backdrop ? CA_CLS_BACKDROP : 0) | layer_name_flags(layer, layer_class);
            store_class_flags(layer_class, flags);
            cls_flags = flags;
        }
        if (vibrant && (p->rgba[3] > 0 || p->background_texture || p->border_texture || p->shadow_texture))
            return "vibrant-leaf-layout";
        void *shape_csrc = n->content_pose ? n->content_pose : layer;
        void *shape_contents = GET(void *, shape_csrc, contents);
        if (shape_contents) {
            /* CAShapeLayer composites its path between its contents and its
             * first sublayer (UISelectionGrabber sets both). */
            if (vibrant || backdrop_matrix || n->source_atop || (have_mult_filter && filter_mult[3] < 1.0f))
                return "shape-plus-contents";
            ca_paint shape = *p;
            shape.texture = 0;
            const char *serr = read_shape(layer, n, &shape, filter_mult, 0);
            if (serr)
                return serr;
            serr = read_contents(layer, shape_csrc, n, cls_flags, shape_contents, p, 0, filter_mult);
            if (serr)
                return serr;
            p->shape_box = shape.shape_box;
            for (unsigned c = 0; c < 4; ++c)
                p->shape_rgba[c] = shape.shape_rgba[c];
            p->shape_texture = shape.texture;
            p->shape_over_contents = 1;
            return NULL;
        }
        const char *serr = read_shape(layer, n, p, filter_mult, vibrant != NULL);
        if (serr)
            return serr;
        if (vibrant) {
            if (!p->texture) {
                p->backdrop_aware = 0;
                return NULL;
            }
            if (!logged_vibrant) {
                vibrant_detail(layer, vibrant, 0, 0);
                logged_vibrant = 1;
            }
            return register_vibrant(&matrix, &p->vibrant_matrix);
        }
        if (have_mult_filter && filter_mult[3] < 1.0f) {
            unsigned prims = (unsigned)(p->rgba[3] > 0 || p->background_texture != 0) +
                             (unsigned)(p->texture != 0 || p->shape_rgba[3] > 0) +
                             (unsigned)(p->border_texture != 0);
            if (prims > 1)
                return "filter-order-or-type";
        }
        return NULL;
    }
    int special;
    if (cls_flags & CA_CLS_COMPUTED) {
        special = !!(cls_flags & CA_CLS_SPECIAL);
    } else {
        special = is_kind(layer, ca.tiles) || is_kind(layer, ca.transform_layer) || is_kind(layer, ca.metal) ||
                  (!backdrop && !n->is_portal && GET(unsigned char, layer_class, special) &&
                   layer_class != ca.window_layer && layer_class != ca.ca_window_layer);
        if (connected && !validate_only && layer_class) {
            uint32_t flags = CA_CLS_COMPUTED | (backdrop ? CA_CLS_BACKDROP : 0) |
                             (special ? CA_CLS_SPECIAL : 0) | (n->any_shape ? CA_CLS_ANY_SHAPE : 0) |
                             (n->is_portal ? CA_CLS_PORTAL : 0) | layer_name_flags(layer, layer_class);
            if (!special && (is_kind(layer, ca.text_layer) || is_kind(layer, ca.label_content)))
                flags |= CA_CLS_TEXT;
            store_class_flags(layer_class, flags);
            cls_flags = flags;
        }
    }
    int gradient = 0;
    if (special && ca.gradient_layer && !backdrop && !n->is_portal && !active_nf && !vibrant && !backdrop_matrix &&
        !have_mult_filter && !mat.flags && !n->source_atop && !native_gradient_off &&
        is_kind(layer, ca.gradient_layer)) {
        const char *gerr = read_gradient(layer, n, p);
        if (gerr)
            return gerr;
        gradient = 1;
        special = 0;
    }
    /* A Metal drawable may be presented independently or published as
     * CALayer.contents. In the latter case the normal image/IOSurface path
     * can compose it here. Never request a drawable or call display on the
     * app's behalf. A portal cannot mirror an independently presented layer. */
    if (special && (!n->allow_raster || scene.portal_depth || !is_kind(layer, ca.metal)))
        return "special-layer";
    /* 23G90 -displayIfNeeded first sends -needsDisplay. A clean layer keeps
     * the sublayer list read by read_node; a real display may replace it or
     * layer.filters (keep vibrant alive if we will log its details below). */
    int dirty = !special && GET(unsigned char, layer, needsDisplay);
    void *held_vibrant = (dirty && vibrant && !logged_vibrant) ? ca.retain(vibrant) : NULL;
    if (dirty) {
        if (layer_class == drawing_damage.cls && drawing_damage.installed)
            mark_drawing_dirty(layer);
        GET(void, layer, display);
    }
    const char *post_err = NULL;
    void *csrc = n->content_pose ? n->content_pose : layer;
    void *contents = GET(void *, csrc, contents);
    size_t count = n->count;
    if (dirty && (n->continuous_radius || vibrant || backdrop_matrix || n->source_atop || have_mult_filter)) {
        void *children = GET(void *, layer, subs);
        count = children ? GET(size_t, children, count) : 0;
    }
    if (n->continuous_clip && !n->clips) {
        if (contents || count) { post_err = "continuous-backdrop-changed"; goto paint_done; }
    }
    /* displayIfNeeded can install a backing. The clipped-leaf exception is
     * only for its background and must survive this second observation. */
    if (n->continuous_radius && n->clips && !n->continuous_clip) {
        if (contents || count) { post_err = "continuous-leaf-changed"; goto paint_done; }
    }
    if (vibrant && count) { post_err = "vibrant-leaf-changed"; goto paint_done; }
    if (n->source_atop &&
        (count > 1 ||
         (count == 1 && (contents || p->rgba[3] > 0 || p->background_texture || p->border_texture ||
                         p->shadow_texture)))) {
        post_err = "source-atop-leaf";
        goto paint_done;
    }
    if (backdrop_matrix && count) { post_err = "filter-order-or-type"; goto paint_done; }
    if (have_mult_filter && count && (filter_mult[3] < 1.0f || !n->count)) {
        post_err = "filter-order-or-type";
        goto paint_done;
    }
    if (gradient && contents) {
        post_err = "special-layer";
        goto paint_done;
    }
    if (contents) {
        if (backdrop_matrix) { post_err = "filter-order-or-type"; goto paint_done; }
        if (vibrant && p->rgba[3] != 0) { post_err = "vibrant-leaf-layout"; goto paint_done; }
        post_err = read_contents(layer, csrc, n, cls_flags, contents, p, vibrant != NULL, filter_mult);
        if (post_err)
            goto paint_done;
        if (vibrant) {
            if (!p->texture) {
                /* Proven zero alpha coverage (e.g. transparent drawing mask):
                 * mix(B, M(B), 0) == B, emit 0 vibrant draws (Astra #16). */
                p->backdrop_aware = 0;
                goto paint_done;
            }
            p->vibrant_alpha = 1.0f;
            if (!logged_vibrant) {
                vibrant_detail(layer, vibrant, 0, 0);
                logged_vibrant = 1;
            }
            post_err = register_vibrant(&matrix, &p->vibrant_matrix);
            goto paint_done;
        }
    }
    if (have_mult_filter && filter_mult[3] < 1.0f) {
        unsigned prims = (unsigned)(p->rgba[3] > 0 || p->background_texture != 0) +
                         (unsigned)(p->texture != 0) +
                         (unsigned)(p->border_texture != 0);
        if (prims > 1) { post_err = "filter-order-or-type"; goto paint_done; }
    }
    if (vibrant) {
        if (!(p->rgba[3] > 0)) {
            if (n->allow_raster && !p->shadow_texture && !p->border_texture &&
                !p->backdrop_material && !p->background_texture && !mat.flags) {
                /* Proven clear undecorated vibrant leaf in live mode (Astra #16):
                 * distinguish known-clear leaf from unresolved text backing. */
                int is_text = (cls_flags & CA_CLS_COMPUTED) ? !!(cls_flags & CA_CLS_TEXT)
                                                            : (is_kind(layer, ca.text_layer) || is_kind(layer, ca.label_content));
                void *delegate = !is_text ? GET(void *, layer, delegate) : NULL;
                int has_label_text = delegate && delegate_is_label(delegate) &&
                                     (GET(void *, delegate, text) || GET(void *, delegate, richText));
                if (!is_text && !has_label_text) {
                    p->backdrop_aware = 0;
                    goto paint_done;
                }
            }
            post_err = "vibrant-coverage";
            goto paint_done;
        }
        if ((post_err = solid_coverage(&p->texture)))
            goto paint_done;
        p->uv = (ca_rect){0, 0, 1, 1};
        p->image_box = (ca_rect){0, 0, 1, 1};
        p->vibrant_alpha = p->rgba[3];
        p->rgba[0] = p->rgba[1] = p->rgba[2] = p->rgba[3] = 0;
        if (!logged_vibrant) {
            vibrant_detail(layer, vibrant, 0, 0);
            logged_vibrant = 1;
        }
        post_err = register_vibrant(&matrix, &p->vibrant_matrix);
        goto paint_done;
    }
    if (backdrop_matrix) {
        if (p->sigma > 0 && p->sigma * p->backing_scale > 128) { post_err = "blur-scale"; goto paint_done; }
        if ((post_err = solid_coverage(&p->texture)))
            goto paint_done;
        p->uv = (ca_rect){0, 0, 1, 1};
        p->image_box = (ca_rect){0, 0, 1, 1};
        p->vibrant_alpha = 1.0f;
        p->backdrop_color_matrix = 1;
        post_err = register_vibrant(&matrix, &p->vibrant_matrix);
        goto paint_done;
    }
    if (!contents && !n->count) {
        int is_text = (cls_flags & CA_CLS_COMPUTED) ? !!(cls_flags & CA_CLS_TEXT)
                                                    : (is_kind(layer, ca.text_layer) || is_kind(layer, ca.label_content));
        if (is_text) { post_err = "missing-text-backing"; goto paint_done; }
        void *delegate = GET(void *, layer, delegate);
        if (delegate && delegate_is_label(delegate) &&
            (GET(void *, delegate, text) || GET(void *, delegate, richText))) {
            post_err = "missing-text-backing";
            goto paint_done;
        }
    }
    if (n->allow_raster && mat.flags) {
        /* Live mode (Astra #10): quantize animated backdrop scalars to 1/32 steps
         * so material transitions reuse table entries instead of exhausting the
         * 64-entry session table and tearing down the helper connection. */
        if (mat.flags & IW_MAT_LUMA_CURVE) {
            mat.luma_amount = quantize_32nd(mat.luma_amount);
            if (mat.luma_amount == 0.0f) {
                mat.flags &= ~IW_MAT_LUMA_CURVE;
                mat.luma_values[0] = mat.luma_values[1] = mat.luma_values[2] = mat.luma_values[3] = 0.0f;
            }
        }
        if (mat.flags & IW_MAT_SATURATE) {
            mat.saturation = quantize_32nd(mat.saturation);
            if (mat.saturation == 1.0f)
                mat.flags &= ~IW_MAT_SATURATE;
        }
        if (mat.flags & IW_MAT_BRIGHTNESS) {
            mat.brightness = quantize_32nd(mat.brightness);
            if (mat.brightness == 0.0f)
                mat.flags &= ~IW_MAT_BRIGHTNESS;
        }
    }
    if (mat.flags) {
        if (p->sigma > 0 && p->sigma * p->backing_scale > 128) { post_err = "blur-scale"; goto paint_done; }
        if (!logged_material) {
            filter_detail(layer);
            logged_material = 1;
        }
        post_err = register_material(&mat, &p->backdrop_material);
    }
paint_done:
    if (held_vibrant)
        ca.release(held_vibrant);
    return post_err;
}

static size_t append(char *buf, size_t pos, size_t cap, const char *s) {
    while (s && *s && pos + 1 < cap)
        buf[pos++] = *s++;
    return pos;
}
static size_t number(char *buf, size_t pos, size_t cap, unsigned value) {
    char rev[12];
    unsigned used = 0;
    do {
        rev[used++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (used && pos + 1 < cap)
        buf[pos++] = rev[--used];
    return pos;
}

static size_t milli(char *line,size_t n,size_t cap,double v) {
    if (!(v>=-1000000 && v<=1000000)) return append(line,n,cap,"other");
    if (v<0) { n=append(line,n,cap,"-"); v=-v; }
    return number(line,n,cap,(unsigned)(v*1000+.5));
}

static void drawing_mask_detail(unsigned kind, void *image, size_t w, size_t h, double scale,
                                int has_color, const char *result) {
    /* Log only fixed source/paint categories, dimensions, and CG metadata.
     * No strings from the app, texels, sample counts or content hashes. */
    unsigned outcome = equal(result, "preflight") ? 0 : equal(result, "texture") ? 1 :
                       equal(result, "empty") ? 2 : 3;
    unsigned flag = 1u << (8 * kind + 4 * has_color + outcome);
    if (logged_drawing_masks & flag)
        return;
    logged_drawing_masks |= flag;
    char line[320];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] drawing-mask kind=");
    static const char *const kinds[] = {"CGImage", "CABackingStore", "CATintedImage", "_SwiftUIProxyImage"};
    pos = append(line, pos, sizeof(line), kind < 4 ? kinds[kind] : "other");
    pos = append(line, pos, sizeof(line), " mask=1 alphaInfo=");
    pos = ca.alpha_info ? number(line, pos, sizeof(line), ca.alpha_info(image)) : append(line, pos, sizeof(line), "unknown");
    pos = append(line, pos, sizeof(line), " bpc=");
    pos = ca.bits_per_component ? number(line, pos, sizeof(line), (unsigned)ca.bits_per_component(image)) : append(line, pos, sizeof(line), "unknown");
    const double *decode = ca.decode ? ca.decode(image) : NULL; /* exactly one pair on a CG mask */
    const char *mode = !ca.decode ? "unknown" : !decode ? "default" :
                       decode[0] == 0 && decode[1] == 1 ? "0:1" :
                       decode[0] == 1 && decode[1] == 0 ? "1:0" : "other";
    pos = append(line, pos, sizeof(line), " decode=");
    pos = append(line, pos, sizeof(line), mode);
    pos = append(line, pos, sizeof(line), " size=");
    pos = number(line, pos, sizeof(line), (unsigned)w);
    pos = append(line, pos, sizeof(line), "x");
    pos = number(line, pos, sizeof(line), (unsigned)h);
    pos = append(line, pos, sizeof(line), " scale1000=");
    pos = milli(line, pos, sizeof(line), scale);
    pos = append(line, pos, sizeof(line), has_color ? " paint=contentsMultiplyColor" : " paint=drawInContext");
    pos = append(line, pos, sizeof(line), " result=");
    pos = append(line, pos, sizeof(line), result);
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

/* Log only the ObjC class name, CFTypeID + static CF type description, fixed
 * swizzle/multiply categories and basic layer geometry. Never call arbitrary
 * -description methods or print app strings or pixel data. */
static void contents_type_detail(void *layer, const ca_node *n, void *contents, size_t cf_type,
                                 int swizzle_mode, int has_mult) {
    char line[320];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] contents-type class=");
    pos = append(line, pos, sizeof(line), ca.class_name(contents));
    pos = append(line, pos, sizeof(line), " cfType=");
    pos = number(line, pos, sizeof(line), (unsigned)cf_type);
    char cfbuf[64];
    const char *cf_desc = "unknown";
    if (ca.type_id_desc && ca.cf_cstr) {
        void *desc = ca.type_id_desc(cf_type);
        if (desc) {
            if (ca.cf_cstr(desc, cfbuf, (ptrdiff_t)sizeof(cfbuf), 0x08000100)) {
                cfbuf[sizeof(cfbuf) - 1] = 0;
                for (size_t i = 0; cfbuf[i]; ++i) {
                    unsigned char ch = (unsigned char)cfbuf[i];
                    if (ch < 0x21 || ch >= 0x7f) {
                        cfbuf[i] = 0;
                        break;
                    }
                }
                cf_desc = cfbuf[0] ? cfbuf : "empty";
            }
            ca.release(desc);
        } else
            cf_desc = "none";
    }
    pos = append(line, pos, sizeof(line), " cfDesc=");
    pos = append(line, pos, sizeof(line), cf_desc);
    pos = append(line, pos, sizeof(line), " swizzle=");
    pos = append(line, pos, sizeof(line), swizzle_mode == 0 ? "RGBA" : swizzle_mode == 1 ? "AAAA" : "other");
    pos = append(line, pos, sizeof(line), " mult=");
    pos = number(line, pos, sizeof(line), (unsigned)has_mult);
    pos = append(line, pos, sizeof(line), " bounds1000=");
    pos = milli(line, pos, sizeof(line), n->bounds.w);
    pos = append(line, pos, sizeof(line), "x");
    pos = milli(line, pos, sizeof(line), n->bounds.h);
    pos = append(line, pos, sizeof(line), " scale1000=");
    pos = milli(line, pos, sizeof(line), GET(double, layer, scale));
    pos = append(line, pos, sizeof(line), " kids=");
    pos = number(line, pos, sizeof(line), (unsigned)n->count);
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static void proxy_image_detail(int swizzle_mode, int is_mask, int has_mult, size_t w, size_t h,
                               void *layer, const char *result) {
    unsigned outcome = equal(result, "preflight") ? 0 : equal(result, "texture") ? 1 : 2;
    unsigned sw = swizzle_mode == 1 ? 1u : 0u;
    unsigned flag = 1u << (3u * (4u * sw + 2u * (unsigned)!!is_mask + (unsigned)!!has_mult) + outcome);
    if (logged_proxy_images & flag)
        return;
    logged_proxy_images |= flag;
    double scale = GET(double, layer, scale);
    char line[256];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] proxy-image swizzle=");
    pos = append(line, pos, sizeof(line), swizzle_mode == 0 ? "RGBA" : swizzle_mode == 1 ? "AAAA" : "other");
    pos = append(line, pos, sizeof(line), " mask=");
    pos = number(line, pos, sizeof(line), (unsigned)!!is_mask);
    pos = append(line, pos, sizeof(line), " mult=");
    pos = number(line, pos, sizeof(line), (unsigned)!!has_mult);
    pos = append(line, pos, sizeof(line), " size=");
    pos = number(line, pos, sizeof(line), (unsigned)w);
    pos = append(line, pos, sizeof(line), "x");
    pos = number(line, pos, sizeof(line), (unsigned)h);
    pos = append(line, pos, sizeof(line), " scale1000=");
    pos = milli(line, pos, sizeof(line), scale);
    pos = append(line, pos, sizeof(line), " result=");
    pos = append(line, pos, sizeof(line), result);
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static void nine_slice_detail(void *layer, const ca_node *n, size_t w, size_t h, const char *result) {
    unsigned outcome = equal(result, "preflight") ? 0 : equal(result, "texture") ? 1 : 2;
    unsigned flag = 1u << outcome;
    if (logged_nine_slice & flag)
        return;
    logged_nine_slice |= flag;
    char line[320];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] nine-slice owner=");
    void *owner = GET(void *, layer, delegate);
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    pos = append(line, pos, sizeof(line), " size=");
    pos = number(line, pos, sizeof(line), (unsigned)w);
    pos = append(line, pos, sizeof(line), "x");
    pos = number(line, pos, sizeof(line), (unsigned)h);
    pos = append(line, pos, sizeof(line), " scale1000=");
    pos = milli(line, pos, sizeof(line), GET(double, layer, scale));
    pos = append(line, pos, sizeof(line), " bounds1000=");
    pos = milli(line, pos, sizeof(line), n->bounds.w);
    pos = append(line, pos, sizeof(line), "x");
    pos = milli(line, pos, sizeof(line), n->bounds.h);
    ca_rect c = GET(ca_rect, layer, center);
    pos = append(line, pos, sizeof(line), " center1000=");
    double cv[4] = {c.x, c.y, c.w, c.h};
    for (unsigned i = 0; i < 4; ++i) {
        if (i)
            pos = append(line, pos, sizeof(line), ",");
        pos = milli(line, pos, sizeof(line), cv[i]);
    }
    void *scaling = GET(void *, layer, contentsScaling);
    const char *sc = !scaling ? "stretch"
                     : is_kind(scaling, ca.string_class)
                         ? (equal(str(scaling), "stretch") ? "stretch"
                            : equal(str(scaling), "repeat") ? "repeat" : "other")
                         : "other";
    pos = append(line, pos, sizeof(line), " scaling=");
    pos = append(line, pos, sizeof(line), sc);
    pos = append(line, pos, sizeof(line), " literal=");
    pos = number(line, pos, sizeof(line), GET(unsigned char, layer, literalContentsCenter));
    pos = append(line, pos, sizeof(line), " result=");
    pos = append(line, pos, sizeof(line), result);
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static void text_tile_detail(void *layer, void *contents, void *image, void *surface, void *tint,
                             const ca_node *node) {
    int tiler = GET(void *, layer, cls) == ca.text_tiler;
    void *tiles = tiler ? GET(void *, layer, textTiles) : NULL;
    size_t count = GET(size_t, tiles, count);
    char line[480];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] text-tile contentsClass=");
    n = append(line, n, sizeof(line), ca.class_name(contents));
    n = append(line, n, sizeof(line), " kind=");
    const char *kind = is_kind(contents, ca.tinted)                   ? "tinted"
                       : ca.type_id(contents) == ca.back_type()       ? "store"
                       : ca.type_id(contents) == ca.ca_surface_type() ? "CAIOSurface"
                                                                      : "other";
    n = append(line, n, sizeof(line), kind);
    if (!is_kind(contents, ca.tinted)) {
        n = append(line, n, sizeof(line), " cfType=");
        n = number(line, n, sizeof(line), (unsigned)ca.type_id(contents));
    }
    n = append(line, n, sizeof(line), " imageClass=");
    n = append(line, n, sizeof(line), image ? ca.class_name(image) : "none");
    n = append(line, n, sizeof(line), " surface=");
    n = number(line, n, sizeof(line), !!surface);
    n = append(line, n, sizeof(line), " tint=");
    n = number(line, n, sizeof(line), !!tint);
    n = append(line, n, sizeof(line), " tiling=");
    n = number(line, n, sizeof(line), tiler ? GET(unsigned char, layer, usesTiles) : 0);
    n = append(line, n, sizeof(line), " tiles=");
    n = number(line, n, sizeof(line), (unsigned)count);
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)node->count);
    if (count) {
        n = append(line, n, sizeof(line), " firstTileClass=");
        n = append(line, n, sizeof(line), ca.class_name(child_at(tiles, 0)));
    }
    n = append(line, n, sizeof(line), " needsDisplay=");
    n = number(line, n, sizeof(line), GET(unsigned char, layer, needsDisplay));
    n = append(line, n, sizeof(line), " clips=");
    n = number(line, n, sizeof(line), GET(unsigned char, layer, clips));
    n = append(line, n, sizeof(line), " bounds1000=");
    double b[] = {node->bounds.x, node->bounds.y, node->bounds.w, node->bounds.h};
    for (unsigned j = 0; j < 4; ++j) {
        if (j)
            n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), b[j]);
    }
    n = append(line, n, sizeof(line), " scale1000=");
    n = milli(line, n, sizeof(line), GET(double, layer, scale));
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void corner_paint_detail(void *layer, const ca_node *node, const ca_paint *paint) {
    char line[256];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] continuous-fill owner=");
    void *owner = GET(void *, layer, delegate);
    n = append(line, n, sizeof(line), owner ? ca.class_name(owner) : "none");
    n = append(line, n, sizeof(line), " rgba1000=");
    for (unsigned c = 0; c < 4; ++c) {
        if (c)
            n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), paint->rgba[c]);
    }
    n = append(line, n, sizeof(line), " opacity1000=");
    n = milli(line, n, sizeof(line), node->opacity);
    n = append(line, n, sizeof(line), " radius1000=");
    n = milli(line, n, sizeof(line), node->continuous_radius);
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)node->count);
    n = append(line, n, sizeof(line), (node->continuous_clip || paint->rgba[3] > 0) ? " coverage=native-path" : " coverage=empty");
    n = append(line, n, sizeof(line), node->continuous_clip ? " clip=subtree" : node->clips ? " clip=on-empty-leaf" : " clip=off");
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void corner_radii_detail(void *layer, const ca_node *node, const char *curve) {
    char line[256];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] corner-radii owner=");
    void *owner = GET(void *, layer, delegate);
    n = append(line, n, sizeof(line), owner ? ca.class_name(owner) : "none");
    n = append(line, n, sizeof(line), " curve=");
    n = append(line, n, sizeof(line), curve ? curve : "none");
    n = append(line, n, sizeof(line), " mask=");
    n = number(line, n, sizeof(line), node->corner_mask);
    n = append(line, n, sizeof(line), " radius1000=");
    n = milli(line, n, sizeof(line), node->radius);
    n = append(line, n, sizeof(line), " clips=");
    n = number(line, n, sizeof(line), node->clips);
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)node->count);
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void shape_detail(void *layer) {
    void *path = GET(void *, layer, path);
    ca_rect box = {0};
    const char *kind = "none";
    if (path) {
        if (ca.path_empty(path))
            kind = "empty";
        else if (ca.path_rect(path, &box))
            kind = "rect";
        else {
            box = ca.path_bounds(path);
            kind = "vector";
        }
    }
    char line[240];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] native-shape path=");
    n = append(line, n, sizeof(line), kind);
    n = append(line, n, sizeof(line), " fill=");
    n = number(line, n, sizeof(line), !!GET(void *, layer, fillColor));
    n = append(line, n, sizeof(line), " rule=");
    n = append(line, n, sizeof(line), str(GET(void *, layer, fillRule)));
    n = append(line, n, sizeof(line), " stroke=");
    n = number(line, n, sizeof(line), !!GET(void *, layer, strokeColor));
    n = append(line, n, sizeof(line), " lineWidth1000=");
    n = milli(line, n, sizeof(line), GET(double, layer, lineWidth));
    n = append(line, n, sizeof(line), " pathSize1000=");
    n = milli(line, n, sizeof(line), box.w);
    n = append(line, n, sizeof(line), "x");
    n = milli(line, n, sizeof(line), box.h);
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void multiply_detail(void *layer, const float rgba[4]) {
    char line[160];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] native-multiply layer=");
    n = append(line, n, sizeof(line), ca.class_name(layer));
    n = append(line, n, sizeof(line), " rgba1000=");
    for (unsigned i = 0; i < 4; ++i) {
        if (i)
            n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), rgba[i]);
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void image_detail(void *layer,size_t w,size_t h,ca_rect box) {
    char line[360]; size_t n=append(line,0,sizeof(line),"[ca-layers] native-image layer=");
    n=append(line,n,sizeof(line),ca.class_name(layer));
    n=append(line,n,sizeof(line)," gravity="); n=append(line,n,sizeof(line),str(GET(void *,layer,gravity)));
    n=append(line,n,sizeof(line)," pixels="); n=number(line,n,sizeof(line),(unsigned)w);
    n=append(line,n,sizeof(line),"x"); n=number(line,n,sizeof(line),(unsigned)h);
    n=append(line,n,sizeof(line)," contentsScale1000="); n=milli(line,n,sizeof(line),GET(double,layer,scale));
    ca_rect rects[]={GET(ca_rect,layer,bounds),GET(ca_rect,layer,rect),GET(ca_rect,layer,center),box};
    const char *labels[]={" bounds1000="," contentsRect1000="," contentsCenter1000="," imageBox1000="};
    for (unsigned i=0;i<4;++i) {
        ca_rect r=rects[i];
        n=append(line,n,sizeof(line),labels[i]);
        double coords[]={r.x,r.y,r.w,r.h};
        for (unsigned j=0;j<4;++j) { if (j) n=append(line,n,sizeof(line),","); n=milli(line,n,sizeof(line),coords[j]); }
    }
    line[n++]='\n'; sys_write(2,line,n);
}

static int matrix_identity(const ca_color_matrix *matrix) {
    for (unsigned i = 0; i < 20; ++i)
        if (matrix->coeff[i] != (i % 6 == 0 ? 1.f : 0.f))
            return 0;
    return 1;
}
static size_t hex32(char *s, size_t n, size_t cap, uint32_t value) {
    const char *digits = "0123456789abcdef";
    for (int i = 7; i >= 0 && n + 1 < cap; --i)
        s[n++] = digits[(value >> (i * 4)) & 15];
    return n;
}

/* Diagnostic only. In particular, identity input does not prove identity
 * compositing: the distinct vibrantColorMatrix function samples underlying
 * content too. No arbitrary KVC value/description or app string is printed. */
static void vibrant_detail(void *layer, void *filter, unsigned index, int background) {
    char line[800];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] vibrant list=");
    n = append(line, n, sizeof(line), background ? "backgroundFilters" : "filters");
    n = append(line, n, sizeof(line), " index=");
    n = number(line, n, sizeof(line), index);
    void *value =
        ca.matrix_key ? ((void *(*)(void *, void *, void *))ca.msg)(filter, sel.value, ca.matrix_key) : NULL;
    n = append(line, n, sizeof(line), " matrixValueClass=");
    n = append(line, n, sizeof(line), value ? ca.class_name(value) : "none");
    if (is_kind(value, ca.value_class) &&
        equal(GET(const char *, value, objcType), "{CAColorMatrix=ffffffffffffffffffff}")) {
        ca_color_matrix m = GET(ca_color_matrix, value, matrixValue);
        unsigned finite = 1;
        n = append(line, n, sizeof(line), " matrixF32Bits=");
        for (unsigned i = 0; i < 20; ++i) {
            uint32_t bits;
            memcpy(&bits, &m.coeff[i], sizeof(bits));
            if (i)
                n = append(line, n, sizeof(line), i % 5 ? "," : "/");
            n = hex32(line, n, sizeof(line), bits);
            if (!__builtin_isfinite(m.coeff[i]))
                finite = 0;
        }
        n = append(line, n, sizeof(line), " finite=");
        n = number(line, n, sizeof(line), finite);
        n = append(line, n, sizeof(line), " identity=");
        n = number(line, n, sizeof(line), matrix_identity(&m));
    } else
        n = append(line, n, sizeof(line), " matrix=unavailable");
    void *aware =
        ca.aware_key ? ((void *(*)(void *, void *, void *))ca.msg)(filter, sel.value, ca.aware_key) : NULL;
    n = append(line, n, sizeof(line), " inputBackdropAware=");
    if (!aware)
        n = append(line, n, sizeof(line), "unset(default0)");
    else if (is_kind(aware, ca.number_class)) {
        double v = GET(double, aware, number);
        n = append(line, n, sizeof(line), v == 0 ? "0" : v == 1 ? "1" : "nonboolean");
    } else
        n = append(line, n, sizeof(line), "unknown");
    n = append(line, n, sizeof(line), " precedingPaint=");
    n = number(line, n, sizeof(line), scene.header.count ? scene.header.count : scene.preceding_paint);
    n = append(line, n, sizeof(line), " precedingBackdrop=");
    n = number(line, n, sizeof(line), scene.backdrops);
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)GET(size_t, GET(void *, layer, subs), count));
    n = append(line, n, sizeof(line), " contents=");
    void *contents = GET(void *, layer, contents);
    n = append(line, n, sizeof(line), contents ? ca.class_name(contents) : "none");
    void *parent = GET(void *, layer, parent);
    n = append(line, n, sizeof(line), " parent=");
    n = append(line, n, sizeof(line), parent ? ca.class_name(parent) : "none");
    unsigned depth = 0;
    for (unsigned step = 1; parent && step <= 64; ++step) {
        if (is_kind(parent, ca.backdrop)) {
            depth = step;
            break;
        }
        parent = GET(void *, parent, parent);
    }
    n = append(line, n, sizeof(line), " ancestorBackdropDepth=");
    n = number(line, n, sizeof(line), depth);
    ca_rect bounds = GET(ca_rect, layer, bounds);
    n = append(line, n, sizeof(line), " size1000=");
    n = milli(line, n, sizeof(line), bounds.w);
    n = append(line, n, sizeof(line), "x");
    n = milli(line, n, sizeof(line), bounds.h);
    n = append(line, n, sizeof(line), " opacity1000=");
    n = milli(line, n, sizeof(line), GET(float, layer, opacity));
    line[n++] = '\n';
    sys_write(2, line, n);
}

/* Only framework class/filter type names and numeric filter metadata. Never
 * ask an arbitrary object for its description or print attributed strings. */
static void filter_detail(void *layer) {
    char line[720];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] detail owner=");
    void *owner = GET(void *, layer, delegate);
    n = append(line, n, sizeof(line), owner ? ca.class_name(owner) : "none");
    void *comp = GET(void *, layer, composite);
    n = append(line, n, sizeof(line), " compositePresent=");
    n = number(line, n, sizeof(line), !!comp);
    if (comp) {
        n = append(line, n, sizeof(line), " compositeClass=");
        n = append(line, n, sizeof(line), ca.class_name(comp));
        int filter = is_kind(comp, ca.filter_class), string = is_kind(comp, ca.string_class);
        n = append(line, n, sizeof(line), " representation=");
        n = append(line, n, sizeof(line), filter ? "CAFilter" : string ? "NSString" : "unknown");
        const char *type = filter_type(comp);
        n = append(line, n, sizeof(line), " operator=");
        n = append(line, n, sizeof(line), type ? type : "(none)");
        if (filter) {
            n = append(line, n, sizeof(line), " zeroAtom=");
            n = number(line, n, sizeof(line), ca.empty_atom && GET(void *, comp, type) == ca.empty_atom);
            n = append(line, n, sizeof(line), " enabled=");
            n = number(line, n, sizeof(line), GET(unsigned char, comp, enabled));
            const char *name = str(GET(void *, comp, name));
            /* Log only known operator aliases, never an app-defined filter name. */
            int known = equal(name, "multiplyBlendMode") || equal(name, "overlayBlendMode") ||
                        equal(name, "sourceOver") || equal(name, "plusL") || equal(name, "plusD");
            n = append(line, n, sizeof(line), " name=");
            n = append(line, n, sizeof(line), known ? name : name ? "(custom)" : "(none)");
        }
        ca_rect frame = GET(ca_rect, layer, frame), bounds = GET(ca_rect, layer, bounds);
        n = append(line, n, sizeof(line), " frame1000=");
        double f[] = {frame.x, frame.y, frame.w, frame.h};
        for (unsigned i = 0; i < 4; ++i) {
            if (i)
                n = append(line, n, sizeof(line), ",");
            n = milli(line, n, sizeof(line), f[i]);
        }
        n = append(line, n, sizeof(line), " bounds1000=");
        double b[] = {bounds.x, bounds.y, bounds.w, bounds.h};
        for (unsigned i = 0; i < 4; ++i) {
            if (i)
                n = append(line, n, sizeof(line), ",");
            n = milli(line, n, sizeof(line), b[i]);
        }
        float rgba[4] = {0};
        int ok = read_color(GET(void *, layer, bg), rgba);
        n = append(line, n, sizeof(line), " bgAlpha1000=");
        n = ok ? milli(line, n, sizeof(line), rgba[3]) : append(line, n, sizeof(line), "unknown");
        n = append(line, n, sizeof(line), " opacity1000=");
        n = milli(line, n, sizeof(line), GET(float, layer, opacity));
        n = append(line, n, sizeof(line), " contents=");
        n = number(line, n, sizeof(line), !!GET(void *, layer, contents));
        n = append(line, n, sizeof(line), " kids=");
        n = number(line, n, sizeof(line), (unsigned)GET(size_t, GET(void *, layer, subs), count));
    }
    if (is_kind(layer, ca.backdrop)) {
        n = append(line, n, sizeof(line), " captureOnly=");
        n = number(line, n, sizeof(line), GET(unsigned char, layer, captureOnly));
        double zoom = GET(double, layer, zoom);
        n = append(line, n, sizeof(line), " zoom1000=");
        if (zoom >= 0 && zoom < 100)
            n = number(line, n, sizeof(line), (unsigned)(zoom * 1000));
        else
            n = append(line, n, sizeof(line), "other");
    }
    void *arrays[] = {GET(void *, layer, filters), GET(void *, layer, bgFilters)};
    for (unsigned j = 0; j < 2; ++j) {
        n = append(line, n, sizeof(line), j ? " bgFilters=" : " filters=");
        size_t count = GET(size_t, arrays[j], count);
        for (size_t i = 0; i < count && i < 12; ++i) {
            void *f = child_at(arrays[j], i);
            if (i)
                n = append(line, n, sizeof(line), ",");
            if (!is_kind(f, ca.filter_class)) {
                n = append(line, n, sizeof(line), ca.class_name(f));
                continue;
            }
            const char *name = str(GET(void *, f, type));
            if (equal(name, "vibrantColorMatrix"))
                vibrant_detail(layer, f, (unsigned)i, j);
            n = append(line, n, sizeof(line), name);
            n = append(line, n, sizeof(line), GET(unsigned char, f, enabled) ? ":on" : ":off");
            if (equal(name, "gaussianBlur") || equal(name, "variableBlur") || equal(name, "colorSaturate")) {
                int sat = equal(name, "colorSaturate");
                double value;
                n = append(line, n, sizeof(line), sat ? ":amount1000=" : ":radius1000=");
                if (filter_number(f, sat ? ca.amount_key : ca.radius_key, &value) && value >= 0 &&
                    value < 65536)
                    n = number(line, n, sizeof(line), (unsigned)(value * 1000));
                else
                    n = append(line, n, sizeof(line), "unset");
            } else if (equal(name, "colorBrightness")) {
                double value;
                n = append(line, n, sizeof(line), ":amount1000=");
                if (filter_number(f, ca.amount_key, &value))
                    n = milli(line, n, sizeof(line), value);
                else
                    n = append(line, n, sizeof(line), "unset");
            } else if (equal(name, "colorMatrix")) {
                ca_color_matrix m;
                void *value =
                    ca.matrix_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.matrix_key) : NULL;
                if (decode_matrix(value, &m)) {
                    n = append(line, n, sizeof(line), ":matrix1000=");
                    for (unsigned k = 0; k < 20; ++k) {
                        if (k)
                            n = append(line, n, sizeof(line), k % 5 ? "," : "/");
                        n = milli(line, n, sizeof(line), m.coeff[k]);
                    }
                } else {
                    n = append(line, n, sizeof(line), ":matrix=unset");
                }
            } else if (equal(name, "luminanceCurveMap")) {
                double value;
                n = append(line, n, sizeof(line), ":amount1000=");
                if (filter_number(f, ca.amount_key, &value))
                    n = milli(line, n, sizeof(line), value);
                else
                    n = append(line, n, sizeof(line), "unset");
                void *vals = ca.values_key ? ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.values_key)
                                           : NULL;
                n = append(line, n, sizeof(line), ":valuesClass=");
                n = append(line, n, sizeof(line), vals ? ca.class_name(vals) : "none");
                if (is_kind(vals, ca.array_class)) {
                    size_t vc = GET(size_t, vals, count);
                    n = append(line, n, sizeof(line), ":valuesCount=");
                    n = number(line, n, sizeof(line), (unsigned)vc);
                    if (vc) {
                        n = append(line, n, sizeof(line), ":values1000=");
                        for (size_t k = 0; k < vc && k < 4; ++k) {
                            if (k)
                                n = append(line, n, sizeof(line), "/");
                            void *item = child_at(vals, k);
                            if (is_kind(item, ca.number_class))
                                n = milli(line, n, sizeof(line), GET(double, item, number));
                            else
                                n = append(line, n, sizeof(line), "nonnum");
                        }
                    }
                }
            } else if (equal(name, "multiplyColor") && ca.color_key) {
                void *col = ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.color_key);
                float rgba[4] = {0};
                if (col && (!ca.cg_color_tid || ca.type_id(col) == ca.cg_color_tid) && read_color(col, rgba)) {
                    n = append(line, n, sizeof(line), ":rgba1000=");
                    for (unsigned c = 0; c < 4; ++c) {
                        if (c)
                            n = append(line, n, sizeof(line), ",");
                        n = milli(line, n, sizeof(line), rgba[c]);
                    }
                } else {
                    n = append(line, n, sizeof(line), ":color=unset");
                }
            }
        }
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

static size_t append_sanitized_keypath(char *line, size_t n, size_t cap, const char *path) {
    if (!path)
        return append(line, n, cap, "(none)");
    if (!path[0])
        return append(line, n, cap, "(empty)");
    unsigned i = 0;
    for (; path[i] && i < 48; ++i) {
        char c = path[i];
        int safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (n + 1 < cap)
            line[n++] = safe ? c : '?';
    }
    if (path[i])
        n = append(line, n, cap, "..");
    return n;
}

/* Log animation classes and sanitized ASCII keyPaths (up to 48 safe chars)
 * so every live presentation-animation decline names the exact property. */
static void animation_detail(void *layer) {
    void *keys = GET(void *, layer, animations);
    size_t count = keys ? GET(size_t, keys, count) : 0;
    char line[480];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] animations count=");
    n = number(line, n, sizeof(line), (unsigned)count);
    for (size_t i = 0; i < count && i < 8; ++i) {
        void *anim = ((void *(*)(void *, void *, void *))ca.msg)(layer, sel.animForKey, child_at(keys, i));
        n = append(line, n, sizeof(line), i ? "," : " list=");
        n = append(line, n, sizeof(line), anim ? ca.class_name(anim) : "nil");
        if (!anim || !is_kind(anim, ca.property_animation))
            continue;
        const char *path = str(GET(void *, anim, keyPath));
        n = append(line, n, sizeof(line), ":");
        n = append_sanitized_keypath(line, n, sizeof(line), path);
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

/* Which scalar made a layer's geometry undrawable: model and in-flight
 * opacity, frame, bounds and transform scale. Once per class. */
static void geometry_detail(void *layer) {
    static void *seen[16];
    static unsigned seen_count;
    void *cls = GET(void *, layer, cls);
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i] == cls)
            return;
    if (seen_count >= 16)
        return;
    seen[seen_count++] = cls;
    void *keys = GET(void *, layer, animations);
    void *pose = keys && GET(size_t, keys, count) && !layer_has_custom_copy_init(layer)
                     ? GET(void *, layer, presentation)
                     : NULL;
    for (int k = 0; k < 2; ++k) {
        void *src = k ? pose : layer;
        if (!src)
            continue;
        char line[320];
        ca_rect f = GET(ca_rect, src, frame), b = GET(ca_rect, src, bounds);
        ca_transform t = GET(ca_transform, src, transform);
        size_t n = append(line, 0, sizeof(line), k ? "[ca-layers] geometry pose" : "[ca-layers] geometry model");
        n = append(line, n, sizeof(line), " opacity1000=");
        n = milli(line, n, sizeof(line), GET(float, src, opacity));
        n = append(line, n, sizeof(line), " frame1000=");
        n = milli(line, n, sizeof(line), f.x);
        n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), f.y);
        n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), f.w);
        n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), f.h);
        n = append(line, n, sizeof(line), " bounds1000=");
        n = milli(line, n, sizeof(line), b.w);
        n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), b.h);
        n = append(line, n, sizeof(line), " m11=");
        n = milli(line, n, sizeof(line), t.cell[0]);
        n = append(line, n, sizeof(line), " m22=");
        n = milli(line, n, sizeof(line), t.cell[5]);
        n = append(line, n, sizeof(line), " radius1000=");
        n = milli(line, n, sizeof(line), GET(double, src, radius));
        line[n++] = '\n';
        sys_write(2, line, n);
    }
}

static void transform_detail(void *layer, int sublayers) {
    char line[320];
    ca_transform sub = sublayers ? GET(ca_transform, layer, subTransform) : GET(ca_transform, layer, transform);
    void *subs = GET(void *, layer, subs);
    size_t sc = subs ? GET(size_t, subs, count) : 0;
    size_t n = append(line, 0, sizeof(line), sublayers ? "[ca-layers] sublayer-transform m11=" :
                                                        "[ca-layers] layer-transform m11=");
    n = milli(line, n, sizeof(line), sub.cell[0]);
    n = append(line, n, sizeof(line), " m12=");
    n = milli(line, n, sizeof(line), sub.cell[1]);
    n = append(line, n, sizeof(line), " m21=");
    n = milli(line, n, sizeof(line), sub.cell[4]);
    n = append(line, n, sizeof(line), " m22=");
    n = milli(line, n, sizeof(line), sub.cell[5]);
    n = append(line, n, sizeof(line), " m33=");
    n = milli(line, n, sizeof(line), sub.cell[10]);
    n = append(line, n, sizeof(line), " m34=");
    n = milli(line, n, sizeof(line), sub.cell[11]);
    n = append(line, n, sizeof(line), " m41=");
    n = milli(line, n, sizeof(line), sub.cell[12]);
    n = append(line, n, sizeof(line), " m42=");
    n = milli(line, n, sizeof(line), sub.cell[13]);
    n = append(line, n, sizeof(line), " m44=");
    n = milli(line, n, sizeof(line), sub.cell[15]);
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)sc);
    if (!sublayers) {
        n = append(line, n, sizeof(line), " geometryFlipped=");
        n = number(line, n, sizeof(line), GET(unsigned char, layer, flipped));
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

static size_t append_alpha(char *line, size_t n, size_t cap, void *color) {
    float rgba[4] = {0};
    if (!color)
        return append(line, n, cap, "nil");
    return read_color(color, rgba) ? milli(line, n, cap, rgba[3]) : append(line, n, cap, "unknown");
}

/* A nonzero shadowOpacity alone says nothing about the shape CA blurs. Log
 * only numeric geometry and the path category, never its vertices or pixels. */
static void shadow_detail(void *layer) {
    char line[440];
    ca_rect bounds = GET(ca_rect, layer, bounds);
    ca_size offset = GET(ca_size, layer, shadowOffset);
    void *path = GET(void *, layer, shadowPath), *color = GET(void *, layer, shadowColor);
    ca_rect path_rect = {0};
    size_t n = append(line, 0, sizeof(line), "[ca-layers] shadow path=");
    if (!path) {
        n = append(line, n, sizeof(line), "layer-alpha");
    } else if (ca.path_empty(path)) {
        n = append(line, n, sizeof(line), "empty");
    } else if (!ca.path_rect(path, &path_rect)) {
        n = append(line, n, sizeof(line), "other");
    } else {
        n = append(line, n, sizeof(line), "rect pathRect1000=");
        const double rect[] = {path_rect.x, path_rect.y, path_rect.w, path_rect.h};
        for (unsigned i = 0; i < 4; ++i) {
            if (i) n = append(line, n, sizeof(line), ",");
            n = milli(line, n, sizeof(line), rect[i]);
        }
    }
    n = append(line, n, sizeof(line), " size1000=");
    n = milli(line, n, sizeof(line), bounds.w);
    n = append(line, n, sizeof(line), "x");
    n = milli(line, n, sizeof(line), bounds.h);
    n = append(line, n, sizeof(line), " shadowOpacity1000=");
    n = milli(line, n, sizeof(line), GET(float, layer, shadow));
    n = append(line, n, sizeof(line), " colorAlpha1000=");
    n = append_alpha(line, n, sizeof(line), color);
    n = append(line, n, sizeof(line), " radius1000=");
    n = milli(line, n, sizeof(line), GET(double, layer, shadowRadius));
    n = append(line, n, sizeof(line), " offset1000=");
    n = milli(line, n, sizeof(line), offset.width);
    n = append(line, n, sizeof(line), ",");
    n = milli(line, n, sizeof(line), offset.height);
    n = append(line, n, sizeof(line), " bgAlpha1000=");
    n = append_alpha(line, n, sizeof(line), GET(void *, layer, bg));
    n = append(line, n, sizeof(line), " borderWidth1000=");
    n = milli(line, n, sizeof(line), GET(double, layer, border));
    n = append(line, n, sizeof(line), " clips=");
    n = number(line, n, sizeof(line), !!GET(unsigned char, layer, clips));
    n = append(line, n, sizeof(line), " contents=");
    n = number(line, n, sizeof(line), !!GET(void *, layer, contents));
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)GET(size_t, GET(void *, layer, subs), count));
    n = append(line, n, sizeof(line), " afterFrame=");
    n = number(line, n, sizeof(line), accepted);
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void mask_detail(void *layer) {
    void *mask = GET(void *, layer, mask);
    char line[320];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] layer-mask class=");
    n = append(line, n, sizeof(line), mask ? ca.class_name(mask) : "nil");
    if (mask && is_kind(mask, ca.base_layer)) {
        ca_rect f = GET(ca_rect, mask, frame);
        n = append(line, n, sizeof(line), " size1000=");
        n = milli(line, n, sizeof(line), f.w);
        n = append(line, n, sizeof(line), "x");
        n = milli(line, n, sizeof(line), f.h);
        n = append(line, n, sizeof(line), " radius1000=");
        n = milli(line, n, sizeof(line), GET(double, mask, radius));
        n = append(line, n, sizeof(line), " bgAlpha1000=");
        n = append_alpha(line, n, sizeof(line), GET(void *, mask, bg));
        n = append(line, n, sizeof(line), " contents=");
        n = number(line, n, sizeof(line), !!GET(void *, mask, contents));
        n = append(line, n, sizeof(line), " kids=");
        n = number(line, n, sizeof(line), (unsigned)GET(size_t, GET(void *, mask, subs), count));
        n = append(line, n, sizeof(line), " opacity1000=");
        n = milli(line, n, sizeof(line), GET(float, mask, opacity));
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void native_shadow_detail(void *layer, const ca_node *node, uint32_t w, uint32_t h, unsigned ds) {
    char line[280];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] native-shadow owner=");
    void *owner = GET(void *, layer, delegate);
    n = append(line, n, sizeof(line), owner ? ca.class_name(owner) : "none");
    n = append(line, n, sizeof(line), node->shadow_path ? " path=cgpath" : " path=layer-alpha");
    n = append(line, n, sizeof(line), " tex=");
    n = number(line, n, sizeof(line), w);
    n = append(line, n, sizeof(line), "x");
    n = number(line, n, sizeof(line), h);
    n = append(line, n, sizeof(line), " ds=");
    n = number(line, n, sizeof(line), ds);
    n = append(line, n, sizeof(line), " radius1000=");
    n = milli(line, n, sizeof(line), node->shadow_radius);
    n = append(line, n, sizeof(line), " alpha1000=");
    n = milli(line, n, sizeof(line), node->shadow_rgba[3]);
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void native_mask_detail(void *layer, void *mask, uint32_t w, uint32_t h, int geometric) {
    char line[256];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] native-mask owner=");
    void *owner = GET(void *, layer, delegate);
    n = append(line, n, sizeof(line), owner ? ca.class_name(owner) : "none");
    n = append(line, n, sizeof(line), " maskClass=");
    n = append(line, n, sizeof(line), mask ? ca.class_name(mask) : "none");
    n = append(line, n, sizeof(line), geometric ? " mode=geometric" : " mode=clip-tex");
    if (!geometric) {
        n = append(line, n, sizeof(line), " tex=");
        n = number(line, n, sizeof(line), w);
        n = append(line, n, sizeof(line), "x");
        n = number(line, n, sizeof(line), h);
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

static void native_mult_filter_detail(void *layer, const float rgba[4]) {
    char line[200];
    size_t n = append(line, 0, sizeof(line), "[ca-layers] native-multiply-filter layer=");
    n = append(line, n, sizeof(line), ca.class_name(layer));
    n = append(line, n, sizeof(line), " rgba1000=");
    for (unsigned i = 0; i < 4; ++i) {
        if (i)
            n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), rgba[i]);
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

static int must_reset_on_decline(const char *reason) {
    if (!reason)
        return 1;
    if (reason[0] == 'h' && reason[1] == 'e' && reason[2] == 'l' && reason[3] == 'p' &&
        reason[4] == 'e' && reason[5] == 'r' && reason[6] == '-')
        return 1;
    return equal(reason, "classic-mode-required") || equal(reason, "output-mode") ||
           equal(reason, "control-ready") || equal(reason, "control-disconnected") ||
           equal(reason, "framework-symbols") || equal(reason, "readback-alloc") ||
           equal(reason, "texture-limit") || equal(reason, "vibrant-matrix-limit") ||
           equal(reason, "backdrop-material-limit");
}

static int decline(const char *reason) {
    CA_PROF_DECLINE(reason);
    /* A transient model-tree rejection in GPU-only scanout mode must not
     * detach the last good buffer or tear down Turnip/AHB + resident textures.
     * Keep reset_session() on actual helper/control/table errors or when CPU
     * snapshot fallback / readback mode is active. */
    int64_t now = present_now_ns();
    int cpu_fallback = equal(lsk_getenv("IOSWINE_SNAPSHOT"), "1");
    int kept = 0;
    if (connected && last.width && last.output == IW_SCENE_SCANOUT && !must_reset_on_decline(reason)) {
        if (!cpu_fallback) {
            if (!hold_until_ns)
                hold_until_ns = now + 500000000;
            kept = 1;
        } else if ((equal(reason, "presentation-animation") || equal(reason, "layer-transform")) &&
                   (!hold_until_ns || now < hold_until_ns)) {
            if (!hold_until_ns)
                hold_until_ns = now + 500000000;
            kept = 1;
        } else {
            reset_session();
        }
    } else if (connected) {
        reset_session();
    }
    if (!equal(last_error, reason)) {
        char line[208];
        size_t n = append(line, 0, sizeof(line), "[ca-layers] declined reason=");
        n = append(line, n, sizeof(line), reason);
        if (missing_symbol && equal(reason, "framework-symbols")) {
            n = append(line, n, sizeof(line), " symbol=");
            n = append(line, n, sizeof(line), missing_symbol);
        }
        if (scene.failed_layer && ca.class_name) {
            n = append(line, n, sizeof(line), " layer=");
            n = append(line, n, sizeof(line), ca.class_name(scene.failed_layer));
        }
        line[n++] = '\n';
        sys_write(2, line, n);
        if (scene.failed_layer && ca.ready)
            filter_detail(scene.failed_layer);
        if (scene.failed_layer && ca.ready && is_kind(scene.failed_layer, ca.shape_layer))
            shape_detail(scene.failed_layer);
        if (scene.failed_layer && ca.ready && equal(reason, "geometry"))
            geometry_detail(scene.failed_layer);
        if (scene.failed_layer && ca.ready && equal(reason, "presentation-animation"))
            animation_detail(scene.failed_layer);
        if (scene.failed_layer && ca.ready && (equal(reason, "sublayer-transform") || equal(reason, "layer-transform")))
            transform_detail(scene.failed_layer, equal(reason, "sublayer-transform"));
        if (scene.failed_layer && ca.ready && equal(reason, "shadow"))
            shadow_detail(scene.failed_layer);
        if (scene.failed_layer && ca.ready && equal(reason, "layer-mask"))
            mask_detail(scene.failed_layer);
        if (scene.failed_layer && ca.ready && reason[0] == 'b' && reason[1] == 'o' && reason[2] == 'r') {
            void *l = scene.failed_layer;
            char geometry[280];
            size_t pos = append(geometry, 0, sizeof(geometry), "[ca-layers] border width1000=");
            pos = milli(geometry, pos, sizeof(geometry), GET(double, l, border));
            pos = append(geometry, pos, sizeof(geometry), " offset1000=");
            pos = milli(geometry, pos, sizeof(geometry), GET(double, l, borderOffset));
            pos = append(geometry, pos, sizeof(geometry), " edgeAA=");
            pos = number(geometry, pos, sizeof(geometry), GET(unsigned, l, edgeAA));
            pos = append(geometry, pos, sizeof(geometry), " curve=");
            pos = append(geometry, pos, sizeof(geometry), str(GET(void *, l, cornerCurve)));
            pos = append(geometry, pos, sizeof(geometry), " usesRadii=");
            pos = number(geometry, pos, sizeof(geometry), !!GET(unsigned char, l, usesCornerRadii));
            pos = append(geometry, pos, sizeof(geometry), " mask=");
            pos = number(geometry, pos, sizeof(geometry), (unsigned)GET(size_t, l, corners));
            pos = append(geometry, pos, sizeof(geometry), " radius1000=");
            pos = milli(geometry, pos, sizeof(geometry), GET(double, l, radius));
            ca_rect b = GET(ca_rect, l, bounds);
            pos = append(geometry, pos, sizeof(geometry), " size1000=");
            pos = milli(geometry, pos, sizeof(geometry), b.w);
            pos = append(geometry, pos, sizeof(geometry), "x");
            pos = milli(geometry, pos, sizeof(geometry), b.h);
            pos = append(geometry, pos, sizeof(geometry), " clips=");
            pos = number(geometry, pos, sizeof(geometry), GET(unsigned char, l, clips));
            pos = append(geometry, pos, sizeof(geometry), " kids=");
            pos = number(geometry, pos, sizeof(geometry), (unsigned)GET(size_t, GET(void *, l, subs), count));
            geometry[pos++] = '\n';
            sys_write(2, geometry, pos);
        }
        if (scene.failed_layer && ca.ready && equal(reason, "corner-shape")) {
            void *l = scene.failed_layer;
            char geometry[280];
            unsigned uses_radii = !!GET(unsigned char, l, usesCornerRadii);
            size_t pos = append(geometry, 0, sizeof(geometry), "[ca-layers] corner curve=");
            pos = append(geometry, pos, sizeof(geometry), str(GET(void *, l, cornerCurve)));
            pos = append(geometry, pos, sizeof(geometry), " usesRadii=");
            pos = number(geometry, pos, sizeof(geometry), uses_radii);
            pos = append(geometry, pos, sizeof(geometry), " mask=");
            pos = number(geometry, pos, sizeof(geometry), (unsigned)GET(size_t, l, corners));
            pos = append(geometry, pos, sizeof(geometry), " radius1000=");
            pos = milli(geometry, pos, sizeof(geometry), GET(double, l, radius));
            if (uses_radii) {
                ca_corner_radii cr = GET(ca_corner_radii, l, cornerRadii);
                const double rv[4] = {cr.tl_w, cr.tr_w, cr.bl_w, cr.br_w};
                pos = append(geometry, pos, sizeof(geometry), " radii1000=");
                for (unsigned i = 0; i < 4; ++i) {
                    if (i)
                        pos = append(geometry, pos, sizeof(geometry), ",");
                    pos = milli(geometry, pos, sizeof(geometry), rv[i]);
                }
            }
            pos = append(geometry, pos, sizeof(geometry), " clips=");
            pos = number(geometry, pos, sizeof(geometry), GET(unsigned char, l, clips));
            pos = append(geometry, pos, sizeof(geometry), " contents=");
            pos = number(geometry, pos, sizeof(geometry), !!GET(void *, l, contents));
            pos = append(geometry, pos, sizeof(geometry), " kids=");
            pos = number(geometry, pos, sizeof(geometry), (unsigned)GET(size_t, GET(void *, l, subs), count));
            geometry[pos++] = '\n';
            sys_write(2, geometry, pos);
        }
    }
    last_error = reason;
    report_recovery = 1;
    retry_at = now + (kept ? 8000000 : 100000000); /* kept scanout: half a frame, so the next 60 Hz pump tick (16.7 ms after this tick began) is not skipped; no reconnect storm */
    return 0;
}

static const char *raster_budget_error(const char *limit) {
    raster_why = limit;
    return "subtree-budget";
}

/* A layer pointer/commit ID cannot identify a presentation or an IOSurface
 * written by a descendant. Compare the actual premultiplied pixels instead.
 * Never replace a texture already referenced by the scene being built. */
static const char *cache_subtree(uint32_t w, uint32_t h, uint32_t *texture) {
    size_t bytes = (size_t)w * h * 4, total = bytes, pinned = 0;
    ca_layer_bitmap *slot = NULL;
    raster_last_slot = -1;
    for (unsigned i = 0; i < RASTER_SLOTS; ++i) {
        ca_layer_bitmap *e = &raster_cache[i];
        if (e->w == w && e->h == h && !memcmp(e->pixels, pixel_buf, bytes)) {
            e->seen = cache.epoch;
            *texture = e->handle;
            ++hits;
            raster_last_slot = (int)i;
            return NULL;
        }
        total += e->bytes;
        if (e->seen == cache.epoch)
            pinned += e->bytes;
        if (!e->pixels)
            slot = e;
    }
    /* No eviction can make this insertion fit. In particular don't destroy
     * the previous generation that raster_defer can still place in the scene. */
    if (pinned + bytes > RASTER_CACHE_BYTES)
        return raster_budget_error("cache-bytes");
    for (unsigned i = 0; (!slot || total > RASTER_CACHE_BYTES) && i < RASTER_SLOTS; ++i) {
        ca_layer_bitmap *e = &raster_cache[i];
        if (!e->pixels || e->seen == cache.epoch)
            continue;
        if (!release_texture(e->handle))
            return "helper-release";
        total -= e->bytes;
        drop_bitmap(e);
        slot = e;
    }
    if (!slot || total > RASTER_CACHE_BYTES)
        return raster_budget_error("cache-slots");
    uint8_t *copy = sys_mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if ((uintptr_t)copy >= (uintptr_t)-4095)
        return "subtree-allocation";
    memcpy(copy, pixel_buf, bytes);
    if (!upload_texture(w, h, copy, texture)) {
        sys_munmap(copy, bytes);
        return "helper-texture";
    }
    *slot = (ca_layer_bitmap){.pixels = copy, .bytes = bytes, .w = w, .h = h,
                              .seen = cache.epoch, .handle = *texture, .generation = ++raster_serial};
    raster_last_slot = (int)(slot - raster_cache);
    ++uploads;
    return NULL;
}

static float clamp01f(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

/* Apply a 4x5 CAColorMatrix directly to premultiplied BGRA8 pixels when
 * vibrantColorMatrix has inputBackdropAware == 0 (pure local leaf filter). */
static void apply_color_matrix_bgra(uint8_t *pixels, size_t count, const ca_color_matrix *m) {
    const float *c = m->coeff;
    int zero_alpha_out = (c[19] == 0.0f);
    for (size_t i = 0; i < count; ++i) {
        uint8_t *p = pixels + 4 * i;
        uint8_t a8 = p[3];
        if (!a8 && zero_alpha_out)
            continue;
        float r = 0.0f, g = 0.0f, b = 0.0f, a = (float)a8 * (1.0f / 255.0f);
        if (a8) {
            float inv = 1.0f / (float)a8;
            b = (float)p[0] * inv;
            g = (float)p[1] * inv;
            r = (float)p[2] * inv;
        }
        float nr = clamp01f(c[0] * r + c[1] * g + c[2] * b + c[3] * a + c[4]);
        float ng = clamp01f(c[5] * r + c[6] * g + c[7] * b + c[8] * a + c[9]);
        float nb = clamp01f(c[10] * r + c[11] * g + c[12] * b + c[13] * a + c[14]);
        float na = clamp01f(c[15] * r + c[16] * g + c[17] * b + c[18] * a + c[19]);
        p[0] = (uint8_t)(nb * na * 255.0f + 0.5f);
        p[1] = (uint8_t)(ng * na * 255.0f + 0.5f);
        p[2] = (uint8_t)(nr * na * 255.0f + 0.5f);
        p[3] = (uint8_t)(na * 255.0f + 0.5f);
    }
}

/* Apply a backdrop-aware 4x5 CAColorMatrix using the rasterized subtree's
 * alpha as coverage: transparent pixels stay (0,0,0,0), non-transparent
 * pixels take the matrix output modulated by their coverage alpha. */
static void apply_vibrant_coverage_matrix_bgra(uint8_t *pixels, size_t count, const ca_color_matrix *m) {
    const float *c = m->coeff;
    for (size_t i = 0; i < count; ++i) {
        uint8_t *p = pixels + 4 * i;
        uint8_t a8 = p[3];
        if (!a8)
            continue;
        float inv = 1.0f / (float)a8;
        float b = (float)p[0] * inv;
        float g = (float)p[1] * inv;
        float r = (float)p[2] * inv;
        float cov = (float)a8 * (1.0f / 255.0f);
        float nr = clamp01f(c[0] * r + c[1] * g + c[2] * b + c[3] * cov + c[4]);
        float ng = clamp01f(c[5] * r + c[6] * g + c[7] * b + c[8] * cov + c[9]);
        float nb = clamp01f(c[10] * r + c[11] * g + c[12] * b + c[13] * cov + c[14]);
        float na = clamp01f(c[15] * r + c[16] * g + c[17] * b + c[18] * cov + c[19]) * cov;
        p[0] = (uint8_t)(nb * na * 255.0f + 0.5f);
        p[1] = (uint8_t)(ng * na * 255.0f + 0.5f);
        p[2] = (uint8_t)(nr * na * 255.0f + 0.5f);
        p[3] = (uint8_t)(na * 255.0f + 0.5f);
    }
}

/* Extract vibrantColorMatrix from layer.filters for CPU matrix application
 * inside raster_subtree(). When allow_backdrop_aware is 0, only local-only
 * matrices (inputBackdropAware unset or 0) are accepted. */
static int read_vibrant_matrix(void *layer, ca_color_matrix *out, int allow_backdrop_aware, int *out_aware) {
    void *filters = GET(void *, layer, filters);
    size_t nf = filters ? GET(size_t, filters, count) : 0;
    if (!nf || nf > 64 || !ca.matrix_key)
        return 0;
    void *f = NULL;
    for (size_t i = 0; i < nf; ++i) {
        void *item = child_at(filters, i);
        if (!is_kind(item, ca.filter_class))
            return 0;
        if (!GET(unsigned char, item, enabled))
            continue;
        if (f)
            return 0;
        f = item;
    }
    if (!f || !equal(filter_type(f), "vibrantColorMatrix"))
        return 0;
    int aware_val = 0;
    if (ca.aware_key) {
        void *aware = ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.aware_key);
        if (aware) {
            if (!is_kind(aware, ca.number_class))
                return 0;
            double v = GET(double, aware, number);
            if (!__builtin_isfinite(v))
                return 0;
            if (v == 1.0 && allow_backdrop_aware)
                aware_val = 1;
            else if (v != 0.0)
                return 0;
        }
    }
    if (out_aware)
        *out_aware = aware_val;
    void *val = ((void *(*)(void *, void *, void *))ca.msg)(f, sel.value, ca.matrix_key);
    return decode_matrix(val, out);
}

/* CA walks masks and children internally. Bound that work too. Metal,
 * backdrops, 3D transform/replicator/emitter/tiled layers and remote hosts
 * have no local backing that renderInContext: can safely reproduce.
 * Always called on MODEL layers (never presentationLayer) so we never trigger
 * -[CALayer initWithLayer:] on custom Swift subclasses that fatalError. */
static int local_raster_tree(void *l, unsigned depth, unsigned *nodes, int local_subtransform,
                             int *has_custom_copy_init) {
    raster_why_layer = l;
    if (depth >= 48 || ++*nodes > 1024 || !is_kind(l, ca.base_layer))
        return 0;
    if (is_kind(l, ca.metal) || is_kind(l, ca.layer_host) || is_kind(l, ca.backdrop) ||
        is_kind(l, ca.transform_layer) || is_kind(l, ca.tiles) ||
        is_kind(l, ca.replicator_layer) || is_kind(l, ca.emitter_layer) ||
        is_kind(l, ca.eagl_layer)) {
        raster_why = nonlocal_paint;
        return 0;
    }
    if (has_custom_copy_init && !*has_custom_copy_init && layer_has_custom_copy_init(l))
        *has_custom_copy_init = 1;
    if (has_enabled_filters(GET(void *, l, bgFilters))) {
        raster_why = nonlocal_paint;
        return 0;
    }
    if (!raster_affine(GET(ca_transform, l, transform)))
        return 0;
    raster_why_layer = NULL;
    ca_transform sub = GET(ca_transform, l, subTransform);
    if (local_subtransform) {
        /* Our target CTM places this layer, not its children. CA renders
         * their finite sublayerTransform inside the clipped bitmap. */
        for (unsigned i = 0; i < 16; ++i)
            if (!__builtin_isfinite(sub.cell[i]))
                return 0;
    } else if (!raster_affine(sub))
        return 0;
    if (is_kind(l, ca.portal_layer) &&
        (depth > 0 || GET(void *, l, portalSource) || GET(uint64_t, l, portalId) ||
         GET(unsigned, l, portalContext))) {
        raster_why = nonlocal_paint;
        return 0;
    }
    void *mask = GET(void *, l, mask);
    if (mask && !local_raster_tree(mask, depth + 1, nodes, 0, has_custom_copy_init))
        return 0;
    void *subs = GET(void *, l, subs);
    size_t count = subs ? GET(size_t, subs, count) : 0;
    if (count > 1024 - *nodes)
        return 0;
    for (size_t i = 0; i < count; ++i)
        if (!local_raster_tree(child_at(subs, i), depth + 1, nodes, 0, has_custom_copy_init))
            return 0;
    return 1;
}

static int raster_row_visible(const uint32_t *pixels, uint32_t w) {
    uint32_t combined = 0;
    for (uint32_t i = 0; i < w; ++i)
        combined |= pixels[i];
    return (combined >> 24) != 0;
}

/* Crop transparent margins before caching/uploading. Use forward copies:
 * packing a row into the beginning of the same buffer can overlap. */
static const char *crop_and_cache_raster(double x, double y, uint32_t w, uint32_t h, const float modulation[4],
                                         ca_rect *dst, uint32_t *texture) {
    uint32_t left = w, top = 0, right = 0, bottom = h;
    uint32_t *pixels = pixel_buf;
    while (top < bottom && !raster_row_visible(pixels + (size_t)top * w, w))
        ++top;
    if (top == bottom)
        return NULL;
    while (bottom > top + 1 && !raster_row_visible(pixels + (size_t)(bottom - 1) * w, w))
        --bottom;
    /* Once a column is inside the crop, its alpha can't change the result.
     * A full-width sheet with opaque corners needs just its first row here. */
    for (uint32_t row = top; row < bottom && (left || right != w); ++row) {
        const uint32_t *p = pixels + (size_t)row * w;
        if (left && raster_row_visible(p, left)) {
            uint32_t x = 0;
            while (!(p[x] >> 24)) ++x;
            left = x;
        }
        if (right < w && raster_row_visible(p + right, w - right)) {
            uint32_t x = w;
            while (!(p[x - 1] >> 24)) --x;
            right = x;
        }
    }
    uint32_t cw = right - left, ch = bottom - top;
    if (!backing_extent(cw, ch))
        return raster_budget_error("texture-extent");
    if (cw != w || top) {
        for (uint32_t row = 0; row < ch; ++row)
            for (uint32_t col = 0; col < cw; ++col)
                pixels[(size_t)row * cw + col] = pixels[(size_t)(row + top) * w + left + col];
    }
    *dst = (ca_rect){x + left, y + top, cw, ch};
    multiply_bgra(pixel_buf, (size_t)cw * ch, modulation);
    return cache_subtree(cw, ch, texture);
}

enum { REPLICATOR_MAX_INSTANCES = 256, REPLICATOR_MAX_CHILDREN = 64, REPLICATOR_MAX_PIXEL_WORK = 32u << 20 };
static int logged_replicator;

/* Apply m1, then m2 (CGAffineTransformConcat order). */
static ca_affine affine_then(ca_affine m1, ca_affine m2) {
    return (ca_affine){m1.a * m2.a + m1.b * m2.c, m1.a * m2.b + m1.b * m2.d,
                       m1.c * m2.a + m1.d * m2.c, m1.c * m2.b + m1.d * m2.d,
                       m1.tx * m2.a + m1.ty * m2.c + m2.tx, m1.tx * m2.b + m1.ty * m2.d + m2.ty};
}

static int affine_finite(ca_affine m) {
    return __builtin_isfinite(m.a) && __builtin_isfinite(m.b) && __builtin_isfinite(m.c) &&
           __builtin_isfinite(m.d) && __builtin_isfinite(m.tx) && __builtin_isfinite(m.ty);
}

static int rect_finite(ca_rect r) {
    return __builtin_isfinite(r.x) && __builtin_isfinite(r.y) && __builtin_isfinite(r.w) &&
           __builtin_isfinite(r.h) && r.w >= 0 && r.h >= 0;
}

/* Union the bounding box of m(r) into *e. */
static void extent_add(ca_rect *e, int *has, ca_affine m, ca_rect r) {
    const double xs[4] = {r.x, r.x + r.w, r.x, r.x + r.w};
    const double ys[4] = {r.y, r.y, r.y + r.h, r.y + r.h};
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (unsigned k = 0; k < 4; ++k) {
        double px = m.a * xs[k] + m.c * ys[k] + m.tx, py = m.b * xs[k] + m.d * ys[k] + m.ty;
        if (!k || px < x0) x0 = px;
        if (!k || px > x1) x1 = px;
        if (!k || py < y0) y0 = py;
        if (!k || py > y1) y1 = py;
    }
    if (*has) {
        if (e->x < x0) x0 = e->x;
        if (e->y < y0) y0 = e->y;
        if (e->x + e->w > x1) x1 = e->x + e->w;
        if (e->y + e->h > y1) y1 = e->y + e->h;
    }
    *e = (ca_rect){x0, y0, x1 - x0, y1 - y0};
    *has = 1;
}

/* Map a sublayer's bounds space into its superlayer's coordinates. The center
 * of an affine-transformed rectangle is the center of its bounding box (the
 * frame), whatever its anchorPoint and position. */
static int sublayer_placement(void *l, ca_affine *out) {
    ca_transform t = GET(ca_transform, l, transform);
    if (!raster_affine(t))
        return 0;
    ca_rect b = GET(ca_rect, l, bounds), f = GET(ca_rect, l, frame);
    if (!rect_finite(b) || !rect_finite(f))
        return 0;
    ca_affine m = {t.cell[0], t.cell[1], t.cell[4], t.cell[5], 0, 0};
    double bcx = b.x + b.w * 0.5, bcy = b.y + b.h * 0.5;
    m.tx = f.x + f.w * 0.5 - (m.a * bcx + m.c * bcy);
    m.ty = f.y + f.h * 0.5 - (m.b * bcx + m.d * bcy);
    if (!affine_finite(m))
        return 0;
    *out = m;
    return 1;
}

/* Conservative box renderInContext: can paint for l, in l's bounds space:
 * its bounds, unclipped descendants and a 3-sigma shadow halo. */
static int subtree_extent(void *l, unsigned depth, ca_rect *out) {
    if (depth >= 48)
        return 0;
    ca_rect e = GET(ca_rect, l, bounds);
    if (!rect_finite(e))
        return 0;
    int has = 1;
    if (!GET(unsigned char, l, clips)) {
        void *subs = GET(void *, l, subs);
        size_t sc = subs ? GET(size_t, subs, count) : 0;
        if (sc > 1024 || (sc && !diag_transform(GET(ca_transform, l, subTransform), 1)))
            return 0;
        for (size_t i = 0; i < sc; ++i) {
            void *c = child_at(subs, i);
            if (!c || GET(unsigned char, c, hidden))
                continue;
            ca_rect ce;
            ca_affine m;
            if (!subtree_extent(c, depth + 1, &ce) || !sublayer_placement(c, &m))
                return 0;
            extent_add(&e, &has, m, ce);
        }
    }
    if (GET(float, l, shadow) > 0) {
        if (!sel.shadowRadius || !sel.shadowOffset)
            return 0;
        double r = GET(double, l, shadowRadius);
        ca_size off = GET(ca_size, l, shadowOffset);
        if (!__builtin_isfinite(r) || r < 0 || !__builtin_isfinite(off.width) || !__builtin_isfinite(off.height))
            return 0;
        double pad = 3.0 * r + 1.0;
        ca_rect halo = {e.x + off.width - pad, e.y + off.height - pad, e.w + 2.0 * pad, e.h + 2.0 * pad};
        extent_add(&e, &has, (ca_affine){1, 0, 0, 1, 0, 0}, halo);
    }
    *out = e;
    return 1;
}

static int subtree_animated(void *l, unsigned depth) {
    if (!l || depth >= 48)
        return 1;
    void *keys = GET(void *, l, animations);
    if (keys && GET(size_t, keys, count))
        return 1;
    void *subs = GET(void *, l, subs);
    size_t sc = subs ? GET(size_t, subs, count) : 0;
    for (size_t i = 0; i < sc; ++i)
        if (subtree_animated(child_at(subs, i), depth + 1))
            return 1;
    return 0;
}

static void replicator_color(const float base[4], const float offset[4], long k, float out[4]) {
    for (unsigned c = 0; c < 4; ++c) {
        float v = base[c] + (float)k * offset[c];
        out[c] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    }
}

/* Premultiplied source-over of src onto dst. */
static void over_bgra(uint8_t *dst, const uint8_t *src, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *s = src + 4 * i;
        uint8_t *d = dst + 4 * i;
        unsigned sa = s[3];
        if (!sa)
            continue;
        unsigned inv = 255u - sa;
        for (unsigned c = 0; c < 4; ++c) {
            unsigned v = s[c] + (d[c] * inv + 127u) / 255u;
            d[c] = (uint8_t)(v > 255u ? 255u : v);
        }
    }
}

static void replicator_detail(void *layer, long count, size_t kids, uint32_t w, uint32_t h, const float base[4],
                              const float offset[4]) {
    char line[320];
    void *owner = GET(void *, layer, delegate);
    size_t n = append(line, 0, sizeof(line), "[ca-layers] native-replicator owner=");
    n = append(line, n, sizeof(line), owner ? ca.class_name(owner) : "none");
    n = append(line, n, sizeof(line), " instances=");
    n = number(line, n, sizeof(line), (unsigned)count);
    n = append(line, n, sizeof(line), " kids=");
    n = number(line, n, sizeof(line), (unsigned)kids);
    n = append(line, n, sizeof(line), " tex=");
    n = number(line, n, sizeof(line), w);
    n = append(line, n, sizeof(line), "x");
    n = number(line, n, sizeof(line), h);
    n = append(line, n, sizeof(line), " color1000=");
    for (unsigned c = 0; c < 4; ++c) {
        if (c)
            n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), base[c]);
    }
    n = append(line, n, sizeof(line), " offset1000=");
    for (unsigned c = 0; c < 4; ++c) {
        if (c)
            n = append(line, n, sizeof(line), ",");
        n = milli(line, n, sizeof(line), offset[c]);
    }
    line[n++] = '\n';
    sys_write(2, line, n);
}

/* CAReplicatorLayer draws instanceCount copies of its sublayers, but
 * renderInContext: draws them only once. Composite the instances here from
 * the sampled presentation values: copy k is transformed by instanceTransform^k
 * about the replicator's bounds center and multiplied by the clamped color
 * instanceColor + k * offsets. Each copy is rendered into a scratch bitmap
 * so its RGB multiply cannot tint earlier copies. */
/* Source line of raster_replicator()'s last refusal, logged as why=replicator:LINE. */
static int replicator_why_line;
#define REPLICATOR_NO() do { replicator_why_line = __LINE__; raster_why = "replicator"; return reason; } while (0)
static const char *raster_replicator(const char *reason, void *layer, const ca_node *n, const float mult[4],
                                     ca_rect *dst, uint32_t *texture) {
    if (!sel.instanceDelay || !sel.instanceTransform || !sel.instanceColor || !sel.instanceRedOffset ||
        !sel.instanceGreenOffset || !sel.instanceBlueOffset || !sel.instanceAlphaOffset ||
        !ca.save_gstate || !ca.restore_gstate)
        REPLICATOR_NO();
    void *rsrc = n->pose ? n->pose : layer;
    long count = GET(long, rsrc, instanceCount);
    if (count <= 0)
        return NULL;
    if (count > REPLICATOR_MAX_INSTANCES)
        REPLICATOR_NO();
    if (GET(unsigned char, rsrc, flipped) || GET(void *, layer, mask) || GET(void *, rsrc, contents) ||
        GET(float, rsrc, shadow) > 0 || GET(double, rsrc, border) > 0 ||
        has_enabled_filters(GET(void *, rsrc, filters)) || has_enabled_filters(GET(void *, layer, bgFilters)) ||
        !source_over(GET(void *, rsrc, composite), rsrc))
        REPLICATOR_NO();
    float bgc[4] = {0};
    if (!read_color(GET(void *, rsrc, bg), bgc) || bgc[3] > 0)
        REPLICATOR_NO();
    if (!diag_transform(GET(ca_transform, rsrc, subTransform), 1))
        REPLICATOR_NO();
    ca_transform it = GET(ca_transform, rsrc, instanceTransform);
    if (!raster_affine(it))
        REPLICATOR_NO();
    float base[4] = {1, 1, 1, 1};
    void *ic = GET(void *, rsrc, instanceColor);
    if (ic && !read_color(ic, base))
        REPLICATOR_NO();
    const float offset[4] = {GET(float, rsrc, instanceRedOffset), GET(float, rsrc, instanceGreenOffset),
                             GET(float, rsrc, instanceBlueOffset), GET(float, rsrc, instanceAlphaOffset)};
    for (unsigned c = 0; c < 4; ++c)
        if (!__builtin_isfinite(offset[c]))
            REPLICATOR_NO();
    double delay = GET(double, rsrc, instanceDelay);
    if (!__builtin_isfinite(delay))
        REPLICATOR_NO();
    void *subs = GET(void *, layer, subs);
    size_t sc = subs ? GET(size_t, subs, count) : 0;
    if (!sc)
        return NULL;
    if (sc > REPLICATOR_MAX_CHILDREN)
        REPLICATOR_NO();
    unsigned nodes = 0;
    int custom = 0;
    for (size_t i = 0; i < sc; ++i)
        if (!local_raster_tree(child_at(subs, i), 1, &nodes, 0, &custom))
            REPLICATOR_NO();
    /* One presentation tree cannot provide per-instance time offsets. */
    if (delay != 0 && count > 1)
        for (size_t i = 0; i < sc; ++i)
            if (subtree_animated(child_at(subs, i), 0))
                REPLICATOR_NO();

    void *srcs[REPLICATOR_MAX_CHILDREN];
    ca_affine place[REPLICATOR_MAX_CHILDREN];
    size_t used = 0;
    ca_rect ext = {0};
    int has_ext = 0;
    for (size_t i = 0; i < sc; ++i) {
        void *child = child_at(subs, i);
        if (GET(unsigned char, child, hidden))
            continue;
        void *cs = child;
        if (!custom && !model_values_only) {
            void *pose = GET(void *, child, presentation);
            if (pose)
                cs = pose;
        }
        if (GET(unsigned char, cs, hidden) || !(GET(float, cs, opacity) > 0))
            continue;
        ca_rect ce;
        ca_affine m;
        if (!subtree_extent(cs, 1, &ce) || !sublayer_placement(cs, &m))
            REPLICATOR_NO();
        extent_add(&ext, &has_ext, m, ce);
        srcs[used] = cs;
        place[used] = m;
        ++used;
    }
    if (!used)
        return NULL;

    /* Replicator bounds space -> top-down target pixels, as in raster_subtree. */
    double cx = n->bounds.x + n->bounds.w * 0.5, cy = n->bounds.y + n->bounds.h * 0.5;
    double fcx = n->parent_x + (n->frame.x + n->frame.w * 0.5) * n->parent_sx;
    double fcy = n->parent_y + (n->frame.y + n->frame.h * 0.5) * n->parent_sy;
    ca_affine g = {n->sx * n->parent_sx, n->yx * n->parent_sy, n->xy * n->parent_sx, n->sy * n->parent_sy, 0, 0};
    g.tx = fcx - g.a * cx - g.c * cy;
    g.ty = fcy - g.b * cx - g.d * cy;
    ca_affine step = {it.cell[0], it.cell[1], it.cell[4], it.cell[5], 0, 0};
    step.tx = cx - (step.a * cx + step.c * cy) + it.cell[12];
    step.ty = cy - (step.b * cx + step.d * cy) + it.cell[13];
    if (!affine_finite(g) || !affine_finite(step))
        return "geometry-range";
    ca_affine inst = {1, 0, 0, 1, 0, 0};
    ca_rect dev = {0};
    int has_dev = 0;
    size_t visible = 0;
    for (long k = 0; k < count; ++k) {
        float rgba[4];
        replicator_color(base, offset, k, rgba);
        if (rgba[3] > 0) {
            extent_add(&dev, &has_dev, affine_then(inst, g), ext);
            ++visible;
        }
        inst = affine_then(inst, step);
        if (!affine_finite(inst))
            return "geometry-range";
    }
    if (!has_dev || !rect_finite(dev))
        return NULL;
    dev = (ca_rect){dev.x - 1.0, dev.y - 1.0, dev.w + 2.0, dev.h + 2.0};
    ca_rect area;
    if (!alpha_rect_intersect(n->parent_clip, dev, &area))
        return NULL;
    double x = pixel_floor(area.x), y = pixel_floor(area.y);
    uint32_t w = (uint32_t)(pixel_ceil(area.x + area.w) - x);
    uint32_t h = (uint32_t)(pixel_ceil(area.y + area.h) - y);
    size_t bytes = (size_t)w * h * 4;
    if (!bytes || bytes > (24u << 20) || bytes > RASTER_FRAME_BYTES - raster_bytes ||
        raster_attempts >= RASTER_SLOTS || visible * w * h > REPLICATOR_MAX_PIXEL_WORK)
        return raster_budget_error("replicator-work");
    ++raster_attempts;
    raster_bytes += bytes;
    ca_affine t = {g.a, -g.b, g.c, -g.d, g.tx - x, y + h - g.ty};
    *dst = (ca_rect){x, y, w, h};
    if (validate_only) {
        *texture = 1;
        return NULL;
    }
    if (!reserve_pixels(2 * bytes))
        return "subtree-allocation";
    uint32_t *acc = pixel_buf;
    uint8_t *scratch = (uint8_t *)pixel_buf + bytes;
    for (size_t i = 0; i < (size_t)w * h; ++i)
        acc[i] = 0;
    inst = (ca_affine){1, 0, 0, 1, 0, 0};
    for (long k = 0; k < count; ++k) {
        float rgba[4];
        replicator_color(base, offset, k, rgba);
        if (rgba[3] > 0) {
            void *ctx = ca.bitmap(scratch, w, h, 8, (size_t)w * 4, ca.rgb, 0x2002);
            if (!ctx)
                return "subtree-context";
            ca.clear(ctx, (ca_rect){0, 0, w, h});
            ca.concat_ctm(ctx, t);
            ca.concat_ctm(ctx, inst);
            rendering = 1;
            for (size_t j = 0; j < used; ++j) {
                ca.save_gstate(ctx);
                ca.concat_ctm(ctx, place[j]);
                ((void (*)(void *, void *, void *))ca.msg)(srcs[j], sel.render, ctx);
                ca.restore_gstate(ctx);
            }
            rendering = 0;
            ca.ctx_release(ctx);
            multiply_bgra(scratch, (size_t)w * h, rgba);
            over_bgra((uint8_t *)acc, scratch, (size_t)w * h);
        }
        inst = affine_then(inst, step);
    }
    if (!logged_replicator) {
        replicator_detail(layer, count, used, w, h, base, offset);
        logged_replicator = 1;
    }
    const float modulation[4] = {mult[0], mult[1], mult[2], mult[3] * n->opacity};
    return crop_and_cache_raster(x, y, w, h, modulation, dst, texture);
}
#undef REPLICATOR_NO

/* Raster reuse. renderInContext: of a fallback subtree costs tens of ms per
 * tick (DuckDuckGo context menu: two fallbacks, ~46 ms every tick while the
 * menu sits still). Digest every input renderInContext: reads (rendered
 * property values, contents identity, sublayer order) and reuse the previous
 * texture when nothing changed. Object identities stay retained by the entry,
 * so a freed and reallocated object can never alias an old digest. Subtrees
 * with content that can change without a property change (IOSurface/Metal
 * contents, text/emitter render subclasses, needsDisplay) never reuse. */
enum { REUSE_SLOTS = 48, REUSE_REFS = 384, REUSE_NODES = 1024 };
typedef struct {
    void *layer;
    const char *reason;
    ca_digest sig;
    unsigned sig_valid; /* 0: scheduling history only; pixels cannot be reused */
    ca_rect dst;
    double ax, ay; /* bitmap origin; the digest is translation-invariant */
    uint64_t serial;
    int slot; /* raster_cache index, -1 = empty raster */
    uint32_t ref_count, seen;
    uint32_t changed; /* epoch of the last content change (raster or deferral) */
    uint32_t stale_ticks;
    void *refs[REUSE_REFS];
} ca_raster_reuse;
static ca_raster_reuse raster_reuse[REUSE_SLOTS];
static struct {
    void *refs[REUSE_REFS];
    uint32_t count;
} reuse_scratch;
static int logged_reuse;
/* Why the last signature refused reuse; logged once per (why, class). */
static const char *reuse_why;
static void *reuse_why_layer;
#define REUSE_REFUSE(why, layer) (reuse_why = (why), reuse_why_layer = (layer), 0)

static void reuse_release_refs(void **refs, uint32_t *count) {
    for (uint32_t i = 0; i < *count; ++i)
        if (refs[i])
            ca.release(refs[i]);
    *count = 0;
}

static void clear_raster_reuse(void) {
    for (unsigned i = 0; i < REUSE_SLOTS; ++i) {
        reuse_release_refs(raster_reuse[i].refs, &raster_reuse[i].ref_count);
        raster_reuse[i] = (ca_raster_reuse){.slot = -1};
    }
    reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
}

/* Takes ownership of an already retained reference. One reference per
 * distinct object: a grouped table repeats the same corner curve, gravity
 * and colors on hundreds of layers. */
static int reuse_own(ca_digest *d, void *obj) {
    digest_u64(d, (uint64_t)(uintptr_t)obj);
    if (!obj)
        return 1;
    for (uint32_t i = reuse_scratch.count; i-- > 0;) {
        if (reuse_scratch.refs[i] == obj) {
            ca.release(obj);
            return 1;
        }
    }
    if (reuse_scratch.count >= REUSE_REFS) {
        ca.release(obj);
        return REUSE_REFUSE("refs", NULL);
    }
    reuse_scratch.refs[reuse_scratch.count++] = obj;
    return 1;
}

static int reuse_ref(ca_digest *d, void *obj) {
    if (!obj || obj == ca.curve_circular || obj == ca.curve_continuous || obj == ca.gravity_resize) {
        digest_u64(d, (uint64_t)(uintptr_t)obj); /* immortal CA constants */
        return 1;
    }
    return reuse_own(d, ca.retain(obj));
}

static int reuse_color(ca_digest *d, void *color) {
    float rgba[4] = {0};
    if (color && !read_color(color, rgba))
        return reuse_ref(d, color);
    for (unsigned i = 0; i < 4; ++i)
        digest_f32(d, rgba[i]);
    return 1;
}

/* Mock-friendly: production registers every selector. */
#define RGET(type, obj, s, def) (sel.s ? GET(type, obj, s) : (def))
/* The affine raster draws the root without its own placement: its frame,
 * position and transform then do not change the pixels. */
static int reuse_pose_free;
static int reuse_layer(void *model, ca_digest *d, unsigned depth, unsigned *nodes) {
    if (!model || depth >= 48 || ++*nodes > REUSE_NODES)
        return REUSE_REFUSE("tree-size", model);
    if (RGET(unsigned char, model, needsDisplay, 0))
        return REUSE_REFUSE("needs-display", model);
    if (is_kind(model, ca.text_layer) ||
        is_kind(model, ca.metal) || is_kind(model, ca.eagl_layer) ||
        is_kind(model, ca.emitter_layer) || is_kind(model, ca.replicator_layer) ||
        is_kind(model, ca.layer_host) || is_kind(model, ca.portal_layer) || is_kind(model, ca.backdrop) ||
        is_kind(model, ca.tiles))
        return REUSE_REFUSE("live-layer", model);
    int shape = is_kind(model, ca.shape_layer);
    int gradient = !shape && is_kind(model, ca.gradient_layer);
    if (!shape && !gradient && RGET(unsigned char, RGET(void *, model, cls, NULL), special, 0))
        return REUSE_REFUSE("special-layer", model);
    void *v = model;
    void *keys = RGET(void *, model, animations, NULL);
    if (keys && RGET(size_t, keys, count, 0) && !model_values_only) {
        if (layer_has_custom_copy_init(model))
            return REUSE_REFUSE("custom-copy", model);
        void *pose = RGET(void *, model, presentation, NULL);
        if (pose)
            v = pose;
    }
    digest_u64(d, 0xC0DE0000u + depth);
    digest_u64(d, (uint64_t)(uintptr_t)RGET(void *, model, cls, NULL));
    digest_u64(d, RGET(unsigned char, v, hidden, 0));
    digest_f32(d, RGET(float, v, opacity, 0));
    digest_rect(d, RGET(ca_rect, v, bounds, (ca_rect){0}));
    int placed = !(depth == 0 && reuse_pose_free);
    if (placed) {
        ca_rect frame = RGET(ca_rect, v, frame, (ca_rect){0});
        /* The CTM in raster_reuse_signature already includes the root's
         * placement relative to the bitmap (including fractional pixels).
         * Its absolute position cannot change that bitmap. */
        if (!depth)
            frame.x = frame.y = 0;
        digest_rect(d, frame);
        ca_point ap = RGET(ca_point, v, anchorPoint, (ca_point){0});
        digest_f64(d, ap.x);
        digest_f64(d, ap.y);
        digest_f64(d, RGET(double, v, z, 0));
    }
    ca_transform t = RGET(ca_transform, v, transform, (ca_transform){{0}});
    ca_transform st = RGET(ca_transform, v, subTransform, (ca_transform){{0}});
    for (unsigned i = 0; i < 16; ++i) {
        if (placed)
            digest_f64(d, t.cell[i]);
        digest_f64(d, st.cell[i]);
    }
    digest_u64(d, RGET(unsigned char, v, clips, 0));
    digest_u64(d, RGET(unsigned char, v, flipped, 0));
    digest_u64(d, RGET(unsigned char, v, group, 0));
    digest_f64(d, RGET(double, v, radius, 0));
    digest_u64(d, RGET(size_t, v, corners, 0));
    if (sel.usesCornerRadii && RGET(unsigned char, v, usesCornerRadii, 0)) {
        ca_corner_radii cr = RGET(ca_corner_radii, v, cornerRadii, (ca_corner_radii){0});
        const double *c = &cr.bl_w;
        for (unsigned i = 0; i < 8; ++i)
            digest_f64(d, c[i]);
    }
    digest_f64(d, RGET(double, v, border, 0));
    if (!reuse_ref(d, RGET(void *, v, cornerCurve, NULL)) || !reuse_color(d, RGET(void *, v, borderColor, NULL)) ||
        !reuse_color(d, RGET(void *, v, bg, NULL)))
        return 0;
    void *contents = RGET(void *, v, contents, NULL);
    if (contents) {
        size_t type = ca.type_id(contents);
        if (type && (type == surface_tid() || type == ca_surface_tid()))
            return REUSE_REFUSE("surface", model);
        if (type && type == back_tid()) {
            /* The store outlives redraws; its cached front CGImage does not. */
            void *img = ca.back_image ? ca.back_image(contents) : NULL;
            if (!img)
                return REUSE_REFUSE("backing-image", model);
            if (!reuse_own(d, img))
                return 0;
        } else if (!reuse_ref(d, contents)) {
            return 0;
        }
        digest_rect(d, RGET(ca_rect, v, rect, (ca_rect){0}));
        digest_rect(d, RGET(ca_rect, v, center, (ca_rect){0}));
        digest_f64(d, RGET(double, v, scale, 0));
        if (!reuse_ref(d, RGET(void *, v, gravity, NULL)) || !reuse_ref(d, RGET(void *, v, swizzle, NULL)) ||
            !reuse_color(d, RGET(void *, v, mult, NULL)))
            return 0;
    }
    if (!reuse_ref(d, RGET(void *, v, filters, NULL)) || !reuse_ref(d, RGET(void *, v, composite, NULL)))
        return 0;
    float so = RGET(float, v, shadow, 0);
    digest_f32(d, so);
    if (so > 0) {
        digest_f64(d, RGET(double, v, shadowRadius, 0));
        ca_size off = RGET(ca_size, v, shadowOffset, (ca_size){0});
        digest_f64(d, off.width);
        digest_f64(d, off.height);
        if (!reuse_color(d, RGET(void *, v, shadowColor, NULL)) || !reuse_ref(d, RGET(void *, v, shadowPath, NULL)))
            return 0;
    }
    if (shape) {
        if (!reuse_ref(d, RGET(void *, v, path, NULL)) || !reuse_color(d, RGET(void *, v, fillColor, NULL)) ||
            !reuse_color(d, RGET(void *, v, strokeColor, NULL)) || !reuse_ref(d, RGET(void *, v, fillRule, NULL)) ||
            !reuse_ref(d, RGET(void *, v, lineDash, NULL)) || !reuse_ref(d, RGET(void *, v, lineCap, NULL)) ||
            !reuse_ref(d, RGET(void *, v, lineJoin, NULL)))
            return 0;
        digest_f64(d, RGET(double, v, lineWidth, 0));
        digest_f64(d, RGET(double, v, strokeStart, 0));
        digest_f64(d, RGET(double, v, strokeEnd, 0));
        digest_f64(d, RGET(double, v, miterLimit, 0));
        digest_f64(d, RGET(double, v, lineDashPhase, 0));
    }
    if (gradient) {
        /* CAGradientLayer copies its arrays on set; `type` is the layer's NSString. */
        if (!reuse_ref(d, RGET(void *, v, gradColors, NULL)) || !reuse_ref(d, RGET(void *, v, gradLocations, NULL)) ||
            !reuse_ref(d, RGET(void *, v, type, NULL)))
            return 0;
        ca_point gs = RGET(ca_point, v, gradStart, (ca_point){0});
        ca_point ge = RGET(ca_point, v, gradEnd, (ca_point){0});
        digest_f64(d, gs.x);
        digest_f64(d, gs.y);
        digest_f64(d, ge.x);
        digest_f64(d, ge.y);
    }
    void *mask = RGET(void *, model, mask, NULL);
    digest_u64(d, mask != NULL);
    if (mask && !reuse_layer(mask, d, depth + 1, nodes))
        return 0;
    void *subs = RGET(void *, model, subs, NULL);
    size_t count = subs ? RGET(size_t, subs, count, 0) : 0;
    digest_u64(d, count);
    for (size_t i = 0; i < count; ++i)
        if (!reuse_layer(child_at(subs, i), d, depth + 1, nodes))
            return 0;
    return 1;
}

/* A fallback that can never reuse re-renders on every tick: name the cause. */
static void reuse_refused_detail(const char *reason, void *root, unsigned nodes) {
    static struct {
        const char *why;
        void *cls;
    } seen[16];
    static unsigned seen_count;
    if (validate_only || !ca.class_name || seen_count >= 16)
        return;
    const char *why = reuse_why ? reuse_why : "unreadable";
    void *node = reuse_why_layer ? reuse_why_layer : root;
    void *cls = RGET(void *, node, cls, NULL);
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i].why == why && seen[i].cls == cls)
            return;
    seen[seen_count].why = why;
    seen[seen_count].cls = cls;
    ++seen_count;
    char line[256];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] raster-reuse-refused reason=");
    pos = append(line, pos, sizeof(line), reason);
    pos = append(line, pos, sizeof(line), " why=");
    pos = append(line, pos, sizeof(line), why);
    pos = append(line, pos, sizeof(line), " root=");
    pos = append(line, pos, sizeof(line), ca.class_name(root));
    pos = append(line, pos, sizeof(line), " node=");
    pos = append(line, pos, sizeof(line), ca.class_name(node));
    pos = append(line, pos, sizeof(line), " nodes=");
    pos = number(line, pos, sizeof(line), nodes);
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

/* Fills *sig and reuse_scratch; 0 = this subtree must render. */
static int raster_reuse_signature(void *model_root, void *src, const char *reason,
                                  uint32_t w, uint32_t h, ca_affine t, const float modulation[4],
                                  const ca_color_matrix *matrix, int vibrant_aware, int clip, ca_digest *sig) {
    reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
    if (!sel.needsDisplay || !ca.retain || !ca.release || !ca.type_id || equal(lsk_getenv("IOSWINE_RASTER_REUSE"), "0"))
        return 0;
    ca_digest d = digest_init(0x5E57u);
    digest_u64(&d, (uint64_t)(uintptr_t)reason);
    digest_u64(&d, src == model_root);
    /* The bitmap depends on its size and t (relative to its origin), not on
     * where it lands: a whole-pixel scroll reuses the texture shifted. */
    digest_u64(&d, ((uint64_t)w << 32) | h);
    const double *tc = &t.a;
    for (unsigned i = 0; i < 6; ++i)
        digest_f64(&d, tc[i]);
    for (unsigned i = 0; i < 4; ++i)
        digest_f32(&d, modulation[i]);
    digest_u64(&d, matrix != NULL);
    if (matrix)
        for (unsigned i = 0; i < 20; ++i)
            digest_f32(&d, matrix->coeff[i]);
    digest_u64(&d, (uint64_t)vibrant_aware << 1 | (uint64_t)clip);
    unsigned nodes = 0;
    reuse_why = NULL;
    reuse_why_layer = NULL;
    if (!reuse_layer(model_root, &d, 0, &nodes)) {
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        reuse_refused_detail(reason, model_root, nodes);
        return 0;
    }
    *sig = d;
    return 1;
}

static ca_raster_reuse *reuse_find(void *layer, const char *reason) {
    for (unsigned i = 0; i < REUSE_SLOTS; ++i)
        if (raster_reuse[i].layer == layer && raster_reuse[i].reason == reason)
            return &raster_reuse[i];
    return NULL;
}

/* The entry's texture, or 0 for a transparent raster; -1 if it was evicted. */
static int64_t reuse_texture(ca_raster_reuse *e) {
    if (e->slot < 0)
        return 0;
    ca_layer_bitmap *b = &raster_cache[e->slot];
    if (!b->pixels || b->generation != e->serial || !b->handle)
        return -1;
    return b->handle;
}

static void reuse_place(ca_raster_reuse *e, double dx, double dy, ca_rect *dst, uint32_t *texture) {
    if (e->slot >= 0) {
        raster_cache[e->slot].seen = cache.epoch;
        ++hits;
    }
    *texture = (uint32_t)reuse_texture(e);
    *dst = (ca_rect){e->dst.x + dx, e->dst.y + dy, e->dst.w, e->dst.h};
    e->seen = cache.epoch;
}

/* 1 = hit: dst and texture hold the previous result. Releases the scratch refs. */
static int reuse_lookup(void *layer, const char *reason, ca_digest sig, double x, double y, ca_rect *dst,
                        uint32_t *texture) {
    ca_raster_reuse *e = reuse_find(layer, reason);
    if (!e || !e->sig_valid || e->sig.h1 != sig.h1 || e->sig.h2 != sig.h2 || reuse_texture(e) < 0)
        return 0;
    reuse_place(e, x - e->ax, y - e->ay, dst, texture);
    reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
    CA_PROF_REUSE();
    if (!logged_reuse && ca.class_name) {
        logged_reuse = 1;
        char line[200];
        size_t pos = append(line, 0, sizeof(line), "[ca-layers] raster-reuse reason=");
        pos = append(line, pos, sizeof(line), reason);
        pos = append(line, pos, sizeof(line), " layer=");
        pos = append(line, pos, sizeof(line), ca.class_name(layer));
        line[pos++] = '\n';
        sys_write(2, line, pos);
    }
    return 1;
}

static void reuse_store(void *layer, const char *reason, int sig_valid, ca_digest sig, double x, double y,
                        ca_rect dst, uint32_t texture) {
    ca_raster_reuse *e = reuse_find(layer, reason);
    /* A digest change of an entry from the previous tick is churn (animation,
     * per-frame model updates); a first raster or a change after a still
     * period is not. */
    uint32_t changed = e && (!sig_valid || !e->sig_valid || e->sig.h1 != sig.h1 || e->sig.h2 != sig.h2)
                           ? cache.epoch
                           : 0;
    if (!e) {
        for (unsigned i = 0; i < REUSE_SLOTS && !e; ++i)
            if (!raster_reuse[i].layer)
                e = &raster_reuse[i];
        for (unsigned i = 0; i < REUSE_SLOTS && !e; ++i)
            if (raster_reuse[i].seen != cache.epoch)
                e = &raster_reuse[i];
    }
    int slot = texture ? raster_last_slot : -1;
    if (!e || (texture && (slot < 0 || raster_cache[slot].handle != texture))) {
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        return;
    }
    reuse_release_refs(e->refs, &e->ref_count);
    *e = (ca_raster_reuse){.layer = layer, .reason = reason, .sig = sig, .sig_valid = (unsigned)sig_valid,
                           .dst = dst, .ax = x, .ay = y, .slot = slot,
                           .serial = slot >= 0 ? raster_cache[slot].generation : 0, .seen = cache.epoch,
                           .changed = changed};
    for (uint32_t i = 0; i < reuse_scratch.count; ++i)
        e->refs[i] = reuse_scratch.refs[i];
    e->ref_count = reuse_scratch.count;
    reuse_scratch.count = 0;
}

/* Main-thread raster budget. Capture runs on the app's main queue, so every
 * renderInContext: delays the app's own work (SpeedTest home: four animated
 * fallbacks, ~50 ms per tick, 85-90 % of the main thread). A time bank
 * refills at IOSWINE_RASTER_BUDGET_PCT percent of wall time and pays for
 * every raster. Off by default (100): on zeus it held SpeedTest's one
 * animated fallback (~45 ms per raster) to 5 visible updates per second
 * instead of ~20. While it is negative, a subtree that also changed
 * on the previous tick defers its paint until the next credit. The oldest deferred entry refreshes
 * first. First rasters and the first change after a still tick always
 * render, so a static screen or a one-off update never shows stale pixels. */
enum { RASTER_BANK_FRAME_NS = 16666667 };
static int raster_budget_pct = -1;
static int64_t raster_bank_ns, raster_bank_at_ns;
static uint32_t stale_floor, stale_floor_next;
static int raster_refresh_owed;

static void raster_budget_tick(void) {
    if (raster_budget_pct < 0) {
        const char *v = lsk_getenv("IOSWINE_RASTER_BUDGET_PCT");
        int pct = 100;
        if (v && *v) {
            pct = 0;
            for (; *v >= '0' && *v <= '9' && pct <= 100; ++v)
                pct = pct * 10 + (*v - '0');
        }
        raster_budget_pct = pct > 100 ? 100 : pct;
    }
    native_gradient_off = equal(lsk_getenv("IOSWINE_NATIVE_GRADIENT"), "0");
    int64_t now = present_now_ns();
    int64_t cap = (int64_t)RASTER_BANK_FRAME_NS * 2 * raster_budget_pct / 100;
    if (!raster_bank_at_ns || now < raster_bank_at_ns)
        raster_bank_ns = cap;
    else
        raster_bank_ns += (now - raster_bank_at_ns) * raster_budget_pct / 100;
    if (raster_bank_ns > cap)
        raster_bank_ns = cap;
    raster_bank_at_ns = now;
    stale_floor = stale_floor_next;
    stale_floor_next = 0;
    raster_refresh_owed = 0;
}

static int raster_budget_active(void) {
    return raster_budget_pct > 0 && raster_budget_pct < 100;
}

static void raster_budget_charge(int64_t ns) {
    if (!raster_budget_active() || ns <= 0)
        return;
    /* Charge the full measured cost. Elapsed time during the draw already
     * earns its normal share at the next tick: with a 50 ms debt ceiling a
     * 200+ ms draw used to pay off all of its own debt at 25%. */
    raster_bank_ns -= ns;
}

/* A signature hit already drew the current pixels. On a miss, the old tile
 * may contain controls no longer visible (or be cropped to a different
 * part of the viewport). A deferred paint must not emit those pixels. */
static int raster_defer(void *layer, const char *reason, ca_rect *dst, uint32_t *texture, int forced) {
    ca_raster_reuse *e = forced || raster_budget_active() ? reuse_find(layer, reason) : NULL;
    if (!e || reuse_texture(e) < 0)
        return 0;
    if (!forced) {
        if (!e->changed || e->changed + 1 < cache.epoch || e->seen + 1 < cache.epoch)
            return 0;
        if (raster_bank_ns >= 0 && e->stale_ticks >= stale_floor)
            return 0;
    }
    if (e->stale_ticks + 1 > stale_floor_next)
        stale_floor_next = e->stale_ticks + 1;
    if (e->seen != cache.epoch)
        ++e->stale_ticks;
    e->seen = e->changed = cache.epoch;
    *texture = 0;
    *dst = (ca_rect){0};
    raster_refresh_owed = 1;
    return 1;
}

int ca_layer_capture_refresh_owed(void) {
    return raster_refresh_owed;
}

static ca_rect rect_union(ca_rect a, ca_rect b) {
    double x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
    double x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    double y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (ca_rect){x0, y0, x1 - x0, y1 - y0};
}

/* Conservative box of everything `l` paints (bounds, stroked path, shadow,
 * sublayers), in its own bounds coordinates, from model geometry. 0 when a
 * sublayer's content cannot be bounded (rotated child overflowing, deep tree). */
static int content_box(void *l, unsigned depth, unsigned *nodes, ca_rect *out) {
    if (depth > 16 || ++*nodes > 128)
        return 0;
    ca_rect b = GET(ca_rect, l, bounds);
    if (!scene_rect_ok(b))
        return 0;
    if (GET(unsigned char, l, clips)) {
        *out = b;
        return 1;
    }
    ca_rect box = b;
    if (is_kind(l, ca.shape_layer)) {
        void *path = GET(void *, l, path);
        if (path && !ca.path_empty(path)) {
            ca_rect pb = ca.path_bounds(path);
            double pad = GET(void *, l, strokeColor) ? GET(double, l, lineWidth) * 0.5 *
                                                           (sel.miterLimit ? GET(double, l, miterLimit) : 10.0)
                                                     : 0.0;
            if (!(pad >= 0 && pad < 4096 && scene_rect_ok(pb)))
                return 0;
            box = rect_union(box, (ca_rect){pb.x - pad, pb.y - pad, pb.w + 2 * pad, pb.h + 2 * pad});
        }
    }
    void *subs = GET(void *, l, subs);
    size_t count = subs ? GET(size_t, subs, count) : 0;
    for (size_t i = 0; i < count; ++i) {
        void *ch = child_at(subs, i);
        if (!ch || GET(unsigned char, ch, hidden))
            continue;
        ca_rect f = GET(ca_rect, ch, frame), cb = GET(ca_rect, ch, bounds), inner;
        if (!scene_rect_ok(f) || !content_box(ch, depth + 1, nodes, &inner))
            return 0;
        if (inner.x < cb.x || inner.y < cb.y || inner.x + inner.w > cb.x + cb.w ||
            inner.y + inner.h > cb.y + cb.h) {
            /* Overflowing child: map its box through an axis-aligned transform only. */
            ca_transform t = GET(ca_transform, ch, transform);
            if (!diag_transform(t, 0) || !(cb.w > 0 && cb.h > 0))
                return 0;
            double kx = f.w / cb.w, ky = f.h / cb.h;
            f = (ca_rect){f.x + (inner.x - cb.x) * kx, f.y + (inner.y - cb.y) * ky, inner.w * kx, inner.h * ky};
        }
        box = rect_union(box, f);
    }
    float so = GET(float, l, shadow);
    if (so > 0) {
        double r = GET(double, l, shadowRadius);
        ca_size off = GET(ca_size, l, shadowOffset);
        if (!(r >= 0 && r < 4096) || !__builtin_isfinite(off.width) || !__builtin_isfinite(off.height))
            return 0;
        box = rect_union(box, (ca_rect){box.x + off.width - 2 * r, box.y + off.height - 2 * r, box.w + 4 * r,
                                        box.h + 4 * r});
    }
    *out = box;
    return scene_rect_ok(box);
}

/* A rotated/skewed layer (reason layer-transform): rasterize its subtree once
 * in its own unrotated bounds and let the helper map that texture onto the
 * transformed parallelogram (op20 kind 9). The raster no longer depends on
 * the rotation, so a spinning needle or spinner reuses it every frame.
 * Returns not_affine when this path does not apply. */
static const char not_affine[] = "not-affine";
/* A stale affine tile is in local bitmap coordinates; the ordinary
 * layer-transform fallback stores a crop in screen coordinates. */
static const char affine_cache_key[] = "affine-layer-transform";
static const char *raster_affine_subtree(const char *reason, void *layer, void *src, const ca_node *n,
                                         ca_rect bounds, const float modulation[4], ca_rect *dst,
                                         uint32_t *texture) {
    if (!scene.affine_ok || !(connected & CA_LAYER_AFFINE) || !equal(reason, "layer-transform") ||
        !(n->xy != 0 || n->yx != 0) || !(bounds.w > 0 && bounds.h > 0) || !scene_rect_ok(bounds))
        return not_affine;
    /* Raster region in local points: the bounds when clipped, else every painted pixel. */
    ca_rect region = bounds;
    unsigned nodes = 0;
    if (!n->clips && !content_box(layer, 0, &nodes, &region))
        return not_affine;
    double m00 = n->sx * n->parent_sx, m01 = n->xy * n->parent_sx;
    double m10 = n->yx * n->parent_sy, m11 = n->sy * n->parent_sy;
    double det = m00 * m11 - m01 * m10;
    double k0 = m00 * m00 + m10 * m10, k1 = m01 * m01 + m11 * m11;
    double k = k0 > k1 ? k0 : k1;
    if (!(det > 1e-9 || det < -1e-9) || !(k > 0) || !__builtin_isfinite(k))
        return not_affine;
    /* sqrt by Newton (freestanding): pixels per point along the longer axis. */
    double r = k > 1 ? k : 1;
    for (unsigned i = 0; i < 40; ++i)
        r = 0.5 * (r + k / r);
    k = r;
    double tw_d = pixel_ceil(region.w * k), th_d = pixel_ceil(region.h * k);
    if (!(tw_d >= 1 && th_d >= 1 && tw_d <= IW_SCENE_MAX_DIM && th_d <= IW_SCENE_MAX_DIM))
        return not_affine;
    uint32_t tw = (uint32_t)tw_d, th = (uint32_t)th_d;
    size_t bytes = (size_t)tw * th * 4;
    if (bytes > (24u << 20))
        return not_affine;
    int over_budget = bytes > RASTER_FRAME_BYTES - raster_bytes || raster_attempts >= RASTER_SLOTS;
    /* Texture pixel (u, v) -> output pixel: frame center + M * (local - bounds center). */
    double fcx = n->parent_x + (n->frame.x + n->frame.w * 0.5) * n->parent_sx;
    double fcy = n->parent_y + (n->frame.y + n->frame.h * 0.5) * n->parent_sy;
    double bcx = bounds.x + bounds.w * 0.5, bcy = bounds.y + bounds.h * 0.5;
    ca_rect cd = {0, 0, tw, th};
    if (!validate_only) {
        ca_affine t = {k, 0, 0, -k, -region.x * k, th + region.y * k};
        ca_digest sig = {0};
        reuse_pose_free = 1;
        int reusable = raster_reuse_signature(layer, src, reason, tw, th, t, modulation, NULL, 0, (int)n->clips,
                                              &sig);
        reuse_pose_free = 0;
        int hit = reusable && reuse_lookup(layer, affine_cache_key, sig, 0, 0, &cd, texture);
        if (!hit && raster_defer(layer, affine_cache_key, &cd, texture, over_budget)) {
            reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
            hit = 1;
        }
        if (!hit) {
            if (over_budget) {
                reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
                return raster_budget_error(raster_attempts >= RASTER_SLOTS ? "frame-attempts" : "frame-bytes");
            }
            ++raster_attempts;
            raster_bytes += bytes;
            int64_t raster_start = present_now_ns();
            if (!reserve_pixels(bytes)) {
                reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
                return "subtree-allocation";
            }
            void *ctx = ca.bitmap(pixel_buf, tw, th, 8, (size_t)tw * 4, ca.rgb, 0x2002);
            if (!ctx) {
                reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
                return "subtree-context";
            }
            ca.clear(ctx, (ca_rect){0, 0, tw, th});
            ca.concat_ctm(ctx, t);
            if (n->clips && ca.clip_rect)
                ca.clip_rect(ctx, bounds);
            rendering = 1;
            ((void (*)(void *, void *, void *))ca.msg)(src, sel.render, ctx);
            ca.ctx_release(ctx);
            rendering = 0;
            raster_last_slot = -1;
            *texture = 0;
            const char *err = crop_and_cache_raster(0, 0, tw, th, modulation, &cd, texture);
            raster_budget_charge(present_now_ns() - raster_start);
            if (err) {
                reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
                if (!equal(err, "subtree-budget") ||
                    !raster_defer(layer, affine_cache_key, &cd, texture, 1))
                    return err;
            } else {
                reuse_store(layer, affine_cache_key, reusable, sig, 0, 0, cd, *texture);
            }
        }
        if (!*texture)
            return NULL;
    } else {
        if (over_budget)
            return raster_budget_error(raster_attempts >= RASTER_SLOTS ? "frame-attempts" : "frame-bytes");
        *texture = 1;
    }
    double lx = region.x + cd.x / k - bcx, ly = region.y + cd.y / k - bcy;
    double ox = fcx + m00 * lx + m01 * ly, oy = fcy + m10 * lx + m11 * ly;
    double u = cd.w / k, v = cd.h / k;
    double e1x = m00 * u, e1y = m10 * u, e2x = m01 * v, e2y = m11 * v;
    double xs[4] = {ox, ox + e1x, ox + e2x, ox + e1x + e2x}, ys[4] = {oy, oy + e1y, oy + e2y, oy + e1y + e2y};
    double x0 = xs[0], x1 = xs[0], y0 = ys[0], y1 = ys[0];
    for (unsigned i = 1; i < 4; ++i) {
        x0 = xs[i] < x0 ? xs[i] : x0;
        x1 = xs[i] > x1 ? xs[i] : x1;
        y0 = ys[i] < y0 ? ys[i] : y0;
        y1 = ys[i] > y1 ? ys[i] : y1;
    }
    x0 = pixel_floor(x0) - 1;
    y0 = pixel_floor(y0) - 1;
    *dst = (ca_rect){x0, y0, pixel_ceil(x1) + 1 - x0, pixel_ceil(y1) + 1 - y0};
    const double q[6] = {ox, oy, e1x, e1y, e2x, e2y};
    for (unsigned i = 0; i < 6; ++i) {
        if (!(q[i] >= -16777216.0 && q[i] <= 16777216.0))
            return "geometry-range";
        scene.raster_quad[i] = (float)q[i];
    }
    scene.raster_affine = 1;
    return NULL;
}

#define REFUSE(why) do { raster_why = (why); return reason; } while (0)
static const char *raster_subtree_unlogged(const char *reason, void *layer, const ca_node *n, const float mult[4],
                                           ca_rect *dst, uint32_t *texture) {
    raster_why = NULL;
    raster_why_layer = NULL;
    static const char *const supported[] = {
        "presentation-animation", "special-layer", "backing-image", "layer-mask", "corner-shape",
        "elliptical-corner", "nested-rounded-clip", "corner-contents", "border-shape", "border-scale",
        "border-antialiasing", "border-offset", "border-color", "group-opacity", "filter-order-or-type",
        "non-ca-filter", "layer-transform", "sublayer-transform", "shadow", "shape-active-stroke",
        "contents-type", "contents-transform", "missing-text-backing", "vibrant-aware",
        "vibrant-leaf-layout", "compositing-filter"
    };
    unsigned i = 0;
    size_t reasons = sizeof(supported) / sizeof(*supported);
    while (i < reasons && !equal(supported[i], reason))
        ++i;
    if (i == reasons || !sel.render || !ca.concat_ctm)
        REFUSE("unsupported");
    if (ca.replicator_layer && sel.instanceCount && is_kind(layer, ca.replicator_layer))
        return raster_replicator(reason, layer, n, mult, dst, texture);
    int local_vibrant = equal(reason, "vibrant-aware");
    int vibrant_layout = equal(reason, "vibrant-leaf-layout");
    int vibrant_aware = 0, has_vibrant_matrix = 0;
    ca_color_matrix local_matrix = {{0}};
    if (local_vibrant) {
        if (n->count || !read_vibrant_matrix(layer, &local_matrix, 0, &vibrant_aware))
            REFUSE("vibrant-matrix");
        has_vibrant_matrix = 1;
    } else if (vibrant_layout) {
        has_vibrant_matrix = read_vibrant_matrix(layer, &local_matrix, 1, &vibrant_aware);
    }
    if (equal(reason, "compositing-filter")) {
        if (!n->count || !has_raster_blend_child(n->children, n->count))
            REFUSE("blend-child");
    }
    ca_rect bounds = n->bounds;
    float modulation[4] = {mult[0], mult[1], mult[2], mult[3]};
    /* CAPortalLayer inherits CALayer's CPU renderer: it does not draw its
     * render-server reference. Resolve a simple in-process mirror explicitly. */
    int portal = is_kind(layer, ca.portal_layer);
    void *source = portal ? GET(void *, layer, portalSource) : NULL;
    void *model_root = layer;
    if (source) {
        void *psubs = GET(void *, layer, subs);
        if (GET(unsigned char, layer, portalPosition) || GET(unsigned char, layer, portalTransform) ||
            GET(void *, layer, portalOverrides) || GET(void *, layer, mask) || GET(void *, layer, bg) ||
            GET(void *, layer, contents) || (psubs && GET(size_t, psubs, count)) ||
            GET(double, layer, border) || GET(float, layer, shadow) || GET(double, layer, radius) ||
            (n->clips && !ca.clip_rect) || !source_over(GET(void *, layer, composite), layer))
            REFUSE("portal");
        model_root = source;
    }
    /* Inspect model topology (never presentationLayer.sublayers) and detect
     * any custom initWithLayer: subclass before calling presentationLayer or
     * renderInContext: (Astra #14: UniversalMediaPlayer.MediaPlayerNodeLayer). */
    unsigned nodes = 0;
    int has_custom_copy_init = 0;
    int local_sub = equal(reason, "sublayer-transform");
    if (!local_raster_tree(model_root, 0, &nodes, local_sub, &has_custom_copy_init)) {
        if (raster_why == nonlocal_paint && !portal && !scene.portal_depth)
            return nonlocal_paint; /* topology changed; an old local tile is no longer valid */
        REFUSE("local-tree");
    }
    void *src = model_root;
    if (source) {
        if (!has_custom_copy_init && !model_values_only) {
            void *pose = GET(void *, source, presentation);
            if (pose)
                src = pose;
        }
        bounds = GET(ca_rect, src, bounds);
        float scale = GET(float, layer, portalScale);
        if (bounds.w != n->bounds.w || bounds.h != n->bounds.h || !(scale >= 0 && scale <= 1) ||
            (!GET(unsigned char, layer, portalOpacity) && GET(float, src, opacity) != 1))
            REFUSE("portal-geometry");
        modulation[3] *= n->opacity * scale;
    } else if (!has_custom_copy_init) {
        /* A static container can contain animated descendants. Render the whole
         * presentation subtree when CA has one and no node overrides initWithLayer:. */
        src = n->pose;
        if (!src && !model_values_only)
            src = GET(void *, layer, presentation);
        if (!src)
            src = layer;
    } else if (n->pose) {
        bounds = GET(ca_rect, layer, bounds);
    }
    if (!source_over(GET(void *, src, composite), src))
        REFUSE("composite");
    if (src != model_root) {
        if (!raster_affine(GET(ca_transform, src, transform)))
            REFUSE("pose-transform");
        if (local_sub) {
            ca_transform psub = GET(ca_transform, src, subTransform);
            for (unsigned k = 0; k < 16; ++k)
                if (!__builtin_isfinite(psub.cell[k]))
                    REFUSE("pose-subtransform");
        }
    }
    if (!portal) {
        const char *aerr = raster_affine_subtree(reason, layer, src, n, bounds, modulation, dst, texture);
        if (aerr != not_affine)
            return aerr;
    }
    ca_rect f = {n->parent_x + n->frame.x * n->parent_sx, n->parent_y + n->frame.y * n->parent_sy,
                 n->frame.w * n->parent_sx, n->frame.h * n->parent_sy};
    ca_rect area = n->parent_clip;
    void *model_subs = GET(void *, model_root, subs);
    size_t model_sc = model_subs ? GET(size_t, model_subs, count) : 0;
    /* Unclipped descendants, paths and shadows can extend past frame. */
    int bounded_leaf = !portal && !n->any_shape &&
                       (((equal(reason, "backing-image") || equal(reason, "presentation-animation") ||
                          equal(reason, "layer-transform")) &&
                         !has_enabled_filters(GET(void *, src, filters))) ||
                        local_vibrant) &&
                       !model_sc &&
                       !GET(double, src, border) && GET(float, src, shadow) == 0 &&
                       !GET(unsigned char, n->cls, special);
    if (n->clips || bounded_leaf) {
        if (!alpha_rect_intersect(area, f, &area))
            return NULL;
    } else if (!portal && n->allow_raster && equal(reason, "special-layer") &&
               !model_sc && !GET(double, src, border) && GET(float, src, shadow) == 0 &&
               (equal(ca.class_name(layer), "CASDFLayer") ||
                starts_with(ca.class_name(layer), "CASDF"))) {
        /* Bound unclipped CASDFLayer leaves (Astra #2: Telegram Liquid Lens pill)
         * to their transformed frame + 32 pt SDF spread margin intersected with
         * parent_clip instead of allocating a 9.76 MB full-screen bitmap. */
        double pad_x = 32.0 * fabs_d(n->parent_sx);
        double pad_y = 32.0 * fabs_d(n->parent_sy);
        if (__builtin_isfinite(pad_x) && __builtin_isfinite(pad_y)) {
            ca_rect sarea = {f.x - pad_x, f.y - pad_y, f.w + 2.0 * pad_x, f.h + 2.0 * pad_y};
            if (!alpha_rect_intersect(area, sarea, &area))
                return NULL;
        }
    } else if (!portal && n->native_shape && equal(reason, "shape-active-stroke") &&
               !model_sc && !has_enabled_filters(GET(void *, src, filters)) &&
               !GET(double, src, border) && GET(float, src, shadow) == 0) {
        /* Bound unclipped stroked CAShapeLayer leaves (e.g. Discord/Telegram/
         * YouTube/SpeedTest spinners & corner strokes) to path bounds + stroke
         * margin (unioned with bounds when backgroundColor is set) instead of
         * allocating and scanning a full-screen 1080x2400 bitmap every frame. */
        void *spath = GET(void *, src, path);
        double lw = GET(double, src, lineWidth);
        if (spath && !ca.path_empty(spath) && __builtin_isfinite(lw) && lw >= 0) {
            ca_rect pb = ca.path_bounds(spath);
            double miter = sel.miterLimit ? GET(double, src, miterLimit) : 10.0;
            if (!__builtin_isfinite(miter) || miter < 1.0)
                miter = 1.0;
            double pad = lw * miter + 2.0;
            if (__builtin_isfinite(pb.x) && __builtin_isfinite(pb.y) &&
                __builtin_isfinite(pb.w) && __builtin_isfinite(pb.h) &&
                pb.w >= 0 && pb.h >= 0 && __builtin_isfinite(pad)) {
                double lx0 = pb.x - pad, ly0 = pb.y - pad;
                double lx1 = pb.x + pb.w + pad, ly1 = pb.y + pb.h + pad;
                if (GET(void *, src, bg)) {
                    if (bounds.x < lx0) lx0 = bounds.x;
                    if (bounds.y < ly0) ly0 = bounds.y;
                    if (bounds.x + bounds.w > lx1) lx1 = bounds.x + bounds.w;
                    if (bounds.y + bounds.h > ly1) ly1 = bounds.y + bounds.h;
                }
                double lcx = bounds.x + bounds.w * 0.5, lcy = bounds.y + bounds.h * 0.5;
                double fcx = f.x + f.w * 0.5, fcy = f.y + f.h * 0.5;
                const double xs[4] = {lx0, lx1, lx0, lx1};
                const double ys[4] = {ly0, ly0, ly1, ly1};
                double min_px = 0, max_px = 0, min_py = 0, max_py = 0;
                int ok = 1;
                for (unsigned k = 0; k < 4; ++k) {
                    double dx = xs[k] - lcx, dy = ys[k] - lcy;
                    double px = fcx + (dx * n->sx + dy * n->xy) * n->parent_sx;
                    double py = fcy + (dx * n->yx + dy * n->sy) * n->parent_sy;
                    if (!__builtin_isfinite(px) || !__builtin_isfinite(py)) {
                        ok = 0;
                        break;
                    }
                    if (!k || px < min_px) min_px = px;
                    if (!k || px > max_px) max_px = px;
                    if (!k || py < min_py) min_py = py;
                    if (!k || py > max_py) max_py = py;
                }
                if (ok) {
                    ca_rect sarea = {min_px, min_py, max_px - min_px, max_py - min_py};
                    if (!alpha_rect_intersect(area, sarea, &area))
                        return NULL;
                }
            }
        }
    }
    double x = pixel_floor(area.x), y = pixel_floor(area.y);
    uint32_t w = (uint32_t)(pixel_ceil(area.x + area.w) - x);
    uint32_t h = (uint32_t)(pixel_ceil(area.y + area.h) - y);
    size_t bytes = (size_t)w * h * 4;
    if (!bytes || bytes > (24u << 20))
        return raster_budget_error("raster-extent");
    int over_frame_budget = bytes > RASTER_FRAME_BYTES - raster_bytes || raster_attempts >= RASTER_SLOTS;
    if (validate_only) {
        if (over_frame_budget)
            return raster_budget_error(raster_attempts >= RASTER_SLOTS ? "frame-attempts" : "frame-bytes");
        ++raster_attempts;
        raster_bytes += bytes;
    }
    /* The center of an affine-transformed rectangle maps to the center of
     * its bounding box, including nondefault anchors and transform translation. */
    double cx = bounds.x + bounds.w / 2, cy = bounds.y + bounds.h / 2;
    ca_affine t = {n->sx * n->parent_sx, -n->yx * n->parent_sy,
                   n->xy * n->parent_sx, -n->sy * n->parent_sy, 0, 0};
    t.tx = f.x + f.w / 2 - x - t.a * cx - t.c * cy;
    t.ty = y + h - f.y - f.h / 2 - t.b * cx - t.d * cy;
    if (!__builtin_isfinite(t.tx) || !__builtin_isfinite(t.ty))
        return "geometry-range";
    *dst = (ca_rect){x, y, w, h};
    if (validate_only) {
        *texture = 1;
        return NULL;
    }
    ca_digest reuse_sig = {0};
    int reusable = raster_reuse_signature(model_root, src, reason, w, h, t, modulation,
                                          has_vibrant_matrix ? &local_matrix : NULL, vibrant_aware,
                                          source && n->clips, &reuse_sig);
    if (reusable && reuse_lookup(layer, reason, reuse_sig, x, y, dst, texture))
        return NULL;
    if (raster_defer(layer, reason, dst, texture, 0)) {
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        return NULL;
    }
    if (over_frame_budget) {
        /* Refresh this subtree on a later tick and keep its siblings moving. */
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        if (raster_defer(layer, reason, dst, texture, 1))
            return NULL;
        return raster_budget_error(raster_attempts >= RASTER_SLOTS ? "frame-attempts" : "frame-bytes");
    }
    ++raster_attempts;
    raster_bytes += bytes;
    int64_t raster_start = present_now_ns();
    if (!reserve_pixels(bytes)) {
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        return "subtree-allocation";
    }
    void *ctx = ca.bitmap(pixel_buf, w, h, 8, (size_t)w * 4, ca.rgb, 0x2002);
    if (!ctx) {
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        return "subtree-context";
    }
    ca.clear(ctx, (ca_rect){0, 0, w, h});
    ca.concat_ctm(ctx, t);
    if (source && n->clips)
        ca.clip_rect(ctx, bounds);
    rendering = 1;
    ((void (*)(void *, void *, void *))ca.msg)(src, sel.render, ctx);
    ca.ctx_release(ctx);
    rendering = 0;
    if (has_vibrant_matrix) {
        if (vibrant_aware)
            apply_vibrant_coverage_matrix_bgra(pixel_buf, (size_t)w * h, &local_matrix);
        else
            apply_color_matrix_bgra(pixel_buf, (size_t)w * h, &local_matrix);
    }
    raster_last_slot = -1;
    const char *err = crop_and_cache_raster(x, y, w, h, modulation, dst, texture);
    raster_budget_charge(present_now_ns() - raster_start);
    if (!err) {
        reuse_store(layer, reason, reusable, reuse_sig, x, y, *dst, *texture);
    } else {
        reuse_release_refs(reuse_scratch.refs, &reuse_scratch.count);
        if (equal(err, "subtree-budget") && raster_defer(layer, reason, dst, texture, 1))
            err = NULL; /* resident raster pool full this frame */
    }
    return err;
}

#undef REFUSE

/* Each CPU subtree raster costs renderInContext:, a full-bitmap scan and a
 * compare or upload on every frame. Name each distinct (reason, class) once
 * per session so a slow app's live log says which layers take this path. */
enum { RASTER_LOG_SLOTS = 16 };
static struct {
    const char *reason;
    void *cls;
} raster_logged[RASTER_LOG_SLOTS];
static unsigned raster_logged_count;

static void raster_refused_detail(const char *reason, const char *err, void *layer, const ca_node *n) {
    static struct {
        const char *reason, *why;
        void *cls;
    } seen[16];
    static unsigned seen_count;
    void *cls = n->cls ? n->cls : GET(void *, layer, cls);
    int budget = equal(err, "subtree-budget");
    const char *why = err == reason || budget ? (raster_why ? raster_why : "?") : err;
    if (seen_count >= 16 || !ca.class_name)
        return;
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i].reason == reason && seen[i].cls == cls && equal(seen[i].why, why))
            return;
    seen[seen_count].reason = reason;
    seen[seen_count].why = why;
    seen[seen_count].cls = cls;
    ++seen_count;
    char line[320];
    void *owner = GET(void *, layer, delegate);
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] raster-refused reason=");
    pos = append(line, pos, sizeof(line), reason);
    pos = append(line, pos, sizeof(line), " why=");
    if (budget) {
        pos = append(line, pos, sizeof(line), "subtree-budget limit=");
        pos = append(line, pos, sizeof(line), why);
        pos = append(line, pos, sizeof(line), " action=omit-subtree");
        ca_raster_reuse *e = reuse_find(layer, reason);
        pos = append(line, pos, sizeof(line), " previous=");
        pos = append(line, pos, sizeof(line), !e ? "none" : reuse_texture(e) < 0 ? "evicted" : "resident");
        if (equal(reason, "layer-transform")) {
            ca_raster_reuse *ae = reuse_find(layer, affine_cache_key);
            pos = append(line, pos, sizeof(line), " previous-affine=");
            pos = append(line, pos, sizeof(line), !ae ? "none" : reuse_texture(ae) < 0 ? "evicted" : "resident");
        }
        pos = append(line, pos, sizeof(line), " raster_bytes=");
        pos = number(line, pos, sizeof(line), raster_bytes);
        pos = append(line, pos, sizeof(line), " attempts=");
        pos = number(line, pos, sizeof(line), raster_attempts);
    } else {
        pos = append(line, pos, sizeof(line), why);
        if (equal(why, "replicator")) {
            pos = append(line, pos, sizeof(line), ":");
            pos = number(line, pos, sizeof(line), (unsigned)replicator_why_line);
        }
    }
    pos = append(line, pos, sizeof(line), " layer=");
    pos = append(line, pos, sizeof(line), ca.class_name(layer));
    pos = append(line, pos, sizeof(line), " owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    if (err == reason && raster_why_layer) {
        pos = append(line, pos, sizeof(line), " node=");
        pos = append(line, pos, sizeof(line), ca.class_name(raster_why_layer));
    }
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static const char *raster_subtree(const char *reason, void *layer, const ca_node *n, const float mult[4],
                                  ca_rect *dst, uint32_t *texture) {
    const char *err = raster_subtree_unlogged(reason, layer, n, mult, dst, texture);
    if (err && !validate_only)
        raster_refused_detail(reason, err, layer, n);
    if (equal(err, "subtree-budget") || err == nonlocal_paint) {
        /* There is no usable tile within the hard limits. Roll back this
         * subtree's draws as for a transparent raster; siblings can still
         * animate. Don't cache the omission: retry on the next capture. */
        *texture = 0;
        *dst = (ca_rect){0};
        return NULL;
    }
    if (err || validate_only || !*texture || raster_logged_count >= RASTER_LOG_SLOTS || !ca.class_name)
        return err;
    void *cls = n->cls ? n->cls : GET(void *, layer, cls);
    for (unsigned i = 0; i < raster_logged_count; ++i)
        if (raster_logged[i].reason == reason && raster_logged[i].cls == cls)
            return err;
    raster_logged[raster_logged_count].reason = reason;
    raster_logged[raster_logged_count].cls = cls;
    ++raster_logged_count;
    char line[256];
    void *owner = GET(void *, layer, delegate);
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] raster-fallback reason=");
    pos = append(line, pos, sizeof(line), reason);
    pos = append(line, pos, sizeof(line), " layer=");
    pos = append(line, pos, sizeof(line), ca.class_name(layer));
    pos = append(line, pos, sizeof(line), " owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    pos = append(line, pos, sizeof(line), " px=");
    pos = number(line, pos, sizeof(line), (unsigned)dst->w);
    pos = append(line, pos, sizeof(line), "x");
    pos = number(line, pos, sizeof(line), (unsigned)dst->h);
    pos = append(line, pos, sizeof(line), " animated=");
    pos = number(line, pos, sizeof(line), n->pose != NULL);
    line[pos++] = '\n';
    sys_write(2, line, pos);
    return err;
}

static size_t format_accepted(char *line, size_t cap, size_t windows, int readback) {
    unsigned vibrant = 0, path_clips = 0;
    for (uint32_t i = 0; i < scene.header.count; ++i) {
        vibrant += scene.draws[i].kind == IW_SCENE_VIBRANT_MASK;
        path_clips += scene.draws[i].kind == IW_SCENE_BEGIN_CLIP;
    }
    size_t n = append(line, 0, cap, "[ca-layers] accepted");
#define FIELD(name, v) \
    do { \
        n = append(line, n, cap, name); \
        n = number(line, n, cap, v); \
    } while (0)
    FIELD(" frame=", accepted);
    FIELD(" windows=", (unsigned)windows);
    FIELD(" nodes=", scene.visited);
    FIELD(" draws=", scene.header.count);
    FIELD(" fallback=", scene.fallbacks);
    FIELD(" textures=", scene.textures);
    FIELD(" uploaded=", uploads);
    FIELD(" reused=", hits);
    FIELD(" images=", images);
    FIELD(" surfaces=", surfaces);
    FIELD(" stores=", backings);
    FIELD(" tinted=", tinted_images);
    FIELD(" vibrant=", vibrant);
    FIELD(" backdrops=", scene.backdrops);
    if (scene.opaque_atop)
        FIELD(" sourceAtopOpaque=", scene.opaque_atop);
    if (path_clips)
        FIELD(" pathClips=", path_clips);
#undef FIELD
    n = append(line, n, cap, readback ? " output=readback" : " output=scanout");
    line[n++] = '\n';
    return n;
}

static size_t sweep_textures_collect(uint32_t *releases) {
    size_t count = 0;
    /* 0. Drain stale IOSurface handles invalidated earlier in this frame. */
    if (deferred_release_count) {
        size_t take = deferred_release_count;
        if (take > CA_SUBMIT_MAX_RELEASES)
            take = CA_SUBMIT_MAX_RELEASES;
        for (size_t i = 0; i < take; ++i)
            releases[count++] = deferred_releases[i];
        size_t remain = deferred_release_count - take;
        for (size_t i = 0; i < remain; ++i)
            deferred_releases[i] = deferred_releases[take + i];
        deferred_release_count = remain;
    }
    /* 1. Evict entries idle longer than CA_LRU_MAX_IDLE_FRAMES, plus any
     * unseen IOSurface entry whose live seed already changed. */
    for (unsigned i = 0; i < RASTER_SLOTS && count < CA_SUBMIT_MAX_RELEASES; ++i) {
        ca_layer_bitmap *e = &raster_cache[i];
        if (e->pixels && (uint32_t)(cache.epoch - e->seen) > CA_LRU_MAX_IDLE_FRAMES) {
            releases[count++] = e->handle;
            drop_bitmap(e);
        }
    }
    for (unsigned i = 0; i < CA_TEXTURE_LIMIT && count < CA_SUBMIT_MAX_RELEASES;) {
        ca_texture_entry *e = &cache.entry[i];
        int idle = e->handle && (uint32_t)(cache.epoch - e->seen) > CA_LRU_MAX_IDLE_FRAMES;
        int stale_surface = e->handle && e->key.surface && e->seen != cache.epoch &&
                            ca.get_seed && ca.get_seed(e->key.surface) != e->key.seed;
        if (!idle && !stale_surface) {
            ++i;
            continue;
        }
        releases[count++] = e->handle;
        drop_entry(e);
        --resident_textures;
        ca_texture_close_hole(&cache, i); /* check the entry moved into i, too */
    }
    for (unsigned i = 0; i < BITMAPS && count < CA_SUBMIT_MAX_RELEASES; ++i) {
        ca_layer_bitmap *e = &bitmaps[i];
        if (!e->layer || (uint32_t)(cache.epoch - e->seen) <= CA_LRU_MAX_IDLE_FRAMES)
            continue;
        if (e->handle)
            releases[count++] = e->handle;
        drop_bitmap(e);
    }
    for (unsigned i = 0; i < ALPHA_CACHE_SLOTS && count < CA_SUBMIT_MAX_RELEASES; ++i) {
        ca_alpha_entry *e = &alpha_cache[i];
        if ((!e->handle && !e->empty) || (uint32_t)(cache.epoch - e->seen) <= CA_LRU_MAX_IDLE_FRAMES)
            continue;
        if (e->handle)
            releases[count++] = e->handle;
        drop_alpha_entry(e);
    }
    /* 2. Enforce strict guest LRU cap (<= 384 handles, <= 96 MiB) by evicting
     * oldest unseen entries (seen != cache.epoch). */
    unsigned handles = 0;
    size_t bytes = 0;
    lru_resident_usage(&handles, &bytes);
    while (count < CA_SUBMIT_MAX_RELEASES && (handles > CA_LRU_MAX_TEXTURES || bytes > CA_LRU_MAX_BYTES)) {
        uint32_t vh = 0;
        size_t vb = 0;
        if (!lru_evict_one(0, &vh, &vb))
            break;
        releases[count++] = vh;
        if (handles)
            --handles;
        bytes = bytes >= vb ? bytes - vb : 0;
    }
    return count;
}

#ifdef CA_LAYER_CAPTURE_TEST
__attribute__((unused)) static int sweep_textures(void) {
    uint32_t releases[CA_SUBMIT_MAX_RELEASES];
    size_t count = sweep_textures_collect(releases);
    if (!count)
        return 1;
    ca_submit_sync();
    return ca_layer_release_many(releases, count);
}
#endif

static const char *raster_subtree_prof(const char *reason, void *layer, const ca_node *n, const float mult[4],
                                       ca_rect *dst, uint32_t *texture) {
    int prof = CA_PROF_ENTER(CA_PROF_ST_RASTER);
    const char *err = raster_subtree(reason, layer, n, mult, dst, texture);
    CA_PROF_LEAVE(prof);
    return err;
}

static const char *read_paint_prof(void *layer, const ca_node *n, ca_paint *p) {
    int prof = CA_PROF_ENTER(CA_PROF_ST_ENCODE);
    const char *err = read_paint(layer, n, p);
    CA_PROF_LEAVE(prof);
    return err;
}

static const char *build_capture_scene(const ca_scene_reader *reader, void *const *roots, size_t count,
                                       uint32_t w, uint32_t h, double scale);

/* A presentation scene that fails falls back to committed model values: the
 * animation is not shown (a sheet or menu appears frozen until it ends). Name
 * each (reason, class) once per session. */
static void model_fallback_detail(const char *reason, void *layer) {
    static struct {
        const char *reason;
        void *cls;
    } seen[16];
    static unsigned seen_count;
    if (!ca.class_name || seen_count >= 16)
        return;
    void *cls = layer ? GET(void *, layer, cls) : NULL;
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i].reason == reason && seen[i].cls == cls)
            return;
    seen[seen_count].reason = reason;
    seen[seen_count].cls = cls;
    ++seen_count;
    char line[256];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] model-fallback reason=");
    pos = append(line, pos, sizeof(line), reason);
    pos = append(line, pos, sizeof(line), " layer=");
    pos = append(line, pos, sizeof(line), layer ? ca.class_name(layer) : "none");
    void *owner = layer ? GET(void *, layer, delegate) : NULL;
    pos = append(line, pos, sizeof(line), " owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    line[pos++] = '\n';
    sys_write(2, line, pos);
    if (layer && ca.ready && equal(reason, "shadow"))
        shadow_detail(layer);
    if (layer && ca.ready && equal(reason, "geometry"))
        geometry_detail(layer);
}

/* A subtree that failed with its in-flight values was drawn with fewer of
 * them; everything else in the frame kept animating. Once per (reason, class). */
static void reduced_subtree_detail(const char *reason, void *layer) {
    static struct {
        const char *reason;
        void *cls;
    } seen[16];
    static unsigned seen_count;
    if (!ca.class_name || seen_count >= 16)
        return;
    void *cls = layer ? GET(void *, layer, cls) : NULL;
    for (unsigned i = 0; i < seen_count; ++i)
        if (seen[i].reason == reason && seen[i].cls == cls)
            return;
    seen[seen_count].reason = reason;
    seen[seen_count].cls = cls;
    ++seen_count;
    char line[256];
    size_t pos = append(line, 0, sizeof(line), "[ca-layers] pose-subtree reason=");
    pos = append(line, pos, sizeof(line), reason);
    pos = append(line, pos, sizeof(line), " layer=");
    pos = append(line, pos, sizeof(line), layer ? ca.class_name(layer) : "none");
    void *owner = layer ? GET(void *, layer, delegate) : NULL;
    pos = append(line, pos, sizeof(line), " owner=");
    pos = append(line, pos, sizeof(line), owner ? ca.class_name(owner) : "none");
    line[pos++] = '\n';
    sys_write(2, line, pos);
}

static const char *build_capture_scene(const ca_scene_reader *reader, void *const *roots, size_t count,
                                       uint32_t w, uint32_t h, double scale) {
    used_presentation = 0;
    ca_scene_raster raster = sel.render ? (CA_PROF_ON() ? raster_subtree_prof : raster_subtree) : NULL;
    int prof = CA_PROF_ENTER(CA_PROF_ST_WALK);
    raster_bytes = raster_attempts = 0;
    anim_obs_expected = count;
    anim_obs_visited = 0;
    anim_obs_seen = 0;
    anim_obs_incomplete = 0;
    scene.unit_texture = group_opacity_enabled() ? unit_texture : NULL;
    scene.cutout_coverage = cutout_coverage;
    /* IOSWINE_CA_POSE_RETRY=0: whole-frame model fallback only (A/B runs). */
    static ca_scene_pose pose;
    static int pose_retry = -1;
    if (pose_retry < 0)
        pose_retry = !equal(lsk_getenv("IOSWINE_CA_POSE_RETRY"), "0");
    if (!pose.mask) {
        pose.mask = scene_pose_mask;
        pose.reads = scene_pose_reads;
    }
    const char *err =
        ca_scene_build_posed(&scene, reader, roots, count, w, h, scale, raster, pose_retry ? &pose : NULL);
    /* A sampled fade may momentarily need a group-opacity render target, or
     * a spring can overshoot the supported geometry. The scene builder first
     * retries just the failing subtree with fewer presentation values; only
     * if that fails is the whole frame drawn from the committed model.
     * Never retry wire/resource errors here. */
    if (used_presentation && (equal(err, "group-opacity") || equal(err, "geometry") ||
        equal(err, "geometry-range") || equal(err, "elliptical-corner") ||
        equal(err, "nested-rounded-clip") || equal(err, "corner-shape") ||
        equal(err, "border-scale") || equal(err, "shadow"))) {
        CA_PROF_MODEL(err);
        if (!validate_only)
            model_fallback_detail(err, scene.failed_layer);
        model_values_only = 1;
        pose_allow = 0;
        raster_bytes = raster_attempts = 0;
        anim_obs_expected = count;
        anim_obs_visited = 0;
        anim_obs_seen = 0;
        anim_obs_incomplete = 0;
        err = ca_scene_build_with_raster(&scene, reader, roots, count, w, h, scale, raster);
        model_values_only = 0;
        pose_allow = CA_POSE_ALL;
    }
    if (!err && scene.reduced_subtrees) {
        CA_PROF_SUBMODEL(scene.reduced_reason);
        if (!validate_only)
            reduced_subtree_detail(scene.reduced_reason, scene.reduced_layer);
    }
    /* hidesSourceLayer: a source painted before its portal (a context-menu
     * lift, a drag preview), or a portal that went away. Walk once more with
     * the updated source set; steady frames reuse it without a second walk. */
    if (!err && ca_scene_hidden_sources_changed(&scene)) {
        raster_bytes = raster_attempts = 0;
        anim_obs_expected = count;
        anim_obs_visited = 0;
        anim_obs_seen = 0;
        anim_obs_incomplete = 0;
        err = ca_scene_build_posed(&scene, reader, roots, count, w, h, scale, raster, pose_retry ? &pose : NULL);
    }
    CA_PROF_LEAVE(prof);
    return err;
}

static int reconfigure_scanout_only(int stopped) {
    if (!connected)
        return 1;
    /* A replacement target needs the identical scene again. Preserve the
     * previous header for decline()'s transient-layout retention policy. */
    redraw_required = 1;
    if (session_output != IW_SCENE_SCANOUT)
        return 1;
    if (stopped && scanout_configured) {
        ca_submit_sync();
        if (!ca_layer_configure_scanout(CA_CONFIG_RECEIPTS, 0))
            return 0;
    }
    scanout_configured = 0;
    return 1;
}

int ca_layer_capture_animation_observation(int *seen_animation, int *complete_observation) {
    if (seen_animation)
        *seen_animation = last_anim_seen;
    if (complete_observation)
        *complete_observation = last_anim_complete;
    return last_anim_complete;
}

static void publish_animation_observation(void) {
    last_anim_seen = anim_obs_seen;
    last_anim_complete = !anim_obs_incomplete && !scene.fallbacks && !raster_attempts &&
                         anim_obs_visited == anim_obs_expected;
}

/* Diagnostics: IOSWINE_CA_READBACK_DIR=<dir> writes every accepted readback
 * frame as <dir>/fNNNNNN.ppm, downsampled 3x (host QEMU frame sequences). */
static void dump_readback(uint32_t w, uint32_t h) {
#ifndef CA_LAYER_CAPTURE_TEST
    static unsigned seq;
    const char *dir = lsk_getenv("IOSWINE_CA_READBACK_DIR");
    if (!dir || !*dir || !pixel_buf)
        return;
    char path[512];
    size_t n = append(path, 0, sizeof(path) - 16, dir);
    n = append(path, n, sizeof(path), "/f");
    unsigned v = seq++;
    for (int d = 5; d >= 0; --d) {
        unsigned p = 1;
        for (int k = 0; k < d; ++k) p *= 10;
        path[n++] = (char)('0' + (v / p) % 10);
    }
    n = append(path, n, sizeof(path), ".ppm");
    path[n] = 0;
    int fd = (int)sys4(SYS_openat, -100 /* AT_FDCWD */, path, 01 | 0100 | 01000 /* WRONLY|CREAT|TRUNC */, 0644);
    if (fd < 0)
        return;
    uint32_t ow = w / 3, oh = h / 3;
    char hdr[40];
    size_t hn = append(hdr, 0, sizeof(hdr), "P6\n");
    hn = number(hdr, hn, sizeof(hdr), ow);
    hn = append(hdr, hn, sizeof(hdr), " ");
    hn = number(hdr, hn, sizeof(hdr), oh);
    hn = append(hdr, hn, sizeof(hdr), "\n255\n");
    sys_write(fd, hdr, hn);
    uint8_t row[2048 * 3];
    const uint8_t *px = (const uint8_t *)pixel_buf;
    for (uint32_t y = 0; y < oh; ++y) {
        uint32_t cols = ow < 2048 ? ow : 2048;
        for (uint32_t x = 0; x < cols; ++x) {
            const uint8_t *s = px + ((size_t)(y * 3) * w + x * 3) * 4;
            row[x * 3] = s[2];
            row[x * 3 + 1] = s[1];
            row[x * 3 + 2] = s[0];
        }
        sys_write(fd, row, (size_t)cols * 3);
    }
    sys1(SYS_close, fd);
#else
    (void)w;
    (void)h;
#endif
}

int ca_layer_capture(void *(*resolve)(const char *), void *const *roots, size_t count, uint32_t w, uint32_t h,
                     double scale) {
    last_anim_seen = 0;
    last_anim_complete = 0;
    if (rendering)
        return CA_PROF_SKIP(CA_PROF_SKIP_REENTRANT);
    if (retry_at && present_now_ns() < retry_at)
        return CA_PROF_SKIP(CA_PROF_SKIP_BACKOFF);
    /* Submitting into a full presenter queue parks the submit thread in the
     * helper until the next latch, and then the next upload parks main. Keep
     * the damage for the next pump slot instead. */
    if (connected && scanout_configured && ca_layer_presenter_busy(present_now_ns()))
        return CA_PROF_SKIP(CA_PROF_SKIP_PRESENTER);
    scene.failed_layer = NULL;
    if (!feature_list_contains(lsk_getenv("FEATUREFLAGS_DISABLED"), "SwiftUI/Solarium") ||
        feature_list_contains(lsk_getenv("FEATUREFLAGS_ENABLED"), "SwiftUI/Solarium"))
        return decline("classic-mode-required");
    if (!roots || !count || !w || !h)
        return decline("no-complete-visible-windows");
    const char *mode = lsk_getenv("IOSWINE_CA_LAYER_OUTPUT");
    int readback = equal(mode, "readback");
    if (mode && !readback && !equal(mode, "scanout"))
        return decline("output-mode");
    uint32_t output = readback ? IW_SCENE_READBACK : IW_SCENE_SCANOUT;
    if (connected && session_output != output)
        reset_session(); /* a new scanout target requires SCANOUT_CONFIG */
    /* ISWS HELLO/READY establishes the input, INFO and visibility subscription
     * used by touch_reader. Its mandatory v1 memfd is never presented here. */
    if (!present_connected() || present_stride() / 4 != w || present_height() != h) {
        reconfigure_scanout_only(0);
        last_visibility = (isws_visibility_t){0};
        last_info_revision = present_info_revision();
        have_info_baseline = 0;
        if (present_init_timeout(w, h, 80))
            return decline("control-ready");
    }
    if (present_pump())
        return decline("control-disconnected");
    uint64_t revision = present_info_revision();
    int changed = 0;
    if (revision != last_info_revision) {
        /* READY's initial INFO can arrive after frame one. Two queued INFOs
         * also include a later mapping change or actual target republish. */
        changed = have_info_baseline || revision - last_info_revision != 1;
        last_info_revision = revision;
        have_info_baseline = 1;
    }
    isws_visibility_t visibility;
    if (present_get_visibility(&visibility)) {
        changed |= last_visibility.revision && (last_visibility.epoch != visibility.epoch ||
                   last_visibility.revision != visibility.revision);
        last_visibility = visibility;
        if (visibility.state == ISWS_VISIBILITY_STOPPED) {
            if (!reconfigure_scanout_only(1)) return decline("helper-scanout-drain");
            return CA_PROF_SKIP(CA_PROF_SKIP_STOPPED);
        }
    }
    if (changed) reconfigure_scanout_only(0);
    if (connected && __atomic_load_n(&g_submit.error, __ATOMIC_ACQUIRE)) {
        ca_submit_sync();
        uint32_t ec = __atomic_exchange_n(&g_submit.error, 0u, __ATOMIC_ACQ_REL);
        return decline(ec == 1u ? "helper-release" : "helper-scene");
    }
    if (connected && __atomic_exchange_n(&g_submit.need_reconfig, 0u, __ATOMIC_ACQ_REL))
        reconfigure_scanout_only(0);
    if (!metadata(resolve))
        return decline("framework-symbols");
    if (!++cache.epoch)
        ++cache.epoch;
    raster_budget_tick();
    uploads = hits = images = surfaces = backings = tinted_images = 0;
    /* Store individually: ld64 cannot represent address-diversified arm64e
     * function relocations in a constant initializer in this dylib. */
    static ca_scene_reader reader;
    if (!reader.node) {
        reader.node = read_node;
        reader.child = child_at;
        reader.z_position = z_position;
        reader.paint = CA_PROF_ON() ? read_paint_prof : read_paint;
        reader.release_children = release_children;
    }
    const char *err;
    if (!connected) {
        /* A rejected layout must not repeatedly open the GPU, attach a
         * scanout or upload textures. Validate geometry/types before HELLO
         * on first use. Connected frames (including post-decline) walk once. */
        validate_only = 1;
        err = build_capture_scene(&reader, roots, count, w, h, scale);
        validate_only = 0;
        if (err)
            return decline(err);
        ca_submit_sync();
        connected = ca_layer_connect(lsk_getenv("IOSWINE_METAL_HELPER_SOCK"));
        if (!connected)
            return decline("helper-hello");
        session_output = output;
        images = surfaces = backings = tinted_images = 0;
    }
    if (!readback && !scanout_configured) {
        ca_submit_sync();
        if (!ca_layer_configure_scanout(CA_CONFIG_RECEIPTS | w, h)) {
            /* A target can still have outstanding SurfaceFlinger callbacks.
             * Distinguish a live helper declining the offer from a dead IWM. */
            if (!ca_layer_configure_scanout(CA_CONFIG_RECEIPTS, 0))
                return decline("helper-no-scanout");
            retry_at = present_now_ns() + 16000000;
            return CA_PROF_SKIP(CA_PROF_SKIP_SCANOUT);
        }
        scanout_configured = 1;
    }
    frame_uploads.active = 1;
    frame_uploads.payload = sizeof(uint32_t);
    err = build_capture_scene(&reader, roots, count, w, h, scale);
    CA_PROF_SCENE(scene.visited, scene.header.count, scene.fallbacks);
    if (err && must_reset_on_decline(err))
        return decline(err);
    /* A transient model rejection can keep this connection. Publish its
     * reusable cache entries just as a synchronous walk would have done. */
    if (!finish_frame_uploads())
        return decline("helper-texture-batch");
    if (err)
        return decline(err);
    hold_until_ns = 0;
    last_error = NULL;
    uint32_t releases[CA_SUBMIT_MAX_RELEASES];
    size_t rel_count = sweep_textures_collect(releases);
    int use_async = !readback && ca_submit_enabled();
    if (!use_async && rel_count) {
        ca_submit_sync();
        if (!ca_layer_release_many(releases, rel_count))
            return decline("helper-release");
        rel_count = 0;
    }
    scene.header.output = output;
    for (unsigned i = 0; i < CA_COLOR_CACHE_SIZE; ++i) {
        ca_color_entry *e = &color_cache[i];
        if (!e->color || e->seen == cache.epoch)
            continue;
        ca.release(e->color);
        *e = (ca_color_entry){0};
    }
    scene.header.frame = accepted + 1;
    CA_PROF_SCENE_ID(scene.header.frame);
    size_t draw_bytes = (size_t)scene.header.count * sizeof(IWLayerDraw);
    if (!redraw_required && last.width == w && last.height == h && last.output == scene.header.output &&
        last.count == scene.header.count && !memcmp(previous, scene.draws, draw_bytes)) {
        if (use_async && rel_count) {
            int enq = ca_submit_enqueue(releases, rel_count, NULL, NULL, 0);
            if (enq == 0) {
                ca_submit_sync();
                uint32_t ec = __atomic_exchange_n(&g_submit.error, 0u, __ATOMIC_ACQ_REL);
                return decline(ec == 1u ? "helper-release" : "helper-scene");
            }
            if (enq < 0 && !ca_layer_release_many(releases, rel_count))
                return decline("helper-release");
        }
        retry_at = 0;
        publish_animation_observation();
        CA_PROF_OUT(CA_PROF_OUT_SAME);
        return 0;
    }
    size_t result = readback ? (size_t)w * h * 4 : 0;
    if (result && !reserve_pixels(result))
        return decline("readback-alloc");
    int submitted_async = 0;
    if (use_async) {
        int prof = CA_PROF_ENTER(CA_PROF_ST_SUBMIT);
        int enq = ca_submit_enqueue(releases, rel_count, &scene.header, scene.draws, draw_bytes);
        CA_PROF_LEAVE(prof);
        if (enq == 0) {
            ca_submit_sync();
            uint32_t ec = __atomic_exchange_n(&g_submit.error, 0u, __ATOMIC_ACQ_REL);
            return decline(ec == 1u ? "helper-release" : "helper-scene");
        }
        if (enq > 0) {
            submitted_async = 1;
        } else if (rel_count) {
            ca_submit_sync();
            if (!ca_layer_release_many(releases, rel_count))
                return decline("helper-release");
        }
    }
    if (!submitted_async) {
        ca_submit_sync();
        uint32_t disposition = UINT32_MAX;
        int prof = CA_PROF_ENTER(CA_PROF_ST_SUBMIT);
        int sent = ca_layer_submit(&scene.header, sizeof(scene.header) + draw_bytes,
                                   readback ? pixel_buf : &disposition, readback ? result : sizeof(disposition));
        CA_PROF_LEAVE(prof);
        if (!sent)
            return decline("helper-scene");
        if (!readback && disposition == 2) {
            reconfigure_scanout_only(0);
            CA_PROF_OUT(CA_PROF_OUT_RECONFIG);
            return 0;
        }
        if (!readback && disposition != 0) return decline("helper-scene");
    }
    int report = !last.width || redraw_required || report_recovery || last_fallbacks != scene.fallbacks ||
                 equal(lsk_getenv("IOSWINE_CA_SCENE_TRACE"), "1");
    last_fallbacks = scene.fallbacks;
    last = scene.header;
    memcpy(previous, scene.draws, draw_bytes);
    ++accepted;
    redraw_required = 0;
    report_recovery = 0;
    retry_at = 0;
    publish_animation_observation();
    if (readback)
        dump_readback(w, h);
    if (report) {
        char line[320];
        size_t n = format_accepted(line, sizeof(line), count, readback);
        sys_write(2, line, n);
    }
    return 1;
}

void ca_layer_capture_shutdown(void) {
    ca_submit_stop();
    scene.pre_hidden_count = 0;
    reset_session();
    present_shutdown();
    last_anim_seen = 0;
    last_anim_complete = 0;
    last_visibility = (isws_visibility_t){0};
    last_info_revision = 0;
    have_info_baseline = 0;
    if (pixel_buf)
        sys_munmap(pixel_buf, pixel_capacity);
    pixel_buf = NULL;
    pixel_capacity = 0;
    retry_at = 0;
    last_error = NULL;
    accepted = 0;
    report_recovery = 0;
    if (ca.rgb)
        ca.release(ca.rgb);
    if (ca.radius_key)
        ca.release(ca.radius_key);
    if (ca.amount_key)
        ca.release(ca.amount_key);
    if (ca.values_key)
        ca.release(ca.values_key);
    ca.values_key = NULL;
    if (ca.matrix_key)
        ca.release(ca.matrix_key);
    ca.matrix_key = NULL;
    if (ca.aware_key)
        ca.release(ca.aware_key);
    ca.aware_key = NULL;
    if (ca.color_key)
        ca.release(ca.color_key);
    ca.color_key = NULL;
    ca.rgb = ca.radius_key = ca.amount_key = NULL;
    ca.color_space = NULL;
    ca.cg_tid = ca.back_tid = ca.surface_tid = ca.ca_surface_tid = ca.image_queue_tid = ca.cg_color_tid = 0;
    ca.image_queue_type = NULL;
    ca.image_queue_copy_last = NULL;
    ca.iosurface_lookup = NULL;
    ca.media_time = NULL;
    ca.proxy_image = NULL;
    ca.proxy_image_offset = 0;
    ca.gravity_resize = ca.curve_circular = ca.curve_continuous = ca.srgb_name = NULL;
    ca.bits_per_pixel = NULL;
    ca.bitmap_info = NULL;
    ca.bytes_per_row = NULL;
    ca.image_color_space = NULL;
    ca.color_space_name = NULL;
    ca.data_provider = NULL;
    ca.provider_copy_data = NULL;
    ca.data_byte_ptr = NULL;
    ca.data_length = NULL;
    ca.is_subimage = NULL;
    ca.method_imp = NULL;
    ca.transition_animation = NULL;
    ca.match_move_animation = NULL;
    ca.base_init_with_layer = NULL;
    ca.get_seed = NULL;
    ca.surface_id = NULL;
    ca.ready = 0;
    logged_text_tile = logged_text_draw = logged_contents_type = 0;
    logged_drawing_masks = logged_proxy_images = logged_nine_slice = 0;
    logged_vibrant = 0;
    logged_label = logged_blur = logged_material = logged_shape = logged_multiply = logged_corner =
        logged_corner_radii = logged_empty_operator = logged_shadow = logged_mask = logged_mult_filter = 0;
    logged_replicator = 0;
    raster_logged_count = 0;
}
