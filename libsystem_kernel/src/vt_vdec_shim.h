/*
 * vt_vdec_shim.h - guest VideoToolbox decode shim on top of IWVD v1 (vdec_bridge).
 *
 * Freestanding C11. No libc, no malloc: every buffer is supplied by the caller
 * or by vt_vdec_ops_t.mem_alloc. CoreMedia / CoreVideo / CoreFoundation / Blocks
 * are reached only through vt_vdec_ops_t, which is filled either by the host test
 * (mocks) or by vt_vdec_ops_resolve() (real 23G90 symbols via a lookup fn).
 */
#ifndef IOSWINE_VT_VDEC_SHIM_H
#define IOSWINE_VT_VDEC_SHIM_H

#include <stddef.h>
#include <stdint.h>
#include "vdec_bridge.h"

#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define VT_VDEC_HAS_PTRAUTH 1
#endif
#endif

/* VideoToolbox OSStatus values (VTErrors.h). */
#define VT_OK                                    0
#define kVT_PropertyNotSupportedErr              (-12900)
#define kVT_ParameterErr                         (-12902)
#define kVT_InvalidSessionErr                    (-12903)
#define kVT_AllocationFailedErr                  (-12904)
#define kVT_CouldNotFindVideoDecoderErr          (-12906)
#define kVT_VideoDecoderBadDataErr               (-12909)
#define kVT_VideoDecoderUnsupportedDataFormatErr (-12910)
#define kVT_VideoDecoderMalfunctionErr           (-12911)

/* FourCCs. */
#define VT_FOURCC_AVC1 0x61766331u /* 'avc1' */
#define VT_FOURCC_HVC1 0x68766331u /* 'hvc1' */
#define VT_FOURCC_HEV1 0x68657631u /* 'hev1' */
#define VT_FOURCC_VP09 0x76703039u /* 'vp09' */
#define VT_FOURCC_AV01 0x61763031u /* 'av01' */
#define VT_CV_420V     0x34323076u /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange */
#define VT_CV_420F     0x34323066u /* kCVPixelFormatType_420YpCbCr8BiPlanarFullRange */
#define VT_CV_BGRA     0x42475241u /* kCVPixelFormatType_32BGRA */

/* VTDecodeFrameFlags / VTDecodeInfoFlags. */
#define VT_DECODE_ENABLE_ASYNC   (1u << 0)
#define VT_INFO_ASYNC            (1u << 0)
#define VT_INFO_FRAME_DROPPED    (1u << 1)

typedef struct {
    int64_t  value;
    int32_t  timescale;
    uint32_t flags;   /* kCMTimeFlags_Valid = 1 */
    int64_t  epoch;
} vt_cmtime_t;        /* layout-compatible with CMTime (24 bytes) */

typedef struct {
    int32_t width;
    int32_t height;
} vt_dims_t;          /* layout-compatible with CMVideoDimensions (8 bytes) */

/* VTDecompressionOutputCallback. */
typedef void (*vt_output_cb_t)(void *refcon, void *source_refcon, int32_t status,
                               uint32_t info_flags, void *image_buffer,
                               vt_cmtime_t pts, vt_cmtime_t duration);

typedef struct {
    vt_output_cb_t cb;
    void *refcon;
} vt_output_record_t; /* VTDecompressionOutputCallbackRecord */

/*
 * Objective-C Block ABI structs for VideoToolbox output handler blocks.
 * On arm64e, `invoke` is IA-signed with address diversity (&block->invoke),
 * matching 23G90 VideoToolbox (`blraa x9, x8` with x8 = &block->invoke).
 */
typedef struct {
#ifdef VT_VDEC_HAS_PTRAUTH
    void *__ptrauth_objc_isa_pointer isa;
#else
    void *isa;
#endif
    int32_t flags;
    int32_t reserved;
#ifdef VT_VDEC_HAS_PTRAUTH
    void (*__ptrauth(ptrauth_key_asia, 1, 0) invoke)(void *block, int32_t status,
                                                     uint32_t info_flags, void *image_buffer,
                                                     vt_cmtime_t pts, vt_cmtime_t duration);
#else
    void (*invoke)(void *block, int32_t status, uint32_t info_flags, void *image_buffer,
                   vt_cmtime_t pts, vt_cmtime_t duration);
#endif
    const void *descriptor;
} vt_output_handler_block_t;

