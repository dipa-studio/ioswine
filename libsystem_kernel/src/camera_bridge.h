/*
 * camera_bridge.h - IWCM v1: iOS guest AVCapture <-> Android Camera2 bridge.
 *
 * Stream (SOCK_STREAM) Unix socket named by IOSWINE_CAMERA_SOCK. Every message
 * is a 24-byte header followed by a payload. All integers are little endian.
 *
 *   header: u32 magic 'IWCM' | u16 version (1) | u16 op | i32 status |
 *           u32 flags | u32 seq | u32 len
 *
 *   ENUMERATE    c->s  (empty)
 *   ENUM_REPLY   s->c  u32 count, count * device record (24 bytes):
 *                      u32 id, u32 facing, u32 max_w, u32 max_h,
 *                      u32 fmt_mask, u32 sensor_orientation (0/90/180/270)
 *   OPEN         c->s  u32 device_id, u32 width, u32 height, u32 fmt, u32 fps
 *   OPEN_OK      s->c  u32 width, u32 height, u32 fmt, u32 fps (negotiated)
 *   START        c->s  (empty)          -> START_OK, then FRAMEs
 *   FRAME        s->c  i64 pts_ns, u32 fmt, u32 width, u32 height, u32 facing,
 *                      u32 orientation, u32 stride (Y or BGRA), u32 uv_stride,
 *                      u32 data_len, data (inline; NV12 = Y plane then UV)
 *   STOP         c->s  (empty)          -> FRAMEs still in flight, then STOP_OK
 *   CLOSE        c->s  (empty)          -> CLOSE_OK
 *   ERROR        s->c  (empty), header.status = negative CAM_E_* / Camera2 code
 *
 * Header status must be 0 on every op except ERROR. flags is reserved (0).
 */
#ifndef IOSWINE_CAMERA_BRIDGE_H
#define IOSWINE_CAMERA_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#define CAM_MAGIC             0x4D435749u /* "IWCM" little endian */
#define CAM_VERSION           1u
#define CAM_HDR_SIZE          24u
#define CAM_MAX_DEVICES       8u
#define CAM_MAX_W             3840u
#define CAM_MAX_H             2160u
#define CAM_MAX_FPS           240u
#define CAM_MAX_FRAME_BYTES   (CAM_MAX_W * 4u * CAM_MAX_H)

#define CAM_OP_ENUMERATE      0x0001u
#define CAM_OP_OPEN           0x0002u
#define CAM_OP_START          0x0003u
#define CAM_OP_STOP           0x0004u
#define CAM_OP_CLOSE          0x0005u
#define CAM_OP_ENUM_REPLY     0x0081u
#define CAM_OP_OPEN_OK        0x0082u
#define CAM_OP_START_OK       0x0083u
#define CAM_OP_FRAME          0x0084u
#define CAM_OP_STOP_OK        0x0085u
#define CAM_OP_CLOSE_OK       0x0086u
#define CAM_OP_ERROR          0x008Fu

#define CAM_FACING_BACK       0u
#define CAM_FACING_FRONT      1u
#define CAM_FACING_EXTERNAL   2u

#define CAM_FMT_NV12          1u /* '420f' kCVPixelFormatType_420YpCbCr8BiPlanarFullRange */
#define CAM_FMT_BGRA          2u /* 'BGRA' kCVPixelFormatType_32BGRA */
#define CAM_FMT_MASK_ALL      ((1u << CAM_FMT_NV12) | (1u << CAM_FMT_BGRA))

#define CAM_DEV_REC_SIZE      24u
#define CAM_ENUM_FIXED        4u
#define CAM_OPEN_SIZE         20u
#define CAM_OPEN_OK_SIZE      16u
#define CAM_FRAME_FIXED       40u
#define CAM_MAX_PAYLOAD       (CAM_FRAME_FIXED + CAM_MAX_FRAME_BYTES)

#define CAM_OK                0
#define CAM_E_UNAVAILABLE    -1 /* IOSWINE_CAMERA_SOCK unset / helper absent */
#define CAM_E_PROTO          -2 /* malformed or oversized message */
#define CAM_E_IO             -3
#define CAM_E_EOF            -4 /* helper closed / reset */
#define CAM_E_ARG            -5
#define CAM_E_STATE          -6
#define CAM_E_DEVICE         -7 /* helper reported ERROR */

/* AVError codes surfaced by the hook layer. */
#define CAM_AVErrorMediaServicesWereReset   (-11819)
#define CAM_AVErrorDeviceNotConnected       (-11814)

typedef struct {
    uint32_t op;
    int32_t  status;
    uint32_t flags, seq, len;
} cam_hdr_t;

typedef struct {
    uint32_t id, facing, max_w, max_h, fmt_mask, sensor_orientation;
} cam_device_t;

typedef struct {
    uint32_t device_id, width, height, fmt, fps;
} cam_open_t;

typedef struct {
    int64_t  pts_ns;
    uint32_t fmt, width, height, facing, orientation, stride, uv_stride, data_len;
    const uint8_t *data;
} cam_frame_t;

