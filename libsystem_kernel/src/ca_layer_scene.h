/* SPDX-License-Identifier: MIT */
#pragma once
#include "../../gpu/metal-plugin/layer_scene.h"
#include <stddef.h>

typedef struct {
    double x, y, w, h;
} ca_rect;
typedef struct {
    ca_rect frame, bounds;
    double sx, sy, radius, continuous_radius;
    /* Off-diagonal terms for an affine layer which requires rasterization. */
    double xy, yx;
    unsigned allow_raster, raster_geometry, half_turn;
    double border_width; /* > 0 only with a non-nil borderColor */
    double stroke_corner_radius; /* classic radius, including for a border-only layer */
    unsigned stroke_continuous, unsupported_stroke_corners;
    float opacity;
    unsigned hidden, clips, group_opacity, native_shape, any_shape, corner_mask;
    unsigned cls_flags, has_bg, continuous_clip, source_atop, has_filters, has_filters_checked;
    void *cls, *bg, *filters, *border_color, *content_pose, *shape_pose, *filter_pose, *pose;
    void *layer_mask; /* CALayer.mask (excluding keyboard popups) */
    unsigned mask_is_rect, mask_corners;
    ca_rect mask_frame; /* in layer bounds coordinates when mask_is_rect=1 */
    double mask_radius;
    unsigned has_shadow;
    float shadow_rgba[4]; /* straight RGB + effective alpha (shadowColor.a * shadowOpacity) */
    double shadow_radius, shadow_ox, shadow_oy;
    void *shadow_path; /* NULL = layer-alpha */
    unsigned is_portal, portal_matches_opacity, portal_hides_source;
    unsigned portal_matches_position, portal_matches_transform, portal_allows_backdrop;
    unsigned has_portal_src_offset;
    float portal_opacity_scale;
    double portal_src_ox, portal_src_oy;
    void *portal_source; /* CAPortalLayer.sourceLayer (in-process mirror) */
    void *children;
    size_t count;
    unsigned children_copied;
    unsigned transform_container; /* flat CATransformLayer: walk children, paint nothing */
    unsigned cutout; /* 1 = destOut, 2 = destIn compositingFilter applied to the parent's group */
    unsigned has_parent_clip;
    double parent_x, parent_y, parent_sx, parent_sy;
    double sub_sx, sub_sy, sub_tx, sub_ty, sub_px, sub_py;
    ca_rect parent_clip;
} ca_node;

/* scene_node reads geometry; scene_paint resolves a visible node's own
 * content. In particular offscreen scrolling rows need no backing upload. */
typedef struct {
    ca_rect uv;           /* normalized source rectangle */
    ca_rect image_box;    /* normalized destination in layer bounds */
    ca_rect center;       /* normalized contentsCenter inside contentsRect when nine_slice=1 */
    double content_w, content_h; /* intrinsic contentsRect size in local layer points */
    unsigned nine_slice;  /* 1 = decompose texture draw into up to 9 IW_SCENE_TEXTURE quads */
    float rgba[4], sigma; /* Gaussian radius in local layer points */
    float saturation;
    unsigned has_saturation;
    ca_rect shape_box; /* fill-only CGPath region in layer coordinates, possibly outside bounds */
    ca_rect visible;   /* inherited output clip projected into layer coordinates */
    float shape_rgba[4];
    uint32_t shape_texture;       /* path coverage when shape_over_contents */
    unsigned shape_over_contents; /* CAShapeLayer: texture holds contents, path drawn above it */
    double backing_scale; /* physical pixels per local point */
    ca_rect target_box, coverage_box; /* native path placement and its pixel-aligned texture */
    uint32_t coverage_texture;
    unsigned need_layer_mask, mask_empty;
    unsigned content_rounded; /* texture follows the rounded corners like the background (gradients) */
    uint32_t shadow_texture; /* blurred premul BGRA8 shadow drawn behind layer */
    ca_rect shadow_box;      /* shadow placement in target pixels */
    float shadow_alpha;      /* applied as draw opacity when has_shadow_alpha */
    unsigned has_shadow_alpha;
    uint32_t texture, background_texture;
    uint32_t border_texture; /* stroked CALayer border, drawn above contents and sublayers */
    ca_rect border_box;      /* its pixel-aligned target box */
    uint32_t vibrant_matrix;
    float vibrant_alpha;
    unsigned backdrop_color_matrix;
    uint32_t folded_matrix, folded_coverage; /* backdrop filter, independent of own contents */
    uint32_t backdrop_material;
    unsigned backdrop_aware;
    unsigned has_mult;       /* input: inherited opaque RGB multiplyColor active */
    float inherit_mult[4];   /* input: inherited RGB multiplyColor (alpha == 1) */
    unsigned propagate_mult; /* output: propagate opaque RGB multiplyColor to children */
    float child_mult[4];     /* output: this layer's RGB multiplyColor for children */
} ca_paint;

typedef struct {
    const char *(*node)(void *layer, ca_node *out);
    void *(*child)(void *array, size_t index);
    double (*z_position)(void *layer);
    const char *(*paint)(void *layer, const ca_node *node, ca_paint *out);
    void (*release_children)(void *children);
} ca_scene_reader;

