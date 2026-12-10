#include "pixels.h"

size_t iw_pixel_format_bpp(uint64_t format) {
    switch (format) {
    case 1: case 10: case 11: case 12: case 13: case 14: return 1; /* A8 / R8* */
    case 20: case 22: case 23: case 24: case 25:                   /* R16* */
    case 30: case 31: case 32: case 33: case 34:                   /* RG8* */
    case 40: case 41: case 42: case 43: return 2;                  /* 16-bit packed */
    case 53: case 54: case 55:                                     /* R32* */
    case 60: case 62: case 63: case 64: case 65:                   /* RG16* */
    case 70: case 71: case 72: case 73: case 74:                   /* RGBA8* */
    case 80: case 81:                                              /* BGRA8* */
    case 90: case 91: case 92: case 93: case 94: return 4;         /* 32-bit packed */
    case 103: case 104: case 105:                                  /* RG32* */
    case 110: case 112: case 113: case 114: case 115: return 8;    /* RGBA16* */
    case 123: case 124: case 125: return 16;                       /* RGBA32* */
    default: return 0;
    }
}

/* Bounds check the last addressed byte, including for a one-row image
 * whose trailing row padding is not part of the allocation. */
bool iw_rows_fit_bpp(size_t length, size_t width, size_t height, size_t stride, size_t bpp) {
    if (!width || !height || !bpp || width > SIZE_MAX / bpp) return false;
    size_t bytes = width * bpp;
    return stride >= bytes && length >= bytes && height - 1 <= (length - bytes) / stride;
}

static bool rows_fit(size_t length, size_t width, size_t height, size_t stride) {
    return iw_rows_fit_bpp(length, width, height, stride, 4);
}

bool iw_image_valid(IWImage image) {
    return image.bytes && rows_fit(image.length, image.width, image.height, image.stride);
}
bool iw_replace_region_bpp(IWImage image, size_t bpp, IWRegion r, const void *bytes, size_t row) {
    if (!image.bytes || !iw_rows_fit_bpp(image.length, image.width, image.height, image.stride, bpp) ||
        !bytes || r.origin.z || r.size.depth != 1 ||
        r.origin.x > image.width || r.size.width > image.width - r.origin.x ||
        r.origin.y > image.height || r.size.height > image.height - r.origin.y ||
        !iw_rows_fit_bpp(SIZE_MAX, r.size.width, r.size.height, row, bpp)) return false;
    for (size_t y = 0; y < r.size.height; ++y)
        __builtin_memcpy(image.bytes + (r.origin.y + y) * image.stride + r.origin.x * bpp,
                         (const uint8_t *)bytes + y * row, r.size.width * bpp);
    return true;
}
bool iw_replace_region(IWImage image, IWRegion r, const void *bytes, size_t row) {
    return iw_replace_region_bpp(image, 4, r, bytes, row);
}
bool iw_get_bytes_bpp(IWImage image, size_t bpp, IWRegion r, void *bytes, size_t row) {
    if (!image.bytes || !iw_rows_fit_bpp(image.length, image.width, image.height, image.stride, bpp) ||
        !bytes || r.origin.z || r.size.depth != 1 ||
        r.origin.x > image.width || r.size.width > image.width - r.origin.x ||
        r.origin.y > image.height || r.size.height > image.height - r.origin.y ||
        !iw_rows_fit_bpp(SIZE_MAX, r.size.width, r.size.height, row, bpp)) return false;
    for (size_t y = 0; y < r.size.height; ++y)
        __builtin_memcpy((uint8_t *)bytes + y * row,
                         image.bytes + (r.origin.y + y) * image.stride + r.origin.x * bpp,
                         r.size.width * bpp);
    return true;
}

static uint8_t unorm8(double value) {
    if (!(value > 0)) return 0; /* also gives NaN a defined result */
    if (value >= 1) return 255;
    double scaled = value * 255;
    unsigned low = (unsigned)scaled;
    double remainder = scaled - low;
    return low + (remainder > 0.5 || (remainder == 0.5 && (low & 1)));
}

bool iw_submit_clear(IWImage target, IWColor color) {
    if (!iw_image_valid(target)) return false;
    uint8_t pixel[4] = { unorm8(color.blue), unorm8(color.green),
                         unorm8(color.red), unorm8(color.alpha) };
    for (size_t y = 0; y < target.height; ++y) {
        uint8_t *row = target.bytes + y * target.stride;
        for (size_t x = 0; x < target.width; ++x) __builtin_memcpy(row + x * 4, pixel, 4);
    }
    return true;
}

bool iw_copy_to_buffer(IWImage src, IWOrigin origin, IWSize size, uint8_t *buf,
                       size_t length, size_t offset, size_t row, size_t imageStride) {
    if (!iw_image_valid(src) || !buf || origin.z || size.depth != 1 || offset > length ||
        origin.x > src.width || size.width > src.width - origin.x ||
        origin.y > src.height || size.height > src.height - origin.y ||
        !rows_fit(length - offset, size.width, size.height, row) ||
        (imageStride && !rows_fit(imageStride, size.width, size.height, row))) return false;
    for (size_t y = 0; y < size.height; ++y) {
        const uint8_t *start = src.bytes + (origin.y + y) * src.stride + origin.x * 4;
        __builtin_memcpy(buf + offset + y * row, start, size.width * 4);
    }
    return true;
}

