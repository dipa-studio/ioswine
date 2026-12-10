#include "revision.h"
#include "../../../gpu/metal-plugin/layer_scene.h"

enum { MAX_DRAWS = 256, MAX_ROWS = 32 };

void scroll_image_id(const uint8_t *bgra, size_t bytes, uint32_t w, uint32_t h, scroll_hash sha256,
                     scroll_image *out) {
    *out = (scroll_image){0};
    if (!w || !h || w > 1024 || h > 512 || bytes != (size_t)w * h * 4 || !bgra)
        return;
    out->width = w;
    out->height = h;
    unsigned dark = 0, light = 0, white = 0;
    for (size_t i = 0; i < bytes; i += 4) {
        const uint8_t *p = bgra + i;
        if (p[0] > p[3] || p[1] > p[3] || p[2] > p[3])
            return;
        if (p[3] >= 192 && p[0] < 64 && p[1] < 64 && p[2] < 64)
            ++dark;
        if (p[3] <= 16 || (p[0] >= 192 && p[1] >= 192 && p[2] >= 192))
            ++light;
        if (p[3] >= 250 && p[0] >= 224 && p[1] >= 224 && p[2] >= 224)
            ++white;
    }
    if (dark < 8 || light < 8)
        return;
    out->flags = white >= 8 ? 3 : 1;
    sha256(bgra, (uint32_t)bytes, out->sha);
}

typedef struct {
    int32_t l, t, r, b;
} rect;
static int32_t edge(float v) {
    float p = v - .5f;
    int32_t i = (int32_t)p;
    return i + (i < p);
}
static int box(const float xywh[4], rect *out) {
    for (int i = 0; i < 4; ++i)
        if (!(xywh[i] >= -16777216.f && xywh[i] <= 16777216.f))
            return 0;
    if (xywh[2] < 0 || xywh[3] < 0)
        return 0;
    *out = (rect){edge(xywh[0]), edge(xywh[1]), edge(xywh[0] + xywh[2]), edge(xywh[1] + xywh[3])};
    return 1;
}
static rect intersect(rect a, rect b) {
    return (rect){a.l > b.l ? a.l : b.l, a.t > b.t ? a.t : b.t, a.r < b.r ? a.r : b.r, a.b < b.b ? a.b : b.b};
}
static int contains(rect a, rect b) { return a.l <= b.l && a.t <= b.t && a.r >= b.r && a.b >= b.b; }
static int overlaps(rect a, rect b) { return a.l < b.r && a.t < b.b && b.l < a.r && b.t < a.b; }

/* Dark ink on a transparent backing is not proof of visible content on a
 * black surface. For masks require the immediate intersecting lower paint
 * to be an opaque, light fill covering the complete row. */
static int light_underlay(const uint8_t *records, size_t before, rect row) {
    while (before) {
        IWLayerDraw d;
        __builtin_memcpy(&d, records + --before * sizeof(d), sizeof(d));
        rect dst, clip;
        if (!box(d.dst, &dst) || !box(d.clip, &clip))
            return 0;
        rect area = intersect(dst, clip);
        if (!d.opacity || (d.kind == 1 && !d.rgba[3]) || area.l >= area.r || area.t >= area.b ||
            !overlaps(area, row))
            continue;
        return d.kind == 1 && d.opacity == 1 && d.corner == 0 && d.rgba[3] == 1 && d.rgba[0] >= .75f &&
               d.rgba[1] >= .75f && d.rgba[2] >= .75f && contains(area, row);
    }
    return 0;
}

/* Hash only entire, independently visible row-label quads in the measured
 * Browsing body. Later intersections (including transparent image/rounded
 * masks/blur) make a candidate unprovable. A full-width tint/navigation
 * screen cannot be mistaken for the list. Actual GPU scissor rounds at pixel
 * centers; extra clip or transparent/offscreen records cannot advance an ID. */
