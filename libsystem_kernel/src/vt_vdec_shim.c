/*
 * vt_vdec_shim.c - guest VideoToolbox decode shim over IWVD v1 (vdec_bridge).
 * Freestanding C11; see vt_vdec_shim.h.
 */
#include "vt_vdec_shim.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include "linux.h"
typedef struct { int fd; short events, revents; } vv_pollfd_t;
typedef struct { long sec, nsec; } vv_timespec_t;
/* 1 if fd has data (or EOF/error) within timeout_ms, else 0. */
static int vv_readable(int fd, int timeout_ms) {
    vv_pollfd_t p = { fd, 1 /* POLLIN */, 0 };
    vv_timespec_t ts = { timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000L };
    long r;
    do { r = sys5(SYS_ppoll, &p, 1, &ts, 0, 0); } while (r == -4 /* EINTR */);
    return r != 0;
}
static int vv_sock_exists(const char *path) {
    if (!path || !path[0]) return 0;
    if (path[0] == '@') return 1;
    return sys4(SYS_faccessat, AT_FDCWD, (long)path, 0 /* F_OK */, 0) == 0;
}
#else
#include <poll.h>
#include <unistd.h>
static int vv_readable(int fd, int timeout_ms) {
    struct pollfd p = { fd, POLLIN, 0 };
    int r;
    do { r = poll(&p, 1, timeout_ms); } while (r < 0);
    return r != 0;
}
static int vv_sock_exists(const char *path) {
    if (!path || !path[0]) return 0;
    if (path[0] == '@') return 1;
    return access(path, F_OK) == 0;
}
#endif

static void vv_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (n >= 16u && (((uintptr_t)d & 7u) == ((uintptr_t)s & 7u))) {
        while (((uintptr_t)d & 7u) && n) { *d++ = *s++; n--; }
        uint64_t *d64 = (uint64_t *)d;
        const uint64_t *s64 = (const uint64_t *)s;
        while (n >= 32u) {
            d64[0] = s64[0]; d64[1] = s64[1];
            d64[2] = s64[2]; d64[3] = s64[3];
            d64 += 4; s64 += 4; n -= 32u;
        }
        while (n >= 8u) { *d64++ = *s64++; n -= 8u; }
        d = (uint8_t *)d64;
        s = (const uint8_t *)s64;
    }
    while (n--) *d++ = *s++;
}

