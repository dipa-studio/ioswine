/* SPDX-License-Identifier: MIT */
#include "ca_layer_scene.h"

int memcmp(const void *, const void *, size_t);

static int scalar(double v) { return v >= -16777216.0 && v <= 16777216.0; }
static int finite_scalar(double v) { return v == v && v - v == 0.0; }
static int rect_ok(ca_rect r) {
    return scalar(r.x) && scalar(r.y) && scalar(r.w) && scalar(r.h) && r.w >= 0 && r.h >= 0;
}
static double lo(double a, double b) { return a < b ? a : b; }
static double hi(double a, double b) { return a > b ? a : b; }
static ca_rect intersect(ca_rect a, ca_rect b) {
    double x = hi(a.x, b.x), y = hi(a.y, b.y);
    return (ca_rect){x, y, hi(0, lo(a.x + a.w, b.x + b.w) - x), hi(0, lo(a.y + a.h, b.y + b.h) - y)};
}
static int empty(ca_rect r) { return r.w == 0 || r.h == 0; }
static ca_rect enclose(ca_rect a, ca_rect b) {
    double x = lo(a.x, b.x), y = lo(a.y, b.y);
    return (ca_rect){x, y, hi(a.x + a.w, b.x + b.w) - x, hi(a.y + a.h, b.y + b.h) - y};
}
static int inside(ca_rect r, ca_rect outer) {
    return r.x >= outer.x && r.y >= outer.y && r.x + r.w <= outer.x + outer.w &&
           r.y + r.h <= outer.y + outer.h;
}
static int overlaps(ca_rect a, ca_rect b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}
static int is_int(double v) {
    int64_t i = (int64_t)v;
    return (double)i == v;
}
static int64_t ceil_f32(float v) {
    int64_t i = (int64_t)v;
    return (float)i < v ? i + 1 : i;
}
/* Non-empty 4-bit CACornerMask (bits 0..3 = TL, TR, BL, BR in top-down UIKit
 * coordinates) is representable by extending 0, 1, or 2 unrounded edges of one
 * rounded-rect SDF iff it is a Cartesian product of {L,R} and {T,B}. */
static int representable_mask(unsigned mask) {
    if (!mask || mask > 15u)
        return 0;
    unsigned v = ((mask & 3u) ? 3u : 0u) | ((mask & 12u) ? 12u : 0u);
    unsigned h = ((mask & 5u) ? 5u : 0u) | ((mask & 10u) ? 10u : 0u);
    return mask == (v & h);
}
static int touches_corner(ca_rect r, ca_rect m, double mr, unsigned cmask) {
    if (mr <= 0 || !cmask || empty(r))
        return 0;
    if ((cmask & 1u) && overlaps(r, (ca_rect){m.x, m.y, mr, mr}))
        return 1;
    if ((cmask & 2u) && overlaps(r, (ca_rect){m.x + m.w - mr, m.y, mr, mr}))
        return 1;
    if ((cmask & 4u) && overlaps(r, (ca_rect){m.x, m.y + m.h - mr, mr, mr}))
        return 1;
    if ((cmask & 8u) && overlaps(r, (ca_rect){m.x + m.w - mr, m.y + m.h - mr, mr, mr}))
        return 1;
    return 0;
}
/* True iff (m, mr, cmask) can reduce coverage below 1.0 for any pixel center in
 * paint, either via an active corner arc or subpixel AA on a fractional edge. */
static int mask_affects_paint(ca_rect paint, ca_rect m, double mr, unsigned cmask) {
    if (mr <= 0 || !cmask)
        return 0;
    if (!inside(paint, m) || touches_corner(paint, m, mr, cmask))
        return 1;
    if (!is_int(m.x) && paint.x < m.x + 0.5)
        return 1;
    if (!is_int(m.y) && paint.y < m.y + 0.5)
        return 1;
    if (!is_int(m.x + m.w) && paint.x + paint.w > m.x + m.w - 0.5)
        return 1;
    if (!is_int(m.y + m.h) && paint.y + paint.h > m.y + m.h - 0.5)
        return 1;
    return 0;
}
/* Push unrounded sides outward by r + 1 px so the existing 4-corner SDF in
 * gpu/backdrop evaluates coverage == 1.0 along every sharp edge inside clip. */
