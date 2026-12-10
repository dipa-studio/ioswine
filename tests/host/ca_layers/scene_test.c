/* SPDX-License-Identifier: MIT */
#include "ca_layer_scene.h"
#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct layer {
    ca_node node;
    struct layer *kids[4];
    double z;
    float alpha, blur, saturation;
    ca_rect shape_box;
    float shape_alpha;
    unsigned has_saturation;
    ca_texture_key key;
    uint32_t matrix, material;
    unsigned aware, backdrop_color_matrix;
} layer;

static ca_scene scene;
static ca_texture_cache cache;
static unsigned next_texture;

static layer make_layer(double x, double y, double w, double h) {
    return (layer){.node = {.frame = {x, y, w, h},
                            .bounds = {0, 0, w, h},
                            .sx = 1,
                            .sy = 1,
                            .opacity = 1,
                            .group_opacity = 1}};
}
static const char *node(void *p, ca_node *n) {
    layer *l = p;
    *n = l->node;
    n->children = l->kids;
    return NULL;
}
static void *child(void *kids, size_t i) { return ((layer **)kids)[i]; }
static double z(void *p) { return ((layer *)p)->z; }
static const char *paint(void *p, const ca_node *n, ca_paint *out) {
    layer *l = p;
    out->rgba[3] = l->alpha;
    out->sigma = l->blur;
    out->vibrant_matrix = l->matrix;
    out->backdrop_material = l->material;
    out->backdrop_aware = l->aware;
    out->backdrop_color_matrix = l->backdrop_color_matrix;
    out->shape_box = l->shape_box;
    if (n->continuous_radius && out->rgba[3] > 0)
        out->background_texture = 1234;
    out->shape_rgba[0] = .75f;
    out->shape_rgba[3] = l->shape_alpha;
    out->has_saturation = l->has_saturation;
    out->saturation = l->saturation;
    if (!l->key.image && !l->key.surface)
        return NULL;
    ca_texture_entry *e = ca_texture_find(&cache, &l->key);
    assert(e);
    if (!e->handle) {
        e->key = l->key;
        e->handle = ++next_texture;
    }
    out->texture = e->handle;
    return NULL;
}
static const ca_scene_reader reader = {node, child, z, paint, NULL};
static const char *build(layer *root) {
    void *roots[] = {root};
    return ca_scene_build(&scene, &reader, roots, 1, 240, 360, 2);
}
static void rect(const float *r, float x, float y, float w, float h) {
    assert(!memcmp(r, (float[]){x, y, w, h}, sizeof(float) * 4));
}

static void recorded_feather(void) {
    /* Real values from Feather 23G90 tree frame 32, scope=host: hidden
     * toolbar -> _UIBarBackground -> UIVisualEffectView -> UICABackdropLayer
     * (nodes 4,7,12,20), and nav bar -> background -> zero-opacity effect
     * -> backdrop (5,8,14,22). Source and uncapped limitations in the doc.
     * Filter radii/colors aren't in that trace: separately marked stimuli. */
    layer root = make_layer(0, 0, 360, 780);
    layer toolbar = make_layer(0, 780, 360, 49), nav = make_layer(0, 0, 360, 56);
    layer tool_bg = make_layer(0, 0, 360, 49), tool_view = tool_bg, tool_bd = tool_bg;
    layer nav_bg = make_layer(0, 0, 360, 56), nav_view = nav_bg, nav_bd = nav_bg;
    root.kids[0] = &nav;
    root.kids[1] = &toolbar;
    root.node.count = 2;
    toolbar.kids[0] = &tool_bg;
    tool_bg.kids[0] = &tool_view;
    tool_view.kids[0] = &tool_bd;
    toolbar.node.count = tool_bg.node.count = tool_view.node.count = 1;
    nav.kids[0] = &nav_bg;
    nav_bg.kids[0] = &nav_view;
    nav_view.kids[0] = &nav_bd;
    nav.node.count = nav_bg.node.count = nav_view.node.count = 1;
    toolbar.node.hidden = 1;
    nav_view.node.opacity = 0;
    root.alpha = 1;
    nav_bd.blur = tool_bd.blur = 4;
    void *roots[] = {&root};
    assert(!ca_scene_build(&scene, &reader, roots, 1, 720, 1560, 2));
    assert(scene.header.count == 1 && !scene.backdrops);
    /* Synthetic visibility change; paint exactly the surviving top bar. */
    nav_view.node.opacity = 1;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 720, 1560, 2));
    assert(scene.header.count == 2 && scene.backdrops == 1);
    rect(scene.draws[1].dst, 0, 0, 720, 112);
    assert(scene.draws[1].sigma == 8);
}