typedef struct {
#ifdef VT_VDEC_HAS_PTRAUTH
    void *__ptrauth_objc_isa_pointer isa;
#else
    void *isa;
#endif
    int32_t flags;
    int32_t reserved;
#ifdef VT_VDEC_HAS_PTRAUTH
    void (*__ptrauth(ptrauth_key_asia, 1, 0) invoke)(void *block, int32_t status,
                                                     uint32_t info_flags, void *image_buffer,
                                                     void *tagged_buffer_group,
                                                     vt_cmtime_t pts, vt_cmtime_t duration);
#else
    void (*invoke)(void *block, int32_t status, uint32_t info_flags, void *image_buffer,
                   void *tagged_buffer_group, vt_cmtime_t pts, vt_cmtime_t duration);
#endif
    const void *descriptor;
} vt_multi_image_handler_block_t;

_Static_assert(offsetof(vt_output_handler_block_t, invoke) == 16, "block invoke offset");
_Static_assert(offsetof(vt_multi_image_handler_block_t, invoke) == 16, "multi block invoke offset");

/* CoreMedia / CoreVideo / CoreFoundation / Block accessors. */
typedef struct {
    void *ctx;
    uint32_t (*fmt_subtype)(void *ctx, const void *fmt);
    int (*fmt_dims)(void *ctx, const void *fmt, int32_t *w, int32_t *h);
    /* Copies the avcC / hvcC record ('avcC' or 'hvcC' atom). Returns length or <0. */
    int (*fmt_config)(void *ctx, const void *fmt, uint32_t codec, uint8_t *out, size_t cap);
    /* Copies the compressed AU bytes of the sample. Returns length or <0. */
    long (*sbuf_au)(void *ctx, const void *sbuf, uint8_t *out, size_t cap);
    void (*sbuf_times)(void *ctx, const void *sbuf, vt_cmtime_t *pts, vt_cmtime_t *dur);
    int (*sbuf_is_sync)(void *ctx, const void *sbuf); /* optional; NULL -> unknown (0) */
    int32_t (*pb_create)(void *ctx, uint32_t w, uint32_t h, uint32_t cvfmt,
                         const void *attrs, void **pb);
    int32_t (*pb_lock)(void *ctx, void *pb);
    int32_t (*pb_unlock)(void *ctx, void *pb);
    void *(*pb_plane_base)(void *ctx, void *pb, size_t plane);
    size_t (*pb_plane_bpr)(void *ctx, void *pb, size_t plane);
    void (*pb_release)(void *ctx, void *pb);
    /* Optional: inspect destinationImageBufferAttributes for explicit pixel format (0 = omitted). */
    uint32_t (*dest_attrs_pixel_format)(void *ctx, const void *dest_attrs);
    /* Optional: IOSurface-backed CVPixelBufferPool (min_buffers >= VT_VDEC_POOL_MIN_BUFFERS). */
    int32_t (*pb_pool_create)(void *ctx, uint32_t w, uint32_t h, uint32_t cvfmt,
                              uint32_t min_buffers, const void *dest_attrs, void **pool_out);
    int32_t (*pb_pool_alloc)(void *ctx, void *pool, void **pb_out);
    void (*pb_pool_release)(void *ctx, void *pool);
    /* Optional: CF-safe session handle lifecycle (CFDataCreateMutable + CFRetain/CFRelease). */
    void *(*cf_handle_create)(void *ctx, uint32_t slot_idx);
    const void *(*cf_retain)(void *ctx, const void *cf);
    void (*cf_release)(void *ctx, const void *cf);
    long (*cf_retain_count)(void *ctx, const void *cf);
    /* Optional: VTSessionSetProperty / VTSessionCopyProperty helpers. */
    int (*cf_str_get_utf8)(void *ctx, const void *cfstr, char *buf, size_t cap);
    const void *cf_bool_true;
    /* Optional: _Block_copy / _Block_release for DecodeFrameWith*OutputHandler. */
    void *(*block_copy)(void *ctx, const void *block);
    void (*block_release)(void *ctx, const void *block);
    /* Optional, only needed by the vt_vdec_VT* frontend. */
    void *(*mem_alloc)(void *ctx, size_t n);
    void (*mem_free)(void *ctx, void *p, size_t n);
} vt_vdec_ops_t;

#define VT_VDEC_PENDING          32u
#define VT_VDEC_DEFAULT_DEPTH    4u
#define VT_VDEC_DEPTH_WAIT_MS    20   /* per decode, only while inflight > depth */
#define VT_VDEC_STALL_MS         200  /* ring full and silent -> reap oldest as dropped */
#define VT_VDEC_POOL_MIN_BUFFERS 6u   /* minimum IOSurface-backed CVPixelBufferPool size */

