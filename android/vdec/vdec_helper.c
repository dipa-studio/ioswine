/*
 * vdec_helper.c - Android AMediaCodec video decode helper for IWVD v1.
 *
 * Build (device):  make vdec-helper  (aarch64-linux-android29, 16 KB pages)
 * Build (host):    cc -DVDEC_HOST_MOCK ... (deterministic mock decoder)
 *
 *   vdec_helper (--socket | --serve) PATH [--allow-uid UID]
 *   vdec_helper --selftest
 *
 * - Multi-client: forks one worker per accepted connection (up to 8 concurrent
 *   sessions so AVSampleBufferDisplayLayer / YouTube preroll + main overlap cleanly).
 * - Peers authenticated with SO_PEERCRED (same uid, root, or --allow-uid)
 *   before any byte is read.
 * - SIGINT/SIGTERM/SIGHUP: stop active children/codecs, close sockets, unlink PATH, exit 0.
 * - Frames are emitted in ascending PTS order; FLUSH drains then FLUSH_DONE.
 * - BGRA output uses ARM64 NEON NV12/I420 -> 32BGRA conversion (portable scalar
 *   fallback on non-ARM64 hosts) with BT.709/BT.601 limited/full color matrix support.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define VDEC_HAVE_NEON 1
#endif

#include "vdec_bridge.h"

#ifndef VDEC_HOST_MOCK
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#endif

#define RX_CAP (VDEC_DECODE_FIXED + VDEC_MAX_AU)
#define AB_CAP (VDEC_MAX_AU + VDEC_MAX_AU / 2u + 64u)
#define VDEC_MAX_CLIENTS 8

/* Color matrix / range selector for YUV420 -> BGRA conversion. */
#define VDEC_COLOR_BT601_LIMITED 0
#define VDEC_COLOR_BT709_LIMITED 1
#define VDEC_COLOR_BT601_FULL    2
#define VDEC_COLOR_BT709_FULL    3

typedef struct {
    int fd;
    uint32_t seq;
    int open;
    uint32_t codec, width, height, out_fmt, nls;
    uint32_t frames_sent;
    uint32_t in_flight;
    uint8_t *annexb;  /* AU conversion scratch */
    uint8_t *frame;   /* output pixels scratch */
#ifdef VDEC_HOST_MOCK
    int64_t pending[16];
    uint32_t npending;
#else
    AMediaCodec *mc;
    int32_t o_w, o_h, o_stride, o_slice, o_color, o_color_mode;
#endif
} vd_sess_t;

static volatile sig_atomic_t g_stop;

/* ------------------------------------------------------------------ */
/* NV12 / I420 -> 32BGRA conversion (scalar + ARM64 NEON)              */
/* ------------------------------------------------------------------ */

typedef struct {
    int16_t y_off;
    int16_t cy;
    int16_t crv;
    int16_t cgu;
    int16_t cgv;
    int16_t cbu;
} vd_yuv_coeffs_t;

static vd_yuv_coeffs_t yuv_coeffs_for(int color_mode) {
    switch (color_mode) {
    case VDEC_COLOR_BT709_LIMITED: { vd_yuv_coeffs_t c = { 16, 298, 459,  55, 136, 541 }; return c; }
    case VDEC_COLOR_BT601_FULL:    { vd_yuv_coeffs_t c = {  0, 256, 359,  88, 183, 454 }; return c; }
    case VDEC_COLOR_BT709_FULL:    { vd_yuv_coeffs_t c = {  0, 256, 403,  48, 120, 475 }; return c; }
    case VDEC_COLOR_BT601_LIMITED:
    default:                       { vd_yuv_coeffs_t c = { 16, 298, 409, 100, 208, 516 }; return c; }
    }
}

static inline uint8_t vd_clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline void yuv_pixel_bgra(uint8_t yv_raw, uint8_t u_raw, uint8_t v_raw,
                                  vd_yuv_coeffs_t c, uint8_t *dst) {
    int Y = (int)yv_raw - (int)c.y_off;
    int U = (int)u_raw - 128;
    int V = (int)v_raw - 128;
    int y_term, r, g, b;
    if (Y < 0) Y = 0;
    y_term = (int)c.cy * Y + 128;
    r = (y_term + (int)c.crv * V) >> 8;
    g = (y_term - (int)c.cgu * U - (int)c.cgv * V) >> 8;
    b = (y_term + (int)c.cbu * U) >> 8;
    dst[0] = vd_clamp_u8(b);
    dst[1] = vd_clamp_u8(g);
    dst[2] = vd_clamp_u8(r);
    dst[3] = 255u;
}

void vdec_yuv420_to_bgra_scalar(const uint8_t *y, const uint8_t *uv, uint32_t ys, uint32_t uvs,
                                int uv_planar, const uint8_t *vpl, uint32_t w, uint32_t h,
                                int color_mode, uint8_t *out);
