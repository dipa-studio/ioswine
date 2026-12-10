/* SPDX-License-Identifier: MIT
 * IWG1 — ioswine OpenGL ES 2.0 wire protocol over local AF_UNIX SOCK_STREAM.
 *
 * Little-endian scalar fields only; no pointers, platform structs, or implicit
 * padding. All object handles are per-connection/per-context guest IDs that
 * never alias raw host GL driver names.
 *
 * Framing:
 *   Request:  IwgHeader (24 bytes, status=0) + payload (hdr.size bytes)
 *   Reply:    IwgHeader (24 bytes, echoing magic/version/op) + payload
 *             When reply.status == IWG_OK (0), payload is opcode-specific.
 *             When reply.status != 0, payload is a UTF-8 diagnostic string
 *             (length = reply.size, no trailing NUL required).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IWG_MAGIC                0x31475749u /* "IWG1" little-endian */
#define IWG_VERSION              1u
#define IWG_MAX_MESSAGE          (64u << 20) /* 64 MiB hard cap per frame */
#define IWG_MAX_SURFACE_DIM      8192u
#define IWG_MAX_TEX_DIM          8192u
#define IWG_MAX_BUFFER_SIZE      (32u << 20) /* 32 MiB max single VBO/EBO */
#define IWG_MAX_SHADER_SOURCE    (1u << 20)  /* 1 MiB max shader source */
#define IWG_MAX_INFO_LOG         (256u << 10)
#define IWG_MAX_NAME_LEN         4096u
#define IWG_MAX_GEN_COUNT        256u
#define IWG_MAX_UNIFORM_COUNT    1024u
#define IWG_MAX_BATCH_CMDS       4096u
#define IWG_MAX_CONTEXTS         32u
#define IWG_MAX_VERTEX_ATTRIBS   32u
#define IWG_MAX_TEX_UNITS        32u

#define IWG_FBO_CURRENT          0xFFFFFFFFu

/* HELLO capability bits */
enum IwgCaps {
    IWG_CAP_BGRA_READBACK = 1u << 0,
    IWG_CAP_BATCH         = 1u << 1,
    IWG_CAP_TEX_BGRA      = 1u << 2,
    IWG_CAP_TEX_RG        = 1u << 3,
    IWG_CAP_DEPTH_STENCIL = 1u << 4,
    IWG_CAP_SURFACELESS   = 1u << 5,
    IWG_CAP_DEPTH24       = 1u << 6,
    IWG_CAP_RBO_READBACK  = 1u << 7,
    IWG_CAP_GLES3         = 1u << 8,
    IWG_CAP_VAO           = 1u << 9,
    IWG_CAP_SRGB          = 1u << 10,
    IWG_CAP_MULTISAMPLE   = 1u << 11
};

/* CREATE_CONTEXT flags */
enum IwgCtxFlags {
    IWG_CTX_FLAG_ES3      = 1u << 0
};

/* SET_SURFACE flags */
enum IwgSurfaceFlags {
    IWG_SURF_DEPTH         = 1u << 0,
    IWG_SURF_STENCIL       = 1u << 1,
    IWG_SURF_KEEP_VIEWPORT = 1u << 2,
    IWG_SURF_BGRA_COLOR    = 1u << 3
};

/* READBACK_BGRA flags */
enum IwgReadbackFlags {
    IWG_READBACK_TOP_DOWN  = 0u,       /* default: top-down BGRA8 for IOSurface */
    IWG_READBACK_BOTTOM_UP = 1u << 0,  /* raw GL bottom-up row order */
    IWG_READBACK_RGBA      = 1u << 1,  /* keep RGBA byte order instead of BGRA */
    IWG_READBACK_RBO       = 1u << 2   /* fbo_id names a color RBO; requires IWG_CAP_RBO_READBACK */
};

/* BATCH request flags */
enum IwgBatchFlags {
    IWG_BATCH_STOP_ON_ERROR     = 0u,
    IWG_BATCH_CONTINUE_ON_ERROR = 1u << 0
};

/* Wire status codes */
typedef enum IwgStatus {
    IWG_OK                 = 0,
    IWG_ERR_PROTOCOL       = 1, /* malformed framing or payload size mismatch */
    IWG_ERR_INVALID_OP     = 2, /* unknown opcode or nested BATCH */
    IWG_ERR_NO_CONTEXT     = 3, /* command requires a current context */
    IWG_ERR_INVALID_HANDLE = 4, /* unknown, deleted, or wrong-kind guest handle */
    IWG_ERR_INVALID_ENUM   = 5, /* unsupported or invalid GL enum */
    IWG_ERR_INVALID_VALUE  = 6, /* out-of-range dimension, offset, count, or index */
    IWG_ERR_INVALID_OP_GL  = 7, /* invalid GL state operation */
    IWG_ERR_LIMIT          = 8, /* resource or message limit exceeded */
    IWG_ERR_EGL            = 9, /* EGL / GLES backend error */
    IWG_ERR_OOM            = 10
} IwgStatus;

