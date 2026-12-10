/* SPDX-License-Identifier: MIT
 * Additive IWM2 records for opcodes 0x8700..0x870A.
 * The guest only sends them after HELLO advertises the token "metal-087-v1";
 * legacy IWM1/IWM2 opcodes 1..23 stay byte-for-byte unchanged. All fields are
 * little-endian u32 unless noted and are appended field by field (no padding). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IW087_TOKEN "metal-087-v1"
#define IW_VERTEX_INPUT_TOKEN "vertex-input-v1"
#define IW_MRT_TOKEN "metal-mrt-v1"
enum IW087Opcode {
    IW087_CAPS = 0x8700, IW087_IMAGE, IW087_PIPELINE, IW087_PASS, IW087_WRITE, IW087_COPY,
    IW087_MIPS, IW087_READ, IW087_MSL, IW087_PRESENT, IW087_SAMPLER,
    IW087_COMPUTE_PIPELINE, IW087_DISPATCH,
    IW087_PIPELINE_MRT, IW087_PASS_MRT /* 0x870D/0x870E, only after HELLO "metal-mrt-v1" */
};
enum IW087Binding { IW087_VERTEX_TEXTURE = 6, IW087_VERTEX_SAMPLER = 7, IW087_VERTEX_STREAM = 8 };
enum IW087CapFlags {
    IW087_CAP_RESIDENT = 1,
    IW087_CAP_MSL_OPTS = 2,
    IW087_CAP_FETCH_1X = 4,
    IW087_CAP_FETCH_4X = 8,
    IW087_CAP_LINE_FILL = 16,
    IW087_CAP_PRESENT = 32, IW087_CAP_COMPUTE = 64
};
enum IW087Usage {
    IW087_USAGE_SAMPLED = 1,
    IW087_USAGE_COLOR = 2,
    IW087_USAGE_DS = 4,
    IW087_USAGE_TRANSFER_SRC = 8,
    IW087_USAGE_TRANSFER_DST = 16,
    IW087_USAGE_INPUT = 32,
    IW087_USAGE_LINEAR = 64,
    IW087_USAGE_BLEND = 128,
    IW087_USAGE_MIP_BLIT = 256, IW087_USAGE_STORAGE = 512
};
typedef struct {
    uint32_t format, usage1, usage4;
} IW087FormatCaps;
typedef struct {
    uint32_t flags, formatCount;
    IW087FormatCaps formats[16];
} IW087Caps;
bool iw087_parse_caps(const uint8_t *data, size_t length, IW087Caps *out);
uint32_t iw087_caps_usage(const IW087Caps *caps, uint64_t format, uint32_t samples);
/* Protocol usage mask for IW087_IMAGE (0x8701) intersected with helper CAPS. */
uint32_t iw087_image_usage(const IW087Caps *caps, uint64_t format, uint32_t samples,
                           uint64_t metalUsage, uint32_t storage);

/* Metal pixel formats accepted by the 087 contract (wire value == Metal value). */
enum IW087Format {
    IW_R8Unorm = 10, IW_RG8Unorm = 30, IW_RG16Float = 65, IW_RGBA8Unorm = 70, IW_BGRA8Unorm = 80, IW_RGB10A2Unorm = 90,
    IW_RGBA16Float = 115, IW_Depth32Float = 252, IW_Stencil8 = 253, IW_Depth32Float_Stencil8 = 260,
    /* GPU-only (private/memoryless); the helper stores it as RGBA16Float. */
    IW_RGB10A8_2P_XR10 = 550
};
bool iw087_color_format(uint64_t format);
bool iw087_depth_format(uint64_t format);   /* has a depth aspect */
bool iw087_stencil_format(uint64_t format); /* has a stencil aspect */
/* CPU shadow bytes per texel for any accepted format (DS formats included). */
size_t iw087_texel_bytes(uint64_t format);

typedef struct { uint32_t enabled, compare, stencilFail, depthFail, pass, readMask, writeMask; } IW087Face;
typedef struct {
    uint32_t depthCompare, depthWrite;
    IW087Face front, back;
} IW087DepthStencil;
/* Metal defaults for a nil MTLDepthStencilState: depth always/no write, stencil off. */
IW087DepthStencil iw087_default_depth_stencil(void);

/* Per-draw state that the legacy IWDraw cannot carry. */
typedef struct {
    uint32_t pso, primitive, indexKind, start, count, instances, firstInstance;
    int32_t baseVertex;
    uint32_t scissor[4];
    float viewport[6];
    uint32_t cull, winding, fill, frontRef, backRef;
    IW087DepthStencil ds;
} IW087Draw;