void vdec_yuv420_to_bgra_scalar(const uint8_t *y, const uint8_t *uv, uint32_t ys, uint32_t uvs,
                                int uv_planar, const uint8_t *vpl, uint32_t w, uint32_t h,
                                int color_mode, uint8_t *out) {
    vd_yuv_coeffs_t c = yuv_coeffs_for(color_mode);
    uint32_t i, j;
    for (j = 0; j < h; j++) {
        const uint8_t *yr = y + (size_t)j * ys;
        const uint8_t *ur = uv + (size_t)(j >> 1) * uvs;
        const uint8_t *vr = uv_planar ? (vpl + (size_t)(j >> 1) * uvs) : NULL;
        uint8_t *dr = out + (size_t)j * w * 4u;
        for (i = 0; i < w; i++) {
            uint8_t u = uv_planar ? ur[i >> 1] : ur[i & ~1u];
            uint8_t v = uv_planar ? vr[i >> 1] : ur[(i & ~1u) + 1u];
            yuv_pixel_bgra(yr[i], u, v, c, dr + (size_t)i * 4u);
        }
    }
}

#ifdef VDEC_HAVE_NEON
static inline void neon_store_row16(const uint8_t *yp, uint8_t *dp,
                                    uint8x16_t v_yoff, int16_t cy,
                                    int32x4_t r0, int32x4_t r1, int32x4_t r2, int32x4_t r3,
                                    int32x4_t g0, int32x4_t g1, int32x4_t g2, int32x4_t g3,
                                    int32x4_t b0, int32x4_t b1, int32x4_t b2, int32x4_t b3) {
    uint8x16_t y8 = vqsubq_u8(vld1q_u8(yp), v_yoff);
    int16x8_t y16_lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y8)));
    int16x8_t y16_hi = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y8)));
    int32x4_t y0 = vmull_n_s16(vget_low_s16(y16_lo), cy);
    int32x4_t y1 = vmull_n_s16(vget_high_s16(y16_lo), cy);
    int32x4_t y2 = vmull_n_s16(vget_low_s16(y16_hi), cy);
    int32x4_t y3 = vmull_n_s16(vget_high_s16(y16_hi), cy);

    int16x8_t b_lo = vcombine_s16(vshrn_n_s32(vaddq_s32(y0, b0), 8),
                                  vshrn_n_s32(vaddq_s32(y1, b1), 8));
    int16x8_t b_hi = vcombine_s16(vshrn_n_s32(vaddq_s32(y2, b2), 8),
                                  vshrn_n_s32(vaddq_s32(y3, b3), 8));
    int16x8_t g_lo = vcombine_s16(vshrn_n_s32(vaddq_s32(y0, g0), 8),
                                  vshrn_n_s32(vaddq_s32(y1, g1), 8));
    int16x8_t g_hi = vcombine_s16(vshrn_n_s32(vaddq_s32(y2, g2), 8),
                                  vshrn_n_s32(vaddq_s32(y3, g3), 8));
    int16x8_t r_lo = vcombine_s16(vshrn_n_s32(vaddq_s32(y0, r0), 8),
                                  vshrn_n_s32(vaddq_s32(y1, r1), 8));
    int16x8_t r_hi = vcombine_s16(vshrn_n_s32(vaddq_s32(y2, r2), 8),
                                  vshrn_n_s32(vaddq_s32(y3, r3), 8));

    uint8x16x4_t bgra;
    bgra.val[0] = vcombine_u8(vqmovun_s16(b_lo), vqmovun_s16(b_hi));
    bgra.val[1] = vcombine_u8(vqmovun_s16(g_lo), vqmovun_s16(g_hi));
    bgra.val[2] = vcombine_u8(vqmovun_s16(r_lo), vqmovun_s16(r_hi));
    bgra.val[3] = vdupq_n_u8(255u);
    vst4q_u8(dp, bgra);
}
#endif

void vdec_yuv420_to_bgra(const uint8_t *y, const uint8_t *uv, uint32_t ys, uint32_t uvs,
                         int uv_planar, const uint8_t *vpl, uint32_t w, uint32_t h,
                         int color_mode, uint8_t *out);