static void vv_memset(void *dst, uint8_t v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

static int vv_memeq(const uint8_t *a, const uint8_t *b, size_t n) {
    while (n--) if (*a++ != *b++) return 0;
    return 1;
}

static int vv_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* ------------------------------------------------------------------ */
/* Pure helpers                                                        */
/* ------------------------------------------------------------------ */

uint32_t vt_vdec_codec_for_subtype(uint32_t subtype) {
    if (subtype == VT_FOURCC_AVC1) return VDEC_CODEC_H264;
    if (subtype == VT_FOURCC_HVC1 || subtype == VT_FOURCC_HEV1) return VDEC_CODEC_HEVC;
    return 0;
}

int vt_vdec_config_nal_len(uint32_t codec, const uint8_t *cfg, size_t n) {
    uint32_t v;
    if (!cfg) return VDEC_E_ARG;
    if (codec == VDEC_CODEC_H264) {
        if (n < 7 || cfg[0] != 1) return VDEC_E_PROTO;
        v = (cfg[4] & 3u) + 1u;
    } else if (codec == VDEC_CODEC_HEVC) {
        if (n < 23 || cfg[0] != 1) return VDEC_E_PROTO;
        v = (cfg[21] & 3u) + 1u;
    } else {
        return VDEC_E_CODEC;
    }
    if (v == 3) return VDEC_E_PROTO;
    return (int)v;
}

int64_t vt_vdec_cmtime_to_us(const vt_cmtime_t *t) {
    int64_t q, r;
    if (!t || !(t->flags & 1u) || (t->flags & 0x1Cu) || t->timescale <= 0) return INT64_MIN;
    q = t->value / t->timescale;
    r = t->value % t->timescale;
    if (q > INT64_MAX / 1000000 || q < -(INT64_MAX / 1000000)) return INT64_MIN;
    return q * 1000000 + (r * 1000000) / t->timescale;
}

uint32_t vt_vdec_wire_fmt_for_cv(uint32_t cvfmt) {
    if (cvfmt == 0 || cvfmt == VT_CV_BGRA) return VDEC_FMT_BGRA;
    if (cvfmt == VT_CV_420V || cvfmt == VT_CV_420F) return VDEC_FMT_NV12;
    return 0;
}

int32_t vt_vdec_status_from_bridge(int r) {
    switch (r) {
    case VDEC_OK: return VT_OK;
    case VDEC_E_UNAVAILABLE: return kVT_CouldNotFindVideoDecoderErr;
    case VDEC_E_ARG: return kVT_ParameterErr;
    case VDEC_E_CODEC: return kVT_VideoDecoderUnsupportedDataFormatErr;
    case VDEC_E_STATE: return kVT_InvalidSessionErr;
    default: return kVT_VideoDecoderMalfunctionErr;
    }
}

/* ------------------------------------------------------------------ */
/* Session                                                             */
/* ------------------------------------------------------------------ */

static int ops_ok(const vt_vdec_ops_t *o) {
    return o && o->fmt_subtype && o->fmt_dims && o->fmt_config && o->sbuf_au && o->sbuf_times &&
           o->pb_create && o->pb_lock && o->pb_unlock && o->pb_plane_base && o->pb_plane_bpr &&
           o->pb_release;
}

static int read_format(const vt_vdec_ops_t *o, const void *fmt, uint32_t *codec, uint32_t *w,
                       uint32_t *h, uint8_t *cfg, uint32_t *cfg_len, uint32_t *nls) {
    int32_t iw = 0, ih = 0;
    int n, l;
    if (!fmt) return kVT_ParameterErr;
    *codec = vt_vdec_codec_for_subtype(o->fmt_subtype(o->ctx, fmt));
    if (!*codec) return kVT_CouldNotFindVideoDecoderErr;
    if (o->fmt_dims(o->ctx, fmt, &iw, &ih) || iw <= 0 || ih <= 0 ||
        (uint32_t)iw > VDEC_MAX_DIM || (uint32_t)ih > VDEC_MAX_DIM)
        return kVT_VideoDecoderUnsupportedDataFormatErr;
    n = o->fmt_config(o->ctx, fmt, *codec, cfg, VDEC_MAX_EXTRADATA);
    if (n <= 0 || (uint32_t)n > VDEC_MAX_EXTRADATA) return kVT_VideoDecoderBadDataErr;
    l = vt_vdec_config_nal_len(*codec, cfg, (size_t)n);
    if (l < 0) return kVT_VideoDecoderBadDataErr;
    *w = (uint32_t)iw; *h = (uint32_t)ih;
    *cfg_len = (uint32_t)n; *nls = (uint32_t)l;
    return VT_OK;
}

static void release_pending_block(const vt_vdec_ops_t *o, void *blk) {
    if (blk && o && o->block_release) o->block_release(o->ctx, blk);
}

static void invoke_output_block(void *blk, int multi, int32_t status, uint32_t info,
                                void *pb, vt_cmtime_t pts, vt_cmtime_t dur) {
    if (!blk) return;
    if (multi) {
        vt_multi_image_handler_block_t *mb = (vt_multi_image_handler_block_t *)blk;
        if (mb->invoke) mb->invoke(mb, status, info, pb, NULL, pts, dur);
    } else {
        vt_output_handler_block_t *sb = (vt_output_handler_block_t *)blk;
        if (sb->invoke) sb->invoke(sb, status, info, pb, pts, dur);
    }
}

int32_t vt_vdec_session_init(vt_vdec_session_t *s, const vt_vdec_ops_t *ops, const char *sock_path,
                             const void *fmt, uint32_t cv_fmt, const void *pb_attrs,
                             const vt_output_record_t *out, uint32_t depth,
                             uint8_t *rx, size_t rx_cap, uint8_t *tx, size_t tx_cap) {
    vdec_open_t op;
    int32_t st;
    int r;
    if (!s) return kVT_ParameterErr;
    vv_memset(s, 0, sizeof(*s));
    s->cli.fd = -1;
    if (!sock_path || !sock_path[0]) return kVT_CouldNotFindVideoDecoderErr;
    if (!ops_ok(ops) || !rx || !tx ||
        rx_cap < VDEC_FRAME_FIXED + 64u || tx_cap < VDEC_OPEN_FIXED + VDEC_MAX_EXTRADATA)
        return kVT_ParameterErr;
    if (cv_fmt == 0 && pb_attrs && ops->dest_attrs_pixel_format) {
        uint32_t req_fmt = ops->dest_attrs_pixel_format(ops->ctx, pb_attrs);
        if (req_fmt) cv_fmt = req_fmt;
    }
    s->wire_fmt = vt_vdec_wire_fmt_for_cv(cv_fmt);
    if (!s->wire_fmt) return kVT_VideoDecoderUnsupportedDataFormatErr;
    s->cv_fmt = s->wire_fmt == VDEC_FMT_BGRA ? VT_CV_BGRA : (cv_fmt == VT_CV_420F ? VT_CV_420F : VT_CV_420V);
    s->ops = ops;
    if (out) s->out = *out;
    s->pb_attrs = pb_attrs;
    s->rx = rx; s->rx_cap = rx_cap; s->tx = tx; s->tx_cap = tx_cap;
    s->depth = depth ? depth : VT_VDEC_DEFAULT_DEPTH;
    if (s->depth >= VT_VDEC_PENDING) s->depth = VT_VDEC_PENDING - 1u;
    st = read_format(ops, fmt, &s->codec, &s->width, &s->height, s->config, &s->config_len,
                     &s->nal_len_size);
    if (st) return st;
    r = vdec_client_connect(&s->cli, sock_path);
    if (r) { s->cli.fd = -1; return kVT_CouldNotFindVideoDecoderErr; }
    op.codec = s->codec; op.width = s->width; op.height = s->height; op.out_fmt = s->wire_fmt;
    op.nal_len_size = s->nal_len_size; op.extradata_len = s->config_len; op.extradata = s->config;
    r = vdec_client_open(&s->cli, &op, tx, tx_cap);
    if (r) {
        vdec_client_shutdown(&s->cli);
        /* Helper refused the stream: let VT fall back like a missing decoder. */
        return kVT_CouldNotFindVideoDecoderErr;
    }
    if (pb_attrs && ops->cf_retain && ops->cf_release) {
        (void)ops->cf_retain(ops->ctx, pb_attrs);
        s->pb_attrs_retained = 1;
    }
    if (ops->pb_pool_create && ops->pb_pool_alloc && ops->pb_pool_release) {
        void *pool = NULL;
        if (ops->pb_pool_create(ops->ctx, s->width, s->height, s->cv_fmt,
                                VT_VDEC_POOL_MIN_BUFFERS, s->pb_attrs, &pool) == 0 && pool) {
            s->pb_pool = pool;
            s->pool_w = s->width;
            s->pool_h = s->height;
        }
    }
    s->valid = 1;
    return VT_OK;
}

static vt_vdec_pending_t *pend_take(vt_vdec_session_t *s, int64_t pts_us) {
    vt_vdec_pending_t *best = NULL;
    uint32_t i;
    for (i = 0; i < VT_VDEC_PENDING; i++) {
        vt_vdec_pending_t *p = &s->pend[i];
        if (!p->used) continue;
        if (p->pts_us == pts_us) return p;
        if (!best || (int32_t)(p->order - best->order) < 0) best = p;
    }
    return best;
}

static void deliver(vt_vdec_session_t *s, vt_vdec_pending_t *p, int32_t status, void *pb) {
    vt_vdec_pending_t e;
    vt_cmtime_t zero;
    uint32_t info = VT_INFO_ASYNC | (pb ? 0u : VT_INFO_FRAME_DROPPED);
    vv_memset(&zero, 0, sizeof(zero));
    if (p) {
        e = *p;
        p->used = 0;
        p->output_block = NULL;
        p->block_multi = 0;
        if (s->inflight) s->inflight--;
    } else {
        vv_memset(&e, 0, sizeof(e));
        e.pts = zero;
        e.dur = zero;
    }
    if (e.output_block) {
        invoke_output_block(e.output_block, (int)e.block_multi, status, info, pb, e.pts, e.dur);
        release_pending_block(s->ops, e.output_block);
    } else if (s->out.cb) {
        s->out.cb(s->out.refcon, e.source_refcon, status, info, pb, e.pts, e.dur);
    }
}

static void copy_plane(uint8_t *dst, size_t dbpr, const uint8_t *src, size_t sbpr,
                       size_t row, size_t rows) {
    size_t y, n = row;
    if (n > dbpr) n = dbpr;
    if (n > sbpr) n = sbpr;
    for (y = 0; y < rows; y++) vv_memcpy(dst + y * dbpr, src + y * sbpr, n);
}

static int32_t alloc_pixbuf(vt_vdec_session_t *s, uint32_t w, uint32_t h, void **pb) {
    const vt_vdec_ops_t *o = s->ops;
    if (o->pb_pool_create && o->pb_pool_alloc && o->pb_pool_release) {
        if (!s->pb_pool || s->pool_w != w || s->pool_h != h) {
            void *pool = NULL;
            if (s->pb_pool) {
                o->pb_pool_release(o->ctx, s->pb_pool);
                s->pb_pool = NULL;
                s->pool_w = s->pool_h = 0;
            }
            if (o->pb_pool_create(o->ctx, w, h, s->cv_fmt, VT_VDEC_POOL_MIN_BUFFERS,
                                  s->pb_attrs, &pool) == 0 && pool) {
                s->pb_pool = pool;
                s->pool_w = w;
                s->pool_h = h;
            }
        }
        if (s->pb_pool) return o->pb_pool_alloc(o->ctx, s->pb_pool, pb);
    }
    return o->pb_create(o->ctx, w, h, s->cv_fmt, s->pb_attrs, pb);
}

static int32_t build_pixbuf(vt_vdec_session_t *s, const vdec_frame_t *f, void **out) {
    const vt_vdec_ops_t *o = s->ops;
    void *pb = NULL;
    uint8_t *b0, *b1;
    int32_t st;
    *out = NULL;
    if (f->fmt != s->wire_fmt) return kVT_VideoDecoderMalfunctionErr;
    st = alloc_pixbuf(s, f->width, f->height, &pb);
    if (st || !pb) return kVT_AllocationFailedErr;
    if (o->pb_lock(o->ctx, pb)) { o->pb_release(o->ctx, pb); return kVT_AllocationFailedErr; }
    b0 = (uint8_t *)o->pb_plane_base(o->ctx, pb, 0);
    if (!b0) goto fail;
    if (f->fmt == VDEC_FMT_BGRA) {
        copy_plane(b0, o->pb_plane_bpr(o->ctx, pb, 0), f->data, f->stride,
                   (size_t)f->width * 4u, f->height);
    } else {
        b1 = (uint8_t *)o->pb_plane_base(o->ctx, pb, 1);
        if (!b1) goto fail;
        copy_plane(b0, o->pb_plane_bpr(o->ctx, pb, 0), f->data, f->stride, f->width, f->height);
        copy_plane(b1, o->pb_plane_bpr(o->ctx, pb, 1), f->data + f->uv_offset, f->stride,
                   ((size_t)f->width + 1u) & ~(size_t)1u, (f->height + 1u) / 2u);
    }
    (void)o->pb_unlock(o->ctx, pb);
    *out = pb;
    return VT_OK;
fail:
    (void)o->pb_unlock(o->ctx, pb);
    o->pb_release(o->ctx, pb);
    return kVT_AllocationFailedErr;
}

static void fail_all(vt_vdec_session_t *s, int32_t status) {
    uint32_t i;
    for (i = 0; i < VT_VDEC_PENDING; i++)
        if (s->pend[i].used) deliver(s, &s->pend[i], status, NULL);
    s->inflight = 0;
}

static void dead(vt_vdec_session_t *s) {
    s->valid = 0;
    vdec_client_shutdown(&s->cli);
    fail_all(s, kVT_VideoDecoderMalfunctionErr);
}

/* Handles one server message. Returns its type, or <0 after tearing down. */
static int pump(vt_vdec_session_t *s, int deliver_frames) {
    vdec_frame_t f;
    int32_t status = 0;
    void *pb;
    int t = vdec_client_next(&s->cli, s->rx, s->rx_cap, &f, &status);
    if (t < 0) { dead(s); return t; }
    if (t == (int)VDEC_MSG_FRAME) {
        vt_vdec_pending_t *p = pend_take(s, f.pts);
        if (!deliver_frames) {
            if (p) {
                void *blk = p->output_block;
                p->output_block = NULL;
                p->block_multi = 0;
                p->used = 0;
                if (s->inflight) s->inflight--;
                release_pending_block(s->ops, blk);
            }
            return t;
        }
        status = build_pixbuf(s, &f, &pb);
        deliver(s, p, status, pb);
        if (pb) { s->frames_out++; s->ops->pb_release(s->ops->ctx, pb); }
        else s->errors++;
    } else if (t == (int)VDEC_MSG_ERROR) {
        s->errors++;
        deliver(s, pend_take(s, INT64_MIN), kVT_VideoDecoderBadDataErr, NULL);
    }
    return t;
}

static int32_t session_decode_common(vt_vdec_session_t *s, const void *sbuf, uint32_t flags,
                                     void *source_refcon, void *output_block, int multi_image,
                                     uint32_t *info_out) {
    /* Frames are always delivered asynchronously (MediaCodec pipelining). */
    (void)flags;
    const vt_vdec_ops_t *o;
    vt_vdec_pending_t *slot = NULL;
    void *copied_block = NULL;
    vdec_decode_t d;
    vt_cmtime_t pts, dur;
    long n;
    int64_t us;
    uint32_t i;
    int r;
    if (info_out) *info_out = 0;
    if (!s || !s->valid) return kVT_InvalidSessionErr;
    if (!sbuf) return kVT_ParameterErr;
    if (!output_block && !s->out.cb) return kVT_ParameterErr;
    o = s->ops;
    n = o->sbuf_au(o->ctx, sbuf, s->tx, s->tx_cap < VDEC_MAX_AU ? s->tx_cap : VDEC_MAX_AU);
    if (n <= 0) return kVT_VideoDecoderBadDataErr;
    if (output_block) {
        copied_block = o->block_copy ? o->block_copy(o->ctx, output_block) : output_block;
        if (!copied_block) return kVT_AllocationFailedErr;
    }
    vv_memset(&pts, 0, sizeof(pts)); vv_memset(&dur, 0, sizeof(dur));
    o->sbuf_times(o->ctx, sbuf, &pts, &dur);
    us = vt_vdec_cmtime_to_us(&pts);
    if (us == INT64_MIN) us = s->synth_pts;
    s->synth_pts = us + 1;
    /* Pending ring full: wait for output; if the decoder swallowed AUs, reap the oldest. */
    for (;;) {
        for (i = 0; i < VT_VDEC_PENDING && !slot; i++) if (!s->pend[i].used) slot = &s->pend[i];
        if (slot) break;
        if (vv_readable(s->cli.fd, VT_VDEC_STALL_MS)) {
            if (pump(s, 1) < 0) {
                release_pending_block(o, copied_block);
                return kVT_VideoDecoderMalfunctionErr;
            }
        } else {
            deliver(s, pend_take(s, INT64_MIN), VT_OK, NULL);
        }
    }
    for (i = 0; i < VT_VDEC_PENDING; i++)
        if (s->pend[i].used && s->pend[i].pts_us == us) { us = s->synth_pts++; i = (uint32_t)-1; }
    slot->pts_us = us; slot->pts = pts; slot->dur = dur;
    slot->source_refcon = source_refcon;
    slot->output_block = copied_block;
    slot->block_multi = multi_image ? 1u : 0u;
    slot->order = s->next_order++;
    slot->used = 1;
    s->inflight++;
    d.pts = us; d.au = s->tx; d.au_len = (uint32_t)n;
    d.flags = (o->sbuf_is_sync && o->sbuf_is_sync(o->ctx, sbuf)) ? VDEC_FLAG_KEYFRAME : 0u;
    r = vdec_client_decode(&s->cli, &d);
    if (r) {
        slot->used = 0;
        slot->output_block = NULL;
        slot->block_multi = 0;
        s->inflight--;
        release_pending_block(o, copied_block);
        dead(s);
        return vt_vdec_status_from_bridge(r);
    }
    /* Deliver whatever is ready; wait briefly only beyond the configured depth. */
    while (vv_readable(s->cli.fd, s->inflight > s->depth ? VT_VDEC_DEPTH_WAIT_MS : 0))
        if (pump(s, 1) < 0) return kVT_VideoDecoderMalfunctionErr;
    if (info_out) *info_out = VT_INFO_ASYNC;
    return VT_OK;
}

int32_t vt_vdec_session_decode(vt_vdec_session_t *s, const void *sbuf, uint32_t flags,
                               void *source_refcon, uint32_t *info_out) {
    return session_decode_common(s, sbuf, flags, source_refcon, NULL, 0, info_out);
}

int32_t vt_vdec_session_decode_block(vt_vdec_session_t *s, const void *sbuf, uint32_t flags,
                                     void *output_block, int multi_image, uint32_t *info_out) {
    if (!output_block) return kVT_ParameterErr;
    return session_decode_common(s, sbuf, flags, NULL, output_block, multi_image, info_out);
}

int32_t vt_vdec_session_wait(vt_vdec_session_t *s) {
    int r, t;
    if (!s || !s->valid) return kVT_InvalidSessionErr;
    if ((r = vdec_client_flush(&s->cli))) { dead(s); return vt_vdec_status_from_bridge(r); }
    do {
        t = pump(s, 1);
        if (t < 0) return kVT_VideoDecoderMalfunctionErr;
    } while (t != (int)VDEC_MSG_FLUSH_DONE);
    /* Anything still pending was swallowed by the decoder. */
    fail_all(s, VT_OK);
    return VT_OK;
}

int vt_vdec_session_can_accept(vt_vdec_session_t *s, const void *fmt) {
    uint8_t cfg[VDEC_MAX_EXTRADATA];
    uint32_t codec, w, h, len, nls;
    if (!s || !s->valid) return 0;
    if (read_format(s->ops, fmt, &codec, &w, &h, cfg, &len, &nls)) return 0;
    return codec == s->codec && w == s->width && h == s->height && nls == s->nal_len_size &&
           len == s->config_len && vv_memeq(cfg, s->config, len);
}

void vt_vdec_session_invalidate(vt_vdec_session_t *s) {
    int t;
    if (!s) return;
    if (s->valid && vdec_client_close(&s->cli) == VDEC_OK) {
        do { t = pump(s, 0); } while (t >= 0 && t != (int)VDEC_MSG_CLOSE_OK);
    }
    s->valid = 0;
    vdec_client_shutdown(&s->cli);
    for (t = 0; t < (int)VT_VDEC_PENDING; t++) {
        if (s->pend[t].used && s->pend[t].output_block)
            release_pending_block(s->ops, s->pend[t].output_block);
        s->pend[t].output_block = NULL;
        s->pend[t].block_multi = 0;
        s->pend[t].used = 0;
    }
    s->inflight = 0;
    if (s->pb_pool && s->ops && s->ops->pb_pool_release) {
        s->ops->pb_pool_release(s->ops->ctx, s->pb_pool);
        s->pb_pool = NULL;
        s->pool_w = s->pool_h = 0;
    }
    if (s->pb_attrs_retained && s->pb_attrs && s->ops && s->ops->cf_release) {
        s->ops->cf_release(s->ops->ctx, s->pb_attrs);
        s->pb_attrs_retained = 0;
    }
    s->pb_attrs = NULL;
}

/* ------------------------------------------------------------------ */
/* VideoToolbox-signature frontend (CF-safe handle + zombie table)     */
/* ------------------------------------------------------------------ */

enum {
    VT_SLOT_FREE         = 0,
    VT_SLOT_RESERVING    = 1,
    VT_SLOT_ACTIVE       = 2,
    VT_SLOT_INVALIDATING = 3,
    VT_SLOT_ZOMBIE       = 4
};

typedef struct {
    vt_vdec_session_t s;
    const vt_vdec_ops_t *ops;
    void *handle; /* CFMutableDataRef (with extra retain) or fallback raw ptr */
    uint8_t *rx, *tx;
    size_t rx_cap, tx_cap;
    int cf_backed;
    int state;
} vt_slot_t;

static vt_slot_t g_vt_slots[VT_VDEC_MAX_SESSIONS];
static const vt_vdec_ops_t *g_vt_ops;
static const char *g_vt_sock;
static uint32_t g_vt_cvfmt;

static void slot_free_bufs(vt_slot_t *sl) {
    const vt_vdec_ops_t *o = sl->ops ? sl->ops : g_vt_ops;
    if (sl->rx && o && o->mem_free) o->mem_free(o->ctx, sl->rx, sl->rx_cap);
    if (sl->tx && o && o->mem_free) o->mem_free(o->ctx, sl->tx, sl->tx_cap);
    sl->rx = sl->tx = NULL;
    sl->rx_cap = sl->tx_cap = 0;
}

static void slot_release_unused(vt_slot_t *sl) {
    slot_free_bufs(sl);
    __atomic_store_n(&sl->handle, NULL, __ATOMIC_RELEASE);
    sl->cf_backed = 0;
    sl->ops = NULL;
    __atomic_store_n(&sl->state, VT_SLOT_FREE, __ATOMIC_RELEASE);
}

void vt_vdec_frontend_reap(void) {
    uint32_t i;
    for (i = 0; i < VT_VDEC_MAX_SESSIONS; i++) {
        vt_slot_t *sl = &g_vt_slots[i];
        int st = __atomic_load_n(&sl->state, __ATOMIC_ACQUIRE);
        const vt_vdec_ops_t *o;
        void *h;
        if (st != VT_SLOT_ZOMBIE && st != VT_SLOT_ACTIVE) continue;
        h = __atomic_load_n(&sl->handle, __ATOMIC_ACQUIRE);
        o = sl->ops;
        if (!sl->cf_backed || !h || !o || !o->cf_retain_count || !o->cf_release) continue;
        /* Only our table's extra retain remains: caller dropped all references. */
        if (o->cf_retain_count(o->ctx, h) != 1) continue;
        if (st == VT_SLOT_ZOMBIE) {
            int expect = VT_SLOT_ZOMBIE;
            if (!__atomic_compare_exchange_n(&sl->state, &expect, VT_SLOT_RESERVING, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                continue;
            __atomic_store_n(&sl->handle, NULL, __ATOMIC_RELEASE);
            o->cf_release(o->ctx, h);
            sl->cf_backed = 0;
            sl->ops = NULL;
            __atomic_store_n(&sl->state, VT_SLOT_FREE, __ATOMIC_RELEASE);
        } else {
            /* Caller called CFRelease without VTDecompressionSessionInvalidate. */
            int expect = VT_SLOT_ACTIVE;
            if (!__atomic_compare_exchange_n(&sl->state, &expect, VT_SLOT_RESERVING, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                continue;
            __atomic_store_n(&sl->handle, NULL, __ATOMIC_RELEASE);
            vt_vdec_session_invalidate(&sl->s);
            slot_free_bufs(sl);
            o->cf_release(o->ctx, h);
            sl->cf_backed = 0;
            sl->ops = NULL;
            __atomic_store_n(&sl->state, VT_SLOT_FREE, __ATOMIC_RELEASE);
        }
    }
}

void vt_vdec_frontend_setup(const vt_vdec_ops_t *ops, const char *sock_path, uint32_t cv_fmt) {
    vt_vdec_frontend_reap();
    g_vt_ops = ops;
    g_vt_sock = sock_path;
    g_vt_cvfmt = cv_fmt;
}

int vt_vdec_probe_helper(const char *sock_path) {
    vdec_client_t cli;
    if (!sock_path || !sock_path[0]) return 0;
    if (vdec_client_connect(&cli, sock_path) != VDEC_OK) return 0;
    vdec_client_shutdown(&cli);
    return 1;
}

uint8_t vt_vdec_VTIsHardwareDecodeSupported(uint32_t codec_type) {
    if (vt_vdec_codec_for_subtype(codec_type) == 0) return 0u;
    if (!g_vt_sock || !g_vt_sock[0] || !g_vt_ops) return 0u;
    if (!vv_sock_exists(g_vt_sock)) return 0u;
    return 1u;
}

static vt_slot_t *slot_of_any(const void *h) {
    uint32_t i;
    if (!h) return NULL;
    for (i = 0; i < VT_VDEC_MAX_SESSIONS; i++) {
        void *sh = __atomic_load_n(&g_vt_slots[i].handle, __ATOMIC_ACQUIRE);
        if (sh == h) return &g_vt_slots[i];
    }
    return NULL;
}

static vt_slot_t *slot_of_active(const void *h) {
    vt_slot_t *sl = slot_of_any(h);
    if (!sl) return NULL;
    return __atomic_load_n(&sl->state, __ATOMIC_ACQUIRE) == VT_SLOT_ACTIVE ? sl : NULL;
}

int vt_vdec_is_shim_session(const void *session) {
    return slot_of_any(session) != NULL;
}

static int ops_have_cf_handles(const vt_vdec_ops_t *o) {
    return o && o->cf_handle_create && o->cf_retain && o->cf_release && o->cf_retain_count;
}

int32_t vt_vdec_VTDecompressionSessionCreateWithOptions(void *alloc, const void *fmt,
                                                        const void *decoder_spec,
                                                        const void *dest_attrs,
                                                        const vt_output_record_t *rec,
                                                        const void *options,
                                                        void **session_out) {
    vt_slot_t *sl = NULL;
    int32_t iw = 0, ih = 0, st;
    uint32_t i, slot_idx = 0, req_fmt, eff_fmt;
    size_t fb;
    void *h;
    int cf_backed = 0;
    (void)alloc; (void)decoder_spec; (void)options;
    if (!session_out) return kVT_ParameterErr;
    *session_out = NULL;
    if (!g_vt_sock || !g_vt_sock[0]) return kVT_CouldNotFindVideoDecoderErr;
    if (!g_vt_ops || !g_vt_ops->mem_alloc || !g_vt_ops->mem_free)
        return kVT_CouldNotFindVideoDecoderErr;
    if (!fmt || g_vt_ops->fmt_dims(g_vt_ops->ctx, fmt, &iw, &ih) || iw <= 0 || ih <= 0 ||
        (uint32_t)iw > VDEC_MAX_DIM || (uint32_t)ih > VDEC_MAX_DIM)
        return kVT_VideoDecoderUnsupportedDataFormatErr;
    vt_vdec_frontend_reap();
    for (i = 0; i < VT_VDEC_MAX_SESSIONS && !sl; i++) {
        int expect = VT_SLOT_FREE;
        if (__atomic_compare_exchange_n(&g_vt_slots[i].state, &expect, VT_SLOT_RESERVING, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            sl = &g_vt_slots[i];
            slot_idx = i;
        }
    }
    if (!sl) return kVT_AllocationFailedErr;
    sl->ops = g_vt_ops;
    /* Room for helper strides/padding: (w + 256) x (h + 64) x 4 bytes. */
    fb = ((size_t)iw + 256u) * ((size_t)ih + 64u) * 4u + VDEC_FRAME_FIXED;
    if (fb > VDEC_MAX_PAYLOAD) fb = VDEC_MAX_PAYLOAD;
    sl->rx_cap = fb;
    sl->tx_cap = VDEC_MAX_AU;
    sl->rx = (uint8_t *)g_vt_ops->mem_alloc(g_vt_ops->ctx, sl->rx_cap);
    sl->tx = (uint8_t *)g_vt_ops->mem_alloc(g_vt_ops->ctx, sl->tx_cap);
    if (!sl->rx || !sl->tx) { slot_release_unused(sl); return kVT_AllocationFailedErr; }
    req_fmt = (g_vt_ops->dest_attrs_pixel_format && dest_attrs)
                  ? g_vt_ops->dest_attrs_pixel_format(g_vt_ops->ctx, dest_attrs)
                  : 0u;
    eff_fmt = req_fmt ? req_fmt : g_vt_cvfmt;
    st = vt_vdec_session_init(&sl->s, g_vt_ops, g_vt_sock, fmt, eff_fmt, dest_attrs, rec, 0,
                              sl->rx, sl->rx_cap, sl->tx, sl->tx_cap);
    if (st) { slot_release_unused(sl); return st; }
    if (ops_have_cf_handles(g_vt_ops)) {
        h = g_vt_ops->cf_handle_create(g_vt_ops->ctx, slot_idx);
        if (!h) {
            vt_vdec_session_invalidate(&sl->s);
            slot_release_unused(sl);
            return kVT_AllocationFailedErr;
        }
        /* Extra retain owned by our slot table so guest CFRelease never crashes. */
        (void)g_vt_ops->cf_retain(g_vt_ops->ctx, h);
        cf_backed = 1;
    } else {
        h = sl;
    }
    sl->cf_backed = cf_backed;
    __atomic_store_n(&sl->handle, h, __ATOMIC_RELEASE);
    __atomic_store_n(&sl->state, VT_SLOT_ACTIVE, __ATOMIC_RELEASE);
    *session_out = h;
    return VT_OK;
}

int32_t vt_vdec_VTDecompressionSessionCreate(void *alloc, const void *fmt, const void *decoder_spec,
                                             const void *dest_attrs, const vt_output_record_t *rec,
                                             void **session_out) {
    return vt_vdec_VTDecompressionSessionCreateWithOptions(alloc, fmt, decoder_spec, dest_attrs,
                                                           rec, NULL, session_out);
}

int32_t vt_vdec_VTDecompressionSessionDecodeFrame(void *session, const void *sbuf, uint32_t flags,
                                                  void *source_refcon, uint32_t *info_out) {
    vt_slot_t *sl = slot_of_active(session);
    if (!sl) return kVT_InvalidSessionErr;
    return vt_vdec_session_decode(&sl->s, sbuf, flags, source_refcon, info_out);
}

int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOptions(void *session, const void *sbuf,
                                                             uint32_t flags,
                                                             const void *decode_options,
                                                             void *source_refcon,
                                                             uint32_t *info_out) {
    (void)decode_options;
    return vt_vdec_VTDecompressionSessionDecodeFrame(session, sbuf, flags, source_refcon, info_out);
}

int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(void *session, const void *sbuf,
                                                                   uint32_t flags,
                                                                   uint32_t *info_out,
                                                                   void *output_handler_block) {
    vt_slot_t *sl = slot_of_active(session);
    if (!sl) return kVT_InvalidSessionErr;
    return vt_vdec_session_decode_block(&sl->s, sbuf, flags, output_handler_block, 0, info_out);
}

int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *output_handler_block) {
    (void)decode_options;
    return vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(
        session, sbuf, flags, info_out, output_handler_block);
}

int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(
    void *session, const void *sbuf, uint32_t flags, uint32_t *info_out,
    void *multi_handler_block) {
    vt_slot_t *sl = slot_of_active(session);
    if (!sl) return kVT_InvalidSessionErr;
    return vt_vdec_session_decode_block(&sl->s, sbuf, flags, multi_handler_block, 1, info_out);
}

int32_t vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *multi_handler_block) {
    (void)decode_options;
    return vt_vdec_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(
        session, sbuf, flags, info_out, multi_handler_block);
}

int32_t vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(void *session) {
    vt_slot_t *sl = slot_of_active(session);
    if (!sl) return kVT_InvalidSessionErr;
    return vt_vdec_session_wait(&sl->s);
}

int32_t vt_vdec_VTDecompressionSessionFinishDelayedFrames(void *session) {
    return vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(session);
}

uint8_t vt_vdec_VTDecompressionSessionCanAcceptFormatDescription(void *session, const void *fmt) {
    vt_slot_t *sl = slot_of_active(session);
    return sl ? (uint8_t)vt_vdec_session_can_accept(&sl->s, fmt) : 0u;
}

void vt_vdec_VTDecompressionSessionInvalidate(void *session) {
    vt_slot_t *sl = slot_of_any(session);
    int expect = VT_SLOT_ACTIVE;
    if (!sl) return;
    if (!__atomic_compare_exchange_n(&sl->state, &expect, VT_SLOT_INVALIDATING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    vt_vdec_session_invalidate(&sl->s);
    slot_free_bufs(sl);
    if (sl->cf_backed) {
        /* Keep handle in zombie state until guest drops its last CFRelease. */
        __atomic_store_n(&sl->state, VT_SLOT_ZOMBIE, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&sl->handle, NULL, __ATOMIC_RELEASE);
        sl->ops = NULL;
        __atomic_store_n(&sl->state, VT_SLOT_FREE, __ATOMIC_RELEASE);
    }
}

int32_t vt_vdec_VTSessionSetProperty(void *session, const void *property_key,
                                     const void *property_value) {
    vt_slot_t *sl = slot_of_active(session);
    char kbuf[96];
    (void)property_value;
    if (!sl) return kVT_InvalidSessionErr;
    if (!property_key || !sl->ops || !sl->ops->cf_str_get_utf8)
        return kVT_PropertyNotSupportedErr;
    if (!sl->ops->cf_str_get_utf8(sl->ops->ctx, property_key, kbuf, sizeof(kbuf)))
        return kVT_PropertyNotSupportedErr;
    if (vv_streq(kbuf, "RealTime") || vv_streq(kbuf, "ThreadCount") ||
        vv_streq(kbuf, "OutputPoolRequestedMinimumBufferCount"))
        return VT_OK;
    return kVT_PropertyNotSupportedErr;
}

int32_t vt_vdec_VTSessionCopyProperty(void *session, const void *property_key,
                                      const void *allocator, void *property_value_out) {
    vt_slot_t *sl = slot_of_active(session);
    char kbuf[96];
    (void)allocator;
    if (!sl) return kVT_InvalidSessionErr;
    if (!property_value_out) return kVT_ParameterErr;
    *(const void **)property_value_out = NULL;
    if (!property_key || !sl->ops || !sl->ops->cf_str_get_utf8)
        return kVT_PropertyNotSupportedErr;
    if (!sl->ops->cf_str_get_utf8(sl->ops->ctx, property_key, kbuf, sizeof(kbuf)))
        return kVT_PropertyNotSupportedErr;
    if (vv_streq(kbuf, "UsingHardwareAcceleratedVideoDecoder") && sl->ops->cf_bool_true) {
        if (sl->ops->cf_retain) (void)sl->ops->cf_retain(sl->ops->ctx, sl->ops->cf_bool_true);
        *(const void **)property_value_out = sl->ops->cf_bool_true;
        return VT_OK;
    }
    return kVT_PropertyNotSupportedErr;
}

/* ------------------------------------------------------------------ */
/* Real CoreMedia / CoreVideo / CoreFoundation / Block adapters        */
/* ------------------------------------------------------------------ */

static struct {
    uint32_t (*CMFormatDescriptionGetMediaSubType)(const void *);
    vt_dims_t (*CMVideoFormatDescriptionGetDimensions)(const void *);
    const void *(*CMFormatDescriptionGetExtension)(const void *, const void *);
    const void *atoms_key; /* *kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms */
    void *(*CMSampleBufferGetDataBuffer)(const void *);
    vt_cmtime_t (*CMSampleBufferGetPresentationTimeStamp)(const void *);
    vt_cmtime_t (*CMSampleBufferGetDuration)(const void *);
    size_t (*CMBlockBufferGetDataLength)(const void *);
    int32_t (*CMBlockBufferCopyDataBytes)(const void *, size_t, size_t, void *);
    const void *(*CFStringCreateWithCString)(const void *, const char *, uint32_t);
    uint8_t (*CFStringGetCString)(const void *, char *, long, uint32_t);
    const void *(*CFDictionaryGetValue)(const void *, const void *);
    void *(*CFDictionaryCreateMutable)(const void *, long, const void *, const void *);
    void *(*CFDictionaryCreateMutableCopy)(const void *, long, const void *);
    void (*CFDictionarySetValue)(void *, const void *, const void *);
    const void *(*CFNumberCreate)(const void *, long, const void *);
    uint8_t (*CFNumberGetValue)(const void *, long, void *);
    unsigned long (*CFNumberGetTypeID)(void);
    unsigned long (*CFGetTypeID)(const void *);
    unsigned long (*CFDataGetTypeID)(void);
    unsigned long (*CFArrayGetTypeID)(void);
    long (*CFArrayGetCount)(const void *);
    const void *(*CFArrayGetValueAtIndex)(const void *, long);
    const uint8_t *(*CFDataGetBytePtr)(const void *);
    long (*CFDataGetLength)(const void *);
    void *(*CFDataCreateMutable)(const void *, long);
    void (*CFDataSetLength)(void *, long);
    uint8_t *(*CFDataGetMutableBytePtr)(void *);
    const void *(*CFRetain)(const void *);
    void (*CFRelease)(const void *);
    long (*CFGetRetainCount)(const void *);
    const void *kCFDictKeyCB;
    const void *kCFDictValCB;
    const void *kCFBooleanTrue;
    int32_t (*CVPixelBufferCreate)(const void *, size_t, size_t, uint32_t, const void *, void **);
    int32_t (*CVPixelBufferLockBaseAddress)(void *, uint64_t);
    int32_t (*CVPixelBufferUnlockBaseAddress)(void *, uint64_t);
    uint8_t (*CVPixelBufferIsPlanar)(void *);
    void *(*CVPixelBufferGetBaseAddress)(void *);
    size_t (*CVPixelBufferGetBytesPerRow)(void *);
    void *(*CVPixelBufferGetBaseAddressOfPlane)(void *, size_t);
    size_t (*CVPixelBufferGetBytesPerRowOfPlane)(void *, size_t);
    void (*CVPixelBufferRelease)(void *);
    int32_t (*CVPixelBufferPoolCreate)(const void *, const void *, const void *, void **);
    int32_t (*CVPixelBufferPoolCreatePixelBuffer)(const void *, void *, void **);
    void (*CVPixelBufferPoolRelease)(void *);
    const void *kCVPixelBufferPixelFormatTypeKey;
    const void *kCVPixelBufferWidthKey;
    const void *kCVPixelBufferHeightKey;
    const void *kCVPixelBufferIOSurfacePropertiesKey;
    const void *kCVPixelBufferPoolMinimumBufferCountKey;
    void *(*Block_copy)(const void *);
    void (*Block_release)(const void *);
} g_cm;

static void *vv_sign_fn(void *p) {
    if (!p) return NULL;
#if defined(__aarch64__) && defined(__APPLE__) && !defined(VT_VDEC_HOST_TEST)
    uint64_t v = (uint64_t)p;
    __asm__ volatile("xpaci %0\n" "paciza %0\n" : "+r"(v));
    return (void *)v;
#else
    return p;
#endif
}

static uint32_t ad_subtype(void *c, const void *fmt) {
    (void)c; return g_cm.CMFormatDescriptionGetMediaSubType(fmt);
}

static int ad_dims(void *c, const void *fmt, int32_t *w, int32_t *h) {
    vt_dims_t d = g_cm.CMVideoFormatDescriptionGetDimensions(fmt);
    (void)c; *w = d.width; *h = d.height;
    return 0;
}

static int ad_config(void *c, const void *fmt, uint32_t codec, uint8_t *out, size_t cap) {
    const void *atoms, *key, *v;
    long n;
    (void)c;
    atoms = g_cm.CMFormatDescriptionGetExtension(fmt, g_cm.atoms_key);
    if (!atoms) return VDEC_E_PROTO;
    key = g_cm.CFStringCreateWithCString(NULL, codec == VDEC_CODEC_HEVC ? "hvcC" : "avcC",
                                         0x08000100u /* kCFStringEncodingUTF8 */);
    if (!key) return VDEC_E_IO;
    v = g_cm.CFDictionaryGetValue(atoms, key);
    g_cm.CFRelease(key);
    if (v && g_cm.CFGetTypeID(v) == g_cm.CFArrayGetTypeID())
        v = g_cm.CFArrayGetCount(v) > 0 ? g_cm.CFArrayGetValueAtIndex(v, 0) : NULL;
    if (!v || g_cm.CFGetTypeID(v) != g_cm.CFDataGetTypeID()) return VDEC_E_PROTO;
    n = g_cm.CFDataGetLength(v);
    if (n <= 0 || (size_t)n > cap) return VDEC_E_PROTO;
    vv_memcpy(out, g_cm.CFDataGetBytePtr(v), (size_t)n);
    return (int)n;
}

static long ad_au(void *c, const void *sbuf, uint8_t *out, size_t cap) {
    void *bb = g_cm.CMSampleBufferGetDataBuffer(sbuf);
    size_t n;
    (void)c;
    if (!bb) return VDEC_E_ARG;
    n = g_cm.CMBlockBufferGetDataLength(bb);
    if (n == 0 || n > cap) return VDEC_E_ARG;
    if (g_cm.CMBlockBufferCopyDataBytes(bb, 0, n, out)) return VDEC_E_IO;
    return (long)n;
}

static void ad_times(void *c, const void *sbuf, vt_cmtime_t *pts, vt_cmtime_t *dur) {
    (void)c;
    *pts = g_cm.CMSampleBufferGetPresentationTimeStamp(sbuf);
    *dur = g_cm.CMSampleBufferGetDuration(sbuf);
}

static void *ad_make_iosurface_attrs(uint32_t w, uint32_t h, uint32_t cvfmt, const void *dest_attrs) {
    void *d;
    int32_t iw = (int32_t)w, ih = (int32_t)h, ifmt = (int32_t)cvfmt;
    const void *nw, *nh, *nf;
    if (!g_cm.CFDictionaryCreateMutable || !g_cm.CFDictionarySetValue || !g_cm.CFNumberCreate)
        return NULL;
    if (dest_attrs && g_cm.CFDictionaryCreateMutableCopy)
        d = g_cm.CFDictionaryCreateMutableCopy(NULL, 0, dest_attrs);
    else
        d = g_cm.CFDictionaryCreateMutable(NULL, 0, g_cm.kCFDictKeyCB, g_cm.kCFDictValCB);
    if (!d) return NULL;
    if (w && g_cm.kCVPixelBufferWidthKey) {
        nw = g_cm.CFNumberCreate(NULL, 3 /* kCFNumberSInt32Type */, &iw);
        if (nw) { g_cm.CFDictionarySetValue(d, g_cm.kCVPixelBufferWidthKey, nw); g_cm.CFRelease(nw); }
    }
    if (h && g_cm.kCVPixelBufferHeightKey) {
        nh = g_cm.CFNumberCreate(NULL, 3, &ih);
        if (nh) { g_cm.CFDictionarySetValue(d, g_cm.kCVPixelBufferHeightKey, nh); g_cm.CFRelease(nh); }
    }
    if (cvfmt && g_cm.kCVPixelBufferPixelFormatTypeKey) {
        nf = g_cm.CFNumberCreate(NULL, 3, &ifmt);
        if (nf) { g_cm.CFDictionarySetValue(d, g_cm.kCVPixelBufferPixelFormatTypeKey, nf); g_cm.CFRelease(nf); }
    }
    if (g_cm.kCVPixelBufferIOSurfacePropertiesKey &&
        !g_cm.CFDictionaryGetValue(d, g_cm.kCVPixelBufferIOSurfacePropertiesKey)) {
        void *empty = g_cm.CFDictionaryCreateMutable(NULL, 0, g_cm.kCFDictKeyCB, g_cm.kCFDictValCB);
        if (empty) {
            g_cm.CFDictionarySetValue(d, g_cm.kCVPixelBufferIOSurfacePropertiesKey, empty);
            g_cm.CFRelease(empty);
        }
    }
    return d;
}

static int32_t ad_pb_create(void *c, uint32_t w, uint32_t h, uint32_t f, const void *a, void **pb) {
    void *attrs = NULL;
    int32_t st;
    (void)c;
    if (g_cm.kCVPixelBufferIOSurfacePropertiesKey &&
        (!a || !g_cm.CFDictionaryGetValue(a, g_cm.kCVPixelBufferIOSurfacePropertiesKey))) {
        attrs = ad_make_iosurface_attrs(0, 0, 0, a);
    }
    st = g_cm.CVPixelBufferCreate(NULL, w, h, f, attrs ? attrs : a, pb);
    if (attrs) g_cm.CFRelease(attrs);
    return st;
}

static int32_t ad_pb_lock(void *c, void *pb) { (void)c; return g_cm.CVPixelBufferLockBaseAddress(pb, 0); }
static int32_t ad_pb_unlock(void *c, void *pb) { (void)c; return g_cm.CVPixelBufferUnlockBaseAddress(pb, 0); }

static void *ad_pb_base(void *c, void *pb, size_t i) {
    void *p;
    (void)c;
    if (g_cm.CVPixelBufferIsPlanar && !g_cm.CVPixelBufferIsPlanar(pb))
        return (i == 0 && g_cm.CVPixelBufferGetBaseAddress) ? g_cm.CVPixelBufferGetBaseAddress(pb) : NULL;
    p = g_cm.CVPixelBufferGetBaseAddressOfPlane(pb, i);
    if (!p && i == 0 && g_cm.CVPixelBufferGetBaseAddress)
        p = g_cm.CVPixelBufferGetBaseAddress(pb);
    return p;
}

static size_t ad_pb_bpr(void *c, void *pb, size_t i) {
    size_t b;
    (void)c;
    if (g_cm.CVPixelBufferIsPlanar && !g_cm.CVPixelBufferIsPlanar(pb))
        return (i == 0 && g_cm.CVPixelBufferGetBytesPerRow) ? g_cm.CVPixelBufferGetBytesPerRow(pb) : 0;
    b = g_cm.CVPixelBufferGetBytesPerRowOfPlane(pb, i);
    if (!b && i == 0 && g_cm.CVPixelBufferGetBytesPerRow)
        b = g_cm.CVPixelBufferGetBytesPerRow(pb);
    return b;
}

static void ad_pb_release(void *c, void *pb) { (void)c; g_cm.CVPixelBufferRelease(pb); }

static uint32_t ad_dest_attrs_pixel_format(void *c, const void *dest_attrs) {
    const void *v;
    (void)c;
    if (!dest_attrs || !g_cm.kCVPixelBufferPixelFormatTypeKey) return 0;
    v = g_cm.CFDictionaryGetValue(dest_attrs, g_cm.kCVPixelBufferPixelFormatTypeKey);
    if (!v || !g_cm.CFNumberGetTypeID || !g_cm.CFNumberGetValue) return 0;
    if (g_cm.CFGetTypeID(v) == g_cm.CFNumberGetTypeID()) {
        int64_t fmt = 0;
        if (g_cm.CFNumberGetValue(v, 4 /* kCFNumberSInt64Type */, &fmt) && fmt > 0)
            return (uint32_t)fmt;
        return 0;
    }
    if (g_cm.CFGetTypeID(v) == g_cm.CFArrayGetTypeID()) {
        long i, cnt = g_cm.CFArrayGetCount(v);
        uint32_t first_any = 0, first_sup = 0;
        for (i = 0; i < cnt; i++) {
            const void *el = g_cm.CFArrayGetValueAtIndex(v, i);
            int64_t fmt = 0;
            if (!el || g_cm.CFGetTypeID(el) != g_cm.CFNumberGetTypeID()) continue;
            if (!g_cm.CFNumberGetValue(el, 4, &fmt) || fmt <= 0) continue;
            if (!first_any) first_any = (uint32_t)fmt;
            if ((uint32_t)fmt == VT_CV_BGRA) return VT_CV_BGRA;
            if (!first_sup && vt_vdec_wire_fmt_for_cv((uint32_t)fmt)) first_sup = (uint32_t)fmt;
        }
        return first_sup ? first_sup : first_any;
    }
    return 0;
}

static int32_t ad_pb_pool_create(void *c, uint32_t w, uint32_t h, uint32_t cvfmt,
                                 uint32_t min_buffers, const void *dest_attrs, void **pool_out) {
    void *pool_attrs, *pb_attrs;
    int32_t minb = (int32_t)(min_buffers < VT_VDEC_POOL_MIN_BUFFERS ? VT_VDEC_POOL_MIN_BUFFERS : min_buffers);
    const void *nmin;
    int32_t st;
    (void)c;
    if (!g_cm.CVPixelBufferPoolCreate || !pool_out) return kVT_ParameterErr;
    *pool_out = NULL;
    pb_attrs = ad_make_iosurface_attrs(w, h, cvfmt, dest_attrs);
    if (!pb_attrs) return kVT_AllocationFailedErr;
    pool_attrs = g_cm.CFDictionaryCreateMutable(NULL, 1, g_cm.kCFDictKeyCB, g_cm.kCFDictValCB);
    if (!pool_attrs) { g_cm.CFRelease(pb_attrs); return kVT_AllocationFailedErr; }
    if (g_cm.kCVPixelBufferPoolMinimumBufferCountKey) {
        nmin = g_cm.CFNumberCreate(NULL, 3 /* kCFNumberSInt32Type */, &minb);
        if (nmin) {
            g_cm.CFDictionarySetValue(pool_attrs, g_cm.kCVPixelBufferPoolMinimumBufferCountKey, nmin);
            g_cm.CFRelease(nmin);
        }
    }
    st = g_cm.CVPixelBufferPoolCreate(NULL, pool_attrs, pb_attrs, pool_out);
    g_cm.CFRelease(pool_attrs);
    g_cm.CFRelease(pb_attrs);
    return st;
}

static int32_t ad_pb_pool_alloc(void *c, void *pool, void **pb_out) {
    (void)c;
    return g_cm.CVPixelBufferPoolCreatePixelBuffer(NULL, pool, pb_out);
}

static void ad_pb_pool_release(void *c, void *pool) {
    (void)c;
    if (pool) g_cm.CVPixelBufferPoolRelease(pool);
}

static void *ad_cf_handle_create(void *c, uint32_t slot_idx) {
    void *d;
    uint8_t *p;
    uintptr_t v = (uintptr_t)slot_idx;
    (void)c;
    if (!g_cm.CFDataCreateMutable || !g_cm.CFDataSetLength || !g_cm.CFDataGetMutableBytePtr)
        return NULL;
    d = g_cm.CFDataCreateMutable(NULL, (long)sizeof(uintptr_t));
    if (!d) return NULL;
    g_cm.CFDataSetLength(d, (long)sizeof(uintptr_t));
    p = g_cm.CFDataGetMutableBytePtr(d);
    if (p) vv_memcpy(p, &v, sizeof(v));
    return d;
}

static const void *ad_cf_retain(void *c, const void *cf) {
    (void)c; return cf ? g_cm.CFRetain(cf) : NULL;
}

static void ad_cf_release(void *c, const void *cf) {
    (void)c; if (cf) g_cm.CFRelease(cf);
}

static long ad_cf_retain_count(void *c, const void *cf) {
    (void)c; return cf ? g_cm.CFGetRetainCount(cf) : 0;
}

static int ad_cf_str_get_utf8(void *c, const void *cfstr, char *buf, size_t cap) {
    (void)c;
    if (!cfstr || !buf || !cap || !g_cm.CFStringGetCString) return 0;
    return g_cm.CFStringGetCString(cfstr, buf, (long)cap, 0x08000100u /* UTF8 */) != 0;
}

static void *ad_block_copy(void *c, const void *blk) {
    (void)c; return blk && g_cm.Block_copy ? g_cm.Block_copy(blk) : NULL;
}

static void ad_block_release(void *c, const void *blk) {
    (void)c; if (blk && g_cm.Block_release) g_cm.Block_release(blk);
}

#define VV_RESOLVE(field, name)                                                  \
    do {                                                                         \
        void *p_ = lookup(name, lookup_ctx);                                     \
        if (!p_) missing++;                                                      \
        *(void **)&g_cm.field = vv_sign_fn(p_);                                  \
    } while (0)

#define VV_RESOLVE_OPT(field, name)                                              \
    do {                                                                         \
        void *p_ = lookup(name, lookup_ctx);                                     \
        *(void **)&g_cm.field = vv_sign_fn(p_);                                  \
    } while (0)

#define VV_RESOLVE_CFKEY_OPT(field, name)                                        \
    do {                                                                         \
        const void *const *kp_ = (const void *const *)lookup(name, lookup_ctx);  \
        g_cm.field = kp_ ? *kp_ : NULL;                                          \
    } while (0)

int vt_vdec_ops_resolve(vdec_lookup_fn lookup, void *lookup_ctx, vt_vdec_ops_t *ops) {
    int missing = 0;
    const void *const *keyp;
    if (!lookup || !ops) return -1;
    vv_memset(&g_cm, 0, sizeof(g_cm));
    VV_RESOLVE(CMFormatDescriptionGetMediaSubType, "CMFormatDescriptionGetMediaSubType");
    VV_RESOLVE(CMVideoFormatDescriptionGetDimensions, "CMVideoFormatDescriptionGetDimensions");
    VV_RESOLVE(CMFormatDescriptionGetExtension, "CMFormatDescriptionGetExtension");
    VV_RESOLVE(CMSampleBufferGetDataBuffer, "CMSampleBufferGetDataBuffer");
    VV_RESOLVE(CMSampleBufferGetPresentationTimeStamp, "CMSampleBufferGetPresentationTimeStamp");
    VV_RESOLVE(CMSampleBufferGetDuration, "CMSampleBufferGetDuration");
    VV_RESOLVE(CMBlockBufferGetDataLength, "CMBlockBufferGetDataLength");
    VV_RESOLVE(CMBlockBufferCopyDataBytes, "CMBlockBufferCopyDataBytes");
    VV_RESOLVE(CFStringCreateWithCString, "CFStringCreateWithCString");
    VV_RESOLVE(CFDictionaryGetValue, "CFDictionaryGetValue");
    VV_RESOLVE(CFGetTypeID, "CFGetTypeID");
    VV_RESOLVE(CFDataGetTypeID, "CFDataGetTypeID");
    VV_RESOLVE(CFArrayGetTypeID, "CFArrayGetTypeID");
    VV_RESOLVE(CFArrayGetCount, "CFArrayGetCount");
    VV_RESOLVE(CFArrayGetValueAtIndex, "CFArrayGetValueAtIndex");
    VV_RESOLVE(CFDataGetBytePtr, "CFDataGetBytePtr");
    VV_RESOLVE(CFDataGetLength, "CFDataGetLength");
    VV_RESOLVE(CFRelease, "CFRelease");
    VV_RESOLVE(CVPixelBufferCreate, "CVPixelBufferCreate");
    VV_RESOLVE(CVPixelBufferLockBaseAddress, "CVPixelBufferLockBaseAddress");
    VV_RESOLVE(CVPixelBufferUnlockBaseAddress, "CVPixelBufferUnlockBaseAddress");
    VV_RESOLVE(CVPixelBufferGetBaseAddressOfPlane, "CVPixelBufferGetBaseAddressOfPlane");
    VV_RESOLVE(CVPixelBufferGetBytesPerRowOfPlane, "CVPixelBufferGetBytesPerRowOfPlane");
    VV_RESOLVE(CVPixelBufferRelease, "CVPixelBufferRelease");
    /* Optional 092 symbols: CF-safe handle, IOSurface pool, non-planar BGRA, Blocks, VTSession props. */
    VV_RESOLVE_OPT(CFStringGetCString, "CFStringGetCString");
    VV_RESOLVE_OPT(CFDictionaryCreateMutable, "CFDictionaryCreateMutable");
    VV_RESOLVE_OPT(CFDictionaryCreateMutableCopy, "CFDictionaryCreateMutableCopy");
    VV_RESOLVE_OPT(CFDictionarySetValue, "CFDictionarySetValue");
    VV_RESOLVE_OPT(CFNumberCreate, "CFNumberCreate");
    VV_RESOLVE_OPT(CFNumberGetValue, "CFNumberGetValue");
    VV_RESOLVE_OPT(CFNumberGetTypeID, "CFNumberGetTypeID");
    VV_RESOLVE_OPT(CFDataCreateMutable, "CFDataCreateMutable");
    VV_RESOLVE_OPT(CFDataSetLength, "CFDataSetLength");
    VV_RESOLVE_OPT(CFDataGetMutableBytePtr, "CFDataGetMutableBytePtr");
    VV_RESOLVE_OPT(CFRetain, "CFRetain");
    VV_RESOLVE_OPT(CFGetRetainCount, "CFGetRetainCount");
    VV_RESOLVE_OPT(CVPixelBufferIsPlanar, "CVPixelBufferIsPlanar");
    VV_RESOLVE_OPT(CVPixelBufferGetBaseAddress, "CVPixelBufferGetBaseAddress");
    VV_RESOLVE_OPT(CVPixelBufferGetBytesPerRow, "CVPixelBufferGetBytesPerRow");
    VV_RESOLVE_OPT(CVPixelBufferPoolCreate, "CVPixelBufferPoolCreate");
    VV_RESOLVE_OPT(CVPixelBufferPoolCreatePixelBuffer, "CVPixelBufferPoolCreatePixelBuffer");
    VV_RESOLVE_OPT(CVPixelBufferPoolRelease, "CVPixelBufferPoolRelease");
    VV_RESOLVE_OPT(Block_copy, "_Block_copy");
    VV_RESOLVE_OPT(Block_release, "_Block_release");
    /* Data symbols: dereferenced CFStringRef/CFBooleanRef globals (never signed). */
    keyp = (const void *const *)lookup("kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms",
                                       lookup_ctx);
    g_cm.atoms_key = keyp ? *keyp : NULL;
    if (!g_cm.atoms_key) missing++;
    g_cm.kCFDictKeyCB = lookup("kCFTypeDictionaryKeyCallBacks", lookup_ctx);
    g_cm.kCFDictValCB = lookup("kCFTypeDictionaryValueCallBacks", lookup_ctx);
    VV_RESOLVE_CFKEY_OPT(kCFBooleanTrue, "kCFBooleanTrue");
    VV_RESOLVE_CFKEY_OPT(kCVPixelBufferPixelFormatTypeKey, "kCVPixelBufferPixelFormatTypeKey");
    VV_RESOLVE_CFKEY_OPT(kCVPixelBufferWidthKey, "kCVPixelBufferWidthKey");
    VV_RESOLVE_CFKEY_OPT(kCVPixelBufferHeightKey, "kCVPixelBufferHeightKey");
    VV_RESOLVE_CFKEY_OPT(kCVPixelBufferIOSurfacePropertiesKey, "kCVPixelBufferIOSurfacePropertiesKey");
    VV_RESOLVE_CFKEY_OPT(kCVPixelBufferPoolMinimumBufferCountKey, "kCVPixelBufferPoolMinimumBufferCountKey");
    vv_memset(ops, 0, sizeof(*ops));
    if (missing) return missing;
    ops->fmt_subtype = ad_subtype;
    ops->fmt_dims = ad_dims;
    ops->fmt_config = ad_config;
    ops->sbuf_au = ad_au;
    ops->sbuf_times = ad_times;
    ops->pb_create = ad_pb_create;
    ops->pb_lock = ad_pb_lock;
    ops->pb_unlock = ad_pb_unlock;
    ops->pb_plane_base = ad_pb_base;
    ops->pb_plane_bpr = ad_pb_bpr;
    ops->pb_release = ad_pb_release;
    if (g_cm.kCVPixelBufferPixelFormatTypeKey && g_cm.CFNumberGetTypeID && g_cm.CFNumberGetValue)
        ops->dest_attrs_pixel_format = ad_dest_attrs_pixel_format;
    if (g_cm.CVPixelBufferPoolCreate && g_cm.CVPixelBufferPoolCreatePixelBuffer &&
        g_cm.CVPixelBufferPoolRelease && g_cm.CFDictionaryCreateMutable &&
        g_cm.CFDictionarySetValue && g_cm.CFNumberCreate) {
        ops->pb_pool_create = ad_pb_pool_create;
        ops->pb_pool_alloc = ad_pb_pool_alloc;
        ops->pb_pool_release = ad_pb_pool_release;
    }
    if (g_cm.CFDataCreateMutable && g_cm.CFDataSetLength && g_cm.CFDataGetMutableBytePtr &&
        g_cm.CFRetain && g_cm.CFGetRetainCount) {
        ops->cf_handle_create = ad_cf_handle_create;
        ops->cf_retain = ad_cf_retain;
        ops->cf_release = ad_cf_release;
        ops->cf_retain_count = ad_cf_retain_count;
    }
    if (g_cm.CFStringGetCString) ops->cf_str_get_utf8 = ad_cf_str_get_utf8;
    ops->cf_bool_true = g_cm.kCFBooleanTrue;
    if (g_cm.Block_copy && g_cm.Block_release) {
        ops->block_copy = ad_block_copy;
        ops->block_release = ad_block_release;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* VideoToolbox runtime detour hooks (patched by loader/lsk.c)         */
/* ------------------------------------------------------------------ */

uint64_t iosw_vt_orig_table[VT_ORIG_COUNT];

#if defined(__APPLE__) && defined(__aarch64__) && !defined(VT_VDEC_HOST_TEST)
extern const char *lsk_getenv(const char *name);

#define VV_GAPIS_ADDR     0x1ec954040ULL
#define VV_GAPIS_OBJ_DISC 0x63faULL
#define VV_SLOT_DLSYM     16ULL
#define VV_DIV_DLSYM      0x839dULL

static void vv_log_str(const char *s) {
    size_t n = 0;
    if (!s) return;
    while (s[n]) n++;
    if (n) (void)sys_write(2, s, n);
}

static void vv_log_i64(int64_t v) {
    char buf[32];
    int i = 0;
    uint64_t u;
    if (v < 0) {
        (void)sys_write(2, "-", 1);
        u = (uint64_t)(-(v + 1)) + 1u;
    } else {
        u = (uint64_t)v;
    }
    if (u == 0) { (void)sys_write(2, "0", 1); return; }
    while (u && i < 31) { buf[i++] = (char)('0' + (u % 10u)); u /= 10u; }
    while (i > 0) { i--; (void)sys_write(2, &buf[i], 1); }
}

static void vv_log_fourcc(uint32_t f) {
    char c[4];
    c[0] = (char)((f >> 24) & 0xffu);
    c[1] = (char)((f >> 16) & 0xffu);
    c[2] = (char)((f >> 8) & 0xffu);
    c[3] = (char)(f & 0xffu);
    for (int i = 0; i < 4; i++)
        if (c[i] < 0x20 || c[i] > 0x7e) c[i] = '?';
    (void)sys_write(2, c, 4);
}

static __attribute__((noinline)) void *vv_gapis_dlsym(const char *name) {
    uint64_t obj = *(volatile uint64_t *)VV_GAPIS_ADDR;
    uint64_t vt, obj_div, slot_addr, fn, fn_div;
    if (!obj) return NULL;
    vt = *(volatile uint64_t *)obj;
    obj_div = (obj & 0x0000ffffffffffffULL) | (VV_GAPIS_OBJ_DISC << 48);
    __asm__ volatile("autda %0, %1" : "+r"(vt) : "r"(obj_div));
    slot_addr = vt + VV_SLOT_DLSYM * 8ULL;
    fn = *(volatile uint64_t *)slot_addr;
    fn_div = (slot_addr & 0x0000ffffffffffffULL) | (VV_DIV_DLSYM << 48);

    register uint64_t x0 __asm__("x0") = obj;
    register uint64_t x1 __asm__("x1") = (uint64_t)(intptr_t)-2; /* RTLD_DEFAULT */
    register uint64_t x2 __asm__("x2") = (uint64_t)name;
    register uint64_t x16 __asm__("x16") = fn;
    register uint64_t x17 __asm__("x17") = fn_div;
    __asm__ volatile(
        "blraa x16, x17"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x16), "+r"(x17)
        :
        : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
          "x12", "x13", "x14", "x15", "x30",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
          "cc", "memory");
    return (void *)x0;
}

static void *vv_dlsym_lookup(const char *sym, void *ctx) {
    (void)ctx;
    return vv_gapis_dlsym(sym);
}

static void *vv_mmap_alloc(void *ctx, size_t n) {
    size_t sz = (n + 16383u) & ~(size_t)16383u;
    void *p;
    (void)ctx;
    if (!sz) sz = 16384u;
    p = sys_mmap(NULL, sz, 3 /* PROT_READ|PROT_WRITE */, 0x22 /* MAP_PRIVATE|MAP_ANON */, -1, 0);
    return ((long)p < 0 && (long)p > -4096) ? NULL : p;
}

static void vv_mmap_free(void *ctx, void *p, size_t n) {
    size_t sz = (n + 16383u) & ~(size_t)16383u;
    (void)ctx;
    if (!p) return;
    if (!sz) sz = 16384u;
    (void)sys_munmap(p, sz);
}

static vt_vdec_ops_t g_live_ops;
static int g_live_ops_state;   /* 0=uninit, 1=initing, 2=ready, 3=failed */
static int g_live_probe_state; /* 0=uninit, 1=up, 2=down */
static uint32_t g_live_create_logs;

static int vt_vdec_ensure_live_setup(int need_ops) {
    const char *sock = lsk_getenv("IOSWINE_VDEC_SOCK");
    if (!sock || !sock[0]) return 0;
    if (!need_ops) {
        int ps = __atomic_load_n(&g_live_probe_state, __ATOMIC_ACQUIRE);
        if (ps == 0) {
            int ok = vt_vdec_probe_helper(sock);
            ps = ok ? 1 : 2;
            __atomic_store_n(&g_live_probe_state, ps, __ATOMIC_RELEASE);
            vv_log_str("[vt-vdec] helper probe sock=");
            vv_log_str(sock);
            vv_log_str(ok ? " ready\n" : " unavailable\n");
        }
        return ps == 1;
    }
    for (;;) {
        int st = __atomic_load_n(&g_live_ops_state, __ATOMIC_ACQUIRE);
        if (st == 2) return 1;
        if (st == 3) return 0;
        if (st == 0) {
            int expect = 0;
            if (__atomic_compare_exchange_n(&g_live_ops_state, &expect, 1, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                int miss = vt_vdec_ops_resolve(vv_dlsym_lookup, NULL, &g_live_ops);
                if (miss == 0) {
                    g_live_ops.mem_alloc = vv_mmap_alloc;
                    g_live_ops.mem_free = vv_mmap_free;
                    vt_vdec_frontend_setup(&g_live_ops, sock, 0);
                    __atomic_store_n(&g_live_ops_state, 2, __ATOMIC_RELEASE);
                    vv_log_str("[vt-vdec] live ops resolved sock=");
                    vv_log_str(sock);
                    vv_log_str("\n");
                    return 1;
                }
                vv_log_str("[vt-vdec] ops resolve missing=");
                vv_log_i64(miss);
                vv_log_str("\n");
                /* Keep state 0 if CoreMedia/CoreVideo not loaded yet? Only fail if >0 missing after VideoToolbox call. */
                __atomic_store_n(&g_live_ops_state, 3, __ATOMIC_RELEASE);
                return 0;
            }
        }
        __asm__ volatile("yield" ::: "memory");
    }
}
#else
static int vt_vdec_ensure_live_setup(int need_ops) {
    if (!g_vt_sock || !g_vt_sock[0]) return 0;
    if (!need_ops) return vt_vdec_probe_helper(g_vt_sock);
    return g_vt_ops != NULL;
}
#endif

static void *vt_orig_fn(unsigned idx) {
    if (idx >= VT_ORIG_COUNT || !iosw_vt_orig_table[idx]) return NULL;
    return vv_sign_fn((void *)(uintptr_t)iosw_vt_orig_table[idx]);
}

int32_t vt_vdec_hook_CreateWithOptions(void *alloc, const void *fmt, const void *decoder_spec,
                                       const void *dest_attrs, const vt_output_record_t *rec,
                                       const void *options, void **session_out) {
    if (vt_vdec_ensure_live_setup(1)) {
        int32_t st = vt_vdec_VTDecompressionSessionCreateWithOptions(
            alloc, fmt, decoder_spec, dest_attrs, rec, options, session_out);
#if defined(__APPLE__) && defined(__aarch64__) && !defined(VT_VDEC_HOST_TEST)
        uint32_t n = __atomic_fetch_add(&g_live_create_logs, 1u, __ATOMIC_RELAXED);
        if (n < 16u) {
            uint32_t sub = (g_live_ops.fmt_subtype && fmt) ? g_live_ops.fmt_subtype(g_live_ops.ctx, fmt) : 0;
            int32_t w = 0, h = 0;
            if (g_live_ops.fmt_dims && fmt) (void)g_live_ops.fmt_dims(g_live_ops.ctx, fmt, &w, &h);
            vv_log_str("[vt-vdec] Create codec=");
            vv_log_fourcc(sub);
            vv_log_str(" ");
            vv_log_i64(w);
            vv_log_str("x");
            vv_log_i64(h);
            vv_log_str(" st=");
            vv_log_i64(st);
            vv_log_str("\n");
        }
#endif
        if (st == VT_OK) return VT_OK;
    }
    typedef int32_t (*fn_t)(void *, const void *, const void *, const void *,
                            const vt_output_record_t *, const void *, void **);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_CREATE_WITH_OPTIONS);
    return orig ? orig(alloc, fmt, decoder_spec, dest_attrs, rec, options, session_out)
                : kVT_CouldNotFindVideoDecoderErr;
}

int32_t vt_vdec_hook_DecodeFrameWithOptions(void *session, const void *sbuf, uint32_t flags,
                                            const void *decode_options, void *source_refcon,
                                            uint32_t *info_out) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTDecompressionSessionDecodeFrameWithOptions(
            session, sbuf, flags, decode_options, source_refcon, info_out);
    typedef int32_t (*fn_t)(void *, const void *, uint32_t, const void *, void *, uint32_t *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_DECODE_WITH_OPTIONS);
    return orig ? orig(session, sbuf, flags, decode_options, source_refcon, info_out)
                : kVT_InvalidSessionErr;
}

int32_t vt_vdec_hook_DecodeFrameWithOptionsAndOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *output_handler_block) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler(
            session, sbuf, flags, decode_options, info_out, output_handler_block);
    typedef int32_t (*fn_t)(void *, const void *, uint32_t, const void *, uint32_t *, void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_DECODE_WITH_OPTIONS_HANDLER);
    return orig ? orig(session, sbuf, flags, decode_options, info_out, output_handler_block)
                : kVT_InvalidSessionErr;
}

int32_t vt_vdec_hook_DecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
    void *session, const void *sbuf, uint32_t flags, const void *decode_options,
    uint32_t *info_out, void *multi_handler_block) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
            session, sbuf, flags, decode_options, info_out, multi_handler_block);
    typedef int32_t (*fn_t)(void *, const void *, uint32_t, const void *, uint32_t *, void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_DECODE_WITH_OPTIONS_MULTI);
    return orig ? orig(session, sbuf, flags, decode_options, info_out, multi_handler_block)
                : kVT_InvalidSessionErr;
}

int32_t vt_vdec_hook_WaitForAsynchronousFrames(void *session) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(session);
    typedef int32_t (*fn_t)(void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_WAIT_ASYNC);
    return orig ? orig(session) : kVT_InvalidSessionErr;
}