/* Wire opcodes */
typedef enum IwgOpcode {
    /* Context & offscreen surface lifecycle */
    IWG_OP_HELLO                        = 1,
    IWG_OP_CREATE_CONTEXT               = 2,
    IWG_OP_DESTROY_CONTEXT              = 3,
    IWG_OP_MAKE_CURRENT                 = 4,
    IWG_OP_SET_SURFACE                  = 5,
    IWG_OP_READBACK_BGRA                = 6,
    IWG_OP_READ_PIXELS                  = 7,

    /* State & query */
    IWG_OP_GET_STRING                   = 10,
    IWG_OP_GET_INTEGERV                 = 11,
    IWG_OP_GET_ERROR                    = 12,
    IWG_OP_VIEWPORT                     = 13,
    IWG_OP_SCISSOR                      = 14,
    IWG_OP_ENABLE                       = 15,
    IWG_OP_DISABLE                      = 16,
    IWG_OP_BLEND_FUNC_SEPARATE          = 17,
    IWG_OP_BLEND_EQUATION_SEPARATE      = 18,
    IWG_OP_BLEND_COLOR                  = 19,
    IWG_OP_COLOR_MASK                   = 20,
    IWG_OP_CLEAR_COLOR                  = 21,
    IWG_OP_CLEAR                        = 22,
    IWG_OP_PIXEL_STOREI                 = 23,
    IWG_OP_ACTIVE_TEXTURE               = 24,
    IWG_OP_DEPTH_FUNC                   = 25,
    IWG_OP_DEPTH_MASK                   = 26,
    IWG_OP_CLEAR_DEPTHF                 = 27,
    IWG_OP_CLEAR_STENCIL                = 28,
    IWG_OP_CULL_FACE                    = 29,
    IWG_OP_FRONT_FACE                   = 30,

    /* Shaders & programs */
    IWG_OP_CREATE_SHADER                = 40,
    IWG_OP_SHADER_SOURCE                = 41,
    IWG_OP_COMPILE_SHADER               = 42,
    IWG_OP_GET_SHADERIV                 = 43,
    IWG_OP_GET_SHADER_INFO_LOG          = 44,
    IWG_OP_DELETE_SHADER                = 45,
    IWG_OP_CREATE_PROGRAM               = 46,
    IWG_OP_ATTACH_SHADER                = 47,
    IWG_OP_DETACH_SHADER                = 48,
    IWG_OP_BIND_ATTRIB_LOCATION         = 49,
    IWG_OP_LINK_PROGRAM                 = 50,
    IWG_OP_GET_PROGRAMIV                = 51,
    IWG_OP_GET_PROGRAM_INFO_LOG         = 52,
    IWG_OP_USE_PROGRAM                  = 53,
    IWG_OP_DELETE_PROGRAM               = 54,
    IWG_OP_GET_UNIFORM_LOCATION         = 55,
    IWG_OP_GET_ATTRIB_LOCATION          = 56,
    IWG_OP_UNIFORM_IV                   = 57, /* comps in 1..4 */
    IWG_OP_UNIFORM_FV                   = 58, /* comps in 1..4 */
    IWG_OP_UNIFORM_MATRIX_FV            = 59, /* dim in 2..4 */

    /* Buffers & vertex attributes */
    IWG_OP_GEN_BUFFERS                  = 60,
    IWG_OP_DELETE_BUFFERS               = 61,
    IWG_OP_BIND_BUFFER                  = 62,
    IWG_OP_BUFFER_DATA                  = 63,
    IWG_OP_BUFFER_SUB_DATA              = 64,
    IWG_OP_ENABLE_VERTEX_ATTRIB_ARRAY   = 65,
    IWG_OP_DISABLE_VERTEX_ATTRIB_ARRAY  = 66,
    IWG_OP_VERTEX_ATTRIB_POINTER        = 67,

    /* Textures, framebuffers, renderbuffers, draw & sync */
    IWG_OP_GEN_TEXTURES                 = 70,
    IWG_OP_DELETE_TEXTURES              = 71,
    IWG_OP_BIND_TEXTURE                 = 72,
    IWG_OP_TEX_PARAMETERI               = 73,
    IWG_OP_TEX_PARAMETERF               = 74,
    IWG_OP_TEX_IMAGE_2D                 = 75,
    IWG_OP_TEX_SUB_IMAGE_2D             = 76,
    IWG_OP_GEN_FRAMEBUFFERS             = 77,
    IWG_OP_DELETE_FRAMEBUFFERS          = 78,
    IWG_OP_BIND_FRAMEBUFFER             = 79,
    IWG_OP_FRAMEBUFFER_TEXTURE_2D       = 80,
    IWG_OP_CHECK_FRAMEBUFFER_STATUS     = 81,
    IWG_OP_GEN_RENDERBUFFERS            = 82,
    IWG_OP_DELETE_RENDERBUFFERS         = 83,
    IWG_OP_BIND_RENDERBUFFER            = 84,
    IWG_OP_RENDERBUFFER_STORAGE         = 85,
    IWG_OP_FRAMEBUFFER_RENDERBUFFER     = 86,
    IWG_OP_GET_RENDERBUFFER_PARAMETERIV = 87,
    IWG_OP_DRAW_ARRAYS                  = 88,
    IWG_OP_DRAW_ELEMENTS                = 89,
    IWG_OP_FLUSH                        = 90,
    IWG_OP_FINISH                       = 91,

    /* Batched command stream */
    IWG_OP_BATCH                        = 100,

    /* GLES 3.0 & high-impact extensions (086) */
    IWG_OP_GEN_VERTEX_ARRAYS            = 110,
    IWG_OP_DELETE_VERTEX_ARRAYS         = 111,
    IWG_OP_BIND_VERTEX_ARRAY            = 112,
    IWG_OP_TEX_STORAGE_2D               = 113,
    IWG_OP_GENERATE_MIPMAP              = 114,
    IWG_OP_BLIT_FRAMEBUFFER             = 115,
    IWG_OP_RENDERBUFFER_STORAGE_MS      = 116,
    IWG_OP_INVALIDATE_FRAMEBUFFER       = 117,
    IWG_OP_GET_BUFFER_SUB_DATA          = 118,
    IWG_OP_DRAW_BUFFERS                 = 119,
    IWG_OP_READ_BUFFER                  = 120,
    IWG_OP_COPY_BUFFER_SUB_DATA         = 121,
    IWG_OP_CLEAR_BUFFER_FV              = 122,
    IWG_OP_CLEAR_BUFFER_IV              = 123,
    IWG_OP_CLEAR_BUFFER_UIV             = 124,
    IWG_OP_CLEAR_BUFFER_FI              = 125,
    IWG_OP_VERTEX_ATTRIB_DIVISOR        = 126,
    IWG_OP_DRAW_ARRAYS_INSTANCED        = 127,
    IWG_OP_DRAW_ELEMENTS_INSTANCED      = 128
} IwgOpcode;