static void texture_probes(void) {
    static ca_texture_cache table;
    ca_texture_key k = {.coverage = 1, .path_box = {-0.0, 0, 20, 20}, .path_scale = 2,
                        .continuous_radius = 10, .tint = {-0.0f,1,1,1}, .multiply = {1,1,1,1}};
    ca_texture_entry *first = ca_texture_find(&table, &k);
    *first = (ca_texture_entry){.key = k, .hash = first->hash, .handle = 1};
    k.path_box.x = 0.0; k.path_box.y = -0.0; k.tint[0] = 0;
    assert(ca_texture_find(&table, &k) == first);
    *first = (ca_texture_entry){0};
    /* A full table exercises collisions/probe wrap, deletion in the middle
     * of clusters, and admission of fresh keys without losing old ones. */
    for (unsigned i = 1; i <= CA_TEXTURE_LIMIT; ++i) {
        k.seed = i;
        ca_texture_entry *e = ca_texture_find(&table, &k);
        assert(e && !e->handle);
        e->key = k; e->handle = i;
    }
    k.seed = 0;
    assert(!ca_texture_find(&table, &k));
    for (unsigned i = 1; i <= CA_TEXTURE_LIMIT; i += 2) {
        k.seed = i;
        ca_texture_entry *e = ca_texture_find(&table, &k);
        assert(e && e->handle == i);
        *e = (ca_texture_entry){0};
        ca_texture_close_hole(&table, (unsigned)(e - table.entry));
    }
    for (unsigned i = 2; i <= CA_TEXTURE_LIMIT; i += 2) {
        k.seed = i;
        assert(ca_texture_find(&table, &k)->handle == i);
        k.seed = i + CA_TEXTURE_LIMIT;
        ca_texture_entry *e = ca_texture_find(&table, &k);
        assert(e && !e->handle); e->key = k; e->handle = k.seed;
    }
}

static void rotated_chat_rows(void) {
    layer root = make_layer(0, 0, 120, 180);
    layer history = make_layer(10, 20, 80, 90);
    layer row = make_layer(8, 24, 50, 20);
    layer label = make_layer(3, 5, 12, 4);
    layer decoration = make_layer(1, 21, 4, 5);
    int a, b;
    root.kids[0] = &history; root.node.count = 1;
    history.kids[0] = &row; history.kids[1] = &decoration; history.node.count = 2;
    row.kids[0] = &label; row.node.count = 1;
    history.node.bounds.y = 20;
    history.node.sx = history.node.sy = row.node.sx = row.node.sy = -1;
    history.node.half_turn = row.node.half_turn = 1;
    history.node.clips = 1;
    label.key.image = &a; decoration.key.image = &b;
    assert(!build(&root) && scene.header.count == 2 && !scene.fallbacks);
    // Row's frame is placed from the bottom right; its own half turn restores
    // the label's top-left-relative position and normal texture orientation.
    rect(scene.draws[0].dst, 70, 182, 24, 8);
    rect(scene.draws[0].clip, 70, 182, 24, 8);
    rect(scene.draws[0].uv, 0, 0, 1, 1);
    // Uncompensated child: both destination and texture really turn.
    rect(scene.draws[1].dst, 170, 208, 8, 10);
    rect(scene.draws[1].uv, 1, 1, -1, -1);
}