int32_t vt_vdec_hook_FinishDelayedFrames(void *session) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTDecompressionSessionFinishDelayedFrames(session);
    typedef int32_t (*fn_t)(void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_FINISH_DELAYED);
    return orig ? orig(session) : kVT_InvalidSessionErr;
}

uint8_t vt_vdec_hook_CanAcceptFormatDescription(void *session, const void *fmt) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTDecompressionSessionCanAcceptFormatDescription(session, fmt);
    typedef uint8_t (*fn_t)(void *, const void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_CAN_ACCEPT);
    return orig ? orig(session, fmt) : 0u;
}

void vt_vdec_hook_Invalidate(void *session) {
    if (!session) return;
    if (vt_vdec_is_shim_session(session)) {
        vt_vdec_VTDecompressionSessionInvalidate(session);
        return;
    }
    typedef void (*fn_t)(void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_INVALIDATE);
    if (orig) orig(session);
}

int32_t vt_vdec_hook_VTSessionSetProperty(void *session, const void *property_key,
                                          const void *property_value) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTSessionSetProperty(session, property_key, property_value);
    typedef int32_t (*fn_t)(void *, const void *, const void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_SET_PROPERTY);
    return orig ? orig(session, property_key, property_value) : kVT_InvalidSessionErr;
}

int32_t vt_vdec_hook_VTSessionCopyProperty(void *session, const void *property_key,
                                           const void *allocator, void *property_value_out) {
    if (vt_vdec_is_shim_session(session))
        return vt_vdec_VTSessionCopyProperty(session, property_key, allocator, property_value_out);
    typedef int32_t (*fn_t)(void *, const void *, const void *, void *);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_COPY_PROPERTY);
    return orig ? orig(session, property_key, allocator, property_value_out) : kVT_InvalidSessionErr;
}

uint8_t vt_vdec_hook_VTIsHardwareDecodeSupported(uint32_t codec_type) {
    if (vt_vdec_ensure_live_setup(0))
        return vt_vdec_codec_for_subtype(codec_type) != 0 ? 1u : 0u;
    typedef uint8_t (*fn_t)(uint32_t);
    fn_t orig = (fn_t)vt_orig_fn(VT_ORIG_IS_HW_SUPPORTED);
    return orig ? orig(codec_type) : 0u;
}