/* Fixed-size wire packet headers (little-endian, zero implicit padding) */

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t op;
    uint32_t size;
    uint32_t status;
    uint32_t flags;
} IwgHeader;

typedef struct {
    uint32_t version;
    uint32_t caps;
    uint32_t max_tex_size;
    uint32_t max_surface_dim;
    uint32_t info_len; /* followed by info_len UTF-8 bytes */
} IwgHelloReply;

typedef struct {
    uint32_t share_ctx_id;
    uint32_t flags;
} IwgCreateContextReq;

typedef struct { uint32_t value; } IwgU32Req;
typedef struct { uint32_t value; } IwgU32Reply;
typedef struct { int32_t  value; } IwgI32Req;
typedef struct { int32_t  value; } IwgI32Reply;
typedef struct { float    value; } IwgF32Req;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t flags;
} IwgSetSurfaceReq;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t color_format;
    uint32_t flags;
} IwgSetSurfaceReply;

typedef struct {
    uint32_t fbo_id; /* 0 = surface FBO, IWG_FBO_CURRENT = currently bound */
    int32_t  x;
    int32_t  y;
    uint32_t width;  /* 0,0 with x=0,y=0 & surface FBO -> full surface */
    uint32_t height;
    uint32_t flags;  /* IwgReadbackFlags */
} IwgReadbackReq;

typedef struct {
    int32_t  x;
    int32_t  y;
    int32_t  width;
    int32_t  height;
    uint32_t format;
    uint32_t type;
} IwgReadPixelsReq;

typedef struct {
    uint32_t count; /* followed by count int32_t values */
} IwgIntvReply;

typedef struct {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
} IwgRectReq;

typedef struct {
    uint32_t src_rgb;
    uint32_t dst_rgb;
    uint32_t src_alpha;
    uint32_t dst_alpha;
} IwgBlendFuncReq;

typedef struct {
    uint32_t mode_rgb;
    uint32_t mode_alpha;
} IwgBlendEqReq;

typedef struct {
    float r;
    float g;
    float b;
    float a;
} IwgColor4fReq;

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} IwgColorMaskReq;

typedef struct {
    uint32_t pname;
    int32_t  param;
} IwgPixelStoreReq;

typedef struct {
    uint32_t shader;
    uint32_t length; /* followed by length UTF-8 bytes */
} IwgShaderSourceReq;

typedef struct {
    uint32_t object;
    uint32_t pname;
} IwgObjParamReq;

typedef struct {
    uint32_t program;
    uint32_t shader;
} IwgProgramShaderReq;

typedef struct {
    uint32_t program;
    uint32_t index;
    uint32_t name_len; /* followed by name_len UTF-8 bytes */
} IwgBindAttribReq;

typedef struct {
    uint32_t program;
    uint32_t name_len; /* followed by name_len UTF-8 bytes */
} IwgNamedObjReq;

typedef struct {
    int32_t  location;
    uint32_t dim;       /* comps 1..4 for IV/FV; matrix dim 2..4 for MATRIX_FV */
    uint32_t count;     /* number of vectors or matrices */
    uint32_t transpose; /* 0 for IV/FV and GLES 2.0 matrices */
} IwgUniformReq;

typedef struct {
    uint32_t target;
    uint32_t id;
} IwgBindTargetReq;

typedef struct {
    uint32_t target;
    uint32_t size;
    uint32_t usage;
    uint32_t has_data; /* if non-zero, followed by size bytes */
} IwgBufferDataReq;

typedef struct {
    uint32_t target;
    uint32_t offset;
    uint32_t size; /* followed by size bytes */
} IwgBufferSubDataReq;