/* Presentation (in-flight animation) values a reader may use; the rest come
 * from the committed model. */
enum { CA_POSE_GEOMETRY = 1, CA_POSE_OPACITY = 2, CA_POSE_STYLE = 4, CA_POSE_ALL = 7 };

/* Optional reader controls: restrict presentation values (returns the
 * previous mask) and count presentation reads. Together they let a subtree
 * that cannot be drawn from its in-flight values retry with fewer of them. */
typedef struct {
    unsigned (*mask)(unsigned mask);
    unsigned long (*reads)(void);
} ca_scene_pose;

/* A successful callback returns a pixel-aligned destination and a texture
 * (zero for transparent). Its pixels already include the node's opacity. */
typedef const char *(*ca_scene_raster)(const char *, void *, const ca_node *, const float mult[4],
                                       ca_rect *, uint32_t *);

#define CA_LAYER_LIMIT 4096u
typedef struct {
    IWLayerScene header;
    IWLayerDraw draws[IW_SCENE_MAX_DRAWS];
    struct ca_sibling {
        void *layer;
        double z;
    } siblings[CA_LAYER_LIMIT];
    unsigned visited, siblings_used, backdrops, textures, preceding_paint, primitives, opaque_atop, path_clips;
    void *failed_layer;
    unsigned fallbacks;
    /* Subtrees drawn with fewer presentation values; the rest stays animated. */
    unsigned pose_retries, reduced_subtrees;
    const char *reduced_reason;
    void *reduced_layer;
    const ca_scene_pose *pose;
    ca_scene_raster raster;
    /* Optional, set by the caller: a 1x1 opaque texture (full BEGIN_CLIP
     * coverage for group opacity); NULL or 0 = unavailable. */
    uint32_t (*unit_texture)(void);
    /* Set by the caller before a raster callback: the result may be an affine
     * parallelogram (no rounded mask, no half turn). The callback then sets
     * raster_affine and raster_quad = {origin x, y, edge u x, y, edge v x, y}. */
    unsigned affine_ok, raster_affine;
    /* Optional: coverage of a cutout node over `area` (whole target pixels),
     * inverted for destOut; *texture = 0 means coverage 0 everywhere. */
    const char *(*cutout_coverage)(void *layer, const ca_node *n, ca_rect area, int invert, uint32_t *texture);
    float raster_quad[6];
    void *ancestors[64];
    unsigned portal_depth;
    void *hidden_sources[16];
    unsigned hidden_source_count;
    /* Owned by the caller across builds: hidesSourceLayer sources found by the
     * previous pass, skipped even when they paint before their portal. Only
     * compared by address. See ca_scene_hidden_sources_changed(). */
    void *pre_hidden[16];
    unsigned pre_hidden_count;
    double scale;
} ca_scene;
_Static_assert(offsetof(ca_scene, draws) == sizeof(IWLayerScene), "contiguous scene packet");

const char *ca_scene_build(ca_scene *scene, const ca_scene_reader *reader, void *const *roots, size_t count,
                           uint32_t width, uint32_t height, double scale);
/* After a successful build: 1 if this pass's hidesSourceLayer sources differ
 * from pre_hidden (a source painted before its portal, or a portal gone);
 * pre_hidden then holds this pass's set and the caller should build again. */
int ca_scene_hidden_sources_changed(ca_scene *s);
const char *ca_scene_build_with_raster(ca_scene *scene, const ca_scene_reader *reader, void *const *roots,
                                       size_t count, uint32_t width, uint32_t height, double scale,
                                       ca_scene_raster raster);
const char *ca_scene_build_posed(ca_scene *scene, const ca_scene_reader *reader, void *const *roots, size_t count,
                                 uint32_t width, uint32_t height, double scale, ca_scene_raster raster,
                                 const ca_scene_pose *pose);

/* A key owns strong references to both objects while cached. CGImage is
 * immutable; an IOSurface also has a mutable write-unlock generation. */
typedef struct {
    void *image, *surface;
    float tint[4];
    float multiply[4]; /* straight SDR RGBA, applied after any native template tint */
    double path_scale;
    ca_rect path_box; /* aligned region in the path's own coordinates */
    double continuous_radius; /* synthetic geometry key; never a fake native layer */
    double border_width, border_radius; /* stroke of path_box inset by width / 2 */
    uint32_t seed, swizzle_aaaa, path_even_odd, path_elements;
    uint32_t coverage, border_continuous, width, height;
    void *path; /* compared by value with the immutable snapshot in a resident entry */
} ca_texture_key;
typedef struct {
    ca_texture_key key;
    uint32_t handle, seen, hash;
} ca_texture_entry;
#define CA_TEXTURE_LIMIT 512u
typedef struct {
    ca_texture_entry entry[CA_TEXTURE_LIMIT];
    uint32_t epoch;
    unsigned char (*paths_equal)(void *, void *);
} ca_texture_cache;
ca_texture_entry *ca_texture_find(ca_texture_cache *cache, ca_texture_key *key);
void ca_texture_close_hole(ca_texture_cache *cache, unsigned hole);
