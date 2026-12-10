#include "wire087.h"

extern void *realloc(void *, size_t);

bool iw087_color_format(uint64_t f) {
    return f == IW_R8Unorm || f == IW_RG8Unorm || f == IW_RG16Float || f == IW_RGBA8Unorm || f == IW_BGRA8Unorm || f == IW_RGBA16Float ||
           f == IW_RGB10A2Unorm || f == IW_RGB10A8_2P_XR10;
}
bool iw087_depth_format(uint64_t f) { return f == IW_Depth32Float || f == IW_Depth32Float_Stencil8; }
bool iw087_stencil_format(uint64_t f) { return f == IW_Stencil8 || f == IW_Depth32Float_Stencil8; }
size_t iw087_texel_bytes(uint64_t f) {
    switch (f) {
    case IW_R8Unorm: case IW_Stencil8: return 1;
    case IW_RG8Unorm: return 2;
    case IW_RG16Float: case IW_RGBA8Unorm: case IW_BGRA8Unorm: case IW_RGB10A2Unorm: case IW_Depth32Float: return 4;
    case IW_RGBA16Float: case IW_RGB10A8_2P_XR10: case IW_Depth32Float_Stencil8: return 8;
    default: return 0;
    }
}
IW087DepthStencil iw087_default_depth_stencil(void) {
    IW087Face off = {0, 7, 0, 0, 0, 0xff, 0xff};
    return (IW087DepthStencil){7, 0, off, off};
}
uint32_t iw087_index_kind(uint64_t t) { return t == 0 ? 1 : t == 1 ? 2 : 0; }

static uint32_t rd32(const uint8_t *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}
bool iw087_parse_caps(const uint8_t *data, size_t length, IW087Caps *out) {
    if (!data || !out || length < 8) return false;
    uint32_t flags = rd32(data), count = rd32(data + 4);
    if (count > 16 || length != 8u + (size_t)count * 12u) return false;
    __builtin_memset(out, 0, sizeof(*out));
    out->flags = flags;
    out->formatCount = count;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *e = data + 8u + (size_t)i * 12u;
        out->formats[i].format = rd32(e);
        out->formats[i].usage1 = rd32(e + 4);
        out->formats[i].usage4 = rd32(e + 8);
    }
    return true;
}
uint32_t iw087_caps_usage(const IW087Caps *caps, uint64_t format, uint32_t samples) {
    if (!caps || (samples != 1 && samples != 4)) return 0;
    for (uint32_t i = 0; i < caps->formatCount && i < 16; ++i) {
        if (caps->formats[i].format == format)
            return samples == 4 ? caps->formats[i].usage4 : caps->formats[i].usage1;
    }
    return 0;
}
uint32_t iw087_image_usage(const IW087Caps *caps, uint64_t format, uint32_t samples,
                           uint64_t metalUsage, uint32_t storage) {
    uint32_t supported = iw087_caps_usage(caps, format, samples) & (31u | IW087_USAGE_STORAGE);
    if (!supported) return 0;
    uint32_t want = 0;
    if (format == IW_RGB10A8_2P_XR10 && storage != 2 && storage != 3) return 0;
    if (iw087_color_format(format)) {
        if (storage == 3 || samples == 4) {
            want = IW087_USAGE_COLOR;
        } else {
            want = IW087_USAGE_TRANSFER_SRC | IW087_USAGE_TRANSFER_DST;
            if (!metalUsage || (metalUsage & 1u)) want |= IW087_USAGE_SAMPLED;
            if (!metalUsage || (metalUsage & 4u)) want |= IW087_USAGE_COLOR;
            if (!metalUsage || (metalUsage & 2u)) want |= IW087_USAGE_STORAGE;
        }
    } else if (iw087_depth_format(format) || iw087_stencil_format(format)) {
        want = IW087_USAGE_DS;
    } else {
        return 0;
    }
    return want & supported;
}

