/* SPDX-License-Identifier: MIT
 * IWM1, local SOCK_STREAM. Little-endian scalar fields; no pointers, platform
 * structs or implicit padding. All handles belong to one connected session.
 * A reply echoes magic/version/op and has status 0 or a UTF-8 diagnostic.
 * v1 transfers tightly packed BGRA; flags=0. FD transport requires negotiating
 * a new version with an explicit ancillary count and synchronization contract. */
#pragma once
#include "pixels.h"
#define IW_MAGIC 0x314d5749u
#define IW_MAGIC2 0x324d5749u
#define IW_MAX_MESSAGE (64u << 20)
#define IW_SLOTS 31u
enum IWOpcode { IW_HELLO = 1, IW_MSL, IW_AIR, IW_FUNCTION, IW_PIPELINE, IW_PASS, IW_RELEASE, IW_SYNC,
                IW_PIPELINE2, IW_TEXTURE, IW_SAMPLER, IW_PASS2, IW_PRESENT_CAPS,
                IW_SCANOUT_CONFIG, IW_SCANOUT_PASS, IW_SCANOUT_DRAIN, IW_SCANOUT_READ };
enum IWPresentCaps { IW_COPY_BGRA = 1, IW_DMABUF = 2, IW_AHARDWAREBUFFER = 4 };
enum { IW_TEXTURE_SLOTS = 128, IW_SAMPLER_SLOTS = 16 };
enum IWBindingKind { IW_VERTEX_BUFFER = 1, IW_FRAGMENT_BUFFER, IW_FRAGMENT_TEXTURE, IW_FRAGMENT_SAMPLER, IW_BLEND_COLOR };
typedef struct { uint32_t enabled, srcRGB, dstRGB, opRGB, srcAlpha, dstAlpha, opAlpha, writeMask; } IWBlend;
typedef struct { uint32_t min, mag, s, t; } IWSampler;
typedef struct {
    uint32_t magic, version, op, size, status, flags;
} IWHeader;
/* HELLO -> UTF-8 device/driver; MSL/AIR bytes -> u32 library;
 * FUNCTION: u32 library, UTF-8 name -> u32 Metal function type (1/2/3);
 * PIPELINE: u32 format, vertex library, fragment library, vertex name length,
 * then vertex and fragment name bytes -> u32 PSO; RELEASE: u32 handle.
 * PASS: header, packed input pixels iff load==1, then draws until end of body.
 * Reply: packed output pixels iff store==1, after queue completion. */
typedef struct {
    uint32_t width, height, load, store;
    float clear[4];
} IWPass;
typedef struct {
    uint32_t pipeline, primitive, start, count, scissor[4];
    float viewport[6]; /* origin x/y, width/height, near/far */
    uint32_t bindings;
} IWDraw;
/* Immediately followed by 'size' bytes, no alignment padding. */
typedef struct {
    uint32_t stage, slot, size;
} IWBinding;
_Static_assert(sizeof(IWHeader) == 24 && sizeof(IWPass) == 32 && sizeof(IWDraw) == 60 &&
                   sizeof(IWBinding) == 12,
               "IWM1 layout");
typedef struct {
    int fd;
    char error[512];
} IWClient;
typedef struct {
    uint8_t *data;
    size_t size, capacity;
} IWBytes;
bool iw_append(IWBytes *b, const void *p, size_t n);
void iw_free(IWBytes *b);
bool iw_connect(IWClient *c, const char *path);
void iw_close(IWClient *c);
bool iw_rpc(IWClient *c, enum IWOpcode op, const void *p, size_t n, IWBytes *result);
bool iw_rpc_op(IWClient *c, uint32_t op, const void *p, size_t n, IWBytes *result);
bool iw_render(IWClient *c, IWImage image, IWPass pass, const IWBytes *draws);
bool iw_render_pass(IWClient *c, IWImage image, IWPass pass, const IWBytes *draws, bool extended);
bool iw_texture_packet(IWBytes *request, IWImage image, uint32_t format);
bool iw_scanout_pass(IWClient *client, IWPass pass, const IWBytes *draws, const IWImage *readback, uint32_t *deferred);
enum IWStatus iw_wait_queue(IWClient *c);