bool iw_transition(enum IWStatus *status, enum IWStatus next) {
    if (*status >= IWCompleted) return false;
    if (next != *status + 1 && !(next == IWError && *status >= IWCommitted)) return false;
    *status = next;
    return true;
}

static uint16_t rd16le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64le(const uint8_t *p) {
    return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

/* Scan the 88-byte MTLB container function directory for NUL-terminated NAME
 * tags. Group spans include their 4-byte size and end at a bare 4-byte ENDT. */
bool iw_metallib_names(const uint8_t *data, size_t size, IWNameVisitor visit, void *context) {
    if (!data || size < 88 || rd32le(data) != 0x424c544du /* "MTLB" */) return false;
    uint64_t file_size = rd64le(data + 16);
    uint64_t list_off = rd64le(data + 24);
    uint64_t list_size = rd64le(data + 32);
    if (file_size < 88 || file_size > size || list_off > file_size ||
        list_size < 4 || list_size > file_size - list_off)
        return false;
    uint32_t count = rd32le(data + list_off);
    uint64_t pos = list_off + 4;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos > file_size - 4) return false;
        uint32_t gsize = rd32le(data + pos);
        if (gsize < 8 || gsize > file_size - pos) return false;
        uint64_t gend = pos + gsize, tpos = pos + 4;
        const char *name = NULL;
        size_t nlen = 0;
        bool saw_endt = false;
        while (tpos < gend) {
            if (tpos > gend - 4) return false;
            uint32_t tag = rd32le(data + tpos);
            if (tag == 0x54444e45u /* "ENDT" */) {
                saw_endt = true;
                break;
            }
            if (tpos > gend - 6) return false;
            uint16_t tsize = rd16le(data + tpos + 4);
            if (tsize > gend - (tpos + 6)) return false;
            const uint8_t *payload = data + tpos + 6;
            if (tag == 0x454d414eu /* "NAME" */) {
                bool nul = false;
                for (uint16_t k = 0; k < tsize; ++k) {
                    if (!payload[k]) {
                        nlen = k;
                        nul = true;
                        break;
                    }
                }
                if (!nul || !nlen) return false;
                name = (const char *)payload;
            }
            tpos += 6 + (uint64_t)tsize;
        }
        if (!saw_endt || !name) return false;
        if (visit && !visit(name, nlen, context)) return false;
        pos += gsize;
    }
    return true;
}

void iw_swap_red_blue(IWImage image) {
    if (!iw_image_valid(image)) return;
    for (size_t y = 0; y < image.height; ++y) {
        uint8_t *p = image.bytes + y * image.stride;
        for (size_t x = 0; x < image.width; ++x, p += 4) {
            uint8_t t = p[0];
            p[0] = p[2];
            p[2] = t;
        }
    }
}
static bool region_in(IWImage im, size_t bpp, IWOrigin o, IWSize s) {
    return im.bytes && iw_rows_fit_bpp(im.length, im.width, im.height, im.stride, bpp) && !o.z && s.depth == 1 &&
           o.x <= im.width && s.width <= im.width - o.x && o.y <= im.height && s.height <= im.height - o.y;
}
bool iw_copy_buffer_to_image(IWImage image, size_t bpp, IWOrigin origin, IWSize size, const uint8_t *buffer,
                             size_t length, size_t offset, size_t row, size_t imageStride) {
    if (!size.width || !size.height) return size.depth <= 1 && region_in(image, bpp, origin, (IWSize){0, 0, 1});
    if (!buffer || !region_in(image, bpp, origin, size) || offset > length ||
        !iw_rows_fit_bpp(length - offset, size.width, size.height, row, bpp) ||
        (imageStride && imageStride < row * size.height))
        return false;
    for (size_t y = 0; y < size.height; ++y)
        __builtin_memmove(image.bytes + (origin.y + y) * image.stride + origin.x * bpp,
                          buffer + offset + y * row, size.width * bpp);
    return true;
}
bool iw_copy_image(IWImage src, IWOrigin so, IWSize size, IWImage dst, IWOrigin dO, size_t bpp) {
    if (!region_in(src, bpp, so, size) || !region_in(dst, bpp, dO, size)) return false;
    if (src.bytes == dst.bytes && so.x < dO.x + size.width && dO.x < so.x + size.width &&
        so.y < dO.y + size.height && dO.y < so.y + size.height && size.width && size.height)
        return false; /* Metal forbids overlapping same-subresource copies. */
    for (size_t y = 0; y < size.height; ++y)
        __builtin_memmove(dst.bytes + (dO.y + y) * dst.stride + dO.x * bpp,
                          src.bytes + (so.y + y) * src.stride + so.x * bpp, size.width * bpp);
    return true;
}
bool iw_fill_range(uint8_t *buffer, size_t length, size_t location, size_t count, uint8_t value) {
    if (location > length || count > length - location) return false;
    if (count && !buffer) return false;
    if (count) __builtin_memset(buffer + location, value, count);
    return true;
}