void vdec_yuv420_to_bgra(const uint8_t *y, const uint8_t *uv, uint32_t ys, uint32_t uvs,
                         int uv_planar, const uint8_t *vpl, uint32_t w, uint32_t h,
                         int color_mode, uint8_t *out) {
#ifdef VDEC_HAVE_NEON
    vd_yuv_coeffs_t c = yuv_coeffs_for(color_mode);
    uint8x16_t v_yoff = vdupq_n_u8((uint8_t)c.y_off);
    int16x8_t v_128 = vdupq_n_s16(128);
    int32x4_t v_bias = vdupq_n_s32(128);
    uint32_t j, w16 = w & ~15u;

    /* Process 2 rows x 16 pixels per iteration, sharing chroma math across both rows. */
    for (j = 0; j + 1u < h; j += 2u) {
        const uint8_t *yr0 = y + (size_t)j * ys;
        const uint8_t *yr1 = yr0 + ys;
        const uint8_t *ur = uv + (size_t)(j >> 1) * uvs;
        const uint8_t *vr = uv_planar ? (vpl + (size_t)(j >> 1) * uvs) : NULL;
        uint8_t *dr0 = out + (size_t)j * w * 4u;
        uint8_t *dr1 = dr0 + (size_t)w * 4u;
        uint32_t i;

        for (i = 0; i < w16; i += 16u) {
            uint8x8_t u8, v8;
            if (uv_planar) {
                u8 = vld1_u8(ur + (i >> 1));
                v8 = vld1_u8(vr + (i >> 1));
            } else {
                uint8x8x2_t uv8 = vld2_u8(ur + i);
                u8 = uv8.val[0];
                v8 = uv8.val[1];
            }
            int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8)), v_128);
            int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8)), v_128);
            int16x4_t u_lo = vget_low_s16(u16), u_hi = vget_high_s16(u16);
            int16x4_t v_lo = vget_low_s16(v16), v_hi = vget_high_s16(v16);

            int32x4_t r_uv_lo = vmlal_n_s16(v_bias, v_lo, c.crv);
            int32x4_t r_uv_hi = vmlal_n_s16(v_bias, v_hi, c.crv);
            int32x4_t g_uv_lo = vmlsl_n_s16(vmlsl_n_s16(v_bias, u_lo, c.cgu), v_lo, c.cgv);
            int32x4_t g_uv_hi = vmlsl_n_s16(vmlsl_n_s16(v_bias, u_hi, c.cgu), v_hi, c.cgv);
            int32x4_t b_uv_lo = vmlal_n_s16(v_bias, u_lo, c.cbu);
            int32x4_t b_uv_hi = vmlal_n_s16(v_bias, u_hi, c.cbu);

            int32x4_t r0 = vzip1q_s32(r_uv_lo, r_uv_lo), r1 = vzip2q_s32(r_uv_lo, r_uv_lo);
            int32x4_t r2 = vzip1q_s32(r_uv_hi, r_uv_hi), r3 = vzip2q_s32(r_uv_hi, r_uv_hi);
            int32x4_t g0 = vzip1q_s32(g_uv_lo, g_uv_lo), g1 = vzip2q_s32(g_uv_lo, g_uv_lo);
            int32x4_t g2 = vzip1q_s32(g_uv_hi, g_uv_hi), g3 = vzip2q_s32(g_uv_hi, g_uv_hi);
            int32x4_t b0 = vzip1q_s32(b_uv_lo, b_uv_lo), b1 = vzip2q_s32(b_uv_lo, b_uv_lo);
            int32x4_t b2 = vzip1q_s32(b_uv_hi, b_uv_hi), b3 = vzip2q_s32(b_uv_hi, b_uv_hi);

            neon_store_row16(yr0 + i, dr0 + (size_t)i * 4u, v_yoff, c.cy,
                             r0, r1, r2, r3, g0, g1, g2, g3, b0, b1, b2, b3);
            neon_store_row16(yr1 + i, dr1 + (size_t)i * 4u, v_yoff, c.cy,
                             r0, r1, r2, r3, g0, g1, g2, g3, b0, b1, b2, b3);
        }
        for (; i < w; i++) {
            uint8_t u = uv_planar ? ur[i >> 1] : ur[i & ~1u];
            uint8_t v = uv_planar ? vr[i >> 1] : ur[(i & ~1u) + 1u];
            yuv_pixel_bgra(yr0[i], u, v, c, dr0 + (size_t)i * 4u);
            yuv_pixel_bgra(yr1[i], u, v, c, dr1 + (size_t)i * 4u);
        }
    }
    if (j < h) {
        const uint8_t *yr = y + (size_t)j * ys;
        const uint8_t *ur = uv + (size_t)(j >> 1) * uvs;
        const uint8_t *vr = uv_planar ? (vpl + (size_t)(j >> 1) * uvs) : NULL;
        uint8_t *dr = out + (size_t)j * w * 4u;
        uint32_t i;
        for (i = 0; i < w; i++) {
            uint8_t u = uv_planar ? ur[i >> 1] : ur[i & ~1u];
            uint8_t v = uv_planar ? vr[i >> 1] : ur[(i & ~1u) + 1u];
            yuv_pixel_bgra(yr[i], u, v, c, dr + (size_t)i * 4u);
        }
    }
#else
    vdec_yuv420_to_bgra_scalar(y, uv, ys, uvs, uv_planar, vpl, w, h, color_mode, out);
#endif
}

static int send_status(vd_sess_t *s, uint32_t type, int32_t st) {
    uint8_t b[4];
    memcpy(b, &st, 4); /* little endian target and host */
    return vdec_send_msg(s->fd, type, s->seq, b, 4, NULL, 0);
}

static int send_frame(vd_sess_t *s, int64_t pts, uint32_t stride) {
    vdec_frame_t f;
    uint8_t fx[VDEC_FRAME_FIXED];
    memset(&f, 0, sizeof(f));
    f.pts = pts; f.fmt = s->out_fmt; f.width = s->width; f.height = s->height; f.stride = stride;
    f.uv_offset = s->out_fmt == VDEC_FMT_NV12 ? stride * s->height : 0;
    f.data_len = (uint32_t)vdec_frame_bytes(f.fmt, f.width, f.height, stride);
    if (!f.data_len) return VDEC_E_ARG;
    vdec_frame_build_hdr(fx, &f);
    s->frames_sent++;
    return vdec_send_msg(s->fd, VDEC_MSG_FRAME, s->seq, fx, sizeof(fx), s->frame, f.data_len);
}

/* ------------------------------------------------------------------ */
#ifdef VDEC_HOST_MOCK
/* Deterministic mock: reorder depth 2 (simulates B-frames), Y = pts & 0xff. */
#define MOCK_REORDER 2u

static int be_open(vd_sess_t *s, const uint8_t *csd, size_t n) {
    (void)csd;
    s->npending = 0;
    return n ? VDEC_OK : VDEC_E_CODEC;
}

