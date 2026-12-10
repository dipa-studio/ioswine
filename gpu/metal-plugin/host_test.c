#include "pixels.h"
#include "wire.h"
#include "wire087.h"
#include <pthread.h>
#include <stdlib.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void clear_and_readback(void) {
    enum { Side = 64, Row = Side * 4, Stride = Row + 16 };
    uint8_t surface[Stride * Side], witness[Row * Side];
    IWImage image = { surface, sizeof(surface), Stride, Side, Side };
    const uint8_t cyan[] = {255, 255, 0, 255};
    memset(surface, 0xa7, sizeof(surface));
    memset(witness, 0xcd, sizeof(witness));
    assert(iw_submit_clear(image, (IWColor){0, 1, 1, 1}));
    assert(iw_copy_to_buffer(image, (IWOrigin){0}, (IWSize){Side,Side,1}, witness, sizeof(witness), 0, Row, 0));
    for (size_t y = 0; y < Side; ++y) {
        for (size_t x = 0; x < Side; ++x) assert(!memcmp(witness + y * Row + x * 4, cyan, 4));
        for (size_t i = Row; i < Stride; ++i) assert(surface[y * Stride + i] == 0xa7);
    }
    puts("clear/store + blit: 4096/4096 BGRA pixels; source row padding preserved");
}

static void conversion(void) {
    uint8_t pixel[4];
    IWImage target = {pixel, 4, 4, 1, 1};
    assert(iw_submit_clear(target, (IWColor){0.25, 0.5, 0.75, -0.01}));
    assert(!memcmp(pixel, (uint8_t[]){191,128,64,0}, 4));
    assert(iw_submit_clear(target, (IWColor){INFINITY, -INFINITY, NAN, 2}));
    assert(!memcmp(pixel, (uint8_t[]){0,0,255,255}, 4));
    assert(iw_submit_clear(target, (IWColor){0.5/255, 1.5/255, 2.5/255, 3.5/255}));
    assert(!memcmp(pixel, (uint8_t[]){2,2,0,4}, 4));
    puts("UNORM8: BGRA order, clamp, fractional rounding and nonfinite inputs OK");
}

static void copy_rect(void) {
    uint8_t src[44], dst[28], expected[28];
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)i;
    IWImage image = {src, sizeof(src), 16, 3, 3}; /* last row has no padding */
    IWOrigin origin = {1, 1, 0};
    IWSize size = {2, 2, 1};
    memset(dst, 0xcc, sizeof(dst));
    memcpy(expected, dst, sizeof(dst));
    memcpy(expected + 3, src + 20, 8);
    memcpy(expected + 16, src + 36, 8);
    assert(iw_copy_to_buffer(image, origin, size, dst, 24, 3, 13, 21));
    assert(!memcmp(dst, expected, sizeof(dst)));
    assert(!iw_copy_to_buffer(image, origin, size, dst, 23, 3, 13, 0));
    assert(!iw_copy_to_buffer(image, origin, size, dst, 24, 3, 13, 20));
    assert(!iw_copy_to_buffer(image, origin, size, dst, 24, SIZE_MAX, 13, 0));
    assert(!iw_copy_to_buffer(image, (IWOrigin){SIZE_MAX,1,0}, size, dst, 24, 3, 13, 0));
    assert(!iw_copy_to_buffer(image, (IWOrigin){1,1,1}, size, dst, 24, 3, 13, 0));
    assert(!iw_copy_to_buffer(image, origin, (IWSize){2,SIZE_MAX,1}, dst, 24, 3, 13, 0));
    assert(!iw_copy_to_buffer(image, origin, (IWSize){2,2,2}, dst, 24, 3, 13, 0));
    assert(!iw_copy_to_buffer(image, origin, size, dst, 24, 3, 7, 0));
    --image.length;
    assert(!iw_submit_clear(image, (IWColor){0}));
    assert(!iw_copy_to_buffer(image, origin, size, dst, 24, 3, 13, 0));
    assert(!iw_image_valid((IWImage){src, SIZE_MAX, SIZE_MAX, SIZE_MAX, 2}));
    assert(!memcmp(dst, expected, sizeof(dst)));
    for (size_t i = 0; i < sizeof(src); ++i) assert(src[i] == i);
    puts("rect blit: origin, independent strides, destination offset, bounds and overflow OK");
}

static void lifecycle(void) {
    for (enum IWStatus from = IWNew; from <= IWError; ++from) {
        for (enum IWStatus to = IWNew; to <= IWError; ++to) {
            enum IWStatus state = from;
            bool valid = (from == IWNew && to == IWEnqueued) || (from == IWEnqueued && to == IWCommitted) ||
                         (from == IWCommitted && (to == IWScheduled || to == IWError)) ||
                         (from == IWScheduled && (to == IWCompleted || to == IWError));
            assert(iw_transition(&state, to) == valid);
            assert(state == (valid ? to : from));
        }
    }
    puts("command status: all 36 transitions checked; completion=4, error=5");
}