static ca_rect extend_mask(ca_rect m, double r, unsigned cmask) {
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
static void put_rect(float out[4], ca_rect r) {
    out[0] = r.x;
    out[1] = r.y;
    out[2] = r.w;
    out[3] = r.h;
}

typedef struct {
    double x, y, sx, sy; /* parent coordinate space -> target pixels */
    ca_rect clip, mask;  /* mask is the un-extended rounded box in target pixels */
    double radius;
    unsigned corner_mask; /* 4-bit CACornerMask (TL=1, TR=2, BL=4, BR=8) */
    unsigned half_turn;   /* local target pixel axes run opposite to the viewport */
    unsigned clip_depth;
    unsigned parent_begin; /* first draw of this parent, never a previous window/group */
    ca_rect continuous_box;
    double continuous_radius;
    float opacity;
    unsigned has_mult;
    float mult[4];
} ca_space;

/* In a turned subtree all existing geometry, culling and paint callbacks work
 * in a positive-scale target space rotated about the viewport center. Convert
 * to physical pixels only when writing a draw. Two nested half turns cancel. */
static ca_rect turned_rect(const ca_scene *s, ca_rect r) {
    return (ca_rect){s->header.width - (r.x + r.w), s->header.height - (r.y + r.h), r.w, r.h};
}

static ca_rect turned_uv(ca_rect uv) {
    return (ca_rect){uv.x + uv.w, uv.y + uv.h, -uv.w, -uv.h};
}

/* Intersecting two independent rounded boundaries requires a second mask.
 * Drop the outer one only when no pixel of the new rect can meet its active arcs. */
/* Point inside the rounded rect (m, r, cmask), within eps pixels. */
static int in_rrect(double px, double py, ca_rect m, double r, unsigned cmask, double eps) {
    if (px < m.x - eps || py < m.y - eps || px > m.x + m.w + eps || py > m.y + m.h + eps)
        return 0;
    for (unsigned c = 0; c < 4; ++c) {
        if (!(cmask & (1u << c)))
            continue;
        double cx = (c & 1u) ? m.x + m.w - r : m.x + r;
        double cy = (c & 2u) ? m.y + m.h - r : m.y + r;
        int in_x = (c & 1u) ? px > cx : px < cx;
        int in_y = (c & 2u) ? py > cy : py < cy;
        if (in_x && in_y) {
            double dx = px - cx, dy = py - cy;
            if (dx * dx + dy * dy > (r + eps) * (r + eps))
                return 0;
        }
    }
    return 1;
}

/* Both shapes are convex: the inner rounded rect lies in the outer one iff its
 * sharp corners and sampled corner arcs do (edges join inside points). */
static int rrect_inside(ca_rect box, double r, unsigned cmask, ca_rect m, double mr, unsigned mcmask) {
    enum { ARC_STEPS = 12 };
    for (unsigned c = 0; c < 4; ++c) {
        double sx = (c & 1u) ? 1.0 : -1.0, sy = (c & 2u) ? 1.0 : -1.0;
        double ox = (c & 1u) ? box.x + box.w : box.x, oy = (c & 2u) ? box.y + box.h : box.y;
        if (!(cmask & (1u << c)) || r <= 0) {
            if (!in_rrect(ox, oy, m, mr, mcmask, 0.5))
                return 0;
            continue;
        }
        double cx = ox - sx * r, cy = oy - sy * r;
        for (unsigned k = 0; k <= ARC_STEPS; ++k) {
            /* Quarter arc from the horizontal to the vertical tangent point. */
            double t = (double)k / ARC_STEPS;
            double a = t * 1.5707963267948966;
            double ca = 1.0 - a * a / 2 + a * a * a * a / 24 - a * a * a * a * a * a / 720;
            double b = 1.5707963267948966 - a;
            double sa = 1.0 - b * b / 2 + b * b * b * b / 24 - b * b * b * b * b * b / 720;
            if (!in_rrect(cx + sx * r * ca, cy + sy * r * sa, m, mr, mcmask, 0.5))
                return 0;
        }
    }
    return 1;
}

static int round_mask(ca_space *space, ca_rect box, double radius, unsigned cmask) {
    if (radius <= 0)
        return 1;
    if (!cmask)
        cmask = 15u;
    double max_rx = ((cmask & 5u) && (cmask & 10u)) ? box.w * 0.5 : box.w;
    double max_ry = ((cmask & 3u) && (cmask & 12u)) ? box.h * 0.5 : box.h;
    radius = lo(radius, lo(max_rx, max_ry));
    if (radius <= 0)
        return 1;
    if (space->radius > 0) {
        ca_rect m = space->mask;
        double mr = space->radius;
        unsigned mcmask = space->corner_mask;
        ca_rect visible = intersect(box, space->clip);
        /* Arcs that reach no visible pixel change nothing: keep the other mask.
         * (iOS 26 sheet in flight: the container rounds its top corners, the
         * content view its bottom ones with another radius, below the screen.) */
        if (!touches_corner(visible, box, radius, cmask))
            return 1;
        if (!touches_corner(visible, m, mr, mcmask)) {
            /* The outer arcs are clipped away: the new mask alone is exact. */
        } else if (box.x == m.x && box.y == m.y && box.w == m.w && box.h == m.h) {
            if (cmask == mcmask) {
                radius = hi(mr, radius);
            } else if ((mcmask & ~cmask) == 0 && radius >= mr) {
                /* New mask subsumes outer mask on the same box. */
            } else if ((cmask & ~mcmask) == 0 && mr >= radius) {
                return 1;
            } else if (radius == mr && representable_mask(cmask | mcmask)) {
                cmask |= mcmask;
                double ux = ((cmask & 5u) && (cmask & 10u)) ? box.w * 0.5 : box.w;
                double uy = ((cmask & 3u) && (cmask & 12u)) ? box.h * 0.5 : box.h;
                if (radius > lo(ux, uy))
                    return 0;
            } else {
                return 0;
            }
        } else if (!rrect_inside(box, radius, cmask, m, mr, mcmask)) {
            /* One rounded mask per draw: exact only when the inner rounded rect
             * lies inside the outer one (iOS 26 sheet: circular close button
             * under the sheet's large top corner). */
            return 0;
        }
    }
    space->mask = box;
    space->radius = radius;
    space->corner_mask = cmask;
    return 1;
}

static const char *emit(ca_scene *s, unsigned kind, ca_rect dst, ca_space space, const ca_paint *p) {
    ca_rect paint = intersect(dst, space.clip);
    if (empty(paint))
        return NULL;
    if (s->header.count >= IW_SCENE_MAX_DRAWS)
        return "draw-limit";
    ca_rect out_mask = {0};
    double out_radius = 0;
    if (mask_affects_paint(paint, space.mask, space.radius, space.corner_mask)) {
        out_mask = extend_mask(space.mask, space.radius, space.corner_mask);
        if (!rect_ok(out_mask))
            return "geometry-range";
        out_radius = space.radius;
    }
    float opacity = space.opacity;
    if (kind == IW_SCENE_SOLID && !out_radius && (dst.w < 1 || dst.h < 1)) {
        /* A sub-pixel hairline (1 px / scale separators, fractional scroll
         * offsets) has no pixel center inside it half of the time and the
         * helper's center-rule scissor drops it, else it pops to full
         * strength. Paint the pixel row/column holding its center at its
         * coverage instead. */
        if (dst.w < 1) {
            double c = dst.x + dst.w * 0.5, px = (double)(int64_t)c - ((double)(int64_t)c > c);
            opacity *= (float)dst.w;
            dst.x = px;
            dst.w = 1;
        }
        if (dst.h < 1) {
            double c = dst.y + dst.h * 0.5, py = (double)(int64_t)c - ((double)(int64_t)c > c);
            opacity *= (float)dst.h;
            dst.y = py;
            dst.h = 1;
        }
        if (empty(intersect(dst, space.clip)))
            return NULL;
    }
    IWLayerDraw *d = &s->draws[s->header.count++];
    *d = (IWLayerDraw){.kind = kind, .opacity = opacity, .corner = out_radius};
    put_rect(d->dst, space.half_turn ? turned_rect(s, dst) : dst);
    put_rect(d->clip, space.half_turn ? turned_rect(s, space.clip) : space.clip);
    put_rect(d->mask, space.half_turn && out_radius ? turned_rect(s, out_mask) : out_mask);
    if (kind == IW_SCENE_SOLID) {
        for (unsigned i = 0; i < 4; ++i)
            d->rgba[i] = p->rgba[i];
    } else if (kind == IW_SCENE_TEXTURE || kind == IW_SCENE_VIBRANT_MASK) {
        d->texture = p->texture;
        put_rect(d->uv, space.half_turn ? turned_uv(p->uv) : p->uv);
        if (kind == IW_SCENE_VIBRANT_MASK) {
            d->rgba[0] = (float)p->vibrant_matrix;
            d->rgba[1] = (float)p->backdrop_aware;
        }
        ++s->textures;
    } else {
        d->sigma = p->sigma * space.sx;
        if (kind == IW_SCENE_GAUSSIAN_SATURATE)
            d->rgba[0] = p->saturation;
        else if (kind == IW_SCENE_BACKDROP_MATERIAL)
            d->rgba[0] = (float)p->backdrop_material;
        ++s->backdrops;
    }
    return NULL;
}

/* A rotated/skewed raster from the caller (s->raster_quad) as kind 9. */
static const char *emit_affine(ca_scene *s, ca_rect dst, ca_space space, uint32_t texture) {
    if (empty(intersect(dst, space.clip)))
        return NULL;
    if (s->header.count >= IW_SCENE_MAX_DRAWS)
        return "draw-limit";
    IWLayerDraw *d = &s->draws[s->header.count++];
    *d = (IWLayerDraw){.kind = IW_SCENE_TEXTURE_AFFINE, .texture = texture, .uv = {0, 0, 1, 1},
                       .mask = {s->raster_quad[0], s->raster_quad[1], 0, 0},
                       .rgba = {s->raster_quad[2], s->raster_quad[3], s->raster_quad[4], s->raster_quad[5]},
                       .opacity = space.opacity};
    put_rect(d->dst, dst);
    put_rect(d->clip, space.clip);
    ++s->textures;
    return NULL;
}

/* Premultiplied sourceAtop is S*Da + D*(1-Sa). Only when Da == 1 is it
 * ordinary source-over. Prove coverage in the float geometry actually sent
 * to the helper, including both scissors; CALayer.opaque is not evidence. */
static int solid_covers_draw(const IWLayerDraw *solid, const IWLayerDraw *draw) {
    for (unsigned i = 0; i < 2; ++i) {
        float start = hi(draw->dst[i], draw->clip[i]);
        float end = lo(draw->dst[i] + draw->dst[i + 2], draw->clip[i] + draw->clip[i + 2]);
        if (solid->dst[i] > start || solid->clip[i] > start ||
            solid->dst[i] + solid->dst[i + 2] < end || solid->clip[i] + solid->clip[i + 2] < end)
            return 0;
    }
    return 1;
}

/* Per-primitive opacity multiplication equals allowsGroupOpacity when every
 * emitted draw in [begin, end) is a simple SOLID/TEXTURE draw and their
 * GPU pixel-center scissors (half-open ceil(edge - 0.5), matching
 * gpu/metal-helper/src/gpu/scene.rs) are pairwise disjoint. */
/* The helper's pixel scissor of a draw (gpu/metal-helper/src/gpu/scene.rs). */
static int draw_scissor(const ca_scene *s, const IWLayerDraw *d, int64_t out[4]) {
    float vw = (float)s->header.width, vh = (float)s->header.height;
    float dl = d->dst[0], dt = d->dst[1], dr = d->dst[0] + d->dst[2], db = d->dst[1] + d->dst[3];
    float cl = d->clip[0], ct = d->clip[1], cr = d->clip[0] + d->clip[2], cb = d->clip[1] + d->clip[3];
    float l = dl > cl ? dl : cl;
    float t = dt > ct ? dt : ct;
    float r = dr < cr ? dr : cr;
    float b = db < cb ? db : cb;
    if (l < 0.0f) l = 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (r > vw) r = vw;
    if (b > vh) b = vh;
    out[0] = ceil_f32(l - 0.5f);
    out[1] = ceil_f32(t - 0.5f);
    out[2] = ceil_f32(r - 0.5f);
    out[3] = ceil_f32(b - 0.5f);
    return out[2] > out[0] && out[3] > out[1];
}

/* allowsGroupOpacity over overlapping draws [begin, end): paint them in place
 * inside a full-coverage BEGIN_CLIP group and mix with the saved destination at
 * END_CLIP by `opacity` -- exactly an offscreen group composited at opacity,
 * without the per-frame CPU raster. The draws already carry `opacity`; divide
 * it back out. The group area is the union of the draws' pixel scissors, so
 * it stays inside any enclosing group. */
/* Union of the pixel scissors of draws [begin, end) and their clip nesting. */
static int draws_area(const ca_scene *s, unsigned begin, unsigned end, int64_t u[4], unsigned *max_depth) {
    unsigned depth = 0;
    int64_t a[4];
    int any = 0;
    *max_depth = 0;
    for (unsigned i = begin; i < end; ++i) {
        const IWLayerDraw *d = &s->draws[i];
        if (d->kind == IW_SCENE_END_CLIP) {
            --depth;
            continue;
        }
        if (d->kind == IW_SCENE_BEGIN_CLIP && ++depth > *max_depth)
            *max_depth = depth;
        if (!draw_scissor(s, d, a))
            continue;
        for (unsigned k = 0; k < 2; ++k) {
            if (!any || a[k] < u[k]) u[k] = a[k];
            if (!any || a[k + 2] > u[k + 2]) u[k + 2] = a[k + 2];
        }
        any = 1;
    }
    return any;
}

/* Wrap draws [begin, end) in BEGIN_CLIP(coverage texture over area u) .. END_CLIP. */
static void wrap_clip_group(ca_scene *s, unsigned begin, const int64_t u[4], uint32_t texture, float opacity) {
    unsigned end = s->header.count;
    for (unsigned i = end; i > begin; --i)
        s->draws[i] = s->draws[i - 1];
    IWLayerDraw *g = &s->draws[begin];
    ca_rect area = {(double)u[0], (double)u[1], (double)(u[2] - u[0]), (double)(u[3] - u[1])};
    *g = (IWLayerDraw){.kind = IW_SCENE_BEGIN_CLIP, .texture = texture, .uv = {0, 0, 1, 1}, .opacity = opacity};
    put_rect(g->dst, area);
    put_rect(g->clip, area);
    s->draws[end + 1] = (IWLayerDraw){.kind = IW_SCENE_END_CLIP, .opacity = 1};
    s->header.count = end + 2;
    ++s->textures;
}

static const char *wrap_group_opacity(ca_scene *s, unsigned begin, float opacity, unsigned base_depth) {
    unsigned end = s->header.count, max_depth = 0;
    int64_t u[4] = {0};
    if (!draws_area(s, begin, end, u, &max_depth)) {
        s->header.count = begin; /* nothing visible */
        return NULL;
    }
    if (!s->unit_texture || base_depth + 1 + max_depth > IW_SCENE_MAX_CLIP_DEPTH ||
        s->header.count + 2 > IW_SCENE_MAX_DRAWS)
        return "group-opacity";
    uint32_t unit = s->unit_texture();
    if (!unit)
        return "group-opacity";
    for (unsigned i = begin; i < end; ++i) {
        IWLayerDraw *d = &s->draws[i];
        if (d->kind != IW_SCENE_BEGIN_CLIP && d->kind != IW_SCENE_END_CLIP)
            d->opacity = d->opacity >= opacity ? 1.0f : d->opacity / opacity;
    }
    wrap_clip_group(s, begin, u, unit, opacity);
    return NULL;
}

/* Blur then colorMatrix are one backdrop filter chain: a translucent layer
 * mixes M(blur(B)) with B once, but the BACKDROP and VIBRANT_MASK draws each
 * mixed with their own input at the opacity. Run both at full strength in a
 * full-coverage group composited at the opacity. */
static void group_backdrop_matrix(ca_scene *s, unsigned begin, float opacity, unsigned base_depth) {
    unsigned end = s->header.count, depth = 0;
    int64_t u[4] = {0};
    if (!(opacity < 1) || end - begin != 2 || !s->unit_texture || base_depth + 1 > IW_SCENE_MAX_CLIP_DEPTH ||
        end + 2 > IW_SCENE_MAX_DRAWS)
        return;
    IWLayerDraw *a = &s->draws[begin], *b = &s->draws[begin + 1];
    if ((a->kind != IW_SCENE_BACKDROP && a->kind != IW_SCENE_GAUSSIAN_SATURATE &&
         a->kind != IW_SCENE_BACKDROP_MATERIAL) ||
        b->kind != IW_SCENE_VIBRANT_MASK || a->opacity != opacity || b->opacity != opacity ||
        !draws_area(s, begin, end, u, &depth))
        return;
    uint32_t unit = s->unit_texture();
    if (!unit)
        return;
    a->opacity = b->opacity = 1;
    wrap_clip_group(s, begin, u, unit, opacity);
}

/* A destOut/destIn sublayer of a parent that the CPU cannot rasterize whole:
 * the parent's content painted so far becomes a clip group whose coverage is
 * the cutout's alpha (destIn) or its inverse (destOut). END_CLIP's
 * mix(saved, painted, k) is then exactly D*(1-Sa) resp. D*Sa inside the
 * parent's group, without painting the cutout itself. A cutout that cannot be
 * expressed is dropped and named by the reader. */
static const char *apply_cutout(ca_scene *s, void *layer, const ca_node *n, ca_space space) {
    unsigned begin = space.parent_begin, end = s->header.count, max_depth = 0;
    int64_t u[4] = {0};
    if (begin > end)
        return NULL;
    /* Stay inside a still open group of the parent itself (its clip/mask group). */
    unsigned open[IW_SCENE_MAX_CLIP_DEPTH + 1], nopen = 0;
    for (unsigned i = begin; i < end; ++i) {
        if (s->draws[i].kind == IW_SCENE_BEGIN_CLIP && nopen <= IW_SCENE_MAX_CLIP_DEPTH)
            open[nopen++] = i;
        else if (s->draws[i].kind == IW_SCENE_END_CLIP && nopen)
            --nopen;
    }
    if (nopen)
        begin = open[nopen - 1] + 1;
    if (!s->cutout_coverage || space.half_turn || !draws_area(s, begin, end, u, &max_depth))
        return NULL; /* nothing painted yet in the parent: nothing to cut */
    if (space.clip_depth + 1 + max_depth > IW_SCENE_MAX_CLIP_DEPTH || end + 2 > IW_SCENE_MAX_DRAWS)
        return NULL;
    ca_rect area = {(double)u[0], (double)u[1], (double)(u[2] - u[0]), (double)(u[3] - u[1])};
    uint32_t texture = 0;
    if (s->cutout_coverage(layer, n, area, n->cutout == 1, &texture))
        return NULL;
    if (!texture) {
        s->header.count = begin; /* coverage 0 everywhere: the saved destination stays */
        return NULL;
    }
    wrap_clip_group(s, begin, u, texture, 1.0f);
    return NULL;
}

static int draws_disjoint_simple(const ca_scene *s, unsigned begin, unsigned end) {
    if (end <= begin || end - begin > 64)
        return 0;
    int64_t x0[64], y0[64], x1[64], y1[64];
    unsigned n = end - begin;
    float vw = (float)s->header.width, vh = (float)s->header.height;
    for (unsigned i = 0; i < n; ++i) {
        const IWLayerDraw *d = &s->draws[begin + i];
        if (d->kind != IW_SCENE_SOLID && d->kind != IW_SCENE_TEXTURE)
            return 0;
        float dl = d->dst[0], dt = d->dst[1], dr = d->dst[0] + d->dst[2], db = d->dst[1] + d->dst[3];
        float cl = d->clip[0], ct = d->clip[1], cr = d->clip[0] + d->clip[2], cb = d->clip[1] + d->clip[3];
        float l = dl > cl ? dl : cl;
        float t = dt > ct ? dt : ct;
        float r = dr < cr ? dr : cr;
        float b = db < cb ? db : cb;
        if (l < 0.0f) l = 0.0f;
        if (t < 0.0f) t = 0.0f;
        if (r > vw) r = vw;
        if (b > vh) b = vh;
        x0[i] = ceil_f32(l - 0.5f);
        y0[i] = ceil_f32(t - 0.5f);
        x1[i] = ceil_f32(r - 0.5f);
        y1[i] = ceil_f32(b - 0.5f);
        if (x1[i] <= x0[i] || y1[i] <= y0[i]) {
            x0[i] = y0[i] = x1[i] = y1[i] = 0;
            continue;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (x1[j] == x0[j] || y1[j] == y0[j])
                continue;
            if (x0[i] < x1[j] && x0[j] < x1[i] && y0[i] < y1[j] && y0[j] < y1[i])
                return 0;
        }
    }
    return 1;
}

static int has_opaque_destination(const ca_scene *s, unsigned parent_begin, unsigned index) {
    /* A regular source-over draw cannot make opaque pixels translucent. Stop
     * at any group or filter; limit work even on an unsupported long list. */
    for (unsigned i = index; i > parent_begin && index - i < 64; --i) {
        const IWLayerDraw *d = &s->draws[i - 1];
        if (d->kind != IW_SCENE_TEXTURE && d->kind != IW_SCENE_SOLID)
            break;
        if (d->kind == IW_SCENE_SOLID && d->opacity == 1 && d->rgba[3] == 1 && d->corner == 0 &&
            solid_covers_draw(d, &s->draws[index]))
            return 1;
    }
    return 0;
}

typedef struct {
    double p0, p1, u0, u1;
} ca_slice_seg;

/* ceil(v - 0.5): the first pixel whose center is at or right of v. */
static double pixel_edge(double v) {
    double t = v - 0.5;
    if (!(t > -1e15 && t < 1e15))
        return v;
    int64_t i = (int64_t)t;
    if ((double)i < t)
        ++i;
    return (double)i;
}

/* 23G90 CA::OGL::ContentsGeometry (0x183f15400) + prepare_9_slice (0x18401b2ac):
 * split one axis into 1..3 non-overlapping destination segments with UVs
 * interpolated inside [uv0, uv1]. Zero-width segments are omitted. */
static unsigned nine_slice_axis(double a0, double a1, double src_len, double uv0, double uv1, double c0,
                                double c1, ca_slice_seg out[3]) {
    if (!((float)a1 > (float)a0))
        return 0;
    if ((c0 <= 0.0 && c1 >= 1.0) || (a1 - a0) == src_len) {
        out[0] = (ca_slice_seg){(float)a0, (float)a1, uv0, uv1};
        return 1;
    }
    double p1 = a0 + src_len * c0;
    double p2 = a1 - src_len * (1.0 - c1);
    double q1 = hi(a0, lo(a1, p1));
    double q2 = hi(a0, lo(a1, p2));
    if (q1 > q2) {
        double mid = 0.5 * (q1 + q2);
        q1 = q2 = mid;
    }
    /* The helper scissors each piece at ceil(edge - 0.5) of f32 x and x + w.
     * Two pieces sharing an f32 split near a pixel center can then both skip
     * or both paint a column (full-height seam). Move interior splits to that
     * integer pixel edge: same pixel ownership, exact in f32. */
    q1 = hi(a0, lo(a1, pixel_edge(q1)));
    q2 = hi(q1, lo(a1, pixel_edge(q2)));
    double uv_span = uv1 - uv0;
    float fp[4] = {(float)a0, (float)q1, (float)q2, (float)a1};
    double raw_u[4] = {uv0, uv0 + uv_span * c0, uv0 + uv_span * c1, uv1};
    unsigned n = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (fp[i + 1] > fp[i])
            out[n++] = (ca_slice_seg){fp[i], fp[i + 1], raw_u[i], raw_u[i + 1]};
    }
    return n;
}