static int mock_emit_min(vd_sess_t *s) {
    uint32_t i, m = 0, w = s->width, h = s->height;
    int64_t pts;
    for (i = 1; i < s->npending; i++) if (s->pending[i] < s->pending[m]) m = i;
    pts = s->pending[m];
    s->pending[m] = s->pending[--s->npending];
    if (s->out_fmt == VDEC_FMT_NV12) {
        memset(s->frame, (int)(pts & 0xff), (size_t)w * h);
        memset(s->frame + (size_t)w * h, 128, (size_t)w * h / 2);
        return send_frame(s, pts, w);
    }
    for (i = 0; i < w * h; i++) {
        s->frame[i * 4 + 0] = (uint8_t)pts; s->frame[i * 4 + 1] = (uint8_t)(pts >> 8);
        s->frame[i * 4 + 2] = (uint8_t)s->codec; s->frame[i * 4 + 3] = 255;
    }
    return send_frame(s, pts, w * 4);
}

static int be_queue(vd_sess_t *s, const uint8_t *au, size_t n, int64_t pts, uint32_t flags) {
    int r;
    (void)flags;
    if (n < 5 || au[0] || au[1] || au[2] || au[3] != 1) return VDEC_E_PROTO;
    if (s->npending == 16) return VDEC_E_STATE;
    s->pending[s->npending++] = pts;
    while (s->npending > MOCK_REORDER)
        if ((r = mock_emit_min(s))) return r;
    return VDEC_OK;
}

static int be_flush(vd_sess_t *s) {
    int r;
    while (s->npending)
        if ((r = mock_emit_min(s))) return r;
    return VDEC_OK;
}

static void be_close(vd_sess_t *s) { s->npending = 0; }

#else
/* ------------------------------------------------------------------ */
/* AMediaCodec ByteBuffer-mode backend (API 29).                       */
#define COLOR_YUV420Planar     19
#define COLOR_YUV420SemiPlanar 21
#define COLOR_STANDARD_BT709   1
#define COLOR_STANDARD_BT2020  6
#define COLOR_RANGE_FULL       1

static void read_out_format(vd_sess_t *s) {
    AMediaFormat *f = AMediaCodec_getOutputFormat(s->mc);
    int32_t cstd = 0, crng = 0, cl = 0, ct = 0, cr = 0, cb = 0;
    int has_std, has_rng, is_709, is_full;
    if (!f) return;
    AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &s->o_w);
    AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &s->o_h);
    if (!AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &s->o_stride)) s->o_stride = s->o_w;
    if (!AMediaFormat_getInt32(f, "slice-height", &s->o_slice)) s->o_slice = s->o_h;
    AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &s->o_color);
    has_std = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_STANDARD, &cstd);
    has_rng = AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_RANGE, &crng);
    if (AMediaFormat_getInt32(f, "crop-left", &cl) && AMediaFormat_getInt32(f, "crop-right", &cr) &&
        AMediaFormat_getInt32(f, "crop-top", &ct) && AMediaFormat_getInt32(f, "crop-bottom", &cb) &&
        cr >= cl && cb >= ct) {
        int32_t cw = cr - cl + 1, ch = cb - ct + 1;
        if (cw > 0 && cw <= s->o_w) s->o_w = cw;
        if (ch > 0 && ch <= s->o_h) s->o_h = ch;
    }
    if (s->o_slice < s->o_h) s->o_slice = s->o_h;
    if (s->o_stride < s->o_w) s->o_stride = s->o_w;
    is_709 = has_std ? (cstd == COLOR_STANDARD_BT709 || cstd == COLOR_STANDARD_BT2020)
                     : (s->height >= 720u);
    is_full = (has_rng && crng == COLOR_RANGE_FULL);
    s->o_color_mode = (is_full ? 2 : 0) | (is_709 ? 1 : 0);
    fprintf(stderr, "vdec_helper: out_fmt %dx%d stride=%d slice=%d color=0x%x mode=%d\n",
            s->o_w, s->o_h, s->o_stride, s->o_slice, s->o_color, s->o_color_mode);
    AMediaFormat_delete(f);
}

static int emit_output(vd_sess_t *s, const uint8_t *buf, size_t cap, int64_t pts) {
    uint32_t w = s->width, h = s->height, j;
    size_t ys = (size_t)s->o_stride, yplane = ys * (size_t)s->o_slice;
    int planar = s->o_color == COLOR_YUV420Planar;
    size_t need = planar ? yplane + 2 * (ys / 2) * ((size_t)s->o_slice / 2) : yplane + ys * (h / 2);
    const uint8_t *y = buf, *uv = buf + yplane, *v = planar ? uv + (ys / 2) * ((size_t)s->o_slice / 2) : NULL;
    if (s->in_flight) s->in_flight--;
    if ((uint32_t)s->o_w < w || (uint32_t)s->o_h < h || cap < need) {
        fprintf(stderr, "vdec_helper: drop frame req=%ux%u out=%dx%d cap=%zu need=%zu\n",
                w, h, s->o_w, s->o_h, cap, need);
        return VDEC_OK;
    }
    if (s->out_fmt == VDEC_FMT_BGRA) {
        vdec_yuv420_to_bgra(y, uv, (uint32_t)ys, planar ? (uint32_t)ys / 2u : (uint32_t)ys,
                            planar, v, w, h, s->o_color_mode, s->frame);
        return send_frame(s, pts, w * 4u);
    }
    for (j = 0; j < h; j++) memcpy(s->frame + (size_t)j * w, y + j * ys, w);
    for (j = 0; j < h / 2; j++) {
        uint8_t *d = s->frame + (size_t)w * h + (size_t)j * w;
        if (!planar) memcpy(d, uv + j * ys, w);
        else {
            uint32_t i;
            for (i = 0; i < w / 2; i++) { d[2 * i] = uv[j * (ys / 2) + i]; d[2 * i + 1] = v[j * (ys / 2) + i]; }
        }
    }
    return send_frame(s, pts, w);
}