/* ---- pure codec (no I/O) ---- */
void   cam_hdr_encode(uint8_t out[CAM_HDR_SIZE], uint32_t op, int32_t status, uint32_t seq, uint32_t len);
int    cam_hdr_decode(const uint8_t in[CAM_HDR_SIZE], cam_hdr_t *h);
size_t cam_frame_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_stride);
int    cam_enum_parse(const uint8_t *p, size_t n, cam_device_t *devs, uint32_t cap, uint32_t *count);
size_t cam_enum_build(uint8_t *out, size_t cap, const cam_device_t *devs, uint32_t count);
int    cam_open_parse(const uint8_t *p, size_t n, cam_open_t *o);
size_t cam_open_build(uint8_t out[CAM_OPEN_SIZE], const cam_open_t *o);
int    cam_open_ok_parse(const uint8_t *p, size_t n, cam_open_t *o);
size_t cam_open_ok_build(uint8_t out[CAM_OPEN_OK_SIZE], const cam_open_t *o);
int    cam_frame_parse(const uint8_t *p, size_t n, cam_frame_t *f);
size_t cam_frame_build_hdr(uint8_t out[CAM_FRAME_FIXED], const cam_frame_t *f);

/* Value of IOSWINE_CAMERA_SOCK in envp, or NULL (unset or empty). */
const char *cam_sock_from_env(const char *const *envp);

/* ---- transport ---- */
int cam_send_msg(int fd, uint32_t op, int32_t status, uint32_t seq,
                 const uint8_t *p1, size_t n1, const uint8_t *p2, size_t n2);
/* Reads one message; payload > cap -> CAM_E_PROTO (connection unusable). */
int cam_recv_msg(int fd, cam_hdr_t *h, uint8_t *buf, size_t cap);

/* ---- blocking client ---- */
enum { CAM_ST_IDLE = 0, CAM_ST_OPEN = 1, CAM_ST_RUNNING = 2, CAM_ST_STOPPING = 3 };

typedef struct {
    int      fd;
    uint32_t seq;
    int      state;
    int32_t  last_status;   /* status of last ERROR */
    cam_open_t cfg;         /* negotiated by OPEN_OK */
    uint32_t facing;        /* facing of the opened device */
    uint64_t frames, dropped;
} cam_client_t;

void cam_client_attach(cam_client_t *c, int fd);
int  cam_client_connect(cam_client_t *c, const char *path); /* NULL/"" -> CAM_E_UNAVAILABLE */
void cam_client_shutdown(cam_client_t *c);
int  cam_client_enumerate(cam_client_t *c, cam_device_t *devs, uint32_t cap, uint32_t *count,
                          uint8_t *scratch, size_t scap);
int  cam_client_open(cam_client_t *c, const cam_open_t *req, uint8_t *scratch, size_t scap);
int  cam_client_start(cam_client_t *c, uint8_t *scratch, size_t scap);
/* Next FRAME (returns CAM_OP_FRAME, f points into buf) or STOP_OK / ERROR op, or <0. */
int  cam_client_next(cam_client_t *c, uint8_t *buf, size_t cap, cam_frame_t *f);
/* Sends STOP and drains frames until STOP_OK. on_frame may be NULL. */
int  cam_client_stop(cam_client_t *c, uint8_t *buf, size_t cap,
                     void (*on_frame)(const cam_frame_t *f, void *ctx), void *ctx);
int  cam_client_close(cam_client_t *c, uint8_t *scratch, size_t scap);

/* ---- AVFoundation / FigCaptureSession hook scaffold ---- */
#define CAM_HOOK_FIG_CREATE        (1u << 0) /* FigCaptureSessionRemoteCreate */
#define CAM_HOOK_FIG_SOURCES       (1u << 1) /* FigCaptureSourceRemoteCopyCaptureSources */
#define CAM_HOOK_CM_SAMPLE         (1u << 2) /* CMSampleBufferCreateReadyWithImageBuffer */
#define CAM_HOOK_CM_FMTDESC        (1u << 3) /* CMVideoFormatDescriptionCreateForImageBuffer */
#define CAM_HOOK_CV_IOSURFACE      (1u << 4) /* CVPixelBufferCreateWithIOSurface */
#define CAM_HOOK_COUNT             5u
#define CAM_HOOK_REQUIRED          0x1Fu

typedef void *(*cam_lookup_fn)(const char *symbol, void *ctx);

typedef struct {
    uint32_t found;
    int      enabled;          /* 1 -> local FigCaptureSession stub uses IWCM */
    uint32_t device_count;     /* 0 -> AVCaptureDevice default... returns nil */
    cam_device_t devices[CAM_MAX_DEVICES];
} cam_hook_state_t;

const char *cam_hook_symbol(uint32_t idx); /* NULL past CAM_HOOK_COUNT */

/* Resolves the symbols and, if the socket is configured, enumerates devices
 * over a short-lived connection. Never patches code. */
int cam_bridge_install_hooks(cam_lookup_fn lookup, void *ctx, const char *sock_path,
                             cam_hook_state_t *st);

/* CVPixelBuffer FourCC for a CAM_FMT_*, 0 if unknown. */
uint32_t cam_cv_format(uint32_t fmt);

#endif
