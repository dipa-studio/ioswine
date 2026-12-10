/*
 * vdec_bridge.h - IWVD v1: iOS guest VideoToolbox <-> Android AMediaCodec bridge.
 *
 * Stream (SOCK_STREAM) Unix socket, every message is a 16-byte header
 * followed by a payload. All integers are little endian.
 *
 *   header: u32 magic 'IWVD' | u16 version (1) | u16 type | u32 len | u32 seq
 *
 *   OPEN      c->s  u32 codec, u32 width, u32 height, u32 out_fmt,
 *                   u32 nal_len_size (0 = Annex-B, 1/2/4 = AVCC/HVCC),
 *                   u32 extradata_len, extradata (avcC/hvcC or Annex-B)
 *   OPEN_OK   s->c  i32 status, u32 out_fmt, u32 width, u32 height
 *   DECODE    c->s  i64 pts, u32 flags, u32 au_len, au
 *   FRAME     s->c  i64 pts, u32 fmt, u32 width, u32 height, u32 stride,
 *                   u32 uv_offset, u32 data_len, data (inline pixels)
 *   FLUSH     c->s  (empty)    -> all pending FRAMEs, then FLUSH_DONE
 *   CLOSE     c->s  (empty)    -> CLOSE_OK
 *   ERROR     s->c  i32 status
 *
 * Frames are delivered in ascending PTS order between flushes.
 */
#ifndef IOSWINE_VDEC_BRIDGE_H
#define IOSWINE_VDEC_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#define VDEC_MAGIC            0x44565749u /* "IWVD" little endian */
#define VDEC_VERSION          1u
#define VDEC_HDR_SIZE         16u
#define VDEC_MAX_EXTRADATA    4096u
#define VDEC_MAX_AU           (2u * 1024u * 1024u)
#define VDEC_MAX_DIM          4096u
#define VDEC_MAX_FRAME_BYTES  (VDEC_MAX_DIM * VDEC_MAX_DIM * 4u)
#define VDEC_MAX_PAYLOAD      (VDEC_MAX_FRAME_BYTES + 64u)

#define VDEC_MSG_OPEN         0x0001u
#define VDEC_MSG_DECODE       0x0002u
#define VDEC_MSG_FLUSH        0x0003u
#define VDEC_MSG_CLOSE        0x0004u
#define VDEC_MSG_OPEN_OK      0x0081u
#define VDEC_MSG_FRAME        0x0082u
#define VDEC_MSG_FLUSH_DONE   0x0083u
#define VDEC_MSG_CLOSE_OK     0x0084u
#define VDEC_MSG_ERROR        0x008Fu

#define VDEC_CODEC_H264       1u
#define VDEC_CODEC_HEVC       2u

#define VDEC_FMT_NV12         1u /* kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange '420v' */
#define VDEC_FMT_BGRA         2u /* kCVPixelFormatType_32BGRA */

#define VDEC_FLAG_KEYFRAME    1u

#define VDEC_OPEN_FIXED       24u
#define VDEC_OPEN_OK_SIZE     16u
#define VDEC_DECODE_FIXED     16u
#define VDEC_FRAME_FIXED      32u
#define VDEC_ERROR_SIZE       4u

/* Error codes (negative). */
#define VDEC_OK               0
#define VDEC_E_UNAVAILABLE   -1 /* IOSWINE_VDEC_SOCK unset / no helper */
#define VDEC_E_PROTO         -2 /* malformed or oversized message */
#define VDEC_E_IO            -3
#define VDEC_E_EOF           -4 /* peer closed */
#define VDEC_E_ARG           -5
#define VDEC_E_CODEC         -6
#define VDEC_E_STATE         -7

/* VideoToolbox status returned to callers when the bridge is unavailable. */
#define VDEC_kVTCouldNotFindVideoDecoderErr (-12906)

typedef struct {
    uint32_t type;
    uint32_t len;
    uint32_t seq;
} vdec_hdr_t;

typedef struct {
    uint32_t codec, width, height, out_fmt, nal_len_size, extradata_len;
    const uint8_t *extradata;
} vdec_open_t;

typedef struct {
    int64_t pts;
    uint32_t flags, au_len;
    const uint8_t *au;
} vdec_decode_t;

typedef struct {
    int64_t pts;
    uint32_t fmt, width, height, stride, uv_offset, data_len;
    const uint8_t *data;
} vdec_frame_t;