typedef struct {
    uint32_t index;
    int32_t  size;       /* 1..4 */
    uint32_t type;       /* GL_FLOAT, GL_UNSIGNED_BYTE, etc. */
    uint32_t normalized; /* 0 or 1 */
    int32_t  stride;
    uint32_t reserved;
    uint64_t offset;     /* byte offset into bound GL_ARRAY_BUFFER */
} IwgVertexAttribPtrReq;

typedef struct {
    uint32_t target;
    uint32_t pname;
    int32_t  param;
} IwgTexParamIReq;

typedef struct {
    uint32_t target;
    uint32_t pname;
    float    param;
} IwgTexParamFReq;

typedef struct {
    uint32_t target;
    int32_t  level;
    int32_t  internalformat;
    int32_t  width;
    int32_t  height;
    int32_t  border;
    uint32_t format;
    uint32_t type;
    uint32_t has_data; /* if non-zero, followed by pixel bytes */
} IwgTexImage2DReq;

typedef struct {
    uint32_t target;
    int32_t  level;
    int32_t  xoffset;
    int32_t  yoffset;
    int32_t  width;
    int32_t  height;
    uint32_t format;
    uint32_t type; /* followed by pixel bytes */
} IwgTexSubImage2DReq;

typedef struct {
    uint32_t target;
    uint32_t attachment;
    uint32_t textarget;
    uint32_t texture;
    int32_t  level;
} IwgFboTex2DReq;

typedef struct {
    uint32_t target;
    uint32_t internalformat;
    int32_t  width;
    int32_t  height;
} IwgRboStorageReq;

typedef struct {
    uint32_t target;
    uint32_t attachment;
    uint32_t renderbuffertarget;
    uint32_t renderbuffer;
} IwgFboRboReq;

typedef struct {
    uint32_t mode;
    int32_t  first;
    int32_t  count;
} IwgDrawArraysReq;

typedef struct {
    uint32_t mode;
    int32_t  count;
    uint32_t type;
    uint32_t reserved;
    uint64_t indices_offset; /* byte offset into bound GL_ELEMENT_ARRAY_BUFFER */
} IwgDrawElementsReq;

typedef struct {
    uint32_t count; /* number of IwgBatchCmd records following */
    uint32_t flags; /* IwgBatchFlags */
} IwgBatchReq;

typedef struct {
    uint32_t op;
    uint32_t size; /* followed by size bytes of sub-command payload */
} IwgBatchCmd;

typedef struct {
    uint32_t executed; /* number of IwgBatchSubReply records following */
    uint32_t flags;
} IwgBatchReply;

typedef struct {
    uint32_t op;
    uint32_t status; /* IwgStatus */
    uint32_t size;   /* followed by size bytes of sub-reply payload */
} IwgBatchSubReply;

/* GLES 3.0 & extension wire structs */
typedef struct {
    uint32_t target;
    int32_t  levels;
    uint32_t internalformat;
    int32_t  width;
    int32_t  height;
} IwgTexStorage2DReq;

typedef struct {
    int32_t  sx0;
    int32_t  sy0;
    int32_t  sx1;
    int32_t  sy1;
    int32_t  dx0;
    int32_t  dy0;
    int32_t  dx1;
    int32_t  dy1;
    uint32_t mask;
    uint32_t filter;
} IwgBlitFboReq;

typedef struct {
    uint32_t target;
    int32_t  samples;
    uint32_t internalformat;
    int32_t  width;
    int32_t  height;
} IwgRboStorageMsReq;

typedef struct {
    uint32_t target;
    uint32_t count; /* followed by count uint32_t attachment enums */
} IwgInvalidateFboReq;

typedef struct {
    uint32_t target;
    uint32_t offset;
    uint32_t size;
} IwgGetBufSubDataReq;

typedef struct {
    uint32_t read_target;
    uint32_t write_target;
    uint32_t read_offset;
    uint32_t write_offset;
    uint32_t size;
} IwgCopyBufSubDataReq;

typedef struct {
    uint32_t buffer;
    int32_t  drawbuffer;
    uint32_t v[4];
} IwgClearBufReq;

typedef struct {
    uint32_t index;
    uint32_t divisor;
} IwgVertexAttribDivisorReq;

typedef struct {
    uint32_t mode;
    int32_t  first;
    int32_t  count;
    int32_t  instance_count;
} IwgDrawArraysInstancedReq;

typedef struct {
    uint32_t mode;
    int32_t  count;
    uint32_t type;
    int32_t  instance_count;
    uint64_t indices_offset;
} IwgDrawElementsInstancedReq;

