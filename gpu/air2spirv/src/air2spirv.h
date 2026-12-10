/* air2spirv.h - translator: parsed AIR function description to SPIR-V.
 *
 * First path only: a trivial vertex+fragment pair. The translator takes
 * a parsed AIR function (entry point name, stage, interface) and emits
 * a valid SPIR-V module into a caller-provided word buffer. A future
 * stage fills the description struct from real AIR bitcode (function
 * name from the VALUE_SYMTAB, stage from the air.vertex / air.fragment
 * metadata, arguments from the function signature); the emitter itself
 * never sees bitcode and has no LLVM dependency.
 *
 * Vertex (passthrough): one vec4 input at the given location is loaded
 * and stored to gl_Position (BuiltIn Position). Fragment (solid
 * color): a constant vec4 color is stored to the vec4 output at
 * location 0. Both modules use OpCapability Shader, Logical addressing
 * with the GLSL450 memory model, and validate with spirv-val.
 *
 * No libc. Freestanding: -Wall -Wextra -Werror clean with the NDK
 * aarch64 clang -ffreestanding.
 */
#ifndef IOSWINE_AIR2SPIRV_H
#define IOSWINE_AIR2SPIRV_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A2S_OK 0
#define A2S_ERR_BAD_ARG -1
#define A2S_ERR_OVERFLOW -2
#define A2S_ERR_BAD_STAGE -3

/* SPIR-V magic and version emitted in the module header. */
#define A2S_SPIRV_MAGIC 0x07230203u
#define A2S_SPIRV_VERSION 0x00010000u /* SPIR-V 1.0 */

typedef enum {
    A2S_STAGE_VERTEX = 0,
    A2S_STAGE_FRAGMENT = 1,
    A2S_STAGE_KERNEL = 2
} a2s_stage_t;

typedef struct {
    const char *entry_name; /* e.g. "main"; NUL-terminated */
    a2s_stage_t stage;
    uint32_t in_location;   /* vertex: location of the vec4 position input */
    float color[4];         /* fragment: solid output color, RGBA */
    uint32_t local_size[3]; /* kernel: LocalSize (0 defaults to 1) */
} a2s_function_t;

/* Emit one SPIR-V module for fn into words[0..capacity). On success
 * *out_count holds the word count (the module is out_count * 4 bytes).
 * The buffer must stay alive while the module is used. Supports
 * A2S_STAGE_VERTEX, A2S_STAGE_FRAGMENT, and A2S_STAGE_KERNEL. Fails
 * with A2S_ERR_BAD_ARG (null pointers, empty entry name),
 * A2S_ERR_OVERFLOW (buffer too small), or A2S_ERR_BAD_STAGE. */
int a2s_emit(const a2s_function_t *fn, uint32_t *words, uint32_t capacity,
             uint32_t *out_count);

/* fragment float4 main(constant float4 &tint [[buffer(0)]])
 * { return tint * scale; }  'scale' is the shader literal, whereas
 * tint is a Vulkan push constant populated at command encoding time. */
int a2s_emit_tinted_fragment(float scale, uint32_t *words, uint32_t capacity,
                             uint32_t *out_count);

/* Textured vertex passthrough: vec4 position @ location 0 -> gl_Position,
 * vec2 uv @ location 1 -> out_uv @ location 0. */
int a2s_emit_textured_vertex(const char *entry_name, uint32_t *words,
                             uint32_t capacity, uint32_t *out_count);

/* Textured 2D fragment shader: vec2 uv @ location 0 + combined image
 * sampler (2D float) @ DescriptorSet 0, Binding 0 -> vec4 out_color @
 * location 0 via OpImageSampleImplicitLod. */
int a2s_emit_textured_fragment(const char *entry_name, uint32_t *words,
                               uint32_t capacity, uint32_t *out_count);

/* Compute kernel: GLCompute with LocalSize(lx, ly, lz) (0 defaults to 1)
 * and GlobalInvocationId input builtin. */
int a2s_emit_compute_kernel(const char *entry_name,
                            uint32_t lx, uint32_t ly, uint32_t lz,
                            uint32_t *words, uint32_t capacity,
                            uint32_t *out_count);

/* Ordered framebuffer fetch building block (087): a fragment shader
 * whose color(0) input is a Vulkan input attachment that aliases the
 * color attachment: InputAttachment capability, image Dim=SubpassData,
 * Sampled=2, format Unknown, InputAttachmentIndex 0 at (set, binding),
 * OpImageRead at ivec2(0,0) -> out_color @ location 0, scaled by the
 * vec4 input at location 0 (the AIR-side source color). */
int a2s_emit_subpass_fetch_fragment(const char *entry_name, uint32_t set,
                                    uint32_t binding, uint32_t *words,
                                    uint32_t capacity, uint32_t *out_count);

/* One-line description of an a2s_* error code. */
const char *a2s_error_string(int err);

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_AIR2SPIRV_H */