static void replace(void) {
    uint8_t storage[40], source[20];
    for (size_t i = 0; i < sizeof(source); ++i) source[i] = (uint8_t)(i+1);
    memset(storage,0xa7,sizeof(storage));
    IWImage im = {storage,sizeof(storage),16,2,3};
    IWRegion r = {{1,1,0},{1,2,1}};
    assert(iw_replace_region(im,r,source,12));
    for (size_t i = 0; i < sizeof(storage); ++i) {
        uint8_t expected = i>=20 && i<24 ? source[i-20] : i>=36 ? source[i-36+12] : 0xa7;
        assert(storage[i] == expected);
    }
    assert(!iw_replace_region(im,r,source,SIZE_MAX));
    assert(!iw_replace_region(im,r,source,3));
    r.origin.y = SIZE_MAX;
    assert(!iw_replace_region(im,r,source,12));
    puts("replaceRegion: pitched subrectangle, row sentinels, overflow and bounds OK");
}

static void multi_bpp(void) {
    assert(iw_pixel_format_bpp(10) == 1);  /* R8Unorm */
    assert(iw_pixel_format_bpp(25) == 2);  /* R16Float */
    assert(iw_pixel_format_bpp(70) == 4);  /* RGBA8Unorm */
    assert(iw_pixel_format_bpp(80) == 4);  /* BGRA8Unorm */
    assert(iw_pixel_format_bpp(115) == 8); /* RGBA16Float */
    assert(iw_pixel_format_bpp(125) == 16);
    assert(iw_pixel_format_bpp(0) == 0);
    assert(iw_pixel_format_bpp(9999) == 0);
    uint8_t storage[20], src[6], dst[8];
    memset(storage, 0xa7, sizeof(storage));
    memset(dst, 0xcc, sizeof(dst));
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)(0x10 + i);
    IWImage im = {storage, sizeof(storage), 8, 4, 3}; /* R8Unorm: stride=8, last row needs 4B (offset 16..19) */
    IWRegion r = {{1, 1, 0}, {2, 2, 1}};
    assert(iw_rows_fit_bpp(sizeof(storage), 4, 3, 8, 1));
    assert(!iw_rows_fit_bpp(19, 4, 3, 8, 1));
    assert(iw_replace_region_bpp(im, 1, r, src, 3));
    assert(storage[9] == 0x10 && storage[10] == 0x11 && storage[17] == 0x13 && storage[18] == 0x14);
    assert(storage[8] == 0xa7 && storage[11] == 0xa7 && storage[16] == 0xa7 && storage[19] == 0xa7);
    assert(iw_get_bytes_bpp(im, 1, r, dst, 4));
    assert(dst[0] == 0x10 && dst[1] == 0x11 && dst[2] == 0xcc && dst[4] == 0x13 && dst[5] == 0x14 && dst[6] == 0xcc);
    assert(!iw_get_bytes_bpp(im, 1, r, dst, 1));
    assert(!iw_get_bytes_bpp(im, 0, r, dst, 4));
    assert(!iw_replace_region_bpp(im, 1, (IWRegion){{3, 1, 0}, {2, 2, 1}}, src, 3));
    puts("multi-bpp: format bpp, pitched replaceRegion and getBytes bounds/overflow OK");
}

struct NameCapture {
    char names[4][32];
    size_t count;
};

static bool record_name(const char *name, size_t len, void *ctx) {
    struct NameCapture *cap = ctx;
    if (cap->count >= 4 || len >= sizeof(cap->names[0])) return false;
    assert(strlen(name) == len);
    memcpy(cap->names[cap->count++], name, len + 1);
    return true;
}

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static size_t append_fn_group(uint8_t *dst, const char *name, uint8_t fn_type) {
    size_t nlen = strlen(name) + 1;
    /* size(4) + TYPE(4+2+1) + NAME(4+2+nlen) + ENDT(4, bare) */
    size_t gsize = 4 + 7 + (6 + nlen) + 4;
    wr32(dst, (uint32_t)gsize);
    size_t at = 4;
    wr32(dst + at, 0x45505954u /* "TYPE" */);
    wr16(dst + at + 4, 1);
    dst[at + 6] = fn_type;
    at += 7;
    wr32(dst + at, 0x454d414eu /* "NAME" */);
    wr16(dst + at + 4, (uint16_t)nlen);
    memcpy(dst + at + 6, name, nlen);
    at += 6 + nlen;
    wr32(dst + at, 0x54444e45u /* "ENDT" */);
    return gsize;
}