_Static_assert(sizeof(IwgHeader)             == 24, "IwgHeader size");
_Static_assert(sizeof(IwgHelloReply)         == 20, "IwgHelloReply size");
_Static_assert(sizeof(IwgCreateContextReq)   == 8,  "IwgCreateContextReq size");
_Static_assert(sizeof(IwgU32Req)             == 4,  "IwgU32Req size");
_Static_assert(sizeof(IwgSetSurfaceReq)      == 12, "IwgSetSurfaceReq size");
_Static_assert(sizeof(IwgSetSurfaceReply)    == 16, "IwgSetSurfaceReply size");
_Static_assert(sizeof(IwgReadbackReq)        == 24, "IwgReadbackReq size");
_Static_assert(sizeof(IwgReadPixelsReq)      == 24, "IwgReadPixelsReq size");
_Static_assert(sizeof(IwgRectReq)            == 16, "IwgRectReq size");
_Static_assert(sizeof(IwgBlendFuncReq)       == 16, "IwgBlendFuncReq size");
_Static_assert(sizeof(IwgBlendEqReq)         == 8,  "IwgBlendEqReq size");
_Static_assert(sizeof(IwgColor4fReq)         == 16, "IwgColor4fReq size");
_Static_assert(sizeof(IwgColorMaskReq)       == 4,  "IwgColorMaskReq size");
_Static_assert(sizeof(IwgPixelStoreReq)      == 8,  "IwgPixelStoreReq size");
_Static_assert(sizeof(IwgShaderSourceReq)    == 8,  "IwgShaderSourceReq size");
_Static_assert(sizeof(IwgObjParamReq)        == 8,  "IwgObjParamReq size");
_Static_assert(sizeof(IwgProgramShaderReq)   == 8,  "IwgProgramShaderReq size");
_Static_assert(sizeof(IwgBindAttribReq)      == 12, "IwgBindAttribReq size");
_Static_assert(sizeof(IwgNamedObjReq)        == 8,  "IwgNamedObjReq size");
_Static_assert(sizeof(IwgUniformReq)         == 16, "IwgUniformReq size");
_Static_assert(sizeof(IwgBindTargetReq)      == 8,  "IwgBindTargetReq size");
_Static_assert(sizeof(IwgBufferDataReq)      == 16, "IwgBufferDataReq size");
_Static_assert(sizeof(IwgBufferSubDataReq)   == 12, "IwgBufferSubDataReq size");
_Static_assert(sizeof(IwgVertexAttribPtrReq) == 32, "IwgVertexAttribPtrReq size");
_Static_assert(sizeof(IwgTexParamIReq)       == 12, "IwgTexParamIReq size");
_Static_assert(sizeof(IwgTexParamFReq)       == 12, "IwgTexParamFReq size");
_Static_assert(sizeof(IwgTexImage2DReq)      == 36, "IwgTexImage2DReq size");
_Static_assert(sizeof(IwgTexSubImage2DReq)   == 32, "IwgTexSubImage2DReq size");
_Static_assert(sizeof(IwgFboTex2DReq)        == 20, "IwgFboTex2DReq size");
_Static_assert(sizeof(IwgRboStorageReq)      == 16, "IwgRboStorageReq size");
_Static_assert(sizeof(IwgFboRboReq)          == 16, "IwgFboRboReq size");
_Static_assert(sizeof(IwgDrawArraysReq)      == 12, "IwgDrawArraysReq size");
_Static_assert(sizeof(IwgDrawElementsReq)    == 24, "IwgDrawElementsReq size");
_Static_assert(sizeof(IwgBatchReq)           == 8,  "IwgBatchReq size");
_Static_assert(sizeof(IwgBatchCmd)           == 8,  "IwgBatchCmd size");
_Static_assert(sizeof(IwgBatchReply)         == 8,  "IwgBatchReply size");
_Static_assert(sizeof(IwgBatchSubReply)      == 12, "IwgBatchSubReply size");
_Static_assert(sizeof(IwgTexStorage2DReq)    == 20, "IwgTexStorage2DReq size");
_Static_assert(sizeof(IwgBlitFboReq)         == 40, "IwgBlitFboReq size");
_Static_assert(sizeof(IwgRboStorageMsReq)    == 20, "IwgRboStorageMsReq size");
_Static_assert(sizeof(IwgInvalidateFboReq)   == 8,  "IwgInvalidateFboReq size");
_Static_assert(sizeof(IwgGetBufSubDataReq)   == 12, "IwgGetBufSubDataReq size");
_Static_assert(sizeof(IwgCopyBufSubDataReq)  == 20, "IwgCopyBufSubDataReq size");
_Static_assert(sizeof(IwgClearBufReq)        == 24, "IwgClearBufReq size");
_Static_assert(sizeof(IwgVertexAttribDivisorReq)   == 8,  "IwgVertexAttribDivisorReq size");
_Static_assert(sizeof(IwgDrawArraysInstancedReq)   == 16, "IwgDrawArraysInstancedReq size");
_Static_assert(sizeof(IwgDrawElementsInstancedReq) == 24, "IwgDrawElementsInstancedReq size");

/* Guarded standard Khronos GLES 2.0 constants for header-free builds */
#ifndef GL_NO_ERROR
#define GL_NO_ERROR                       0x0000u
#define GL_INVALID_ENUM                   0x0500u
#define GL_INVALID_VALUE                  0x0501u
#define GL_INVALID_OPERATION              0x0502u
#define GL_OUT_OF_MEMORY                  0x0505u
#define GL_INVALID_FRAMEBUFFER_OPERATION  0x0506u
#endif