static int drain(vd_sess_t *s, int64_t timeout_us, int until_eos) {
    for (;;) {
        AMediaCodecBufferInfo info;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(s->mc, &info, timeout_us);
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { read_out_format(s); continue; }
        if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            if (until_eos && !g_stop) continue;
            return VDEC_OK;
        }
        if (idx < 0) return VDEC_E_CODEC;
        {
            size_t cap = 0;
            uint8_t *b = AMediaCodec_getOutputBuffer(s->mc, (size_t)idx, &cap);
            int r = VDEC_OK, eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            if (b && info.size > 0 && (size_t)info.offset + (size_t)info.size <= cap)
                r = emit_output(s, b + info.offset, (size_t)info.size, info.presentationTimeUs);
            AMediaCodec_releaseOutputBuffer(s->mc, (size_t)idx, false);
            if (r) return r;
            if (eos) return VDEC_OK;
        }
    }
}

static int be_try_open(vd_sess_t *s, AMediaCodec *mc, const char *mime, const uint8_t *csd, size_t n, int set_color) {
    AMediaFormat *f;
    media_status_t st;
    size_t split = n;
    if (!mc) return VDEC_E_CODEC;
    f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, (int32_t)s->width);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)s->height);
    if (set_color) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, COLOR_YUV420SemiPlanar);
    if (s->codec == VDEC_CODEC_H264) {
        /* csd-0 = SPS NALs, csd-1 = PPS NALs (type 8). */
        size_t i;
        for (i = 0; i + 4 < n; i++)
            if (!csd[i] && !csd[i + 1] && !csd[i + 2] && csd[i + 3] == 1 && (csd[i + 4] & 0x1f) == 8) { split = i; break; }
        AMediaFormat_setBuffer(f, "csd-0", csd, split);
        if (split < n) AMediaFormat_setBuffer(f, "csd-1", csd + split, n - split);
    } else {
        AMediaFormat_setBuffer(f, "csd-0", csd, n);
    }
    st = AMediaCodec_configure(mc, f, NULL, NULL, 0);
    AMediaFormat_delete(f);
    if (st != AMEDIA_OK || AMediaCodec_start(mc) != AMEDIA_OK) {
        AMediaCodec_delete(mc);
        return VDEC_E_CODEC;
    }
    s->mc = mc;
    return VDEC_OK;
}

static int be_open(vd_sess_t *s, const uint8_t *csd, size_t n) {
    const char *mime = s->codec == VDEC_CODEC_HEVC ? "video/hevc" : "video/avc";
    const char *sw_name = s->codec == VDEC_CODEC_HEVC ? "c2.android.hevc.decoder" : "c2.android.avc.decoder";
    if (be_try_open(s, AMediaCodec_createDecoderByType(mime), mime, csd, n, 1) != VDEC_OK &&
        be_try_open(s, AMediaCodec_createDecoderByType(mime), mime, csd, n, 0) != VDEC_OK &&
        be_try_open(s, AMediaCodec_createCodecByName(sw_name), mime, csd, n, 0) != VDEC_OK) {
        return VDEC_E_CODEC;
    }
    s->in_flight = 0;
    s->o_w = (int32_t)s->width; s->o_h = (int32_t)s->height;
    s->o_stride = s->o_w; s->o_slice = s->o_h; s->o_color = COLOR_YUV420SemiPlanar;
    s->o_color_mode = (s->height >= 720u) ? VDEC_COLOR_BT709_LIMITED : VDEC_COLOR_BT601_LIMITED;
    return VDEC_OK;
}

static int be_queue(vd_sess_t *s, const uint8_t *au, size_t n, int64_t pts, uint32_t flags) {
    ssize_t idx;
    int tries;
    (void)flags;
    for (tries = 0; tries < 200 && !g_stop; tries++) {
        idx = AMediaCodec_dequeueInputBuffer(s->mc, 5000);
        if (idx >= 0) {
            size_t cap = 0;
            uint8_t *b = AMediaCodec_getInputBuffer(s->mc, (size_t)idx, &cap);
            if (!b || cap < n) {
                AMediaCodec_queueInputBuffer(s->mc, (size_t)idx, 0, 0, (uint64_t)pts, 0);
                return VDEC_E_ARG;
            }
            memcpy(b, au, n);
            if (AMediaCodec_queueInputBuffer(s->mc, (size_t)idx, 0, n, (uint64_t)pts, 0) != AMEDIA_OK)
                return VDEC_E_CODEC;
            s->in_flight++;
            return drain(s, 0, 0);
        }
        if (drain(s, 0, 0)) return VDEC_E_CODEC;
    }
    return VDEC_E_IO;
}