static void metallib_names(void) {
    uint8_t blob[256];
    memset(blob, 0, sizeof(blob));
    memcpy(blob, "MTLB", 4);
    size_t pos = 88;
    wr32(blob + pos, 2); /* 2 functions */
    size_t cur = pos + 4;
    cur += append_fn_group(blob + cur, "vs_main", 0);
    cur += append_fn_group(blob + cur, "fs_main", 1);
    wr64(blob + 16, cur);
    wr64(blob + 24, pos);
    /* Real Apple .metallib headers record func_list_size landing on the last ENDT (-4). */
    wr64(blob + 32, (cur - pos) - 4);

    struct NameCapture cap = {0};
    assert(iw_metallib_names(blob, cur, record_name, &cap));
    assert(cap.count == 2);
    assert(!strcmp(cap.names[0], "vs_main") && !strcmp(cap.names[1], "fs_main"));

    /* Zero-function archive is valid and visits 0 names. */
    uint8_t empty[92] = {0};
    memcpy(empty, "MTLB", 4);
    wr64(empty + 16, sizeof(empty));
    wr64(empty + 24, 88);
    wr64(empty + 32, 4);
    cap.count = 0;
    assert(iw_metallib_names(empty, sizeof(empty), record_name, &cap) && cap.count == 0);

    /* Reject truncated buffers, bad magic, unterminated NAME, and missing ENDT. */
    assert(!iw_metallib_names(blob, 87, record_name, &cap));
    assert(!iw_metallib_names(blob, cur - 1, record_name, &cap));
    uint8_t bad[256];
    memcpy(bad, blob, cur);
    bad[0] = 'X';
    assert(!iw_metallib_names(bad, cur, record_name, &cap));
    memcpy(bad, blob, cur);
    /* Overwrite vs_main's NUL byte so NAME has no terminator within tsize. */
    bad[88 + 4 + 4 + 7 + 6 + 7] = 'z';
    assert(!iw_metallib_names(bad, cur, record_name, &cap));
    memcpy(bad, blob, cur);
    /* Corrupt final ENDT tag. */
    wr32(bad + cur - 4, 0xdeadbeefu);
    assert(!iw_metallib_names(bad, cur, record_name, &cap));
    puts("metallib functionNames: multi-entry MTLB, bare ENDT and malformed bounds OK");
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wave13_blits(void) {
    /* Padded buffer -> texture upload never copies row padding; guards survive. */
    uint8_t tex[4 * 4 * 4], src[64];
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)i;
    memset(tex, 0xee, sizeof(tex));
    IWImage im = {tex, sizeof(tex), 16, 4, 4};
    assert(iw_copy_buffer_to_image(im, 4, (IWOrigin){1, 1, 0}, (IWSize){2, 2, 1}, src, sizeof(src), 4, 20, 0));
    assert(!memcmp(tex + 16 + 4, src + 4, 8) && !memcmp(tex + 32 + 4, src + 24, 8));
    assert(tex[0] == 0xee && tex[16 + 12] == 0xee && tex[48] == 0xee);
    assert(!iw_copy_buffer_to_image(im, 4, (IWOrigin){3, 0, 0}, (IWSize){2, 1, 1}, src, sizeof(src), 0, 8, 0));
    assert(!iw_copy_buffer_to_image(im, 4, (IWOrigin){0, 0, 0}, (IWSize){2, 2, 1}, src, sizeof(src), 60, 8, 0));
    assert(!iw_copy_buffer_to_image(im, 4, (IWOrigin){0, 0, 0}, (IWSize){2, 2, 1}, src, sizeof(src), 0, 7, 0));
    assert(iw_copy_buffer_to_image(im, 4, (IWOrigin){0, 0, 0}, (IWSize){0, 0, 1}, NULL, 0, 0, 0, 0));
    /* R8 upload. */
    uint8_t r8[3 * 2];
    memset(r8, 0, sizeof(r8));
    assert(iw_copy_buffer_to_image((IWImage){r8, 6, 3, 3, 2}, 1, (IWOrigin){0}, (IWSize){3, 2, 1}, src, 64, 1, 5, 0));
    assert(r8[0] == 1 && r8[2] == 3 && r8[3] == 6 && r8[5] == 8);
    /* Texture -> texture, overlap rejected, disjoint same-image allowed. */
    uint8_t dst[sizeof(tex)];
    memset(dst, 0, sizeof(dst));
    IWImage dm = {dst, sizeof(dst), 16, 4, 4};
    assert(iw_copy_image(im, (IWOrigin){1, 1, 0}, (IWSize){2, 2, 1}, dm, (IWOrigin){0, 0, 0}, 4));
    assert(!memcmp(dst, src + 4, 8) && !memcmp(dst + 16, src + 24, 8));
    assert(!iw_copy_image(im, (IWOrigin){0, 0, 0}, (IWSize){2, 2, 1}, im, (IWOrigin){1, 1, 0}, 4));
    assert(iw_copy_image(im, (IWOrigin){0, 0, 0}, (IWSize){2, 2, 1}, im, (IWOrigin){2, 2, 0}, 4));
    assert(!iw_copy_image(im, (IWOrigin){0, 0, 0}, (IWSize){5, 1, 1}, dm, (IWOrigin){0, 0, 0}, 4));
    /* fillBuffer: unaligned head/tail, overflow-safe bounds. */
    uint8_t buf[11];
    memset(buf, 0, sizeof(buf));
    assert(iw_fill_range(buf, sizeof(buf), 3, 5, 0xab));
    assert(buf[2] == 0 && buf[3] == 0xab && buf[7] == 0xab && buf[8] == 0);
    assert(iw_fill_range(buf, sizeof(buf), 11, 0, 1) && !iw_fill_range(buf, sizeof(buf), 12, 0, 1));
    assert(!iw_fill_range(buf, sizeof(buf), 1, SIZE_MAX, 1));
    /* RGBA8 <-> BGRA8 swizzle used to render RGBA8 targets through the BGRA8 helper. */
    uint8_t px[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    iw_swap_red_blue((IWImage){px, 8, 8, 2, 1});
    assert(px[0] == 3 && px[2] == 1 && px[4] == 7 && px[6] == 5 && px[3] == 4);
    puts("087 blits: padded upload, R8, texture copy/overlap, fill and RB swizzle OK");
}
static void wave13_wire(void) {
    assert(iw087_hello_has_token("ioswine helper upload-batch-v1 metal-087-v1", 43, IW087_TOKEN));
    assert(!iw087_hello_has_token("ioswine metal-087-v10", 21, IW087_TOKEN));
    assert(!iw087_hello_has_token("xmetal-087-v1", 13, IW087_TOKEN));
    assert(iw087_texel_bytes(10) == 1 && iw087_texel_bytes(30) == 2 && iw087_texel_bytes(65) == 4 && iw087_texel_bytes(115) == 8 &&
           iw087_texel_bytes(252) == 4 && iw087_texel_bytes(253) == 1 && iw087_texel_bytes(260) == 8 &&
           !iw087_texel_bytes(250));
    assert(iw087_depth_format(260) && iw087_stencil_format(260) && !iw087_stencil_format(252) &&
           !iw087_color_format(252) && iw087_color_format(115) && iw087_color_format(65));
    assert(iw087_index_kind(0) == 1 && iw087_index_kind(1) == 2 && iw087_index_kind(2) == 0);
    /* Two draws with different stencil refs, negative baseVertex, 6-byte index payload. */
    IW087Draw d = {.pso = 7, .primitive = 3, .indexKind = 1, .count = 3, .instances = 2, .firstInstance = 5,
                   .baseVertex = -1, .scissor = {0, 0, 8, 8}, .viewport = {0, 0, 8, 8, 0, 1},
                   .cull = 2, .winding = 1, .frontRef = 0x12, .backRef = 0x34,
                   .ds = iw087_default_depth_stencil()};
    uint16_t idx[3] = {0, 1, 2};
    uint8_t binding[16] = {6, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 9, 0, 0, 0};
    uint8_t *buf = NULL;
    size_t size = 0, cap = 0;
    assert(iw087_append_draw(&buf, &size, &cap, &d, idx, sizeof(idx), 1, binding, sizeof(binding)));
    assert(size == 9 * 4 + 6 + 16 + 24 + 7 * 4 + 2 * 7 * 4 + 4 + 16);
    assert(rd32(buf) == 7 && rd32(buf + 8) == 1 && rd32(buf + 20) == 2 && rd32(buf + 24) == 5 &&
           (int32_t)rd32(buf + 28) == -1 && rd32(buf + 32) == 6);
    const uint8_t *raster = buf + 36 + 6 + 16 + 24;
    assert(rd32(raster) == 2 && rd32(raster + 4) == 1 && rd32(raster + 12) == 0x12 && rd32(raster + 16) == 0x34 &&
           rd32(raster + 20) == 7);
    assert(rd32(buf + size - 20) == 1 && rd32(buf + size - 16) == 6);
    size_t first = size;
    d.frontRef = d.backRef = 0x56;
    d.indexKind = 0; d.baseVertex = 0; d.start = 4;
    assert(iw087_append_draw(&buf, &size, &cap, &d, NULL, 0, 0, NULL, 0) && size == first + first - 6 - 16);
    /* Rejects: direct with baseVertex/index bytes, wrong index length, overflow, bad enums, NaN viewport. */
    d.baseVertex = -1;
    assert(!iw087_append_draw(&buf, &size, &cap, &d, NULL, 0, 0, NULL, 0));
    d.baseVertex = 0; d.indexKind = 2; d.start = 0;
    assert(!iw087_append_draw(&buf, &size, &cap, &d, idx, sizeof(idx), 0, NULL, 0));
    d.indexKind = 0; d.count = 1u << 23; d.instances = 4;
    assert(!iw087_draw_valid(&d, 0));
    d.count = 3; d.instances = 1; d.cull = 3;
    assert(!iw087_draw_valid(&d, 0));
    d.cull = 0; d.viewport[2] = NAN;
    assert(!iw087_draw_valid(&d, 0));
    d.viewport[2] = 8; d.ds.front.compare = 8;
    assert(!iw087_draw_valid(&d, 0));
    IW087Pass p = {.width = 8, .height = 8, .color = {1, 0, 0}, .resolve = {2, 0, 0}, .stencil = {3, 0, 0},
                   .cLoad = 2, .cStore = 2, .sLoad = 2, .clearDepth = 1.0, .clearStencil = 0, .drawCount = 2};
    size_t before = size;
    assert(iw087_append_pass_header(&buf, &size, &cap, &p) && size - before == 20 * 4 + 16 + 8 + 8);
    p.clearDepth = INFINITY;
    assert(!iw087_append_pass_header(&buf, &size, &cap, &p));
    p.clearDepth = 1.5; p.depth.image = 4;
    assert(!iw087_append_pass_header(&buf, &size, &cap, &p));
    free(buf);
    puts("087 wire: HELLO token, formats, drawBody packing/refs/baseVertex/6-byte index and rejects OK");
}

static bool read_all(int fd, void *dst, size_t n) {
    uint8_t *p = dst;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}
static bool write_all(int fd, const void *src, size_t n) {
    const uint8_t *p = src;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0) return false;
        p += r; n -= (size_t)r;
    }
    return true;
}
static void *mock_087_peer(void *arg) {
    int fd = *(int *)arg;
    IWHeader h;
    while (read_all(fd, &h, sizeof(h))) {
        uint8_t *body = h.size ? malloc(h.size) : NULL;
        if (h.size) assert(body && read_all(fd, body, h.size));
        if (h.op == IW_HELLO) {
            assert(h.magic == IW_MAGIC && h.version == 1 && h.size == 0);
            const char *id = "MockGPU upload-batch-v1 metal-087-v1";
            IWHeader rep = {IW_MAGIC, 1, IW_HELLO, (uint32_t)strlen(id), 0, 0};
            assert(write_all(fd, &rep, sizeof(rep)) && write_all(fd, id, rep.size));
        } else if (h.op == IW087_CAPS) {
            assert(h.magic == IW_MAGIC2 && h.version == 2 && h.size == 0);
            uint32_t caps[] = {
                IW087_CAP_RESIDENT | IW087_CAP_LINE_FILL | IW087_CAP_PRESENT, 8,
                10, 1|2|8|16|64|128|256, 2,
                30, 1|2|8|16|64|128|256, 2,
                70, 1|2|8|16|64|128|256, 2,
                80, 1|2|8|16|64|128|256, 2,
                115, 1|2|8|16|64|128|256, 2,
                252, 4, 4,
                253, 4, 4,
                260, 4, 4
            };
            IWHeader rep = {IW_MAGIC2, 2, IW087_CAPS, sizeof(caps), 0, 0};
            assert(write_all(fd, &rep, sizeof(rep)) && write_all(fd, caps, sizeof(caps)));
        } else if (h.op == IW087_IMAGE) {
            assert(h.magic == IW_MAGIC2 && h.version == 2 && h.size == 32);
            uint32_t handle = 42;
            IWHeader rep = {IW_MAGIC2, 2, IW087_IMAGE, 4, 0, 0};
            assert(write_all(fd, &rep, sizeof(rep)) && write_all(fd, &handle, 4));
        } else if (h.op == IW087_PIPELINE) {
            assert(h.magic == IW_MAGIC2 && h.version == 2 && h.size == 64 + 4);
            assert(rd32(body) == 115 && rd32(body + 4) == 260 && rd32(body + 8) == 260 && rd32(body + 12) == 4);
            assert(rd32(body + 56) == 2 && rd32(body + 60) == 2 && !memcmp(body + 64, "vsfs", 4));
            uint32_t handle = 77;
            IWHeader rep = {IW_MAGIC2, 2, IW087_PIPELINE, 4, 0, 0};
            assert(write_all(fd, &rep, sizeof(rep)) && write_all(fd, &handle, 4));
        } else if (h.op == IW087_COPY) {
            assert(h.magic == IW_MAGIC2 && h.version == 2 && h.size == 48);
            const char *err = "overlapping texture copy";
            bool overlap = rd32(body) == rd32(body + 20) && rd32(body + 12) == rd32(body + 32);
            IWHeader rep = {IW_MAGIC2, 2, IW087_COPY, overlap ? (uint32_t)strlen(err) : 0, overlap ? 1u : 0u, 0};
            assert(write_all(fd, &rep, sizeof(rep)) && (!rep.size || write_all(fd, err, rep.size)));
        } else if (h.op == IW087_MIPS) {
            assert(h.magic == IW_MAGIC2 && h.version == 2 && h.size == 4 && rd32(body) == 42);
            IWHeader rep = {IW_MAGIC2, 2, IW087_MIPS, 0, 0, 0};
            assert(write_all(fd, &rep, sizeof(rep)));
        } else {
            assert(0 && "unexpected opcode");
        }
        free(body);
    }
    close(fd);
    return NULL;
}