static const char *emit_nine_slice(ca_scene *s, ca_rect box, ca_space content, const ca_paint *p) {
    /* Vibrant pieces are pixel-disjoint: each reads only the backdrop below it. */
    unsigned kind = p->vibrant_matrix ? IW_SCENE_VIBRANT_MASK : IW_SCENE_TEXTURE;
    if (p->vibrant_matrix && p->vibrant_alpha > 0 && p->vibrant_alpha < 1)
        content.opacity *= p->vibrant_alpha;
    if (!(p->content_w > 0 && p->content_h > 0) || !scalar(p->content_w) || !scalar(p->content_h) ||
        !rect_ok(p->center) || p->center.x < 0 || p->center.y < 0 || p->center.x + p->center.w > 1.0 ||
        p->center.y + p->center.h > 1.0)
        return "nine-slice-center";
    double src_w = p->content_w * content.sx, src_h = p->content_h * content.sy;
    if (!scalar(src_w) || !scalar(src_h) || !(src_w > 0 && src_h > 0))
        return "texture-geometry";
    ca_slice_seg xs[3], ys[3];
    unsigned nx = nine_slice_axis(box.x, box.x + box.w, src_w, p->uv.x, p->uv.x + p->uv.w, p->center.x,
                                  p->center.x + p->center.w, xs);
    unsigned ny = nine_slice_axis(box.y, box.y + box.h, src_h, p->uv.y, p->uv.y + p->uv.h, p->center.y,
                                  p->center.y + p->center.h, ys);
    for (unsigned r = 0; r < ny; ++r) {
        for (unsigned c = 0; c < nx; ++c) {
            ca_rect sd = {xs[c].p0, ys[r].p0, xs[c].p1 - xs[c].p0, ys[r].p1 - ys[r].p0};
            ca_paint sp = *p;
            sp.uv = (ca_rect){xs[c].u0, ys[r].u0, hi(0.0, xs[c].u1 - xs[c].u0), hi(0.0, ys[r].u1 - ys[r].u0)};
            const char *err = emit(s, kind, sd, content, &sp);
            if (err)
                return err;
        }
    }
    return NULL;
}