static int be_flush(vd_sess_t *s) {
    ssize_t idx = -1;
    int tries, r;
    for (tries = 0; tries < 200 && idx < 0 && !g_stop; tries++) {
        idx = AMediaCodec_dequeueInputBuffer(s->mc, 5000);
        if (idx < 0 && drain(s, 0, 0)) return VDEC_E_CODEC;
    }
    if (idx < 0) return VDEC_E_IO;
    AMediaCodec_queueInputBuffer(s->mc, (size_t)idx, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    r = drain(s, 10000, 1);
    s->in_flight = 0;
    AMediaCodec_flush(s->mc); /* leave decoder ready for the next DECODE */
    return r;
}

static void be_close(vd_sess_t *s) {
    s->in_flight = 0;
    if (s->mc) { AMediaCodec_stop(s->mc); AMediaCodec_delete(s->mc); s->mc = NULL; }
}
#endif

/* ------------------------------------------------------------------ */

static int handle_open(vd_sess_t *s, const uint8_t *p, size_t n) {
    vdec_open_t o;
    int r, csd_len;
    uint32_t nls = 0;
    uint8_t ok[VDEC_OPEN_OK_SIZE];
    int32_t zero = 0;
    if (s->open) return send_status(s, VDEC_MSG_ERROR, VDEC_E_STATE);
    if ((r = vdec_open_parse(p, n, &o))) return send_status(s, VDEC_MSG_ERROR, r);
    s->codec = o.codec; s->width = o.width; s->height = o.height; s->out_fmt = o.out_fmt;
    if (o.nal_len_size) {
        csd_len = vdec_config_to_annexb(o.codec, o.extradata, o.extradata_len, s->annexb, AB_CAP, &nls);
        if (csd_len < 0) return send_status(s, VDEC_MSG_ERROR, VDEC_E_CODEC);
        if (nls != o.nal_len_size) return send_status(s, VDEC_MSG_ERROR, VDEC_E_PROTO);
    } else {
        if (o.extradata_len) memcpy(s->annexb, o.extradata, o.extradata_len);
        csd_len = (int)o.extradata_len;
    }
    s->nls = o.nal_len_size;
    if ((r = be_open(s, s->annexb, (size_t)csd_len))) {
#ifndef VDEC_HOST_MOCK
        fprintf(stderr, "vdec_helper: OPEN failed codec=%u %ux%u fmt=%u rc=%d\n",
                s->codec, s->width, s->height, s->out_fmt, r);
#endif
        return send_status(s, VDEC_MSG_ERROR, r);
    }
    s->open = 1;
    s->frames_sent = 0;
#ifndef VDEC_HOST_MOCK
    fprintf(stderr, "vdec_helper: OPEN ok codec=%u %ux%u fmt=%u\n",
            s->codec, s->width, s->height, s->out_fmt);
#endif
    memcpy(ok, &zero, 4); memcpy(ok + 4, &s->out_fmt, 4); memcpy(ok + 8, &s->width, 4); memcpy(ok + 12, &s->height, 4);
    return vdec_send_msg(s->fd, VDEC_MSG_OPEN_OK, s->seq, ok, sizeof(ok), NULL, 0);
}

static int handle_decode(vd_sess_t *s, const uint8_t *p, size_t n) {
    vdec_decode_t d;
    int r;
    const uint8_t *au;
    size_t len;
    if (!s->open) return send_status(s, VDEC_MSG_ERROR, VDEC_E_STATE);
    if ((r = vdec_decode_parse(p, n, &d))) return send_status(s, VDEC_MSG_ERROR, r);
    au = d.au; len = d.au_len;
    if (s->nls) {
        r = vdec_au_to_annexb(d.au, d.au_len, s->nls, s->annexb, AB_CAP);
        if (r < 0) return send_status(s, VDEC_MSG_ERROR, VDEC_E_PROTO);
        au = s->annexb; len = (size_t)r;
    }
    r = be_queue(s, au, len, d.pts, d.flags);
    if (r == VDEC_E_IO) return r;
    return r ? send_status(s, VDEC_MSG_ERROR, r) : VDEC_OK;
}

int vdec_helper_serve_fd(int fd);
int vdec_helper_serve_fd(int fd) {
    vd_sess_t s;
    uint8_t *rx;
    int r = VDEC_OK;
    memset(&s, 0, sizeof(s));
    s.fd = fd;
    rx = malloc(RX_CAP);
    s.annexb = malloc(AB_CAP);
    s.frame = malloc(VDEC_MAX_FRAME_BYTES);
    if (!rx || !s.annexb || !s.frame) { r = VDEC_E_IO; goto out; }
    while (!g_stop) {
        vdec_hdr_t h;
#ifndef VDEC_HOST_MOCK
        while (!g_stop && s.open && s.in_flight > 0) {
            struct pollfd pfd = { fd, POLLIN, 0 };
            int pr = poll(&pfd, 1, 2);
            if (pr > 0) break;
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if ((r = drain(&s, 1000, 0)) != VDEC_OK) goto out;
        }
        if (g_stop) break;
#endif
        r = vdec_recv_msg(fd, &h, rx, RX_CAP);
        if (r == VDEC_E_EOF) { r = VDEC_OK; break; }
        if (r) break; /* malformed/oversized: drop connection */
        s.seq = h.seq;
        switch (h.type) {
        case VDEC_MSG_OPEN:   r = handle_open(&s, rx, h.len); break;
        case VDEC_MSG_DECODE: r = handle_decode(&s, rx, h.len); break;
        case VDEC_MSG_FLUSH:
            if (!s.open) { r = send_status(&s, VDEC_MSG_ERROR, VDEC_E_STATE); break; }
            r = be_flush(&s);
            if (!r) r = vdec_send_msg(fd, VDEC_MSG_FLUSH_DONE, s.seq, NULL, 0, NULL, 0);
            break;
        case VDEC_MSG_CLOSE:
            if (s.open) { be_close(&s); s.open = 0; }
            r = vdec_send_msg(fd, VDEC_MSG_CLOSE_OK, s.seq, NULL, 0, NULL, 0);
            break;
        default: r = VDEC_E_PROTO; break; /* server->client types from a client */
        }
        if (r) break;
    }
out:
    if (s.open) {
#ifndef VDEC_HOST_MOCK
        fprintf(stderr, "vdec_helper: CLOSE codec=%u %ux%u frames=%u\n",
                s.codec, s.width, s.height, s.frames_sent);
#endif
        be_close(&s);
    }
    free(rx); free(s.annexb); free(s.frame);
    return r;
}

#ifndef VDEC_HELPER_NO_MAIN
static volatile sig_atomic_t g_chld;
static void on_sig(int s) { (void)s; g_stop = 1; }
static void on_chld(int s) { (void)s; g_chld = 1; }

static int peer_ok(int fd, long allow_uid) {
    struct ucred uc;
    socklen_t l = sizeof(uc);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &l) != 0) return 0;
    return uc.uid == 0 || uc.uid == getuid() || uc.uid == geteuid() ||
           (allow_uid >= 0 && (long)uc.uid == allow_uid);
}