#ifndef GL_COLOR_BUFFER_BIT
#define GL_DEPTH_BUFFER_BIT               0x00000100u
#define GL_STENCIL_BUFFER_BIT             0x00000400u
#define GL_COLOR_BUFFER_BIT               0x00004000u
#endif

#ifndef GL_TRIANGLES
#define GL_POINTS                         0x0000u
#define GL_LINES                          0x0001u
#define GL_LINE_LOOP                      0x0002u
#define GL_LINE_STRIP                     0x0003u
#define GL_TRIANGLES                      0x0004u
#define GL_TRIANGLE_STRIP                 0x0005u
#define GL_TRIANGLE_FAN                   0x0006u
#endif

#ifndef GL_ZERO
#define GL_ZERO                           0x0000u
#define GL_ONE                            0x0001u
#define GL_SRC_COLOR                      0x0300u
#define GL_ONE_MINUS_SRC_COLOR            0x0301u
#define GL_SRC_ALPHA                      0x0302u
#define GL_ONE_MINUS_SRC_ALPHA            0x0303u
#define GL_DST_ALPHA                      0x0304u
#define GL_ONE_MINUS_DST_ALPHA            0x0305u
#define GL_DST_COLOR                      0x0306u
#define GL_ONE_MINUS_DST_COLOR            0x0307u
#define GL_SRC_ALPHA_SATURATE             0x0308u
#define GL_CONSTANT_COLOR                 0x8001u
#define GL_ONE_MINUS_CONSTANT_COLOR       0x8002u
#define GL_CONSTANT_ALPHA                 0x8003u
#define GL_ONE_MINUS_CONSTANT_ALPHA       0x8004u
#define GL_FUNC_ADD                       0x8006u
#define GL_FUNC_SUBTRACT                  0x800Au
#define GL_FUNC_REVERSE_SUBTRACT          0x800Bu
#endif

#ifndef GL_BLEND
#define GL_CULL_FACE                      0x0B44u
#define GL_DEPTH_TEST                     0x0B71u
#define GL_STENCIL_TEST                   0x0B90u
#define GL_DITHER                         0x0BD0u
#define GL_BLEND                          0x0BE2u
#define GL_SCISSOR_TEST                   0x0C11u
#define GL_POLYGON_OFFSET_FILL            0x8037u
#define GL_SAMPLE_ALPHA_TO_COVERAGE       0x809Eu
#define GL_SAMPLE_COVERAGE                0x80A0u
#endif

#ifndef GL_NEVER
#define GL_NEVER                          0x0200u
#define GL_LESS                           0x0201u
#define GL_EQUAL                          0x0202u
#define GL_LEQUAL                         0x0203u
#define GL_GREATER                        0x0204u
#define GL_NOTEQUAL                       0x0205u
#define GL_GEQUAL                         0x0206u
#define GL_ALWAYS                         0x0207u
#define GL_FRONT                          0x0404u
#define GL_BACK                           0x0405u
#define GL_FRONT_AND_BACK                 0x0408u
#define GL_CW                             0x0900u
#define GL_CCW                            0x0901u
#endif

#ifndef GL_BYTE
#define GL_BYTE                           0x1400u
#define GL_UNSIGNED_BYTE                  0x1401u
#define GL_SHORT                          0x1402u
#define GL_UNSIGNED_SHORT                 0x1403u
#define GL_INT                            0x1404u
#define GL_UNSIGNED_INT                   0x1405u
#define GL_FLOAT                          0x1406u
#endif

#ifndef GL_RGBA
#define GL_ALPHA                          0x1906u
#define GL_RGB                            0x1907u
#define GL_RGBA                           0x1908u
#define GL_LUMINANCE                      0x1909u
#define GL_LUMINANCE_ALPHA                0x190Au
#define GL_UNSIGNED_SHORT_4_4_4_4         0x8033u
#define GL_UNSIGNED_SHORT_5_5_5_1         0x8034u
#define GL_UNSIGNED_SHORT_5_6_5           0x8363u
#endif

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT                       0x80E1u
#endif
#ifndef GL_BGRA8_EXT
#define GL_BGRA8_EXT                      0x93A1u
#endif
#ifndef GL_RED_EXT
#define GL_RED_EXT                        0x1903u
#endif
#ifndef GL_RG_EXT
#define GL_RG_EXT                         0x8227u
#endif
#ifndef GL_R8_EXT
#define GL_R8_EXT                         0x8229u
#endif
#ifndef GL_RG8_EXT
#define GL_RG8_EXT                        0x822Bu
#endif
#ifndef GL_RGBA8_OES
#define GL_RGBA8_OES                      0x8058u
#endif
#ifndef GL_RGB8_OES
#define GL_RGB8_OES                       0x8051u
#endif
#ifndef GL_HALF_FLOAT_OES
#define GL_HALF_FLOAT_OES                 0x8D61u
#endif
#ifndef GL_HALF_FLOAT
#define GL_HALF_FLOAT                     0x140Bu
#endif
#ifndef GL_DEPTH24_STENCIL8_OES
#define GL_DEPTH24_STENCIL8_OES           0x88F0u
#endif
#ifndef GL_DEPTH_COMPONENT24_OES
#define GL_DEPTH_COMPONENT24_OES          0x81A6u
#endif