static const char *walk(ca_scene *s, const ca_scene_reader *r, void *layer, ca_space space, unsigned depth);
static const char *walk_portal_source(ca_scene *s, const ca_scene_reader *r, void *source, const ca_node *portal,
                                      ca_space space, unsigned depth);

static const char *walk_body(ca_scene *s, const ca_scene_reader *r, void *layer, ca_node n, ca_space space,
                              unsigned depth) {
    const char *err = NULL;
    if (n.half_turn) {
        n.sx = -n.sx;
        n.sy = -n.sy;
    }
    /* CA clamps opacity to [0, 1] (a spring overshoots it) and a layer scaled
     * to zero on either axis (React Native scale-in/out) draws nothing. */
    if (n.opacity > 1 && finite_scalar(n.opacity))
        n.opacity = 1;
    if (n.opacity <= 0 ||
        (finite_scalar(n.sx) && finite_scalar(n.sy) && (n.sx == 0 || n.sy == 0)))
        return NULL;
    if (!(n.opacity > 0 && n.opacity <= 1) || !rect_ok(n.frame) || !rect_ok(n.bounds) ||
        !(n.sx > 0 && n.sy > 0) || !scalar(n.sx) || !scalar(n.sy) || !scalar(n.radius) || n.radius < 0)
        return "geometry";

    ca_rect dst = {space.x + n.frame.x * space.sx, space.y + n.frame.y * space.sy, n.frame.w * space.sx,
                   n.frame.h * space.sy};
    if (n.half_turn) {
        dst = turned_rect(s, dst);
        space.clip = turned_rect(s, space.clip);
        if (space.radius) {
            space.mask = turned_rect(s, space.mask);
            unsigned m = space.corner_mask;
            space.corner_mask = (m & 1u) << 3 | (m & 2u) << 1 | (m & 4u) >> 1 | (m & 8u) >> 3;
        }
        if (space.continuous_radius)
            space.continuous_box = turned_rect(s, space.continuous_box);
        space.half_turn ^= 1;
    }
    space.sx *= n.sx;
    space.sy *= n.sy;
    if (!rect_ok(dst) || !scalar(space.sx) || !scalar(space.sy))
        return "geometry-range";
    space.x = dst.x - n.bounds.x * space.sx;
    space.y = dst.y - n.bounds.y * space.sy;
    unsigned begin = s->header.count;
    int mask_clip = 0;
    if (n.layer_mask) {
        if (n.mask_is_rect) {
            if (!rect_ok(n.mask_frame) || !scalar(n.mask_radius) || n.mask_radius < 0)
                return "layer-mask";
            ca_rect mdst = {space.x + n.mask_frame.x * space.sx, space.y + n.mask_frame.y * space.sy,
                            n.mask_frame.w * space.sx, n.mask_frame.h * space.sy};
            if (!rect_ok(mdst))
                return "geometry-range";
            ca_rect mclip = intersect(space.clip, mdst);
            if (empty(mclip))
                return NULL;
            if (n.mask_radius == 0 && is_int(mdst.x) && is_int(mdst.y) &&
                is_int(mdst.w) && is_int(mdst.h)) {
                space.clip = mclip;
            } else if (n.mask_radius > 0 && space.sx == space.sy &&
                       representable_mask(n.mask_corners ? n.mask_corners : 15u)) {
                ca_space try_s = space;
                try_s.clip = mclip;
                if (round_mask(&try_s, mdst, n.mask_radius * space.sx,
                               n.mask_corners ? n.mask_corners : 15u)) {
                    space = try_s;
                } else {
                    mask_clip = 1;
                }
            } else {
                mask_clip = 1;
            }
        } else {
            mask_clip = 1;
        }
    }
    int clip_group = n.continuous_clip || mask_clip;
    /* UIKit applies the same path to the knockout wrapper and effect view.
     * Intersecting identical geometry does not square edge coverage. */
    if (!mask_clip && space.clip_depth && n.continuous_radius && (n.clips || n.continuous_clip) &&
        space.continuous_radius == n.continuous_radius * space.sx && space.sx == space.sy &&
        !memcmp(&dst, &space.continuous_box, sizeof(dst))) {
        n.continuous_radius = 0;
        n.continuous_clip = 0;
        clip_group = 0;
    }
    /* Cap offscreen continuous-corner BEGIN_CLIP render-pass splits per frame
     * (e.g. Overcast's 144 rounded podcast artwork thumbnails): after the first 4
     * exact squircle clip groups, downgrade remaining simple 4-corner continuous
     * containers to the inline fragment-shader rounded-rect clip (zero coverage
     * textures, zero Adreno TBDR GMEM flushes) whenever round_mask() fits cleanly.
     * A bordered layer keeps the exact clip: its border is stroked as a
     * continuous squircle and a circular fill would leave crescents at 45 deg. */
    if (n.continuous_clip && n.clips && !mask_clip && !n.has_filters &&
        !(n.group_opacity && n.opacity != 1.0f) && !(n.border_width > 0 && n.stroke_continuous) &&
        (s->path_clips >= 4 || (n.allow_raster && (n.pose || dst.w * dst.h > 262144.0))) &&
        space.sx == space.sy && n.continuous_radius > 0) {
        ca_space try_r = space;
        try_r.clip = intersect(try_r.clip, dst);
        if (!empty(try_r.clip) && round_mask(&try_r, dst, n.continuous_radius * space.sx, 15u)) {
            n.radius = n.continuous_radius;
            n.corner_mask = 15u;
            n.continuous_radius = 0;
            n.continuous_clip = 0;
            clip_group = 0;
        }
    }
    /* A clip group with allowsGroupOpacity is one offscreen layer: paint its
     * content at full strength and apply the inherited and own opacity once,
     * at END_CLIP (an ancestor's per-sublayer opacity must not leak in). */
    float group_alpha = 1.0f;
    if (clip_group && n.group_opacity) {
        group_alpha = space.opacity * n.opacity;
        space.opacity = 1.0f;
    } else {
        space.opacity *= n.opacity;
    }
    ca_space border_space = space;
    if (n.clips || n.continuous_clip)
        space.clip = intersect(space.clip, dst);
    if (empty(space.clip))
        return NULL;
    unsigned cmask = n.corner_mask ? n.corner_mask : 15u;
    if (n.radius > 0 && !representable_mask(cmask))
        return "corner-shape";
    if ((n.radius || n.continuous_clip) && space.sx != space.sy)
        return "elliptical-corner";
    if (n.has_shadow && (space.sx != space.sy || n.layer_mask))
        return "shadow";
    if (mask_clip && (space.sx != space.sy || (n.continuous_clip && n.border_width > 0)))
        return "layer-mask";

    ca_space rounded = space;
    if (!round_mask(&rounded, dst, n.radius * space.sx, cmask))
        return "nested-rounded-clip";
    if (n.clips)
        space = rounded;
    unsigned first_prim = s->primitives;
    uint32_t border_texture = 0;
    ca_rect border_box = {0};
    unsigned propagate_mult = 0;
    float child_mult[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (n.native_shape || n.has_shadow || mask_clip || (n.has_filters && n.count) || !empty(intersect(dst, space.clip))) {
        ca_paint p = {.uv = {0, 0, 1, 1}, .image_box = {0, 0, 1, 1}};
        p.backing_scale = hi(space.sx, space.sy);
        p.target_box = dst;
        p.need_layer_mask = (unsigned)mask_clip;
        p.visible = (ca_rect){(space.clip.x - space.x) / space.sx, (space.clip.y - space.y) / space.sy,
                              space.clip.w / space.sx, space.clip.h / space.sy};
        p.has_mult = space.has_mult;
        for (unsigned c = 0; c < 4; ++c)
            p.inherit_mult[c] = space.has_mult ? space.mult[c] : 1.0f;
        err = r->paint(layer, &n, &p);
        if (err)
            return err;
        if (p.propagate_mult) {
            propagate_mult = 1;
            for (unsigned c = 0; c < 4; ++c)
                child_mult[c] = p.child_mult[c];
        }
        if (mask_clip && p.mask_empty)
            return NULL;
        if (clip_group) {
            if (++space.clip_depth > IW_SCENE_MAX_CLIP_DEPTH)
                return mask_clip ? "layer-mask" : "continuous-clip-depth";
            if (!p.coverage_texture || !rect_ok(p.coverage_box) || empty(p.coverage_box))
                return mask_clip ? "layer-mask" : "continuous-clip-mask";
            if (mask_clip) {
                float dl = (float)p.coverage_box.x, dt = (float)p.coverage_box.y;
                float dr = dl + (float)p.coverage_box.w, db = dt + (float)p.coverage_box.h;
                ca_rect fcov = {dl, dt, hi(0.0, (double)dr - (double)dl), hi(0.0, (double)db - (double)dt)};
                space.clip = intersect(space.clip, fcov);
                border_space.clip = intersect(border_space.clip, space.clip);
                rounded.clip = intersect(rounded.clip, space.clip);
                if (empty(space.clip))
                    return NULL;
            }
            if (s->header.count >= IW_SCENE_MAX_DRAWS)
                return "draw-limit";
            IWLayerDraw *d = &s->draws[s->header.count++];
            ++s->path_clips;
            *d = (IWLayerDraw){.kind = IW_SCENE_BEGIN_CLIP, .texture = p.coverage_texture,
                               .uv = {0, 0, 1, 1}, .opacity = group_alpha};
            put_rect(d->dst, space.half_turn ? turned_rect(s, p.coverage_box) : p.coverage_box);
            put_rect(d->clip, space.half_turn ? turned_rect(s, space.clip) : space.clip);
            if (space.half_turn)
                put_rect(d->uv, turned_uv((ca_rect){0, 0, 1, 1}));
            if (mask_clip) {
                space.continuous_radius = 0;
            } else {
                space.continuous_box = dst;
                space.continuous_radius = n.continuous_radius * space.sx;
            }
        }
        if (p.backdrop_color_matrix && !p.vibrant_matrix)
            return "vibrant-leaf-layout";
        if (p.vibrant_matrix) {
            if ((!p.backdrop_color_matrix && p.sigma > 0) || p.has_saturation || p.backdrop_material ||
                p.background_texture || p.rgba[3] > 0 || p.shadow_texture)
                return "vibrant-leaf-layout";
            if (!p.texture)
                return "vibrant-coverage";
            if (p.vibrant_matrix > IW_SCENE_MAX_MATRIX_HANDLE)
                return "vibrant-matrix-handle";
            if (p.backdrop_aware != 1 && p.backdrop_aware != 2)
                return "vibrant-aware";
        }
        if (p.shadow_texture) {
            if (!rect_ok(p.shadow_box) || empty(p.shadow_box))
                return "shadow";
            ca_paint sp = {.texture = p.shadow_texture, .uv = {0, 0, 1, 1}};
            uint32_t before = s->header.count;
            ca_space shadow_space = space;
            if (p.has_shadow_alpha)
                shadow_space.opacity *= p.shadow_alpha;
            if ((err = emit(s, IW_SCENE_TEXTURE, p.shadow_box, shadow_space, &sp)))
                return err;
            if (s->header.count > before)
                ++s->primitives;
        }
        unsigned fx_begin = s->header.count;
        if (p.backdrop_material) {
            if (p.has_saturation)
                return "backdrop-material-conflict";
            if (p.backdrop_material > IW_SCENE_MAX_MATERIAL_HANDLE)
                return "backdrop-material-handle";
            if (n.allow_raster && p.sigma > 0 && space.sx > 0 && space.sy > 0 &&
                p.sigma * space.sx <= 1024.0f && p.sigma * space.sy <= 1024.0f) {
                if (p.sigma * space.sx > 128.0f) p.sigma = 127.99f / space.sx;
            } else if ((p.sigma > 0 && space.sx != space.sy) || !(p.sigma >= 0 && p.sigma * space.sx <= 128))
                return "blur-scale";
            uint32_t before = s->header.count;
            if ((err = emit(s, IW_SCENE_BACKDROP_MATERIAL, dst, rounded, &p)))
                return err;
            if (s->header.count > before)
                ++s->primitives;
        } else if (p.sigma > 0 || p.has_saturation) {
            if (n.allow_raster && space.sx > 0 && space.sy > 0 &&
                p.sigma >= 0 && p.sigma * space.sx <= 1024.0f && p.sigma * space.sy <= 1024.0f) {
                if (p.sigma * space.sx > 128.0f) p.sigma = 127.99f / space.sx;
            } else if (space.sx != space.sy || !(p.sigma >= 0 && p.sigma * space.sx <= 128))
                return "blur-scale";
            if (p.has_saturation && !(p.saturation >= 0 && p.saturation <= 4))
                return "blur-saturation";
            unsigned kind = p.has_saturation ? IW_SCENE_GAUSSIAN_SATURATE : IW_SCENE_BACKDROP;
            uint32_t before = s->header.count;
            if ((err = emit(s, kind, dst, rounded, &p)))
                return err;
            if (s->header.count > before)
                ++s->primitives;
        }
        if (p.folded_matrix) {
            ca_paint filter = {.vibrant_matrix = p.folded_matrix, .texture = p.folded_coverage,
                               .uv = {0, 0, 1, 1}, .backdrop_aware = 1};
            uint32_t before = s->header.count;
            if ((err = emit(s, IW_SCENE_VIBRANT_MASK, dst, rounded, &filter)))
                return err;
            s->primitives += before != s->header.count;
            group_backdrop_matrix(s, fx_begin, rounded.opacity, space.clip_depth);
        }
        if (p.background_texture) {
            ca_paint fill = {.texture = p.background_texture, .uv = {0, 0, 1, 1}};
            uint32_t before = s->header.count;
            if ((err = emit(s, IW_SCENE_TEXTURE, dst, space, &fill)))
                return err;
            if (s->header.count > before)
                ++s->primitives;
        } else if (p.rgba[3] > 0) {
            uint32_t before = s->header.count;
            if ((err = emit(s, IW_SCENE_SOLID, dst, rounded, &p)))
                return err;
            if (s->header.count > before)
                ++s->primitives;
        }
        if (p.texture && (!n.native_shape || p.shape_over_contents)) {
            ca_rect box = {dst.x + dst.w * p.image_box.x, dst.y + dst.h * p.image_box.y,
                           dst.w * p.image_box.w, dst.h * p.image_box.h};
            if (!rect_ok(box) || !rect_ok(p.uv))
                return "texture-geometry";
            /* Contents overflow bounds unless masksToBounds (space.clip already
             * holds dst then): 23G90 -[CALayer _renderForegroundInContext:]
             * clips only to the gravity-placed image rect. */
            ca_space content = (p.backdrop_color_matrix || p.content_rounded) ? rounded : space;
            content.clip = intersect(content.clip, inside(box, dst) ? dst : enclose(dst, box));
            uint32_t before = s->header.count;
            if (p.nine_slice) {
                if ((err = emit_nine_slice(s, box, content, &p)))
                    return err;
            } else {
                unsigned kind = p.vibrant_matrix ? IW_SCENE_VIBRANT_MASK : IW_SCENE_TEXTURE;
                if (p.vibrant_matrix && p.vibrant_alpha > 0 && p.vibrant_alpha < 1)
                    content.opacity *= p.vibrant_alpha;
                if ((err = emit(s, kind, box, content, &p)))
                    return err;
                if (p.backdrop_color_matrix && p.vibrant_matrix)
                    group_backdrop_matrix(s, fx_begin, content.opacity, space.clip_depth);
            }
            if (s->header.count > before)
                ++s->primitives;
        }
        uint32_t shape_texture = p.shape_over_contents ? p.shape_texture : p.texture;
        if (n.native_shape && (p.shape_rgba[3] > 0 || shape_texture)) {
            ca_rect box = {space.x + space.sx * p.shape_box.x, space.y + space.sy * p.shape_box.y,
                           space.sx * p.shape_box.w, space.sy * p.shape_box.h};
            if (!rect_ok(box))
                return "shape-geometry";
            ca_paint sp = p;
            for (unsigned i = 0; i < 4; ++i)
                sp.rgba[i] = p.shape_rgba[i];
            sp.texture = shape_texture;
            if (p.shape_over_contents)
                sp.uv = (ca_rect){0, 0, 1, 1};
            unsigned kind = sp.vibrant_matrix ? IW_SCENE_VIBRANT_MASK
                                              : sp.texture ? IW_SCENE_TEXTURE : IW_SCENE_SOLID;
            ca_space shape_space = space;
            if (sp.vibrant_matrix && sp.vibrant_alpha > 0 && sp.vibrant_alpha < 1)
                shape_space.opacity *= sp.vibrant_alpha;
            uint32_t before = s->header.count;
            if ((err = emit(s, kind, box, shape_space, &sp)))
                return err;
            if (s->header.count > before)
                ++s->primitives;
        }
        if (p.border_texture) {
            if (p.vibrant_matrix)
                return "vibrant-border";
            if (!rect_ok(p.border_box) || empty(p.border_box))
                return "border-geometry";
            border_texture = p.border_texture;
            border_box = p.border_box;
        }
    }

    unsigned atop_parent_begin = space.parent_begin;
    if (n.source_atop) {
        unsigned draws = s->header.count - begin;
        if (n.count == 0) {
            if (clip_group || border_texture || draws > 1 ||
                (draws && s->draws[begin].kind != IW_SCENE_TEXTURE))
                return "source-atop-leaf";
            if (draws) {
                if (space.clip_depth || !has_opaque_destination(s, space.parent_begin, begin))
                    return "source-atop-destination-alpha";
                ++s->opaque_atop;
            }
        } else if (n.count == 1) {
            if (clip_group || border_texture || draws > 0)
                return "source-atop-leaf";
            if (space.clip_depth)
                return "source-atop-destination-alpha";
        } else {
            return "source-atop-leaf";
        }
    }

    if (propagate_mult) {
        if (space.has_mult) {
            for (unsigned c = 0; c < 4; ++c)
                space.mult[c] *= child_mult[c];
        } else {
            space.has_mult = 1;
            for (unsigned c = 0; c < 4; ++c)
                space.mult[c] = child_mult[c];
        }
    }
    space.parent_begin = begin;
    size_t base = s->siblings_used;
    if (n.count > CA_LAYER_LIMIT - base || n.count > CA_LAYER_LIMIT - s->visited)
        return "child-limit";
    s->siblings_used += (unsigned)n.count;
    struct ca_sibling *children = &s->siblings[base];
    for (size_t i = 0; i < n.count; ++i) {
        void *child = r->child(n.children, i);
        double z = child && n.count > 1 ? r->z_position(child) : 0;
        if (!child || !finite_scalar(z))
            return "child-order";
        size_t j = i;
        while (j && children[j - 1].z > z) {
            children[j] = children[j - 1];
            --j;
        }
        children[j] = (struct ca_sibling){child, z};
    }
    ca_space child_space = space;
    if (n.sub_sx != 0.0 || n.sub_sy != 0.0 || n.sub_tx != 0.0 || n.sub_ty != 0.0) {
        double sub_sx = n.sub_sx == 0.0 ? 1.0 : n.sub_sx;
        double sub_sy = n.sub_sy == 0.0 ? 1.0 : n.sub_sy;
        if (!(sub_sx > 0.0 && sub_sy > 0.0) || !scalar(sub_sx) || !scalar(sub_sy) ||
            !scalar(n.sub_tx) || !scalar(n.sub_ty) || !scalar(n.sub_px) || !scalar(n.sub_py))
            return "geometry";
        if (sub_sx != 1.0 || sub_sy != 1.0 || n.sub_tx != 0.0 || n.sub_ty != 0.0) {
            child_space.x += (n.sub_tx + (1.0 - sub_sx) * n.sub_px) * space.sx;
            child_space.y += (n.sub_ty + (1.0 - sub_sy) * n.sub_py) * space.sy;
            child_space.sx *= sub_sx;
            child_space.sy *= sub_sy;
            if (!scalar(child_space.x) || !scalar(child_space.y) ||
                !scalar(child_space.sx) || !scalar(child_space.sy))
                return "geometry-range";
        }
    }
    if (n.is_portal && n.portal_source) {
        float pscale = n.portal_opacity_scale;
        int portal_ok = 1;
        if (pscale > 0.0f) {
            ca_space pspace = child_space;
            pspace.opacity *= pscale;
            unsigned pbegin = s->header.count, psiblings = s->siblings_used, pprims = s->primitives;
            unsigned ptex = s->textures, pbd = s->backdrops, patop = s->opaque_atop, pclips = s->path_clips;
            unsigned pfallbacks = s->fallbacks, phidden = s->hidden_source_count;
            err = walk_portal_source(s, r, n.portal_source, &n, pspace, depth + 1);
            if (err) {
                if (n.allow_raster) {
                    s->header.count = pbegin;
                    s->siblings_used = psiblings;
                    s->primitives = pprims;
                    s->textures = ptex;
                    s->backdrops = pbd;
                    s->opaque_atop = patop;
                    s->path_clips = pclips;
                    s->fallbacks = pfallbacks;
                    s->hidden_source_count = phidden;
                    err = NULL;
                    portal_ok = 0;
                } else {
                    return err;
                }
            }
        }
        /* Register hidesSourceLayer only after mirroring succeeded so a failed
         * portal never hides the original sourceLayer as well. */
        if (portal_ok && n.portal_hides_source && s->hidden_source_count < 16) {
            int seen = 0;
            for (unsigned h = 0; h < s->hidden_source_count; ++h) {
                if (s->hidden_sources[h] == n.portal_source) {
                    seen = 1;
                    break;
                }
            }
            if (!seen)
                s->hidden_sources[s->hidden_source_count++] = n.portal_source;
        }
    }
    for (size_t i = 0; i < n.count; ++i) {
        err = walk(s, r, children[i].layer, child_space, depth + 1);
        if (err)
            return err;
    }
    s->siblings_used = (unsigned)base;
    s->failed_layer = layer;
    if (n.source_atop && n.count == 1) {
        unsigned draws = s->header.count - begin;
        if (draws > 1 || (draws && s->draws[begin].kind != IW_SCENE_TEXTURE &&
                          s->draws[begin].kind != IW_SCENE_SOLID))
            return "source-atop-leaf";
        if (draws) {
            if (!has_opaque_destination(s, atop_parent_begin, begin))
                return "source-atop-destination-alpha";
            ++s->opaque_atop;
        }
    }
    /* 23G90 CALayer.mask masks the layer's border too (renderInContext:
     * 0x183ffe338 before DestinationIn mask at 0x183ffe350), whereas
     * masksToBounds / continuous_clip does not clip the border. */
    if (border_texture && mask_clip) {
        ca_paint bp = {.texture = border_texture, .uv = {0, 0, 1, 1}};
        uint32_t before = s->header.count;
        if ((err = emit(s, IW_SCENE_TEXTURE, border_box, border_space, &bp)))
            return err;
        if (s->header.count > before)
            ++s->primitives;
    }
    if (clip_group) {
        if (s->header.count == begin + 1) {
            s->header.count = begin; /* empty subtree leaves the saved destination intact */
        } else {
            if (s->header.count >= IW_SCENE_MAX_DRAWS)
                return "draw-limit";
            s->draws[s->header.count++] = (IWLayerDraw){.kind = IW_SCENE_END_CLIP, .opacity = 1};
            ++s->textures;
        }
    }
    if (border_texture && !mask_clip) {
        if (clip_group && n.group_opacity && n.opacity < 1)
            return "group-opacity";
        ca_paint bp = {.texture = border_texture, .uv = {0, 0, 1, 1}};
        uint32_t before = s->header.count;
        if ((err = emit(s, IW_SCENE_TEXTURE, border_box, border_space, &bp)))
            return err;
        if (s->header.count > before)
            ++s->primitives;
    }
    /* Per-primitive multiplication equals group opacity for a single primitive
     * or for pairwise pixel-disjoint simple SOLID/TEXTURE draws. Never
     * silently darken an overlapping, shadowed, backdrop, or clipped subtree. */
    if (!clip_group && n.group_opacity && n.opacity < 1 && s->primitives - first_prim > 1) {
        if (n.has_shadow || !draws_disjoint_simple(s, begin, s->header.count))
            return wrap_group_opacity(s, begin, n.opacity, space.clip_depth);
    }
    return NULL;
}

static const char *walk_portal_source(ca_scene *s, const ca_scene_reader *r, void *source, const ca_node *portal,
                                      ca_space space, unsigned depth) {
    if (!source || depth >= 64 || s->portal_depth >= 4)
        return NULL;
    for (unsigned i = 0; i < depth; ++i) {
        if (s->ancestors[i] == source)
            return NULL; /* cycle guard: portal cannot mirror itself or an ancestor */
    }
    if (++s->visited > CA_LAYER_LIMIT)
        return "tree-limit";
    if (empty(space.clip))
        return NULL;
    s->failed_layer = source;
    s->ancestors[depth] = source;
    ++s->portal_depth;
    ca_node n = {
        .allow_raster = s->raster != NULL,
        .has_parent_clip = 1,
        .parent_x = space.x,
        .parent_y = space.y,
        .parent_sx = space.sx,
        .parent_sy = space.sy,
        .parent_clip = space.clip,
    };
    unsigned begin = s->header.count, siblings = s->siblings_used, primitives = s->primitives;
    unsigned textures = s->textures, backdrops = s->backdrops, atop = s->opaque_atop, fallbacks = s->fallbacks;
    unsigned path_clips = s->path_clips, hidden_sources = s->hidden_source_count;
    const char *err = r->node(source, &n);
    if (!err && !n.hidden && n.opacity != 0) {
        if (!portal->portal_matches_opacity)
            n.opacity = 1.0f;
        if (portal->portal_matches_position && portal->has_portal_src_offset) {
            /* matchesPosition=YES: place sourceLayer at its true superlayer
             * position projected into the portal's local coordinate space. */
            n.frame.x = portal->portal_src_ox;
            n.frame.y = portal->portal_src_oy;
        } else {
            /* Place sourceLayer's bounds origin at the portal's origin rather than
             * sourceLayer's frame inside its own superlayer. */
            n.frame.x = portal->bounds.x;
            n.frame.y = portal->bounds.y;
        }
        if (n.frame.w == 0 && portal->bounds.w > 0)
            n.frame.w = portal->bounds.w;
        if (n.frame.h == 0 && portal->bounds.h > 0)
            n.frame.h = portal->bounds.h;
        err = walk_body(s, r, source, n, space, depth);
    }
    if (err && s->raster && s->failed_layer == source && n.raster_geometry &&
        rect_ok(n.bounds) && rect_ok(n.frame) && n.opacity > 0 && n.opacity <= 1) {
        ca_rect dst;
        uint32_t texture = 0;
        s->affine_ok = !space.half_turn && !space.radius;
        s->raster_affine = 0;
        err = s->raster(err, source, &n, space.mult, &dst, &texture);
        s->affine_ok = 0;
        if (!err) {
            s->header.count = begin;
            s->siblings_used = siblings;
            s->primitives = primitives;
            s->textures = textures;
            s->backdrops = backdrops;
            s->opaque_atop = atop;
            s->path_clips = path_clips;
            s->hidden_source_count = hidden_sources;
            s->fallbacks = fallbacks + 1;
            if (texture && s->raster_affine) {
                err = emit_affine(s, dst, space, texture);
                s->primitives += s->header.count != begin;
            } else if (texture) {
                ca_paint bitmap = {.texture = texture, .uv = {0, 0, 1, 1}};
                err = emit(s, IW_SCENE_TEXTURE, dst, space, &bitmap);
                s->primitives += s->header.count != begin;
            }
        }
    }
    if (n.children && n.children_copied && r->release_children)
        r->release_children(n.children);
    --s->portal_depth;
    return err;
}

typedef struct {
    unsigned count, siblings, primitives, textures, backdrops, atop, fallbacks, path_clips, hidden, visited;
} scene_mark;

static scene_mark scene_save(const ca_scene *s) {
    return (scene_mark){s->header.count, s->siblings_used, s->primitives, s->textures, s->backdrops,
                        s->opaque_atop, s->fallbacks, s->path_clips, s->hidden_source_count, s->visited};
}

static void scene_rewind(ca_scene *s, scene_mark m) {
    s->header.count = m.count;
    s->siblings_used = m.siblings;
    s->primitives = m.primitives;
    s->textures = m.textures;
    s->backdrops = m.backdrops;
    s->opaque_atop = m.atop;
    s->fallbacks = m.fallbacks;
    s->path_clips = m.path_clips;
    s->hidden_source_count = m.hidden;
}

static const char *walk_layer(ca_scene *s, const ca_scene_reader *r, void *layer, ca_space space, unsigned depth,
                              int *own_pose) {
    ca_node n = {
        .allow_raster = depth && s->raster,
        .has_parent_clip = 1,
        .parent_x = space.x,
        .parent_y = space.y,
        .parent_sx = space.sx,
        .parent_sy = space.sy,
        .parent_clip = space.clip,
    };
    scene_mark m = scene_save(s);
    const char *err = r->node(layer, &n);
    *own_pose = n.pose != NULL;
    if (!err && n.cutout && !n.hidden)
        err = apply_cutout(s, layer, &n, space);
    else if (!err && !n.hidden && n.opacity != 0)
        err = walk_body(s, r, layer, n, space, depth);
    if (err && depth && s->raster && s->failed_layer == layer && n.raster_geometry &&
        rect_ok(n.bounds) && rect_ok(n.frame) && n.opacity > 0 && n.opacity <= 1) {
        ca_rect dst;
        uint32_t texture = 0;
        s->affine_ok = !space.half_turn && !space.radius;
        s->raster_affine = 0;
        err = s->raster(err, layer, &n, space.mult, &dst, &texture);
        s->affine_ok = 0;
        if (!err) {
            scene_rewind(s, m);
            s->fallbacks = m.fallbacks + 1;
            if (texture && s->raster_affine) {
                err = emit_affine(s, dst, space, texture);
                s->primitives += s->header.count != m.count;
            } else if (texture) {
                ca_paint bitmap = {.texture = texture, .uv = {0, 0, 1, 1}};
                err = emit(s, IW_SCENE_TEXTURE, dst, space, &bitmap);
                s->primitives += s->header.count != m.count;
            }
        }
    }
    if (err && n.is_portal && n.allow_raster) {
        scene_rewind(s, m);
        err = NULL;
    }
    if (n.children && n.children_copied && r->release_children)
        r->release_children(n.children);
    return err;
}

static int same_str(const char *a, const char *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

/* Errors an in-flight value can cause for a while (a spring overshoot, a
 * fade that needs a group target, corner radii, or a non-uniform scale on
 * the way between two representable states; such a scale also breaks masks
 * and blurs, which would otherwise decline the frame), and the presentation
 * values to keep on retry, most first. Mask 0 is the committed model for
 * this subtree only. */
static unsigned pose_retry_masks(const char *err, unsigned masks[2]) {
    if (same_str(err, "group-opacity")) {
        masks[0] = CA_POSE_GEOMETRY | CA_POSE_STYLE;
        masks[1] = 0;
        return 2;
    }
    if (same_str(err, "nested-rounded-clip") || same_str(err, "corner-shape") ||
        same_str(err, "elliptical-corner") || same_str(err, "shadow") || same_str(err, "border-scale") ||
        same_str(err, "layer-mask") || same_str(err, "blur-scale")) {
        masks[0] = CA_POSE_GEOMETRY | CA_POSE_OPACITY;
        masks[1] = 0;
        return 2;
    }
    if (same_str(err, "geometry") || same_str(err, "geometry-range")) {
        masks[0] = 0;
        return 1;
    }
    return 0;
}

enum { POSE_RETRY_LIMIT = 16 };

static const char *walk(ca_scene *s, const ca_scene_reader *r, void *layer, ca_space space, unsigned depth) {
    s->failed_layer = layer;
    if (!layer || depth >= 64 || ++s->visited > CA_LAYER_LIMIT)
        return "tree-limit";
    if (empty(space.clip))
        return NULL;
    for (unsigned h = 0; h < s->hidden_source_count; ++h) {
        if (s->hidden_sources[h] == layer)
            return NULL;
    }
    for (unsigned h = 0; h < s->pre_hidden_count; ++h) {
        if (s->pre_hidden[h] == layer)
            return NULL;
    }
    s->ancestors[depth] = layer;
    int own_pose = 0;
    const ca_scene_pose *pose = s->pose;
    int can_retry = depth && pose && s->pose_retries < POSE_RETRY_LIMIT;
    scene_mark m = scene_save(s);
    unsigned long reads = can_retry ? pose->reads() : 0;
    const char *err = walk_layer(s, r, layer, space, depth, &own_pose);
    /* Retry where the failure is, or at an animated ancestor (a scale that
     * makes a descendant's corners elliptical), and only if this subtree read
     * presentation values. Siblings and ancestors keep theirs. */
    if (!err || !can_retry || (s->failed_layer != layer && !own_pose) || pose->reads() == reads)
        return err;
    unsigned prev = pose->mask(CA_POSE_ALL);
    pose->mask(prev);
    unsigned masks[2];
    unsigned nm = prev == CA_POSE_ALL ? pose_retry_masks(err, masks) : 0;
    const char *first = err;
    void *failed = s->failed_layer;
    for (unsigned i = 0; i < nm && s->pose_retries < POSE_RETRY_LIMIT; ++i) {
        ++s->pose_retries;
        scene_rewind(s, m);
        s->visited = m.visited;
        pose->mask(masks[i]);
        err = walk_layer(s, r, layer, space, depth, &own_pose);
        pose->mask(prev);
        if (!err) {
            if (!s->reduced_subtrees++) {
                s->reduced_reason = first;
                s->reduced_layer = failed;
            }
            return NULL;
        }
    }
    s->failed_layer = failed;
    return first;
}

const char *ca_scene_build(ca_scene *s, const ca_scene_reader *r, void *const *roots, size_t count,
                           uint32_t width, uint32_t height, double scale) {
    return ca_scene_build_with_raster(s, r, roots, count, width, height, scale, NULL);
}

int ca_scene_hidden_sources_changed(ca_scene *s) {
    int changed = s->hidden_source_count != s->pre_hidden_count;
    for (unsigned i = 0; !changed && i < s->hidden_source_count; ++i) {
        unsigned j = 0;
        while (j < s->pre_hidden_count && s->pre_hidden[j] != s->hidden_sources[i])
            ++j;
        changed = j == s->pre_hidden_count;
    }
    for (unsigned i = 0; i < s->hidden_source_count; ++i)
        s->pre_hidden[i] = s->hidden_sources[i];
    s->pre_hidden_count = s->hidden_source_count;
    return changed;
}

const char *ca_scene_build_with_raster(ca_scene *s, const ca_scene_reader *r, void *const *roots, size_t count,
                                       uint32_t width, uint32_t height, double scale, ca_scene_raster raster) {
    return ca_scene_build_posed(s, r, roots, count, width, height, scale, raster, NULL);
}

const char *ca_scene_build_posed(ca_scene *s, const ca_scene_reader *r, void *const *roots, size_t count,
                                 uint32_t width, uint32_t height, double scale, ca_scene_raster raster,
                                 const ca_scene_pose *pose) {
    s->raster = raster;
    s->pose = pose && pose->mask && pose->reads ? pose : NULL;
    s->pose_retries = s->reduced_subtrees = 0;
    s->reduced_reason = NULL;
    s->reduced_layer = NULL;
    s->header = (IWLayerScene){.width = width, .height = height};
    s->visited = s->siblings_used = s->textures = s->backdrops = s->preceding_paint = s->primitives = 0;
    s->opaque_atop = s->fallbacks = s->path_clips = 0;
    s->portal_depth = s->hidden_source_count = 0;
    s->scale = scale;
    s->failed_layer = NULL;
    if (!width || !height || width > IW_SCENE_MAX_DIM || height > IW_SCENE_MAX_DIM || !count || count > 64 ||
        !(scale > 0 && scale <= 8))
        return "viewport";
    ca_space viewport = {.sx = scale, .sy = scale, .clip = {0, 0, width, height}, .opacity = 1,
                         .mult = {1, 1, 1, 1}};
    for (size_t i = 0; i < count; ++i) {
        viewport.parent_begin = s->header.count;
        const char *err = walk(s, r, roots[i], viewport, 0);
        if (err) {
            s->preceding_paint = s->header.count; /* diagnostic only; partial scene is never sent */
            s->header.count = 0;
            return err;
        }
    }
    s->failed_layer = NULL;
    return NULL;
}

/* Hash the padding-free scalar key, never the address of a copied CGPath.
 * Equal geometry, including opposite signs of zero, describes the same texels. */
enum { KEY_BYTES = offsetof(ca_texture_key, path), SLOT_MASK = CA_TEXTURE_LIMIT - 1 };
_Static_assert(KEY_BYTES == 2 * sizeof(void *) + 8 * sizeof(float) + 8 * sizeof(double) + 8 * sizeof(uint32_t),
               "texture key has padding");
_Static_assert(!(CA_TEXTURE_LIMIT & SLOT_MASK), "texture capacity must be a power of two");
static double positive_zero(double v) { return v == 0 ? 0.0 : v; }
static uint32_t texture_hash(ca_texture_key *k) {
    k->path_scale = positive_zero(k->path_scale);
    k->continuous_radius = positive_zero(k->continuous_radius);
    k->border_width = positive_zero(k->border_width);
    k->border_radius = positive_zero(k->border_radius);
    k->path_box = (ca_rect){positive_zero(k->path_box.x), positive_zero(k->path_box.y),
                            positive_zero(k->path_box.w), positive_zero(k->path_box.h)};
    for (unsigned i = 0; i < 4; ++i) {
        k->tint[i] = positive_zero(k->tint[i]);
        k->multiply[i] = positive_zero(k->multiply[i]);
    }
    uint64_t hash = 14695981039346656037ull;
    for (size_t off = 0; off < KEY_BYTES; off += sizeof(uint64_t)) {
        uint64_t word;
        __builtin_memcpy(&word, (const char *)k + off, sizeof(word));
        hash = (hash ^ word) * 1099511628211ull;
    }
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdull;
    return (uint32_t)(hash ^ (hash >> 32));
}

ca_texture_entry *ca_texture_find(ca_texture_cache *cache, ca_texture_key *key) {
    uint32_t hash = texture_hash(key);
    for (unsigned i = 0; i < CA_TEXTURE_LIMIT; ++i) {
        ca_texture_entry *e = &cache->entry[(hash + i) & SLOT_MASK];
        if (!e->handle) {
            e->hash = hash; /* remains a free slot until the upload succeeds */
            return e;
        }
        if (e->hash == hash && !memcmp(&e->key, key, KEY_BYTES) &&
            (e->key.path == key->path || (e->key.path && key->path && cache->paths_equal(e->key.path, key->path))))
            return e;
    }
    return NULL;
}

/* Backward-shift deletion: move only entries whose probe crossed the hole.
 * No tombstones accumulate after scrolling through many short-lived textures. */
void ca_texture_close_hole(ca_texture_cache *cache, unsigned hole) {
    for (unsigned i = (hole + 1) & SLOT_MASK; cache->entry[i].handle; i = (i + 1) & SLOT_MASK) {
        unsigned home = cache->entry[i].hash;
        if (((hole - home) & SLOT_MASK) < ((i - home) & SLOT_MASK)) {
            cache->entry[hole] = cache->entry[i];
            cache->entry[i] = (ca_texture_entry){0};
            hole = i;
        }
    }
}