static void wave14_wire087_packets(void) {
    /* Verify byte-exact encoding matching gpu/metal-helper/src/wire087.rs. */
    uint8_t *buf = NULL;
    size_t size = 0, cap = 0;

    /* 0x8701 IMAGE: 8 u32s */
    assert(iw087_append_image_req(&buf, &size, &cap, 115, 64, 32, 3, 2, 1, 25, 2));
    assert(size == 32 && rd32(buf) == 115 && rd32(buf + 4) == 64 && rd32(buf + 8) == 32 &&
           rd32(buf + 12) == 3 && rd32(buf + 16) == 2 && rd32(buf + 20) == 1 &&
           rd32(buf + 24) == 25 && rd32(buf + 28) == 2);
    assert(!iw087_append_image_req(&buf, &size, &cap, 115, 64, 32, 2, 1, 4, 2, 2)); /* 4x with >1 mip */
    assert(!iw087_append_image_req(&buf, &size, &cap, 999, 8, 8, 1, 1, 1, 2, 0));  /* bad format */

    /* 0x8702 PIPELINE: targets[4] + blend[8] + libs[4] + vName + fName */
    size = 0;
    uint32_t blend[8] = {1, 4, 5, 0, 1, 5, 0, 15};
    assert(iw087_append_pipeline_req(&buf, &size, &cap, 115, 260, 260, 4, blend, 3, 4, "vs", 2, "fs", 2));
    assert(size == 68 && rd32(buf) == 115 && rd32(buf + 4) == 260 && rd32(buf + 8) == 260 &&
           rd32(buf + 12) == 4 && rd32(buf + 16) == 1 && rd32(buf + 44) == 15 &&
           rd32(buf + 48) == 3 && rd32(buf + 52) == 4 && rd32(buf + 56) == 2 && rd32(buf + 60) == 2 &&
           !memcmp(buf + 64, "vsfs", 4));
    assert(!iw087_append_pipeline_req(&buf, &size, &cap, 80, 252, 253, 1, blend, 3, 4, "vs", 2, "fs", 2)); /* D32 + S8 */

    /* 0x8704 WRITE: ref[3] + region[4] + len + payload */
    size = 0;
    uint8_t px[4] = {10, 20, 30, 40};
    assert(iw087_append_write_req(&buf, &size, &cap, (IW087Ref){5, 1, 2}, 3, 4, 1, 1, px, 4));
    assert(size == 36 && rd32(buf) == 5 && rd32(buf + 4) == 1 && rd32(buf + 8) == 2 &&
           rd32(buf + 12) == 3 && rd32(buf + 16) == 4 && rd32(buf + 20) == 1 && rd32(buf + 24) == 1 &&
           rd32(buf + 28) == 4 && !memcmp(buf + 32, px, 4));

    /* 0x8705 COPY: src[3]+xy[2]+dst[3]+xy[2]+wh[2] = 48B */
    size = 0;
    assert(iw087_append_copy_req(&buf, &size, &cap, (IW087Ref){1, 0, 0}, 2, 3, (IW087Ref){2, 1, 0}, 4, 5, 6, 7));
    assert(size == 48 && rd32(buf) == 1 && rd32(buf + 12) == 2 && rd32(buf + 16) == 3 &&
           rd32(buf + 20) == 2 && rd32(buf + 24) == 1 && rd32(buf + 32) == 4 && rd32(buf + 44) == 7);

    /* 0x8706 MIPS, 0x8707 READ, 0x8709 PRESENT, 0x870A SAMPLER */
    size = 0;
    assert(iw087_append_mips_req(&buf, &size, &cap, 9) && size == 4 && rd32(buf) == 9);
    size = 0;
    assert(iw087_append_read_req(&buf, &size, &cap, (IW087Ref){9, 2, 1}, 1, 2, 3, 4) &&
           size == 28 && rd32(buf) == 9 && rd32(buf + 4) == 2 && rd32(buf + 8) == 1 && rd32(buf + 24) == 4);
    size = 0;
    assert(iw087_append_present_req(&buf, &size, &cap, (IW087Ref){9, 0, 0}) && size == 12 && rd32(buf) == 9);
    size = 0;
    assert(iw087_append_sampler_req(&buf, &size, &cap, 1, 1, 0, 2, 2, 0.5f, 4.0f) && size == 28 &&
           rd32(buf + 16) == 2);
    float lodMin = 0, lodMax = 0;
    memcpy(&lodMin, buf + 20, 4); memcpy(&lodMax, buf + 24, 4);
    assert(lodMin == 0.5f && lodMax == 4.0f);
    assert(!iw087_append_sampler_req(&buf, &size, &cap, 1, 1, 0, 2, 3, 0.0f, 1.0f));
    assert(!iw087_append_sampler_req(&buf, &size, &cap, 1, 1, 0, 2, 1, 2.0f, 1.0f));

    /* Live socketpair roundtrip: HELLO -> CAPS -> IMAGE -> PIPELINE -> COPY(error survives) -> MIPS */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pthread_t peer;
    assert(pthread_create(&peer, NULL, mock_087_peer, &sv[1]) == 0);
    IWClient cli = {.fd = sv[0]};
    IWBytes rep = {0};
    assert(iw_rpc(&cli, IW_HELLO, NULL, 0, &rep));
    assert(iw087_hello_has_token((const char *)rep.data, rep.size, IW087_TOKEN));
    assert(iw_rpc_op(&cli, IW087_CAPS, NULL, 0, &rep));
    IW087Caps caps = {0};
    assert(iw087_parse_caps(rep.data, rep.size, &caps));
    assert((caps.flags & (IW087_CAP_RESIDENT | IW087_CAP_LINE_FILL | IW087_CAP_PRESENT)) ==
           (IW087_CAP_RESIDENT | IW087_CAP_LINE_FILL | IW087_CAP_PRESENT));
    assert(caps.formatCount == 8);
    assert(iw087_image_usage(&caps, 80, 1, 0, 0) == (1 | 2 | 8 | 16));
    assert(iw087_image_usage(&caps, 80, 1, 4, 0) == (2 | 8 | 16));
    assert(iw087_image_usage(&caps, 80, 4, 4, 3) == 2);
    assert(iw087_image_usage(&caps, 260, 4, 4, 3) == 4);
    assert(iw087_image_usage(&caps, 115, 1, 5, 2) == (1 | 2 | 8 | 16));
    assert(!iw087_parse_caps(rep.data, 4, &caps));

    size = 0;
    assert(iw087_append_image_req(&buf, &size, &cap, 115, 8, 8, 1, 1, 1, 27, 2));
    assert(iw_rpc_op(&cli, IW087_IMAGE, buf, size, &rep) && rep.size == 4 && rd32(rep.data) == 42);

    size = 0;
    assert(iw087_append_pipeline_req(&buf, &size, &cap, 115, 260, 260, 4, blend, 3, 4, "vs", 2, "fs", 2));
    assert(iw_rpc_op(&cli, IW087_PIPELINE, buf, size, &rep) && rep.size == 4 && rd32(rep.data) == 77);

    /* Non-fatal status=1 error must leave the socket usable for the next request. */
    size = 0;
    assert(iw087_append_copy_req(&buf, &size, &cap, (IW087Ref){42, 0, 0}, 1, 1, (IW087Ref){42, 0, 0}, 1, 1, 4, 4));
    assert(!iw_rpc_op(&cli, IW087_COPY, buf, size, &rep) && strstr(cli.error, "overlapping"));
    size = 0;
    assert(iw087_append_mips_req(&buf, &size, &cap, 42));
    assert(iw_rpc_op(&cli, IW087_MIPS, buf, size, &rep) && rep.size == 0);

    iw_free(&rep);
    iw_close(&cli);
    assert(pthread_join(peer, NULL) == 0);
    free(buf);
    puts("087 wire087 packets + IWM2 socketpair roundtrip (CAPS/IMAGE/PIPELINE/WRITE/COPY/MIPS/READ/PRESENT/SAMPLER) OK");
}

