/* SPDX-License-Identifier: MIT
 * IWM2 op 20: committed UIKit window layers in back-to-front paint order.
 * Same 24-byte envelope/session as wire.h; HELLO first, IW_TEXTURE (10,
 * format 80, tight top-down premultiplied BGRA8) and IW_RELEASE (7).
 * Texture handles are session-local; no guest address crosses the socket.
 * All fields little endian, finite f32. Rectangles are x,y,width,height in
 * top-left physical pixels, except normalized top-left UVs. Clip applies
 * to the output only. With HELLO token scene-half-turn-v1, a 180-degree
 * rotation reverses both UV extents on texture/vibrant/coverage draws;
 * BEGIN_CLIP then uses {1,1,-1,-1}. Destination extents stay positive.
 * A nonzero corner radius rounds mask's four corners.
 * Start transparent black; solid RGBA is straight, textures premultiplied.
 * Composite premultiplied source-over at opacity. BACKDROP samples only
 * the scene painted BEFORE this record, including its convolution halo;
 * its rgba is all zero (tint, if present, is the next SOLID record).
 * GAUSSIAN_SATURATE (4): same backdrop, then saturation amount in rgba[0]
 * (0..4), rgba[1..3]=0. Kind 3 always means unmodified Gaussian output.
 * Supported Gaussian sigma is 0..128 physical pixels; never clamp a larger radius.
 * VIBRANT_MATRIX op 21 registers 20 finite little-endian f32 coefficients
 * m11..m45; reply is a session-unique u32 handle in [1,2^24]. Up to 64
 * distinct matrices per connection; do not release them individually.
 * VIBRANT_MASK (5) uses a real op10 coverage texture in `texture`; dst,
 * clip, mask, uv, opacity, corner have the same meanings as kind 2. rgba
 * is [matrix handle as exact f32, inputBackdropAware (=1), 0, 0], sigma 0.
 * BACKDROP_MATERIAL op 22 registers a 32-byte IWBackdropMaterial describing
 * pre-blur backdrop point filters in canonical order: luminanceCurveMap
 * (bit 0, 4 finite Bezier values in [-4,4], amount in [0,1]) -> colorSaturate
 * (bit 1, amount in [0,4]) -> colorBrightness (bit 2, amount in [-1,1]); reply
 * is a session-unique u32 handle in [1,2^24] (up to 64 per connection, never
 * released via op 7). Unused fields must carry canonical defaults (0 for luma
 * and brightness, 1 for saturation). BACKDROP_MATERIAL (kind 6) has texture 0,
 * uv all zero, sigma in [0,128] physical pixels (0 allowed), and rgba
 * [material handle as exact f32, 0, 0, 0].
 * BEGIN_CLIP (7): save dst intersect clip, paint the following subtree in place,
 * including backdrop inputs outside the clipped output. At END_CLIP (8), mix
 * saved and current premultiplied RGBA by texture alpha times group opacity.
 * BEGIN uses a unit UV coverage texture; mask/rgba/radius/sigma are zero. END
 * is all zero except kind and opacity=1. Groups nest to depth 4.
 * TEXTURE_AFFINE (9), with HELLO token scene-affine-v1: an op10 texture whose
 * uv rect fills the parallelogram mask.xy + s*rgba.xy + t*rgba.zw (s,t in
 * [0,1]; pixel edge vectors, nonzero determinant), e.g. a rotated layer.
 * dst is its pixel bounding box (scissor only); mask.zw, corner and sigma are
 * zero. Edges get 1-px coverage.
 * A readback reply is exactly width*height*4 completed top-down BGRA bytes.
 * Scanout first requires IWM2 op 14 {width,height,80} -> u32 with bit 4 set;
 * release uses IWM2 op 16 (no body). Require successful scanout submit;
 * empty success acknowledges submit only. Unsupported output must error.
 */
#pragma once
#include <stdint.h>

#define IW_LAYER_SCENE 20u
#define IW_VIBRANT_MATRIX 21u
#define IW_BACKDROP_MATERIAL 22u
#define IW_SCENE_MAX_MATRICES 64u
#define IW_SCENE_MAX_MATRIX_HANDLE 16777216u
#define IW_SCENE_MAX_MATERIALS 64u
#define IW_SCENE_MAX_MATERIAL_HANDLE 16777216u
#define IW_SCENE_MAX_DRAWS 2048u
#define IW_SCENE_MAX_DIM 4096u
enum { IW_SCENE_READBACK = 0, IW_SCENE_SCANOUT = 1 };
enum { IW_SCENE_SOLID = 1, IW_SCENE_TEXTURE = 2, IW_SCENE_BACKDROP = 3, IW_SCENE_GAUSSIAN_SATURATE = 4,
       IW_SCENE_VIBRANT_MASK = 5, IW_SCENE_BACKDROP_MATERIAL = 6,
       IW_SCENE_BEGIN_CLIP = 7, IW_SCENE_END_CLIP = 8, IW_SCENE_TEXTURE_AFFINE = 9 };
#define IW_SCENE_MAX_CLIP_DEPTH 4u
enum {
    IW_MAT_LUMA_CURVE = 1u << 0,
    IW_MAT_SATURATE = 1u << 1,
    IW_MAT_BRIGHTNESS = 1u << 2,
};

typedef struct {
    uint32_t flags;
    float luma_values[4];
    float luma_amount;
    float saturation;
    float brightness;
} IWBackdropMaterial;
_Static_assert(sizeof(IWBackdropMaterial) == 32, "IWM2 backdrop material layout");

typedef struct {
    uint32_t width, height, count, output, frame;
} IWLayerScene;

typedef struct {
    uint32_t kind, texture;
    float dst[4], clip[4], mask[4], uv[4], rgba[4];
    float opacity, corner, sigma;
} IWLayerDraw;

_Static_assert(sizeof(IWLayerScene) == 20 && sizeof(IWLayerDraw) == 100,
               "IWM2 layer scene layout");