#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER                0x8B30u
#define GL_VERTEX_SHADER                  0x8B31u
#define GL_SHADER_TYPE                    0x8B4Fu
#define GL_DELETE_STATUS                  0x8B80u
#define GL_COMPILE_STATUS                 0x8B81u
#define GL_LINK_STATUS                    0x8B82u
#define GL_VALIDATE_STATUS                0x8B83u
#define GL_INFO_LOG_LENGTH                0x8B84u
#define GL_ATTACHED_SHADERS               0x8B85u
#define GL_ACTIVE_UNIFORMS                0x8B86u
#define GL_ACTIVE_UNIFORM_MAX_LENGTH      0x8B87u
#define GL_SHADER_SOURCE_LENGTH           0x8B88u
#define GL_ACTIVE_ATTRIBUTES              0x8B89u
#define GL_ACTIVE_ATTRIBUTE_MAX_LENGTH    0x8B8Au
#define GL_SHADING_LANGUAGE_VERSION       0x8B8Cu
#define GL_CURRENT_PROGRAM                0x8B8Du
#endif

#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER                   0x8892u
#define GL_ELEMENT_ARRAY_BUFFER           0x8893u
#define GL_ARRAY_BUFFER_BINDING           0x8894u
#define GL_ELEMENT_ARRAY_BUFFER_BINDING   0x8895u
#define GL_STREAM_DRAW                    0x88E0u
#define GL_STATIC_DRAW                    0x88E4u
#define GL_DYNAMIC_DRAW                   0x88E8u
#endif

#ifndef GL_TEXTURE_2D
#define GL_TEXTURE_2D                     0x0DE1u
#define GL_TEXTURE_BINDING_2D             0x8069u
#define GL_TEXTURE_CUBE_MAP               0x8513u
#define GL_TEXTURE_BINDING_CUBE_MAP       0x8514u
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X    0x8515u
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Z    0x851Au
#define GL_MAX_CUBE_MAP_TEXTURE_SIZE      0x851Cu
#define GL_TEXTURE0                       0x84C0u
#define GL_ACTIVE_TEXTURE                 0x84E0u
#define GL_NEAREST                        0x2600u
#define GL_LINEAR                         0x2601u
#define GL_NEAREST_MIPMAP_NEAREST         0x2700u
#define GL_LINEAR_MIPMAP_NEAREST          0x2701u
#define GL_NEAREST_MIPMAP_LINEAR          0x2702u
#define GL_LINEAR_MIPMAP_LINEAR           0x2703u
#define GL_TEXTURE_MAG_FILTER             0x2800u
#define GL_TEXTURE_MIN_FILTER             0x2801u
#define GL_TEXTURE_WRAP_S                 0x2802u
#define GL_TEXTURE_WRAP_T                 0x2803u
#define GL_REPEAT                         0x2901u
#define GL_CLAMP_TO_EDGE                  0x812Fu
#define GL_MIRRORED_REPEAT                0x8370u
#endif

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                    0x8D40u
#define GL_RENDERBUFFER                   0x8D41u
#define GL_RGBA4                          0x8056u
#define GL_RGB5_A1                        0x8057u
#define GL_RGB565                         0x8D62u
#define GL_DEPTH_COMPONENT16              0x81A5u
#define GL_STENCIL_INDEX8                 0x8D48u
#define GL_RENDERBUFFER_WIDTH             0x8D42u
#define GL_RENDERBUFFER_HEIGHT            0x8D43u
#define GL_RENDERBUFFER_INTERNAL_FORMAT   0x8D44u
#define GL_RENDERBUFFER_RED_SIZE          0x8D50u
#define GL_RENDERBUFFER_GREEN_SIZE        0x8D51u
#define GL_RENDERBUFFER_BLUE_SIZE         0x8D52u
#define GL_RENDERBUFFER_ALPHA_SIZE        0x8D53u
#define GL_RENDERBUFFER_DEPTH_SIZE        0x8D54u
#define GL_RENDERBUFFER_STENCIL_SIZE      0x8D55u
#define GL_COLOR_ATTACHMENT0              0x8CE0u
#define GL_DEPTH_ATTACHMENT               0x8D00u
#define GL_STENCIL_ATTACHMENT             0x8D20u
#define GL_FRAMEBUFFER_COMPLETE           0x8CD5u
#define GL_FRAMEBUFFER_BINDING            0x8CA6u
#define GL_RENDERBUFFER_BINDING           0x8CA7u
#define GL_MAX_RENDERBUFFER_SIZE          0x84E8u
#endif