static bool put(uint8_t **buf, size_t *size, size_t *cap, const void *p, size_t n) {
    if (n > SIZE_MAX - *size) return false;
    if (*size + n > *cap) {
        size_t next = *cap ? *cap : 256;
        while (next < *size + n) {
            if (next > SIZE_MAX / 2) return false;
            next *= 2;
        }
        uint8_t *grown = realloc(*buf, next);
        if (!grown) return false;
        *buf = grown;
        *cap = next;
    }
    if (n) __builtin_memcpy(*buf + *size, p, n);
    *size += n;
    return true;
}
static bool face_valid(const IW087Face *f) {
    return f->enabled <= 1 && f->compare <= 7 && f->stencilFail <= 7 && f->depthFail <= 7 && f->pass <= 7;
}
bool iw087_append_kernel_req(uint8_t **buf, size_t *size, size_t *cap, uint32_t library,
                             const char *name, size_t length) {
    if (!library || !name || !length || length > 4096) return false;
    for (size_t i = 0; i < length; ++i) if (!name[i]) return false;
    uint32_t header[] = {library, (uint32_t)length};
    return put(buf,size,cap,header,sizeof(header)) && put(buf,size,cap,name,length);
}
bool iw087_draw_valid(const IW087Draw *d, size_t indexBytes) {
    enum { MaxWork = 16u << 20 };
    if (!d || !d->pso || d->primitive > 4 || d->indexKind > 2 || d->cull > 2 || d->winding > 1 || d->fill > 1 ||
        d->ds.depthCompare > 7 || d->ds.depthWrite > 1 || !face_valid(&d->ds.front) || !face_valid(&d->ds.back) ||
        d->count > MaxWork || d->instances > MaxWork ||
        (d->instances && ((uint64_t)d->count * d->instances > MaxWork ||
                          d->firstInstance > UINT32_MAX - (d->instances - 1u))))
        return false;
    for (int i = 0; i < 6; ++i)
        if (!__builtin_isfinite(d->viewport[i])) return false;
    if (d->viewport[2] <= 0.0f || d->viewport[3] <= 0.0f ||
        d->viewport[4] < 0.0f || d->viewport[4] > 1.0f ||
        d->viewport[5] < 0.0f || d->viewport[5] > 1.0f)
        return false;
    if (!d->indexKind) return !d->baseVertex && !indexBytes && d->start <= UINT32_MAX - d->count;
    return !d->start && indexBytes == (size_t)d->count * (d->indexKind == 1 ? 2u : 4u);
}
bool iw087_append_draw(uint8_t **buf, size_t *size, size_t *cap, const IW087Draw *d, const void *index,
                       size_t indexLength, uint32_t bindingCount, const void *bindings, size_t bindingLength) {
    if (!iw087_draw_valid(d, indexLength) || (indexLength && !index) || (bindingLength && !bindings) ||
        indexLength > UINT32_MAX || bindingCount > 351u)
        return false;
    uint32_t head[] = {d->pso, d->primitive, d->indexKind, d->start, d->count, d->instances, d->firstInstance,
                       (uint32_t)d->baseVertex, (uint32_t)indexLength};
    uint32_t raster[] = {d->cull, d->winding, d->fill, d->frontRef, d->backRef, d->ds.depthCompare, d->ds.depthWrite};
    return put(buf, size, cap, head, sizeof(head)) && put(buf, size, cap, index, indexLength) &&
           put(buf, size, cap, d->scissor, sizeof(d->scissor)) && put(buf, size, cap, d->viewport, sizeof(d->viewport)) &&
           put(buf, size, cap, raster, sizeof(raster)) && put(buf, size, cap, &d->ds.front, sizeof(d->ds.front)) &&
           put(buf, size, cap, &d->ds.back, sizeof(d->ds.back)) && put(buf, size, cap, &bindingCount, 4) &&
           put(buf, size, cap, bindings, bindingLength);
}
bool iw087_append_pass_header(uint8_t **buf, size_t *size, size_t *cap, const IW087Pass *p) {
    if (!p || !p->width || !p->height || p->width > 16384 || p->height > 16384 || p->drawCount > 1024) return false;
    for (int i = 0; i < 4; ++i)
        if (!__builtin_isfinite(p->clear[i])) return false;
    if (!__builtin_isfinite(p->clearDepth)) return false;
    if (p->depth.image && (p->clearDepth < 0.0 || p->clearDepth > 1.0)) return false;
    uint32_t words[] = {p->width, p->height,
                        p->color.image, p->color.level, p->color.layer,
                        p->resolve.image, p->resolve.level, p->resolve.layer,
                        p->depth.image, p->depth.level, p->depth.layer,
                        p->stencil.image, p->stencil.level, p->stencil.layer,
                        p->cLoad, p->cStore, p->dLoad, p->dStore, p->sLoad, p->sStore};
    return put(buf, size, cap, words, sizeof(words)) && put(buf, size, cap, p->clear, sizeof(p->clear)) &&
           put(buf, size, cap, &p->clearDepth, 8) && put(buf, size, cap, &p->clearStencil, 4) &&
           put(buf, size, cap, &p->drawCount, 4);
}
bool iw087_append_mrt_pass_header(uint8_t **buf, size_t *size, size_t *cap, const IW087Pass *p,
                                  uint32_t count, const IW087ColorSlot *slots) {
    if (!p || !slots || !count || count > IW087_MAX_COLORS || !slots[0].color.image || !p->width ||
        !p->height || p->width > 16384 || p->height > 16384 || p->drawCount > 1024 ||
        !__builtin_isfinite(p->clearDepth) || (p->depth.image && (p->clearDepth < 0.0 || p->clearDepth > 1.0)))
        return false;
    uint32_t head[] = {p->width, p->height, count};
    if (!put(buf, size, cap, head, sizeof(head))) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const IW087ColorSlot *s = &slots[i];
        for (int k = 0; k < 4; ++k)
            if (!__builtin_isfinite(s->clear[k])) return false;
        if (!s->color.image && (s->resolve.image || s->load || s->store)) return false;
        IW087ColorSlot z = {0};
        const IW087ColorSlot *w = s->color.image ? s : &z;
        uint32_t words[] = {w->color.image, w->color.level, w->color.layer, w->resolve.image, w->resolve.level,
                            w->resolve.layer, w->load, w->store};
        if (!put(buf, size, cap, words, sizeof(words)) || !put(buf, size, cap, w->clear, sizeof(w->clear)))
            return false;
    }
    uint32_t tail[] = {p->depth.image, p->depth.level, p->depth.layer,
                       p->stencil.image, p->stencil.level, p->stencil.layer,
                       p->dLoad, p->dStore, p->sLoad, p->sStore};
    return put(buf, size, cap, tail, sizeof(tail)) && put(buf, size, cap, &p->clearDepth, 8) &&
           put(buf, size, cap, &p->clearStencil, 4) && put(buf, size, cap, &p->drawCount, 4);
}
bool iw087_append_image_req(uint8_t **buf, size_t *size, size_t *cap,
                            uint32_t format, uint32_t width, uint32_t height,
                            uint32_t levels, uint32_t layers, uint32_t samples,
                            uint32_t usage, uint32_t storage) {
    if (!iw087_texel_bytes(format) || !width || !height || width > 16384 || height > 16384 ||
        !levels || !layers || (samples != 1 && samples != 4) ||
        (samples == 4 && (levels != 1 || layers != 1)) ||
        (storage != 0 && storage != 2 && storage != 3) || !usage || (usage & ~(31u | IW087_USAGE_STORAGE)))
        return false;
    uint32_t words[] = {format, width, height, levels, layers, samples, usage, storage};
    return put(buf, size, cap, words, sizeof(words));
}
bool iw087_append_pipeline_req(uint8_t **buf, size_t *size, size_t *cap,
                               uint32_t colorFmt, uint32_t depthFmt, uint32_t stencilFmt, uint32_t samples,
                               const uint32_t blend[8], uint32_t vLib, uint32_t fLib,
                               const char *vName, size_t vLen, const char *fName, size_t fLen) {
    if (!iw087_color_format(colorFmt) || (samples != 1 && samples != 4) ||
        (depthFmt && !iw087_depth_format(depthFmt)) || (stencilFmt && !iw087_stencil_format(stencilFmt)) ||
        (depthFmt && stencilFmt && depthFmt != stencilFmt) ||
        !blend || blend[0] > 1 || !vLib || !fLib || !vName || !fName || !vLen || !fLen ||
        vLen > UINT32_MAX || fLen > UINT32_MAX)
        return false;
    uint32_t targets[] = {colorFmt, depthFmt, stencilFmt, samples};
    uint32_t libs[] = {vLib, fLib, (uint32_t)vLen, (uint32_t)fLen};
    return put(buf, size, cap, targets, sizeof(targets)) && put(buf, size, cap, blend, 32) &&
           put(buf, size, cap, libs, sizeof(libs)) && put(buf, size, cap, vName, vLen) &&
           put(buf, size, cap, fName, fLen);
}
bool iw087_append_mrt_pipeline_req(uint8_t **buf, size_t *size, size_t *cap, uint32_t count,
                                   const uint32_t formats[IW087_MAX_COLORS],
                                   const uint32_t blends[IW087_MAX_COLORS][8], uint32_t depthFmt,
                                   uint32_t stencilFmt, uint32_t samples, uint32_t vLib, uint32_t fLib,
                                   const char *vName, size_t vLen, const char *fName, size_t fLen) {
    if (!formats || !blends || !count || count > IW087_MAX_COLORS || !iw087_color_format(formats[0]) ||
        (samples != 1 && samples != 4) || (depthFmt && !iw087_depth_format(depthFmt)) ||
        (stencilFmt && !iw087_stencil_format(stencilFmt)) || (depthFmt && stencilFmt && depthFmt != stencilFmt) ||
        !vLib || !fLib || !vName || !fName || !vLen || !fLen || vLen > UINT32_MAX || fLen > UINT32_MAX)
        return false;
    uint32_t head[] = {count, depthFmt, stencilFmt, samples};
    if (!put(buf, size, cap, head, sizeof(head))) return false;
    static const uint32_t none[9];
    for (uint32_t i = 0; i < count; ++i) {
        if (!formats[i]) {
            if (!put(buf, size, cap, none, sizeof(none))) return false;
            continue;
        }
        if (!iw087_color_format(formats[i]) || blends[i][0] > 1 || !put(buf, size, cap, &formats[i], 4) ||
            !put(buf, size, cap, blends[i], 32))
            return false;
    }
    uint32_t libs[] = {vLib, fLib, (uint32_t)vLen, (uint32_t)fLen};
    return put(buf, size, cap, libs, sizeof(libs)) && put(buf, size, cap, vName, vLen) &&
           put(buf, size, cap, fName, fLen);
}
bool iw087_append_write_req(uint8_t **buf, size_t *size, size_t *cap,
                            IW087Ref ref, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                            const void *bytes, size_t byteLen) {
    if (!ref.image || (byteLen && !bytes) || byteLen > UINT32_MAX) return false;
    uint32_t words[] = {ref.image, ref.level, ref.layer, x, y, width, height, (uint32_t)byteLen};
    return put(buf, size, cap, words, sizeof(words)) && put(buf, size, cap, bytes, byteLen);
}
bool iw087_append_copy_req(uint8_t **buf, size_t *size, size_t *cap,
                           IW087Ref src, uint32_t sx, uint32_t sy,
                           IW087Ref dst, uint32_t dx, uint32_t dy, uint32_t width, uint32_t height) {
    if (!src.image || !dst.image) return false;
    uint32_t words[] = {src.image, src.level, src.layer, sx, sy,
                        dst.image, dst.level, dst.layer, dx, dy, width, height};
    return put(buf, size, cap, words, sizeof(words));
}
bool iw087_append_mips_req(uint8_t **buf, size_t *size, size_t *cap, uint32_t image) {
    if (!image) return false;
    return put(buf, size, cap, &image, sizeof(image));
}
bool iw087_append_read_req(uint8_t **buf, size_t *size, size_t *cap,
                           IW087Ref ref, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    if (!ref.image) return false;
    uint32_t words[] = {ref.image, ref.level, ref.layer, x, y, width, height};
    return put(buf, size, cap, words, sizeof(words));
}
bool iw087_append_present_req(uint8_t **buf, size_t *size, size_t *cap, IW087Ref ref) {
    if (!ref.image) return false;
    uint32_t words[] = {ref.image, ref.level, ref.layer};
    return put(buf, size, cap, words, sizeof(words));
}
bool iw087_append_sampler_req(uint8_t **buf, size_t *size, size_t *cap,
                              uint32_t minFilter, uint32_t magFilter, uint32_t sMode, uint32_t tMode,
                              uint32_t mipFilter, float lodMin, float lodMax) {
    if (mipFilter > 2 || !__builtin_isfinite(lodMin) || !__builtin_isfinite(lodMax) ||
        lodMin < 0.0f || lodMin > lodMax)
        return false;
    uint32_t words[] = {minFilter, magFilter, sMode, tMode, mipFilter};
    float lod[] = {lodMin, lodMax};
    return put(buf, size, cap, words, sizeof(words)) && put(buf, size, cap, lod, sizeof(lod));
}
static bool delim(char c) { return c == ' ' || c == ',' || c == ';' || c == '\n' || c == '\t' || c == 0; }
bool iw087_hello_has_token(const char *s, size_t n, const char *token) {
    size_t t = 0;
    while (token[t]) ++t;
    if (!s || !t) return false;
    for (size_t i = 0; i + t <= n; ++i) {
        size_t k = 0;
        while (k < t && s[i + k] == token[k]) ++k;
        if (k == t && (i == 0 || delim(s[i - 1])) && (i + t == n || delim(s[i + t]))) return true;
    }
    return false;
}