typedef struct { uint32_t image, level, layer; } IW087Ref;
typedef struct {
    uint32_t width, height;
    IW087Ref color, resolve, depth, stencil;
    uint32_t cLoad, cStore, dLoad, dStore, sLoad, sStore;
    float clear[4];
    double clearDepth;
    uint32_t clearStencil, drawCount;
} IW087Pass;

/* One Metal color attachment slot of a 0x870E pass; color.image == 0 marks an unused slot. */
typedef struct {
    IW087Ref color, resolve;
    uint32_t load, store;
    float clear[4];
} IW087ColorSlot;
#define IW087_MAX_COLORS 8

/* Append drawBody without the leading drawBytes word. indexBytes must be
 * count*indexSize bytes for indexed draws; bindings is the already-encoded
 * (kind,slot,n,payload) list. Rejects any record the helper would reject. */
bool iw087_draw_valid(const IW087Draw *draw, size_t indexBytes);
bool iw087_append_draw(uint8_t **buf, size_t *size, size_t *cap, const IW087Draw *draw,
                       const void *indexBytes, size_t indexLength,
                       uint32_t bindingCount, const void *bindings, size_t bindingLength);
bool iw087_append_pass_header(uint8_t **buf, size_t *size, size_t *cap, const IW087Pass *pass);
/* 0x870E header: width, height, count, count slots, then the 0x8703 depth/stencil
 * fields and drawCount from pass (pass->color/resolve/cLoad/cStore/clear are ignored). */
bool iw087_append_mrt_pass_header(uint8_t **buf, size_t *size, size_t *cap, const IW087Pass *pass,
                                  uint32_t count, const IW087ColorSlot *slots);
bool iw087_append_image_req(uint8_t **buf, size_t *size, size_t *cap,
                            uint32_t format, uint32_t width, uint32_t height,
                            uint32_t levels, uint32_t layers, uint32_t samples,
                            uint32_t usage, uint32_t storage);
bool iw087_append_pipeline_req(uint8_t **buf, size_t *size, size_t *cap,
                               uint32_t colorFmt, uint32_t depthFmt, uint32_t stencilFmt, uint32_t samples,
                               const uint32_t blend[8], uint32_t vLib, uint32_t fLib,
                               const char *vName, size_t vLen, const char *fName, size_t fLen);
/* 0x870D: count, depth, stencil, samples, count x (format, blend[8]), then libraries and
 * names as in 0x8702 (an optional vertex-input trailer may follow). Format 0 = unused slot. */
bool iw087_append_mrt_pipeline_req(uint8_t **buf, size_t *size, size_t *cap, uint32_t count,
                                   const uint32_t formats[IW087_MAX_COLORS],
                                   const uint32_t blends[IW087_MAX_COLORS][8], uint32_t depthFmt,
                                   uint32_t stencilFmt, uint32_t samples, uint32_t vLib, uint32_t fLib,
                                   const char *vName, size_t vLen, const char *fName, size_t fLen);
bool iw087_append_write_req(uint8_t **buf, size_t *size, size_t *cap,
                            IW087Ref ref, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                            const void *bytes, size_t byteLen);
bool iw087_append_copy_req(uint8_t **buf, size_t *size, size_t *cap,
                           IW087Ref src, uint32_t sx, uint32_t sy,
                           IW087Ref dst, uint32_t dx, uint32_t dy, uint32_t width, uint32_t height);
bool iw087_append_mips_req(uint8_t **buf, size_t *size, size_t *cap, uint32_t image);
bool iw087_append_read_req(uint8_t **buf, size_t *size, size_t *cap,
                           IW087Ref ref, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
bool iw087_append_present_req(uint8_t **buf, size_t *size, size_t *cap, IW087Ref ref);
bool iw087_append_sampler_req(uint8_t **buf, size_t *size, size_t *cap,
                              uint32_t minFilter, uint32_t magFilter, uint32_t sMode, uint32_t tMode,
                              uint32_t mipFilter, float lodMin, float lodMax);
/* Index type from Metal (0 UInt16, 1 UInt32) to wire indexKind (1/2); 0 on error. */
uint32_t iw087_index_kind(uint64_t metalIndexType);
/* Token search in the HELLO UTF-8 reply (whole token, space/comma/semicolon delimited). */
bool iw087_hello_has_token(const char *hello, size_t length, const char *token);

/* Compute PSO: library, name length, UTF-8 bytes. Dispatch: PSO, mode
 * (0=groups, 1=threads, 2=indirect group counts sampled at commit), xyz
 * extent, xyz local size, binding count. Each binding starts kind,slot,value:
 * 0=buffer length + offset + full bytes; 4=prior buffer slot + offset;
 * 1=image handle; 2=sampler handle; 3=threadgroup byte count. */
bool iw087_append_kernel_req(uint8_t **buf, size_t *size, size_t *cap, uint32_t library,
                             const char *name, size_t length);