typedef struct {
    int64_t pts_us;
    vt_cmtime_t pts, dur;
    void *source_refcon;
    void *output_block;  /* _Block_copy'd block, or NULL for session callback */
    uint8_t block_multi; /* 1 if VTDecompressionMultiImageCapableOutputHandler */
    uint32_t order;
    int used;
} vt_vdec_pending_t;

typedef struct {
    vdec_client_t cli;
    const vt_vdec_ops_t *ops;
    vt_output_record_t out;
    const void *pb_attrs;
    int pb_attrs_retained;
    void *pb_pool;
    uint32_t pool_w, pool_h;
    uint32_t codec, width, height, nal_len_size, wire_fmt, cv_fmt;
    uint32_t depth, inflight;
    uint8_t *rx; size_t rx_cap;   /* >= VDEC_HDR_SIZE + VDEC_FRAME_FIXED + max frame */
    uint8_t *tx; size_t tx_cap;   /* >= VDEC_OPEN_FIXED + VDEC_MAX_EXTRADATA and max AU */
    uint8_t config[VDEC_MAX_EXTRADATA];
    uint32_t config_len;
    int64_t synth_pts;
    uint32_t next_order;
    vt_vdec_pending_t pend[VT_VDEC_PENDING];
    uint32_t frames_out, errors;
    int valid;
} vt_vdec_session_t;

/* ---- pure helpers ---- */
uint32_t vt_vdec_codec_for_subtype(uint32_t subtype);       /* 0 if unsupported */
int      vt_vdec_config_nal_len(uint32_t codec, const uint8_t *cfg, size_t n); /* 1/2/4 or <0 */
int64_t  vt_vdec_cmtime_to_us(const vt_cmtime_t *t);        /* INT64_MIN if invalid */
/* cvfmt 0 -> VDEC_FMT_BGRA (IOSurface-displayable default); VT_CV_420V -> VDEC_FMT_NV12. */
uint32_t vt_vdec_wire_fmt_for_cv(uint32_t cvfmt);           /* 0 if unsupported */
/* Map a vdec_bridge error to an OSStatus. */
int32_t  vt_vdec_status_from_bridge(int r);

/* ---- session ---- */
/* cv_fmt 0 -> explicit pixel format in pb_attrs, or 'BGRA' if omitted.
 * out may be NULL when using block-based DecodeFrameWith*OutputHandler.
 * depth 0 -> VT_VDEC_DEFAULT_DEPTH frames in flight.
 * Returns kVT_CouldNotFindVideoDecoderErr when sock_path is NULL/empty or no helper. */
int32_t vt_vdec_session_init(vt_vdec_session_t *s, const vt_vdec_ops_t *ops, const char *sock_path,
                             const void *fmt, uint32_t cv_fmt, const void *pb_attrs,
                             const vt_output_record_t *out, uint32_t depth,
                             uint8_t *rx, size_t rx_cap, uint8_t *tx, size_t tx_cap);
int32_t vt_vdec_session_decode(vt_vdec_session_t *s, const void *sbuf, uint32_t flags,
                               void *source_refcon, uint32_t *info_out);
int32_t vt_vdec_session_decode_block(vt_vdec_session_t *s, const void *sbuf, uint32_t flags,
                                     void *output_block, int multi_image, uint32_t *info_out);
/* Flushes the decoder, delivering every pending frame (WaitForAsynchronousFrames /
 * FinishDelayedFrames). */
int32_t vt_vdec_session_wait(vt_vdec_session_t *s);
/* 1 if fmt matches the open codec + config record. */
int     vt_vdec_session_can_accept(vt_vdec_session_t *s, const void *fmt);
void    vt_vdec_session_invalidate(vt_vdec_session_t *s);

/* ---- VideoToolbox-signature frontend (CF-safe handles, bounded table) ---- */
#define VT_VDEC_MAX_SESSIONS 8u
void    vt_vdec_frontend_setup(const vt_vdec_ops_t *ops, const char *sock_path, uint32_t cv_fmt);
/* Reaps invalidated/unreferenced CF handles whose retain count dropped to 1. */
void    vt_vdec_frontend_reap(void);
/* Returns 1 if helper accepts a connection on sock_path, else 0. */
int     vt_vdec_probe_helper(const char *sock_path);
/* Returns 1 ONLY for H.264 ('avc1') and HEVC ('hvc1'/'hev1') when helper is configured/present;
 * returns 0 for VP9 ('vp09'), AV1 ('av01'), etc. so YouTube selects H.264. */