static void reap_children(pid_t *children, int *nchildren, int wait_for_slot) {
    int i;
    g_chld = 0;
    for (;;) {
        int flags = (wait_for_slot && *nchildren >= VDEC_MAX_CLIENTS && !g_stop) ? 0 : WNOHANG;
        pid_t p = waitpid(-1, NULL, flags);
        if (p <= 0) break;
        for (i = 0; i < *nchildren; i++) {
            if (children[i] == p) {
                children[i] = children[--(*nchildren)];
                break;
            }
        }
        if (wait_for_slot && *nchildren < VDEC_MAX_CLIENTS) wait_for_slot = 0;
    }
}

static int run_yuv_selftest(void) {
    /* Golden-vector checks for NV12 & I420 -> BGRA across BT.601/BT.709 limited/full,
     * non-multiple-of-16 widths and padded strides, plus NEON == scalar bit-exactness. */
    static const struct {
        int mode;
        uint8_t y, u, v;
        uint8_t eb, eg, er;
    } vecs[] = {
        /* BT.601 limited: black, white, pure red, pure blue */
        { VDEC_COLOR_BT601_LIMITED,  16, 128, 128,   0,   0,   0 },
        { VDEC_COLOR_BT601_LIMITED, 235, 128, 128, 255, 255, 255 },
        { VDEC_COLOR_BT601_LIMITED,  81,  90, 240,   0,   0, 255 },
        { VDEC_COLOR_BT601_LIMITED,  41, 240, 110, 255,   0,   0 },
        /* BT.709 limited: black, white, pure red, pure blue */
        { VDEC_COLOR_BT709_LIMITED,  16, 128, 128,   0,   0,   0 },
        { VDEC_COLOR_BT709_LIMITED, 235, 128, 128, 255, 255, 255 },
        { VDEC_COLOR_BT709_LIMITED,  63, 102, 240,   0,   1, 255 },
        { VDEC_COLOR_BT709_LIMITED,  32, 240, 118, 255,   0,   1 },
        /* Full-range black & white */
        { VDEC_COLOR_BT601_FULL,      0, 128, 128,   0,   0,   0 },
        { VDEC_COLOR_BT601_FULL,    255, 128, 128, 255, 255, 255 },
        { VDEC_COLOR_BT709_FULL,      0, 128, 128,   0,   0,   0 },
        { VDEC_COLOR_BT709_FULL,    255, 128, 128, 255, 255, 255 },
    };
    int checks = 0, fails = 0;
    size_t k;
    for (k = 0; k < sizeof(vecs) / sizeof(vecs[0]); k++) {
        uint8_t y[20 * 4], uv[20 * 2], out[18 * 4 * 4], ref[18 * 4 * 4];
        memset(y, vecs[k].y, sizeof(y));
        for (size_t i = 0; i < sizeof(uv); i += 2) { uv[i] = vecs[k].u; uv[i + 1] = vecs[k].v; }
        vdec_yuv420_to_bgra(y, uv, 20, 20, 0, NULL, 18, 4, vecs[k].mode, out);
        vdec_yuv420_to_bgra_scalar(y, uv, 20, 20, 0, NULL, 18, 4, vecs[k].mode, ref);
        checks++;
        if (memcmp(out, ref, sizeof(out)) != 0) {
            fprintf(stderr, "selftest: NEON/scalar mismatch on vec %zu\n", k);
            fails++;
        }
        checks++;
        if (abs((int)out[0] - (int)vecs[k].eb) > 1 ||
            abs((int)out[1] - (int)vecs[k].eg) > 1 ||
            abs((int)out[2] - (int)vecs[k].er) > 1 ||
            out[3] != 255u) {
            fprintf(stderr, "selftest: vec %zu got BGRA=(%u,%u,%u,%u) want (%u,%u,%u,255)\n",
                    k, out[0], out[1], out[2], out[3], vecs[k].eb, vecs[k].eg, vecs[k].er);
            fails++;
        }
    }
    /* Ramp pattern covering both NV12 and I420 planar across 4 modes and tail widths (34x6). */
    for (int mode = 0; mode < 4; mode++) {
        for (int planar = 0; planar <= 1; planar++) {
            uint32_t w = 34, h = 6, ys = 48, uvs = planar ? 24 : 48;
            uint8_t y[48 * 6], u[48 * 3], v[24 * 3], out[34 * 6 * 4], ref[34 * 6 * 4];
            for (uint32_t i = 0; i < sizeof(y); i++) y[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
            for (uint32_t i = 0; i < sizeof(u); i++) u[i] = (uint8_t)((i * 53u + 29u) & 0xFFu);
            for (uint32_t i = 0; i < sizeof(v); i++) v[i] = (uint8_t)((i * 71u + 97u) & 0xFFu);
            vdec_yuv420_to_bgra(y, u, ys, uvs, planar, planar ? v : NULL, w, h, mode, out);
            vdec_yuv420_to_bgra_scalar(y, u, ys, uvs, planar, planar ? v : NULL, w, h, mode, ref);
            checks++;
            if (memcmp(out, ref, sizeof(out)) != 0) {
                fprintf(stderr, "selftest: ramp mismatch mode=%d planar=%d\n", mode, planar);
                fails++;
            }
        }
    }
    printf("vdec_helper selftest: %d checks, %d failures (neon=%d)\n",
           checks, fails,
#ifdef VDEC_HAVE_NEON
           1
#else
           0
#endif
    );
    return fails ? 1 : 0;
}

int main(int argc, char **argv) {
    const char *path = NULL;
    long allow_uid = -1;
    struct sockaddr_un sa;
    struct sigaction act, chld_act;
    pid_t children[VDEC_MAX_CLIENTS];
    int nchildren = 0;
    int i, lfd;
    for (i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "--socket") || !strcmp(argv[i], "--serve")) && i + 1 < argc)
            path = argv[++i];
        else if (!strcmp(argv[i], "--allow-uid") && i + 1 < argc)
            allow_uid = strtol(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--selftest"))
            return run_yuv_selftest();
        else {
            fprintf(stderr, "usage: %s (--socket|--serve) PATH [--allow-uid UID] | --selftest\n", argv[0]);
            return 2;
        }
    }
    if (!path || strlen(path) >= sizeof(sa.sun_path)) { fprintf(stderr, "vdec_helper: bad --socket/--serve\n"); return 2; }
    memset(&act, 0, sizeof(act));
    act.sa_handler = on_sig; /* no SA_RESTART: accept/recv return EINTR */
    sigaction(SIGINT, &act, NULL); sigaction(SIGTERM, &act, NULL); sigaction(SIGHUP, &act, NULL);
    memset(&chld_act, 0, sizeof(chld_act));
    chld_act.sa_handler = on_chld;
    chld_act.sa_flags = SA_NOCLDSTOP;
    sigaction(SIGCHLD, &chld_act, NULL);
    signal(SIGPIPE, SIG_IGN);
    lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, path);
    if (path[0] != '@') unlink(path); else sa.sun_path[0] = 0;
    if (bind(lfd, (struct sockaddr *)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + (path[0] == '@' ? 0 : 1))) != 0 ||
        (path[0] != '@' && chmod(path, 0600) != 0) ||
        listen(lfd, 16) != 0) { perror("bind/listen"); close(lfd); return 1; }
    fprintf(stderr, "vdec_helper: listening on %s\n", path);
    while (!g_stop) {
        int cfd;
        reap_children(children, &nchildren, 0);
        cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        if (!peer_ok(cfd, allow_uid)) {
            fprintf(stderr, "vdec_helper: peer rejected\n");
            close(cfd);
            continue;
        }
        reap_children(children, &nchildren, 1);
        if (g_stop) { close(cfd); break; }
        {
            pid_t pid = fork();
            if (pid == 0) {
                int rc;
                close(lfd);
                signal(SIGCHLD, SIG_DFL);
                rc = vdec_helper_serve_fd(cfd);
                close(cfd);
                _exit(rc == VDEC_OK ? 0 : 1);
            } else if (pid > 0) {
                close(cfd);
                if (nchildren < VDEC_MAX_CLIENTS) children[nchildren++] = pid;
            } else {
                /* Fork failed: fall back to serving this connection inline. */
                (void)vdec_helper_serve_fd(cfd);
                close(cfd);
            }
        }
    }
    close(lfd);
    if (path[0] != '@') unlink(path);
    for (i = 0; i < nchildren; i++) kill(children[i], SIGTERM);
    for (i = 0; i < nchildren; i++) {
        while (waitpid(children[i], NULL, 0) < 0 && errno == EINTR) {}
    }
    fprintf(stderr, "vdec_helper: exit\n");
    return 0;
}
#endif