#include "heap_ranges.h"
static void heap_suballocation(void) {
    IWHeapRange *head = NULL, buffer, texture, gap;
    assert(iw_heap_reserve(&head, 512, &buffer, 65, 64, false, 0));
    assert(iw_heap_reserve(&head, 512, &texture, 256, 64, false, 0));
    assert(buffer.offset == 0 && texture.offset == 128);
    assert(iw_heap_available(head, 512, 64) == 128);
    assert(!iw_heap_reserve(&head, 512, &gap, 32, 64, true, 64));
    assert(!iw_heap_reserve(&head, 512, &gap, 32, 64, true, SIZE_MAX));
    iw_heap_release(&head, &buffer);
    assert(iw_heap_reserve(&head, 512, &gap, 64, 64, true, 64));
    iw_heap_release(&head, &gap);
    iw_heap_release(&head, &texture);
    assert(iw_heap_available(head, 512, 64) == 512);
}
static void mrt_wire(void) {
    assert(iw087_hello_has_token("x metal-087-v1 vertex-input-v1 metal-mrt-v1", 44, IW_MRT_TOKEN));
    assert(IW087_PIPELINE_MRT == 0x870D && IW087_PASS_MRT == 0x870E);
    assert(iw087_color_format(IW_RGB10A2Unorm) && iw087_texel_bytes(IW_RGB10A2Unorm) == 4);
    assert(iw087_color_format(IW_RGB10A8_2P_XR10) && iw087_texel_bytes(IW_RGB10A8_2P_XR10) == 8);
    IW087Caps caps = {.flags = 1, .formatCount = 1, .formats = {{550, 31, 2}}};
    assert(!iw087_image_usage(&caps, 550, 1, 5, 0));
    assert(iw087_image_usage(&caps, 550, 1, 5, 2) == (IW087_USAGE_SAMPLED | IW087_USAGE_COLOR |
                                                     IW087_USAGE_TRANSFER_SRC | IW087_USAGE_TRANSFER_DST));
    uint8_t *buf = NULL;
    size_t size = 0, cap = 0;
    /* 0x870D: header[4] + 3 x (format + blend[8]) + libs[4] + names */
    uint32_t formats[IW087_MAX_COLORS] = {80, 0, 90};
    uint32_t blends[IW087_MAX_COLORS][8] = {{0, 1, 0, 0, 1, 0, 0, 15}, {0}, {1, 4, 5, 0, 1, 5, 0, 7}};
    assert(iw087_append_mrt_pipeline_req(&buf, &size, &cap, 3, formats, blends, 260, 260, 1, 3, 4, "vs", 2,
                                         "fs", 2));
    assert(size == 16 + 3 * 36 + 16 + 4 && rd32(buf) == 3 && rd32(buf + 4) == 260 && rd32(buf + 12) == 1);
    assert(rd32(buf + 16) == 80 && rd32(buf + 16 + 32) == 15);
    for (int i = 0; i < 9; ++i) assert(rd32(buf + 52 + 4 * i) == 0);
    assert(rd32(buf + 88) == 90 && rd32(buf + 92) == 1 && rd32(buf + 120) == 7);
    assert(rd32(buf + 124) == 3 && rd32(buf + 128) == 4 && !memcmp(buf + size - 4, "vsfs", 4));
    formats[0] = 0;
    assert(!iw087_append_mrt_pipeline_req(&buf, &size, &cap, 3, formats, blends, 0, 0, 1, 3, 4, "vs", 2, "fs", 2));
    formats[0] = 80; formats[1] = 252;
    assert(!iw087_append_mrt_pipeline_req(&buf, &size, &cap, 3, formats, blends, 0, 0, 1, 3, 4, "vs", 2, "fs", 2));
    formats[1] = 0;
    assert(!iw087_append_mrt_pipeline_req(&buf, &size, &cap, 9, formats, blends, 0, 0, 1, 3, 4, "vs", 2, "fs", 2));
    /* 0x870E: w,h,n + n x 12 words + depth/stencil tail (10 words) + clearDepth + stencil + drawCount */
    size = 0;
    IW087Pass p = {.width = 8, .height = 4, .depth = {5, 0, 0}, .stencil = {5, 0, 0}, .dLoad = 2, .sLoad = 2,
                   .clearDepth = 1.0, .clearStencil = 3, .drawCount = 1};
    IW087ColorSlot slots[IW087_MAX_COLORS] = {
        {.color = {1, 0, 0}, .load = 2, .store = 1, .clear = {1, 0, 0, 1}},
        {.load = 0},
        {.color = {2, 1, 0}, .resolve = {0}, .load = 1, .store = 1, .clear = {0, 0, 1, 1}},
    };
    assert(iw087_append_mrt_pass_header(&buf, &size, &cap, &p, 3, slots));
    assert(size == 12 + 3 * 48 + 40 + 16 && rd32(buf) == 8 && rd32(buf + 4) == 4 && rd32(buf + 8) == 3);
    assert(rd32(buf + 12) == 1 && rd32(buf + 36) == 2 && rd32(buf + 40) == 1);
    for (int i = 0; i < 12; ++i) assert(rd32(buf + 60 + 4 * i) == 0);
    assert(rd32(buf + 108) == 2 && rd32(buf + 112) == 1 && rd32(buf + 132) == 1);
    assert(rd32(buf + 156) == 5 && rd32(buf + 168) == 5 && rd32(buf + 180) == 2 && rd32(buf + size - 4) == 1 &&
           rd32(buf + size - 8) == 3);
    slots[1].load = 2; /* actions on an unused slot */
    assert(!iw087_append_mrt_pass_header(&buf, &size, &cap, &p, 3, slots));
    slots[1].load = 0; slots[0].color.image = 0;
    assert(!iw087_append_mrt_pass_header(&buf, &size, &cap, &p, 3, slots));
    slots[0].color.image = 1; slots[2].clear[0] = NAN;
    assert(!iw087_append_mrt_pass_header(&buf, &size, &cap, &p, 3, slots));
    free(buf);
    puts("mrt wire: token, RGB10A2/XR10 formats, 0x870D/0x870E packing and rejects OK");
}
int main(void) {
    heap_suballocation();
    mrt_wire();
    wave13_blits(); wave13_wire(); wave14_wire087_packets();
    conversion(); clear_and_readback(); copy_rect(); replace(); multi_bpp(); lifecycle(); metallib_names();
    return 0;
}