uint8_t vt_vdec_VTIsHardwareDecodeSupported(uint32_t codec_type);

int32_t vt_vdec_VTDecompressionSessionCreate(void *alloc, const void *fmt, const void *decoder_spec,
                                             const void *dest_attrs, const vt_output_record_t *rec,
                                             void **session_out);
int32_t vt_vdec_VTDecompressionSessionCreateWithOptions(void *alloc, const void *fmt,
                                                        const void *decoder_spec,
                                                        const void *dest_attrs,
                                                        const vt_output_record_t *rec,
                                                        const void *options,
                                                        void **session_out);
int32_t vt_vdec_VTDecompressionSessionDecodeFrame(void *session, const void *sbuf, uint32_t flags,
                                                  void *source_refcon, uint32_t *info_out);
int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOptions(void *session, const void *sbuf,
                                                             uint32_t flags,
                                                             const void *decode_options,
                                                             void *source_refcon,
                                                             uint32_t *info_out);
int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(void *session, const void *sbuf,
                                                                   uint32_t flags,
                                                                   uint32_t *info_out,
                                                                   void *output_handler_block);
int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *output_handler_block);
int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(
    void *session, const void *sbuf, uint32_t flags, uint32_t *info_out,
    void *multi_handler_block);
int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *multi_handler_block);
int32_t vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(void *session);
int32_t vt_vdec_VTDecompressionSessionFinishDelayedFrames(void *session);
uint8_t vt_vdec_VTDecompressionSessionCanAcceptFormatDescription(void *session, const void *fmt);
void    vt_vdec_VTDecompressionSessionInvalidate(void *session);
int32_t vt_vdec_VTSessionSetProperty(void *session, const void *property_key,
                                     const void *property_value);
int32_t vt_vdec_VTSessionCopyProperty(void *session, const void *property_key,
                                      const void *allocator, void *property_value_out);
/* 1 if handle belongs to the shim table (active or zombie; never dereferences handle). */
int     vt_vdec_is_shim_session(const void *session);

/* ---- real-symbol resolution (arm64e guest) ---- */
/* Resolves CoreMedia / CoreVideo / CoreFoundation / Blocks and fills ops with adapters.
 * Returns number of missing required symbols (0 = complete). */
int vt_vdec_ops_resolve(vdec_lookup_fn lookup, void *lookup_ctx, vt_vdec_ops_t *ops);

/* ---- VideoToolbox detour hook table (filled by loader/lsk.c) ---- */
enum {
    VT_ORIG_CREATE_WITH_OPTIONS = 0,
    VT_ORIG_DECODE_WITH_OPTIONS,
    VT_ORIG_DECODE_WITH_OPTIONS_HANDLER,
    VT_ORIG_DECODE_WITH_OPTIONS_MULTI,
    VT_ORIG_WAIT_ASYNC,
    VT_ORIG_FINISH_DELAYED,
    VT_ORIG_CAN_ACCEPT,
    VT_ORIG_INVALIDATE,
    VT_ORIG_SET_PROPERTY,
    VT_ORIG_COPY_PROPERTY,
    VT_ORIG_IS_HW_SUPPORTED,
    VT_ORIG_COUNT
};

extern uint64_t iosw_vt_orig_table[VT_ORIG_COUNT];

int32_t vt_vdec_hook_CreateWithOptions(void *alloc, const void *fmt, const void *decoder_spec,
                                       const void *dest_attrs, const vt_output_record_t *rec,
                                       const void *options, void **session_out);
int32_t vt_vdec_hook_DecodeFrameWithOptions(void *session, const void *sbuf, uint32_t flags,
                                            const void *decode_options, void *source_refcon,
                                            uint32_t *info_out);
int32_t vt_vdec_hook_DecodeFrameWithOptionsAndOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *output_handler_block);
int32_t vt_vdec_hook_DecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *multi_handler_block);
int32_t vt_vdec_hook_WaitForAsynchronousFrames(void *session);
int32_t vt_vdec_hook_FinishDelayedFrames(void *session);
uint8_t vt_vdec_hook_CanAcceptFormatDescription(void *session, const void *fmt);
void    vt_vdec_hook_Invalidate(void *session);
int32_t vt_vdec_hook_VTSessionSetProperty(void *session, const void *property_key,
                                          const void *property_value);
int32_t vt_vdec_hook_VTSessionCopyProperty(void *session, const void *property_key,
                                           const void *allocator, void *property_value_out);
uint8_t vt_vdec_hook_VTIsHardwareDecodeSupported(uint32_t codec_type);

#endif