uint64_t scroll_rows_id(const void *op20, size_t bytes, const scroll_binding *bindings, size_t n,
                        const uint8_t run[16], scroll_hash sha256) {
    if (!op20 || bytes < sizeof(IWLayerScene) || !bindings || n > 512)
        return 0;
    IWLayerScene s;
    __builtin_memcpy(&s, op20, sizeof(s));
    if ((s.width != 1080 && s.width != 1440) || s.height != s.width / 360 * 800 || s.output != 1 ||
        !s.count || s.count > MAX_DRAWS || bytes != sizeof(s) + s.count * sizeof(IWLayerDraw))
        return 0;
    int scale = (int)s.width / 360;
    const rect canvas = {0, 0, (int)s.width, (int)s.height};
    /* Inspect the complete scrolling body for occluders. Only complete
     * label-side quads ending at or before x=278pt count. */
    const rect body = {0, 140 * scale, (int)s.width, 700 * scale};
    rect later[MAX_DRAWS];
    uint32_t n_later = 0, rows = 0;
    /* Explicit LE fixed-size rows, sorted by visible geometry rather than
     * ordering between disjoint quads. No padding, wire IDs or trace serial. */
    struct row {
        rect bounds;
        uint32_t width, height;
        uint8_t digest[32];
    };
    struct witness {
        uint8_t run[16];
        uint32_t width, height;
        struct row rows[MAX_ROWS];
    } witness;
    _Static_assert(sizeof(struct row) == 56 && offsetof(struct witness, rows) == 24, "row hash layout");
    __builtin_memcpy(witness.run, run, 16);
    witness.width = s.width;
    witness.height = s.height;
    for (size_t i = s.count; i-- > 0;) {
        IWLayerDraw d;
        __builtin_memcpy(&d, (const uint8_t *)op20 + sizeof(s) + i * sizeof(d), sizeof(d));
        rect dst, clip;
        if (d.kind < 1 || d.kind > 6 || ((d.kind == 2 || d.kind == 5) != (d.texture != 0)) ||
            !box(d.dst, &dst) || !box(d.clip, &clip) || !(d.opacity >= 0 && d.opacity <= 1) ||
            !(d.corner >= 0 && d.corner <= 16777216.f) || !(d.sigma >= 0 && d.sigma <= 128))
            return 0;
        if (d.kind == 5) {
            /* IW_SCENE_VIBRANT_MASK: rgba = [matrix_handle, aware, 0, 0].
             * Validated as a conservative body occluder only; never a row or hashed handle. */
            if (!(d.rgba[0] >= 1.f && d.rgba[0] <= 16777216.f) ||
                (float)(uint32_t)d.rgba[0] != d.rgba[0] ||
                d.rgba[1] != 1.f || d.rgba[2] != 0.f || d.rgba[3] != 0.f || d.sigma != 0.f)
                return 0;
        } else if (d.kind == 6) {
            /* IW_SCENE_BACKDROP_MATERIAL: rgba = [material_handle, 0, 0, 0], uv = 0, sigma in [0, 128].
             * Validated as a conservative body occluder only; never a row or hashed handle. */
            if (!(d.rgba[0] >= 1.f && d.rgba[0] <= 16777216.f) ||
                (float)(uint32_t)d.rgba[0] != d.rgba[0] ||
                d.rgba[1] != 0.f || d.rgba[2] != 0.f || d.rgba[3] != 0.f ||
                d.uv[0] != 0.f || d.uv[1] != 0.f || d.uv[2] != 0.f || d.uv[3] != 0.f)
                return 0;
        } else {
            for (int k = 0; k < 4; ++k)
                if (!(d.rgba[k] >= 0 && d.rgba[k] <= (d.kind == 4 && k == 0 ? 4.f : 1.f)))
                    return 0;
        }
        rect paint = intersect(intersect(dst, clip), canvas);
        if (paint.l >= paint.r || paint.t >= paint.b || !d.opacity || (d.kind == 1 && d.rgba[3] == 0))
            continue;
        if (!overlaps(paint, body))
            continue;
        int candidate = d.kind == 2 && d.opacity == 1 && d.corner == 0 && d.uv[0] == 0 && d.uv[1] == 0 &&
                        d.uv[2] == 1 && d.uv[3] == 1 && contains(body, dst) && contains(paint, dst) &&
                        dst.l < 100 * scale && dst.r <= 278 * scale && dst.r - dst.l >= 32 * scale &&
                        dst.b - dst.t >= 8 * scale && dst.b - dst.t <= 100 * scale;
        if (candidate) {
            size_t j = 0;
            while (j < n_later && !overlaps(later[j], dst))
                ++j;
            if (j == n_later) {
                const scroll_image *im = NULL;
                for (size_t k = 0; k < n; ++k)
                    if (bindings[k].id == d.texture) {
                        if (im)
                            return 0;
                        im = &bindings[k].image;
                    }
                /* A missing upload can never be filled from the peer's hash. */
                if (!im)
                    return 0;
                int contrast = im->flags == 3 ||
                               (im->flags == 1 && light_underlay((const uint8_t *)op20 + sizeof(s), i, dst));
                if (contrast && im->width && im->height && dst.r - dst.l >= (int)im->width &&
                    dst.b - dst.t >= (int)im->height) {
                    if (rows == MAX_ROWS)
                        return 0;
                    struct row row = {dst, im->width, im->height, {0}};
                    __builtin_memcpy(row.digest, im->sha, 32);
                    size_t at = rows++;
                    while (at && (witness.rows[at - 1].bounds.t > dst.t ||
                                  (witness.rows[at - 1].bounds.t == dst.t &&
                                   witness.rows[at - 1].bounds.l > dst.l))) {
                        witness.rows[at] = witness.rows[at - 1];
                        --at;
                    }
                    witness.rows[at] = row;
                }
            }
        }
        later[n_later++] = paint;
    }
    if (rows < 2 || witness.rows[rows - 1].bounds.t - witness.rows[0].bounds.t < 24 * scale)
        return 0;
    uint8_t digest[32];
    uint64_t id;
    sha256((const uint8_t *)&witness, 24 + rows * sizeof(struct row), digest);
    __builtin_memcpy(&id, digest, sizeof(id));
    return id;
}