#ifndef GL_VENDOR
#define GL_VENDOR                         0x1F00u
#define GL_RENDERER                       0x1F01u
#define GL_VERSION                        0x1F02u
#define GL_EXTENSIONS                     0x1F03u
#define GL_VIEWPORT                       0x0BA2u
#define GL_SCISSOR_BOX                    0x0C10u
#define GL_UNPACK_ALIGNMENT               0x0CF5u
#define GL_PACK_ALIGNMENT                 0x0D05u
#define GL_MAX_TEXTURE_SIZE               0x0D33u
#define GL_MAX_VIEWPORT_DIMS              0x0D3Au
#define GL_SUBPIXEL_BITS                  0x0D50u
#define GL_RED_BITS                       0x0D52u
#define GL_GREEN_BITS                     0x0D53u
#define GL_BLUE_BITS                      0x0D54u
#define GL_ALPHA_BITS                     0x0D55u
#define GL_DEPTH_BITS                     0x0D56u
#define GL_STENCIL_BITS                   0x0D57u
#define GL_MAX_VERTEX_ATTRIBS             0x8869u
#define GL_MAX_VERTEX_UNIFORM_VECTORS     0x8DFBu
#define GL_MAX_VARYING_VECTORS            0x8DFCu
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4Du
#define GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS 0x8B4Cu
#define GL_MAX_TEXTURE_IMAGE_UNITS        0x8872u
#define GL_MAX_FRAGMENT_UNIFORM_VECTORS   0x8DFDu
#define GL_CULL_FACE_MODE                 0x0B45u
#define GL_FRONT_FACE                     0x0B46u
#define GL_DEPTH_FUNC                     0x0B74u
#define GL_STENCIL_FUNC                   0x0B92u
#define GL_STENCIL_VALUE_MASK             0x0B93u
#define GL_STENCIL_REF                    0x0B97u
#define GL_STENCIL_WRITEMASK              0x0B98u
#define GL_SAMPLE_BUFFERS                 0x80A8u
#define GL_SAMPLES                        0x80A9u
#define GL_ALIASED_POINT_SIZE_RANGE       0x846Du
#define GL_ALIASED_LINE_WIDTH_RANGE       0x846Eu
#define GL_NUM_COMPRESSED_TEXTURE_FORMATS 0x86A2u
#define GL_IMPLEMENTATION_COLOR_READ_TYPE 0x8B9Au
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT 0x8B9Bu
#define GL_BLEND_DST_RGB                  0x80C8u
#define GL_BLEND_SRC_RGB                  0x80C9u
#define GL_BLEND_DST_ALPHA                0x80CAu
#define GL_BLEND_SRC_ALPHA                0x80CBu
#define GL_BLEND_EQUATION_RGB             0x8009u
#define GL_BLEND_EQUATION_ALPHA           0x883Du
#endif

/* Guarded GLES 3.0 / extension constants */
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER               0x8CA8u
#define GL_DRAW_FRAMEBUFFER               0x8CA9u
#define GL_READ_FRAMEBUFFER_BINDING       0x8CAAu
#define GL_DRAW_FRAMEBUFFER_BINDING       0x8CA6u
#endif
#ifndef GL_VERTEX_ARRAY_BINDING
#define GL_VERTEX_ARRAY_BINDING           0x85B5u
#endif
#ifndef GL_MAX_SAMPLES
#define GL_MAX_SAMPLES                    0x8D57u
#define GL_RENDERBUFFER_SAMPLES           0x8CABu
#endif
#ifndef GL_SRGB8_ALPHA8
#define GL_SRGB_EXT                       0x8C40u
#define GL_SRGB8                          0x8C41u
#define GL_SRGB_ALPHA_EXT                 0x8C42u
#define GL_SRGB8_ALPHA8                   0x8C43u
#endif
#ifndef GL_R16F
#define GL_R16F                           0x822Du
#define GL_R32F                           0x822Eu
#define GL_RG16F                          0x822Fu
#define GL_RG32F                          0x8230u
#define GL_RGBA32F                        0x8814u
#define GL_RGB32F                         0x8815u
#define GL_RGBA16F                        0x881Au
#define GL_RGB16F                         0x881Bu
#define GL_DEPTH_COMPONENT32F             0x8CACu
#define GL_DEPTH32F_STENCIL8              0x8CADu
#define GL_DEPTH_STENCIL_ATTACHMENT       0x821Au
#define GL_DEPTH_STENCIL                  0x84F9u
#define GL_UNSIGNED_INT_24_8              0x84FAu
#endif
#ifndef GL_COLOR
#define GL_COLOR                          0x1800u
#define GL_DEPTH                          0x1801u
#define GL_STENCIL                        0x1802u
#endif
#ifndef GL_NONE
#define GL_NONE                           0u
#endif
#ifndef GL_COLOR_ATTACHMENT1
#define GL_COLOR_ATTACHMENT1              0x8CE1u
#define GL_COLOR_ATTACHMENT2              0x8CE2u
#define GL_COLOR_ATTACHMENT3              0x8CE3u
#endif
#ifndef GL_COPY_READ_BUFFER
#define GL_COPY_READ_BUFFER               0x8F36u
#define GL_COPY_WRITE_BUFFER              0x8F37u
#define GL_UNIFORM_BUFFER                 0x8A11u
#define GL_PIXEL_PACK_BUFFER              0x88EBu
#define GL_PIXEL_UNPACK_BUFFER            0x88ECu
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT                   0x0001u
#define GL_MAP_WRITE_BIT                  0x0002u
#define GL_MAP_INVALIDATE_RANGE_BIT       0x0004u
#define GL_MAP_INVALIDATE_BUFFER_BIT      0x0008u
#define GL_MAP_FLUSH_EXPLICIT_BIT         0x0010u
#define GL_MAP_UNSYNCHRONIZED_BIT         0x0020u
#endif