int main(void) {
    texture_probes();
    layer root = make_layer(0, 0, 120, 180), scroll = make_layer(10, 20, 80, 70);
    layer row = make_layer(5, 12, 44, 9), fx = make_layer(0, 0, 80, 40), label = make_layer(0, 3, 20, 8);
    root.alpha = 1;
    root.node.count = 2;
    root.kids[0] = &fx;
    root.kids[1] = &scroll;
    scroll.z = -1;
    scroll.node.clips = 1;
    scroll.node.bounds.y = 10;
    scroll.node.count = 1;
    scroll.kids[0] = &row;
    int image1, image2, surface;
    row.key.image = &image1;
    fx.blur = 3;
    fx.kids[0] = &label;
    fx.node.count = 1;
    label.key.surface = &surface;
    label.key.seed = 7;
    label.node.opacity = .5f;
    assert(!build(&root));
    assert(scene.header.count == 4 && scene.textures == 2 && scene.backdrops == 1);
    assert(scene.draws[0].kind == IW_SCENE_SOLID && scene.draws[1].kind == IW_SCENE_TEXTURE);
    assert(scene.draws[2].kind == IW_SCENE_BACKDROP && scene.draws[3].kind == IW_SCENE_TEXTURE);
    rect(scene.draws[1].dst, 30, 44, 88, 18);
    rect(scene.draws[1].clip, 30, 44, 88, 18);
    assert(scene.draws[2].sigma == 6 && scene.draws[3].opacity == .5f);
    label.matrix = 1234567;
    label.aware = 1;
    assert(!build(&root) && scene.draws[3].kind == IW_SCENE_VIBRANT_MASK && scene.draws[3].texture);
    rect(scene.draws[3].dst, 0, 6, 40, 16);
    rect(scene.draws[3].clip, 0, 6, 40, 16);
    rect(scene.draws[3].uv, 0, 0, 1, 1);
    rect(scene.draws[3].rgba, 1234567, 1, 0, 0);
    assert(!scene.draws[3].sigma && scene.draws[3].opacity == .5f);
    label.matrix = IW_SCENE_MAX_MATRIX_HANDLE;
    assert(!build(&root) && scene.draws[3].kind == IW_SCENE_VIBRANT_MASK &&
           (uint32_t)scene.draws[3].rgba[0] == IW_SCENE_MAX_MATRIX_HANDLE);
    label.matrix = IW_SCENE_MAX_MATRIX_HANDLE + 1;
    assert(!strcmp(build(&root), "vibrant-matrix-handle") && !scene.header.count);
    label.matrix = 1;
    label.aware = 0;
    assert(!strcmp(build(&root), "vibrant-aware") && !scene.header.count);
    label.aware = 2; /* source-over mode (scene-vibrant-over-v1) */
    assert(!build(&root) && scene.draws[3].kind == IW_SCENE_VIBRANT_MASK && scene.draws[3].rgba[1] == 2);
    label.aware = 3;
    assert(!strcmp(build(&root), "vibrant-aware") && !scene.header.count);
    label.aware = 1;
    label.key.surface = NULL;
    assert(!strcmp(build(&root), "vibrant-coverage") && !scene.header.count);
    label.key.surface = &surface;
    label.alpha = .25f;
    assert(!strcmp(build(&root), "vibrant-leaf-layout") && !scene.header.count);
    label.alpha = 0;
    label.matrix = 0;
    label.aware = 0;
    fx.has_saturation = 1;
    fx.saturation = 1.75f;
    fx.blur = 30;
    void *roots[] = {&root};
    assert(!ca_scene_build(&scene, &reader, roots, 1, 480, 720, 4));
    assert(scene.draws[2].kind == IW_SCENE_GAUSSIAN_SATURATE && scene.draws[2].sigma == 120);
    rect(scene.draws[2].rgba, 1.75f, 0, 0, 0);
    assert(scene.draws[3].texture && scene.draws[2].texture == 0);
    fx.blur = 33;
    assert(!strcmp(ca_scene_build(&scene, &reader, roots, 1, 480, 720, 4), "blur-scale"));
    fx.saturation = 5;
    fx.blur = 30;
    assert(!strcmp(build(&root), "blur-saturation"));
    fx.has_saturation = 0;
    fx.blur = 22.5f;
    fx.material = 42;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 360, 540, 3));
    assert(scene.draws[2].kind == IW_SCENE_BACKDROP_MATERIAL && !scene.draws[2].texture);
    assert(scene.draws[2].sigma == 67.5f && scene.backdrops == 1);
    rect(scene.draws[2].rgba, 42.f, 0, 0, 0);
    rect(scene.draws[2].uv, 0, 0, 0, 0);
    fx.material = IW_SCENE_MAX_MATERIAL_HANDLE;
    assert(!ca_scene_build(&scene, &reader, roots, 1, 360, 540, 3));
    assert((uint32_t)scene.draws[2].rgba[0] == IW_SCENE_MAX_MATERIAL_HANDLE);
    fx.material = IW_SCENE_MAX_MATERIAL_HANDLE + 1;
    assert(!strcmp(build(&root), "backdrop-material-handle") && !scene.header.count);
    fx.material = 1;
    fx.has_saturation = 1;
    assert(!strcmp(build(&root), "backdrop-material-conflict") && !scene.header.count);
    fx.has_saturation = 0;
    fx.blur = 50;
    assert(!strcmp(ca_scene_build(&scene, &reader, roots, 1, 360, 540, 3), "blur-scale") &&
           !scene.header.count);
    fx.node.sx = 2;
    fx.blur = 1;
    assert(!strcmp(build(&root), "blur-scale") && !scene.header.count);
    fx.blur = 0;
    assert(!build(&root) && scene.draws[2].kind == IW_SCENE_BACKDROP_MATERIAL && !scene.draws[2].sigma);
    fx.node.sx = 1;
    fx.material = 0;
    label.matrix = 1;
    label.aware = 1;
    label.material = 1;
    assert(!strcmp(build(&root), "vibrant-leaf-layout") && !scene.header.count);
    label.matrix = 0;
    label.aware = 0;
    label.material = 0;
    fx.blur = 3;
    assert(!build(&root));
    uint32_t a = scene.draws[1].texture, b = scene.draws[3].texture;
    scroll.node.bounds.y = 18;
    assert(!build(&root));
    rect(scene.draws[1].dst, 30, 28, 88, 18);
    rect(scene.draws[1].clip, 30, 40, 88, 6);
    assert(scene.draws[1].texture == a && scene.draws[3].texture == b && next_texture == 2);
    row.key.image = &image2;
    ++label.key.seed;
    assert(!build(&root));
    assert(scene.draws[1].texture != a && scene.draws[3].texture != b && next_texture == 4);
    scroll.node.hidden = 1;
    assert(!build(&root));
    assert(scene.header.count == 3 && scene.draws[1].kind == IW_SCENE_BACKDROP);
    scroll.node.hidden = 0;
    root.kids[0] = &scroll;
    root.node.count = 1;
    assert(!build(&root));
    assert(scene.header.count == 2 && !scene.backdrops);
    scroll.node.radius = 6;
    scroll.node.bounds.y = 0;
    /* Child strictly clear of scroll's rounded corners elides the mask. */
    assert(!build(&root));
    assert(scene.draws[1].corner == 0);
    rect(scene.draws[1].mask, 0, 0, 0, 0);
    /* Child intersecting scroll's top-left corner keeps the rounded mask. */
    row.node.frame.y = 2;
    assert(!build(&root));
    assert(scene.draws[1].corner == 12);
    rect(scene.draws[1].mask, 20, 40, 160, 140);
    row.node.frame.y = 12;
    scroll.node.opacity = .5;
    assert(!build(&root));
    assert(scene.draws[1].opacity == .5f);
    row.key.tint[0] = .25;
    assert(!build(&root));
    assert(next_texture == 5);
    scroll.alpha = 1;
    assert(!strcmp(build(&root), "group-opacity") && !scene.header.count);
    scroll.node.group_opacity = 0;
    assert(!build(&root));
    assert(scene.header.count == 3 && scene.draws[1].opacity == .5f);
    scroll.node.radius = 0;
    scroll.node.sx = 2;
    scroll.node.frame.w = 160;
    assert(!build(&root));
    rect(scene.draws[2].dst, 40, 64, 176, 18);
    scroll.node.count = CA_LAYER_LIMIT;
    assert(!strcmp(build(&root), "child-limit") && !scene.header.count);
    layer shape = make_layer(10, 10, 40, 60);
    shape.alpha = 1;
    shape.node.native_shape = 1;
    shape.shape_box = (ca_rect){10, 30, 20, 15};
    shape.shape_alpha = .4;
    assert(!build(&shape) && scene.header.count == 2);
    rect(scene.draws[0].dst, 20, 20, 80, 120);
    rect(scene.draws[1].dst, 40, 80, 40, 30);
    assert(scene.draws[1].kind == IW_SCENE_SOLID && scene.draws[1].rgba[0] == .75f &&
           scene.draws[1].rgba[3] == .4f);
    /* Unclipped vector, partially visible with its nominal frame entirely
     * offscreen. Its native raster must not be stretched/clipped to that frame. */
    shape.node.frame = (ca_rect){130, 20, 10, 10};
    shape.node.bounds = (ca_rect){2, 3, 10, 10};
    shape.shape_box = (ca_rect){-24, -8, 29, 23};
    shape.alpha = 0;
    shape.shape_alpha = 0;
    shape.key.image = &image1;
    assert(!build(&shape) && scene.header.count == 1 && scene.draws[0].kind == IW_SCENE_TEXTURE);
    rect(scene.draws[0].dst, 208, 18, 58, 46);
    rect(scene.draws[0].clip, 0, 0, 240, 360);
    rect(scene.draws[0].uv, 0, 0, 1, 1);
    shape.node.clips = 1;
    assert(!build(&shape) && scene.header.count == 0);
    shape.node.clips = 0;
    shape.node.frame.w = shape.node.bounds.w = 0;
    assert(!build(&shape) && scene.header.count == 1);
    rect(scene.draws[0].dst, 208, 18, 58, 46);
    /* A real clipped scroll parent still cuts output independently of UVs. */
    shape.node.frame.x = 20;
    shape.node.bounds.w = 10;
    layer container = make_layer(10, 20, 30, 30);
    container.node.clips = 1;
    container.node.radius = 3;
    container.node.count = 1;
    container.kids[0] = &shape;
    assert(!build(&container) && scene.header.count == 1);
    rect(scene.draws[0].dst, 8, 58, 58, 46);
    rect(scene.draws[0].clip, 20, 40, 60, 60);
    rect(scene.draws[0].mask, 20, 40, 60, 60);
    assert(scene.draws[0].corner == 6);
    /* Nonclipping continuous background or no paint: neither clips a child
     * that extends beyond the parent. A visible background precedes the child. */
    shape.node.frame = (ca_rect){-2, -2, 20, 25};
    shape.node.bounds = (ca_rect){0, 0, 20, 25};
    shape.shape_box = (ca_rect){0, 0, 20, 25};
    container.node.clips = 0;
    container.node.radius = 0;
    container.node.continuous_radius = 10;
    assert(!build(&container) && scene.header.count == 1 && !scene.draws[0].corner);
    rect(scene.draws[0].clip, 0, 0, 240, 360);
    container.alpha = .7;
    assert(!build(&container) && scene.header.count == 2 && scene.draws[0].texture == 1234);
    rect(scene.draws[0].uv, 0, 0, 1, 1);
    rect(scene.draws[0].dst, 20, 40, 60, 60);
    assert(!scene.draws[1].corner && scene.draws[1].texture != 1234);
    rect(scene.draws[1].dst, 16, 36, 40, 50);
    rect(scene.draws[1].clip, 0, 0, 240, 360);
    recorded_feather();
    /* Backdrop blur + colorMatrix emits IW_SCENE_BACKDROP then IW_SCENE_VIBRANT_MASK
     * with matching rounded corners even when masksToBounds == 0. */
    layer kb_root = make_layer(0, 0, 120, 180);
    layer kb_bd = make_layer(10, 80, 100, 90);
    int solid_img;
    kb_root.alpha = 1;
    kb_root.node.count = 1;
    kb_root.kids[0] = &kb_bd;
    kb_bd.blur = 10;
    kb_bd.matrix = 77;
    kb_bd.aware = 1;
    kb_bd.backdrop_color_matrix = 1;
    kb_bd.key.image = &solid_img;
    kb_bd.node.radius = 6;
    kb_bd.node.clips = 0;
    assert(!build(&kb_root) && scene.header.count == 3 && scene.backdrops == 1 && scene.textures == 1);
    assert(scene.draws[0].kind == IW_SCENE_SOLID);
    assert(scene.draws[1].kind == IW_SCENE_BACKDROP && scene.draws[1].sigma == 20 && scene.draws[1].corner == 12);
    rect(scene.draws[1].mask, 20, 160, 200, 180);
    assert(scene.draws[2].kind == IW_SCENE_VIBRANT_MASK && !scene.draws[2].sigma && scene.draws[2].corner == 12);
    assert(scene.draws[2].texture && scene.draws[2].rgba[0] == 77.f && scene.draws[2].rgba[1] == 1.f);
    rect(scene.draws[2].mask, 20, 160, 200, 180);
    rect(scene.draws[2].dst, 20, 160, 200, 180);
    /* Zero sigma omits the blur draw and emits only IW_SCENE_VIBRANT_MASK. */
    kb_bd.blur = 0;
    assert(!build(&kb_root) && scene.header.count == 2 && !scene.backdrops && scene.textures == 1);
    assert(scene.draws[1].kind == IW_SCENE_VIBRANT_MASK && scene.draws[1].corner == 12);
    /* Negative: sigma > 0 with vibrant_matrix but without backdrop_color_matrix declines. */
    kb_bd.blur = 10;
    kb_bd.backdrop_color_matrix = 0;
    assert(!strcmp(build(&kb_root), "vibrant-leaf-layout") && !scene.header.count);
    /* Negative: backdrop_color_matrix without vibrant_matrix declines. */
    kb_bd.backdrop_color_matrix = 1;
    kb_bd.matrix = 0;
    assert(!strcmp(build(&kb_root), "vibrant-leaf-layout") && !scene.header.count);
    /* Negative: translucent group_opacity across 2 backdrop draws declines group-opacity. */
    kb_bd.matrix = 77;
    kb_bd.node.opacity = 0.5f;
    assert(!strcmp(build(&kb_root), "group-opacity") && !scene.header.count);
    /* Discord 357.0 / React Native large finite zPosition values sort cleanly without child-order decline. */
    layer zroot = make_layer(0, 0, 100, 100);
    layer z0 = make_layer(0, 0, 10, 10); z0.alpha = 1; z0.z = (double)FLT_MAX;
    layer z1 = make_layer(20, 0, 10, 10); z1.alpha = 1; z1.z = -(double)FLT_MAX;
    layer z2 = make_layer(40, 0, 10, 10); z2.alpha = 1; z2.z = 1e9;
    layer z3 = make_layer(60, 0, 10, 10); z3.alpha = 1; z3.z = 0.0;
    zroot.node.count = 4;
    zroot.kids[0] = &z0;
    zroot.kids[1] = &z1;
    zroot.kids[2] = &z2;
    zroot.kids[3] = &z3;
    assert(!build(&zroot) && scene.header.count == 4);
    /* Ascending z order: z1 (-FLT_MAX, x=40), z3 (0, x=120), z2 (1e9, x=80), z0 (+FLT_MAX, x=0). */
    assert(scene.draws[0].dst[0] == 40 && scene.draws[1].dst[0] == 120 &&
           scene.draws[2].dst[0] == 80 && scene.draws[3].dst[0] == 0);
    /* Negative: NaN, +Inf, -Inf, and NULL child still decline child-order. */
    z0.z = NAN;
    assert(!strcmp(build(&zroot), "child-order") && !scene.header.count);
    z0.z = INFINITY;
    assert(!strcmp(build(&zroot), "child-order") && !scene.header.count);
    z0.z = -INFINITY;
    assert(!strcmp(build(&zroot), "child-order") && !scene.header.count);
    z0.z = 0.0;
    zroot.kids[2] = NULL;
    assert(!strcmp(build(&zroot), "child-order") && !scene.header.count);
    rotated_chat_rows();
    puts("scene: geometry/clip, paint order, opacity/hidden parents, hierarchy, scroll, seed, image and tint "
         "replacement passed");
}