/* ---- pure codec (no I/O) ---- */
void vdec_hdr_encode(uint8_t out[VDEC_HDR_SIZE], uint32_t type, uint32_t len, uint32_t seq);
int  vdec_hdr_decode(const uint8_t in[VDEC_HDR_SIZE], vdec_hdr_t *h);
/* Bytes needed for a payload of this message, or 0 if invalid parameters. */
size_t vdec_frame_bytes(uint32_t fmt, uint32_t width, uint32_t height, uint32_t stride);
int  vdec_open_parse(const uint8_t *p, size_t n, vdec_open_t *o);
int  vdec_decode_parse(const uint8_t *p, size_t n, vdec_decode_t *d);
int  vdec_frame_parse(const uint8_t *p, size_t n, vdec_frame_t *f);
size_t vdec_open_build(uint8_t *out, size_t cap, const vdec_open_t *o);
size_t vdec_decode_build(uint8_t *out, size_t cap, const vdec_decode_t *d);
size_t vdec_frame_build_hdr(uint8_t out[VDEC_FRAME_FIXED], const vdec_frame_t *f);

/* avcC/hvcC configuration record -> Annex-B parameter sets.
 * Returns output length, or negative error. *nal_len_size receives the
 * record's NAL length size (1/2/4). */
int vdec_config_to_annexb(uint32_t codec, const uint8_t *cfg, size_t n,
                          uint8_t *out, size_t cap, uint32_t *nal_len_size);
/* AVCC length-prefixed access unit -> Annex-B start codes. */
int vdec_au_to_annexb(const uint8_t *au, size_t n, uint32_t nal_len_size,
                      uint8_t *out, size_t cap);

/* Returns pointer to the value of IOSWINE_VDEC_SOCK in envp, or NULL. */
const char *vdec_sock_from_env(const char *const *envp);

/* ---- blocking client over a connected stream fd ---- */
typedef struct {
    int fd;
    uint32_t seq;
    int open;
} vdec_client_t;

int  vdec_client_connect(vdec_client_t *c, const char *path); /* path NULL -> E_UNAVAILABLE */
void vdec_client_attach(vdec_client_t *c, int fd);
void vdec_client_shutdown(vdec_client_t *c);
int  vdec_send_msg(int fd, uint32_t type, uint32_t seq, const uint8_t *p1, size_t n1,
                   const uint8_t *p2, size_t n2);
/* Reads one message; payload must fit cap (else E_PROTO, connection unusable). */
int  vdec_recv_msg(int fd, vdec_hdr_t *h, uint8_t *buf, size_t cap);

int  vdec_client_open(vdec_client_t *c, const vdec_open_t *o, uint8_t *scratch, size_t cap);
int  vdec_client_decode(vdec_client_t *c, const vdec_decode_t *d);
int  vdec_client_flush(vdec_client_t *c);
int  vdec_client_close(vdec_client_t *c);
/* Receives the next server message. Returns its type (FRAME fills *f, pointing
 * into buf; FLUSH_DONE / CLOSE_OK / ERROR) or negative error. */
int  vdec_client_next(vdec_client_t *c, uint8_t *buf, size_t cap, vdec_frame_t *f, int32_t *status);

/* ---- VideoToolbox hook scaffold ---- */
#define VDEC_HOOK_VT_CREATE   (1u << 0)
#define VDEC_HOOK_VT_DECODE   (1u << 1)
#define VDEC_HOOK_VT_WAIT     (1u << 2)
#define VDEC_HOOK_VT_INVAL    (1u << 3)
#define VDEC_HOOK_FIG_INPROC  (1u << 4)
#define VDEC_HOOK_VT_ALL      0x0Fu

typedef void *(*vdec_lookup_fn)(const char *symbol, void *ctx);

typedef struct {
    uint32_t found;     /* VDEC_HOOK_* bits resolved */
    int      enabled;   /* 1 if bridge decode should be used */
    int      fallback_status; /* VT status to return when disabled */
} vdec_hook_state_t;

/* Resolves the VideoToolbox/MediaToolbox entry points; decides whether the
 * bridge is usable. Does not patch code. */
int vdec_bridge_install_hooks(vdec_lookup_fn lookup, void *ctx, const char *sock_path,
                              vdec_hook_state_t *st);

/* CVPixelBuffer / IOSurface plane layout for a decoded frame (64-byte row alignment). */
typedef struct {
    uint32_t planes;
    uint32_t bytes_per_row[2];
    uint32_t plane_offset[2];
    uint32_t plane_height[2];
    uint32_t alloc_size;
    uint32_t cv_format; /* FourCC */
} vdec_surface_layout_t;
int vdec_surface_layout(uint32_t fmt, uint32_t width, uint32_t height, vdec_surface_layout_t *l);

#endif
