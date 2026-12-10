/* vt_vdec_shim_test.c: host test for the guest VideoToolbox decode shim
 * (vt_vdec_shim.c) against the real vdec_bridge.c and a loopback IWVD server. */
#define _GNU_SOURCE
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "vt_vdec_shim.h"

static int g_checks, g_fail;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ---- mock CoreFoundation / CoreMedia / CoreVideo / Blocks ---- */
typedef struct { uint32_t subtype; int32_t w, h; const uint8_t *cfg; int cfg_len; } mfmt_t;
typedef struct { const uint8_t *au; long len; vt_cmtime_t pts, dur; int sync; } msbuf_t;

enum { MCF_DATA = 1, MCF_DICT = 2, MCF_STR = 3, MCF_BOOL = 4 };
typedef struct {
    int kind;
    long refs;
    uint64_t id;
    uint32_t slot_idx;
    uint32_t req_pixfmt;   /* for MCF_DICT dest_attrs */
    int has_iosurface;     /* for MCF_DICT dest_attrs */
    const char *str;       /* for MCF_STR */
} mcf_t;

typedef struct mpool_s mpool_t;
typedef struct {
    uint32_t w, h, fmt;
    uint8_t *plane[2];
    size_t bpr[2];
    int locked, refs;
    int iosurface_backed;
    mpool_t *owner_pool;
    int in_pool_free;
} mpb_t;

struct mpool_s {
    uint32_t w, h, fmt, min_buffers;
    int iosurface_backed;
    mpb_t *free_list[16];
    uint32_t nfree;
    uint32_t total_created;
    uint32_t total_reused;
};

static int g_pb_live, g_pb_fail, g_alloc_live, g_pool_live, g_cf_live, g_cf_freed, g_blk_live;
static uint64_t g_cf_next_id = 1;
static uint32_t g_last_pool_min, g_last_pool_fmt, g_last_pool_created, g_last_pool_reused;
static int g_last_pool_iosurface;

static mcf_t *mcf_new(int kind) {
    mcf_t *o = calloc(1, sizeof(*o));
    o->kind = kind;
    o->refs = 1;
    o->id = g_cf_next_id++;
    g_cf_live++;
    return o;
}

static void *m_cf_handle_create(void *c, uint32_t slot_idx) {
    mcf_t *o = mcf_new(MCF_DATA);
    (void)c;
    o->slot_idx = slot_idx;
    return o;
}

static const void *m_cf_retain(void *c, const void *cf) {
    mcf_t *o = (mcf_t *)cf;
    (void)c;
    if (!o) return NULL;
    if (o->kind == MCF_BOOL) return o; /* immortal singleton */
    o->refs++;
    return o;
}

static void m_cf_release(void *c, const void *cf) {
    mcf_t *o = (mcf_t *)cf;
    (void)c;
    if (!o || o->kind == MCF_BOOL) return;
    CHECK(o->refs > 0);
    if (--o->refs == 0) {
        g_cf_live--;
        g_cf_freed++;
        free(o);
    }
}

static long m_cf_retain_count(void *c, const void *cf) {
    const mcf_t *o = (const mcf_t *)cf;
    (void)c;
    return o ? o->refs : 0;
}

static int m_cf_str_get_utf8(void *c, const void *cfstr, char *buf, size_t cap) {
    const mcf_t *o = (const mcf_t *)cfstr;
    (void)c;
    if (!o || o->kind != MCF_STR || !o->str || !buf || cap == 0) return 0;
    if (strlen(o->str) + 1 > cap) return 0;
    strcpy(buf, o->str);
    return 1;
}

static mcf_t g_mock_bool_true = { MCF_BOOL, 1, 0, 0, 0, 0, NULL };

static uint32_t m_dest_attrs_pixfmt(void *c, const void *attrs) {
    const mcf_t *d = (const mcf_t *)attrs;
    (void)c;
    return (d && d->kind == MCF_DICT) ? d->req_pixfmt : 0u;
}

static uint32_t m_subtype(void *c, const void *f) { (void)c; return ((const mfmt_t *)f)->subtype; }
static int m_dims(void *c, const void *f, int32_t *w, int32_t *h) {
    (void)c; *w = ((const mfmt_t *)f)->w; *h = ((const mfmt_t *)f)->h; return 0;
}
static int m_config(void *c, const void *f, uint32_t codec, uint8_t *out, size_t cap) {
    const mfmt_t *m = f; (void)c; (void)codec;
    if (!m->cfg || m->cfg_len <= 0 || (size_t)m->cfg_len > cap) return -2;
    memcpy(out, m->cfg, (size_t)m->cfg_len); return m->cfg_len;
}
static long m_au(void *c, const void *s, uint8_t *out, size_t cap) {
    const msbuf_t *b = s; (void)c;
    if (b->len <= 0 || (size_t)b->len > cap) return -5;
    memcpy(out, b->au, (size_t)b->len); return b->len;
}
static void m_times(void *c, const void *s, vt_cmtime_t *p, vt_cmtime_t *d) {
    (void)c; *p = ((const msbuf_t *)s)->pts; *d = ((const msbuf_t *)s)->dur;
}
static int m_sync(void *c, const void *s) { (void)c; return ((const msbuf_t *)s)->sync; }

static mpb_t *mpb_alloc_raw(uint32_t w, uint32_t h, uint32_t f, int iosurf) {
    mpb_t *p = calloc(1, sizeof(*p));
    p->w = w; p->h = h; p->fmt = f; p->refs = 1; p->iosurface_backed = iosurf;
    if (f == VT_CV_BGRA) {
        p->bpr[0] = ((w * 4u) + 63u) & ~63u;
        p->plane[0] = calloc(p->bpr[0], h);
    } else {
        p->bpr[0] = p->bpr[1] = (w + 63u) & ~63u;
        p->plane[0] = calloc(p->bpr[0], h);
        p->plane[1] = calloc(p->bpr[1], (h + 1) / 2);
    }
    g_pb_live++;
    return p;
}

static int32_t m_pb_create(void *c, uint32_t w, uint32_t h, uint32_t f, const void *a, void **pb) {
    (void)c; (void)a;
    if (g_pb_fail) return -6662;
    *pb = mpb_alloc_raw(w, h, f, 1);
    return 0;
}

static int32_t m_pool_create(void *c, uint32_t w, uint32_t h, uint32_t f,
                             uint32_t min_buffers, const void *attrs, void **pool_out) {
    mpool_t *pl = calloc(1, sizeof(*pl));
    (void)c; (void)attrs;
    pl->w = w; pl->h = h; pl->fmt = f;
    pl->min_buffers = min_buffers;
    pl->iosurface_backed = 1; /* shim ensures IOSurfaceProperties = {} */
    g_pool_live++;
    g_last_pool_min = min_buffers;
    g_last_pool_fmt = f;
    g_last_pool_iosurface = pl->iosurface_backed;
    g_last_pool_created = 0;
    g_last_pool_reused = 0;
    *pool_out = pl;
    return 0;
}

static int32_t m_pool_alloc(void *c, void *pool, void **pb_out) {
    mpool_t *pl = (mpool_t *)pool;
    mpb_t *p;
    (void)c;
    if (g_pb_fail) return -6662;
    if (pl->nfree > 0) {
        p = pl->free_list[--pl->nfree];
        p->in_pool_free = 0;
        p->refs = 1;
        pl->total_reused++;
        g_last_pool_reused = pl->total_reused;
    } else {
        p = mpb_alloc_raw(pl->w, pl->h, pl->fmt, pl->iosurface_backed);
        p->owner_pool = pl;
        pl->total_created++;
        g_last_pool_created = pl->total_created;
    }
    *pb_out = p;
    return 0;
}

static void m_pool_release(void *c, void *pool) {
    mpool_t *pl = (mpool_t *)pool;
    uint32_t i;
    (void)c;
    if (!pl) return;
    for (i = 0; i < pl->nfree; i++) {
        mpb_t *p = pl->free_list[i];
        free(p->plane[0]); free(p->plane[1]); free(p);
        g_pb_live--;
    }
    g_pool_live--;
    free(pl);
}

static int32_t m_lock(void *c, void *pb) { (void)c; ((mpb_t *)pb)->locked++; return 0; }
static int32_t m_unlock(void *c, void *pb) { (void)c; ((mpb_t *)pb)->locked--; return 0; }
static void *m_base(void *c, void *pb, size_t i) {
    mpb_t *p = pb; (void)c;
    if (!p->locked) return NULL;
    if (p->fmt == VT_CV_BGRA) return i == 0 ? p->plane[0] : NULL;
    return i < 2 ? p->plane[i] : NULL;
}
static size_t m_bpr(void *c, void *pb, size_t i) {
    mpb_t *p = pb; (void)c;
    if (p->fmt == VT_CV_BGRA) return i == 0 ? p->bpr[0] : 0;
    return i < 2 ? p->bpr[i] : 0;
}
static void m_release(void *c, void *pb) {
    mpb_t *p = pb; (void)c;
    if (--p->refs == 0) {
        if (p->owner_pool && p->owner_pool->nfree < 16u) {
            p->in_pool_free = 1;
            p->owner_pool->free_list[p->owner_pool->nfree++] = p;
        } else {
            free(p->plane[0]); free(p->plane[1]); free(p); g_pb_live--;
        }
    }
}
static void *m_alloc(void *c, size_t n) { (void)c; g_alloc_live++; return malloc(n); }
static void m_free(void *c, void *p, size_t n) { (void)c; (void)n; g_alloc_live--; free(p); }

/* Mock Objective-C block layout with captured tag for testing _Block_copy/_Block_release. */
typedef struct {
    vt_output_handler_block_t hdr;
    int tag;
    int heap_copy;
} mblk_single_t;

typedef struct {
    vt_multi_image_handler_block_t hdr;
    int tag;
    int heap_copy;
} mblk_multi_t;

static void *m_block_copy(void *c, const void *blk) {
    const mblk_single_t *s = (const mblk_single_t *)blk;
    (void)c;
    if (!blk) return NULL;
    if (s->hdr.flags == 2) {
        mblk_multi_t *cp = malloc(sizeof(*cp));
        memcpy(cp, blk, sizeof(*cp));
        cp->heap_copy = 1;
        g_blk_live++;
        return cp;
    } else {
        mblk_single_t *cp = malloc(sizeof(*cp));
        memcpy(cp, blk, sizeof(*cp));
        cp->heap_copy = 1;
        g_blk_live++;
        return cp;
    }
}

static void m_block_release(void *c, const void *blk) {
    (void)c;
    if (!blk) return;
    g_blk_live--;
    free((void *)blk);
}

static vt_vdec_ops_t mk_ops(void) {
    vt_vdec_ops_t o;
    memset(&o, 0, sizeof(o));
    o.fmt_subtype = m_subtype; o.fmt_dims = m_dims; o.fmt_config = m_config;
    o.sbuf_au = m_au; o.sbuf_times = m_times; o.sbuf_is_sync = m_sync;
    o.pb_create = m_pb_create; o.pb_lock = m_lock; o.pb_unlock = m_unlock;
    o.pb_plane_base = m_base; o.pb_plane_bpr = m_bpr; o.pb_release = m_release;
    o.dest_attrs_pixel_format = m_dest_attrs_pixfmt;
    o.pb_pool_create = m_pool_create; o.pb_pool_alloc = m_pool_alloc; o.pb_pool_release = m_pool_release;
    o.cf_handle_create = m_cf_handle_create; o.cf_retain = m_cf_retain;
    o.cf_release = m_cf_release; o.cf_retain_count = m_cf_retain_count;
    o.cf_str_get_utf8 = m_cf_str_get_utf8; o.cf_bool_true = &g_mock_bool_true;
    o.block_copy = m_block_copy; o.block_release = m_block_release;
    o.mem_alloc = m_alloc; o.mem_free = m_free;
    return o;
}

/* avcC: version 1, profile 66, nal length 4, 1 SPS, 1 PPS */
static const uint8_t AVCC[] = { 1, 66, 0, 30, 0xFF, 0xE1, 0, 4, 0x67, 66, 0, 30, 1, 0, 2, 0x68, 0xCE };

/* ---- output callback recorder ---- */
#define MAXREC 64
typedef struct {
    void *src;
    int32_t st;
    uint32_t info;
    int has_pb;
    int iosurface;
    int64_t pts;
    uint32_t w, h, fmt;
    uint8_t y0, uv0;
    int locked;
    int block_tag;
    int is_multi;
    void *tagged_group;
} rec_t;
static rec_t g_rec[MAXREC];
static int g_nrec;

static void record_img(rec_t *r, void *img) {
    if (!img) return;
    mpb_t *p = img;
    r->has_pb = 1;
    r->iosurface = p->iosurface_backed;
    r->w = p->w; r->h = p->h; r->fmt = p->fmt; r->locked = p->locked;
    r->y0 = p->plane[0][p->bpr[0] * 1 + 1];
    if (p->fmt == VT_CV_420V || p->fmt == VT_CV_420F) r->uv0 = p->plane[1][0];
    else r->uv0 = p->plane[0][2];
}

static void out_cb(void *refcon, void *src, int32_t st, uint32_t info, void *img, vt_cmtime_t pts,
                   vt_cmtime_t dur) {
    rec_t *r = &g_rec[g_nrec < MAXREC ? g_nrec++ : MAXREC - 1];
    (void)dur;
    CHECK(refcon == (void *)0xC0FFEE);
    memset(r, 0, sizeof(*r));
    r->src = src; r->st = st; r->info = info; r->pts = pts.value;
    record_img(r, img);
}

static void blk_single_invoke(void *blk, int32_t st, uint32_t info, void *img,
                              vt_cmtime_t pts, vt_cmtime_t dur) {
    mblk_single_t *b = (mblk_single_t *)blk;
    rec_t *r = &g_rec[g_nrec < MAXREC ? g_nrec++ : MAXREC - 1];
    (void)dur;
    CHECK(b->heap_copy == 1);
    memset(r, 0, sizeof(*r));
    r->st = st; r->info = info; r->pts = pts.value; r->block_tag = b->tag;
    record_img(r, img);
}

static void blk_multi_invoke(void *blk, int32_t st, uint32_t info, void *img,
                             void *tagged_group, vt_cmtime_t pts, vt_cmtime_t dur) {
    mblk_multi_t *b = (mblk_multi_t *)blk;
    rec_t *r = &g_rec[g_nrec < MAXREC ? g_nrec++ : MAXREC - 1];
    (void)dur;
    CHECK(b->heap_copy == 1);
    memset(r, 0, sizeof(*r));
    r->st = st; r->info = info; r->pts = pts.value; r->block_tag = b->tag;
    r->is_multi = 1; r->tagged_group = tagged_group;
    record_img(r, img);
}

/* ---- loopback IWVD server (supports sequential connections until stop) ---- */
enum { MODE_OK, MODE_REFUSE, MODE_ERR_ON_2, MODE_HANGUP_ON_3, MODE_SWALLOW_ODD, MODE_SWALLOW_ALL };
typedef struct {
    int lfd;
    int mode;
    volatile int stop;
    int opens, decodes, flushes, closes, keyframes;
    uint32_t last_nls, last_fmt, last_ext;
} srv_t;

static int send_frame(int fd, uint32_t seq, int64_t pts, uint32_t fmt, uint32_t w, uint32_t h) {
    uint32_t stride = fmt == VDEC_FMT_BGRA ? w * 4u + 32u : w + 16u;
    size_t n = vdec_frame_bytes(fmt, w, h, stride);
    uint8_t hdr[VDEC_FRAME_FIXED], *px = malloc(n);
    vdec_frame_t f = { pts, fmt, w, h, stride, fmt == VDEC_FMT_NV12 ? stride * h : 0, (uint32_t)n, NULL };
    int r;
    memset(px, (uint8_t)(pts & 0x7F), n);
    if (fmt == VDEC_FMT_NV12) memset(px + stride * h, 0x80, n - stride * h);
    else for (size_t i = 2; i < n; i += 4) px[i] = 0xEE;
    vdec_frame_build_hdr(hdr, &f);
    r = vdec_send_msg(fd, VDEC_MSG_FRAME, seq, hdr, sizeof(hdr), px, n);
    free(px);
    return r;
}

static void *srv_main(void *arg) {
    srv_t *s = arg;
    static uint8_t buf[VDEC_DECODE_FIXED + VDEC_MAX_AU];
    while (!s->stop) {
        struct pollfd pfd = { s->lfd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 20);
        if (pr <= 0) continue;
        int fd = accept(s->lfd, NULL, NULL);
        if (fd < 0) continue;
        int64_t held[64]; int nheld = 0;
        uint32_t w = 0, h = 0, fmt = 0;
        vdec_hdr_t hd;
        while (vdec_recv_msg(fd, &hd, buf, sizeof(buf)) == 0) {
            if (hd.type == VDEC_MSG_OPEN) {
                vdec_open_t o; uint8_t ok[VDEC_OPEN_OK_SIZE];
                s->opens++;
                if (vdec_open_parse(buf, hd.len, &o) || s->mode == MODE_REFUSE) {
                    uint8_t e[4] = { 0xFA, 0xFF, 0xFF, 0xFF }; /* -6 */
                    vdec_send_msg(fd, VDEC_MSG_ERROR, hd.seq, e, 4, NULL, 0); continue;
                }
                s->last_nls = o.nal_len_size; s->last_fmt = o.out_fmt; s->last_ext = o.extradata_len;
                w = o.width; h = o.height; fmt = o.out_fmt;
                memset(ok, 0, sizeof(ok));
                vdec_send_msg(fd, VDEC_MSG_OPEN_OK, hd.seq, ok, sizeof(ok), NULL, 0);
            } else if (hd.type == VDEC_MSG_DECODE) {
                vdec_decode_t d;
                s->decodes++;
                if (vdec_decode_parse(buf, hd.len, &d)) break;
                if (d.flags & VDEC_FLAG_KEYFRAME) s->keyframes++;
                if (s->mode == MODE_HANGUP_ON_3 && s->decodes == 3) break;
                if (s->mode == MODE_ERR_ON_2 && s->decodes == 2) {
                    uint8_t e[4] = { 0xFE, 0xFF, 0xFF, 0xFF };
                    vdec_send_msg(fd, VDEC_MSG_ERROR, hd.seq, e, 4, NULL, 0); continue;
                }
                if (s->mode == MODE_SWALLOW_ODD && (s->decodes & 1)) continue;
                if (s->mode == MODE_SWALLOW_ALL) continue;
                held[nheld++] = d.pts;
                if (nheld >= 2) { /* emit smallest pts (B-frame reorder) */
                    int m = held[0] < held[1] ? 0 : 1;
                    send_frame(fd, hd.seq, held[m], fmt, w, h);
                    held[m] = held[1 - m]; nheld = 1;
                }
            } else if (hd.type == VDEC_MSG_FLUSH) {
                s->flushes++;
                for (int i = 0; i < nheld; i++) send_frame(fd, hd.seq, held[i], fmt, w, h);
                nheld = 0;
                vdec_send_msg(fd, VDEC_MSG_FLUSH_DONE, hd.seq, NULL, 0, NULL, 0);
            } else if (hd.type == VDEC_MSG_CLOSE) {
                s->closes++;
                for (int i = 0; i < nheld; i++) send_frame(fd, hd.seq, held[i], fmt, w, h);
                vdec_send_msg(fd, VDEC_MSG_CLOSE_OK, hd.seq, NULL, 0, NULL, 0);
                break;
            }
        }
        close(fd);
    }
    return NULL;
}

static char g_path[108];
static pthread_t g_thr;
static srv_t g_srv;

static void srv_start(int mode) {
    struct sockaddr_un sa;
    memset(&g_srv, 0, sizeof(g_srv));
    g_srv.mode = mode;
    snprintf(g_path, sizeof(g_path), "/tmp/opencode/vtvd-%d.sock", (int)getpid());
    unlink(g_path);
    g_srv.lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa)); sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, g_path);
    if (bind(g_srv.lfd, (struct sockaddr *)&sa, sizeof(sa)) || listen(g_srv.lfd, 8)) { perror("bind"); exit(2); }
    pthread_create(&g_thr, NULL, srv_main, &g_srv);
}
static void srv_stop(void) {
    g_srv.stop = 1;
    shutdown(g_srv.lfd, SHUT_RDWR);
    pthread_join(g_thr, NULL);
    close(g_srv.lfd);
    unlink(g_path);
}

static vt_cmtime_t T(int64_t v) { vt_cmtime_t t = { v, 30, 1, 0 }; return t; }

static uint8_t *g_rx, *g_tx;
#define RXCAP (VDEC_FRAME_FIXED + 4096u * 1100u * 4u)
#define TXCAP (VDEC_MAX_AU)

static void test_pure(void) {
    vt_cmtime_t t = { 3, 2, 1, 0 }, bad = { 1, 0, 1, 0 }, inv = { 1, 30, 0, 0 };
    uint8_t hv[23] = { 1 };
    CHECK(vt_vdec_codec_for_subtype(VT_FOURCC_AVC1) == VDEC_CODEC_H264);
    CHECK(vt_vdec_codec_for_subtype(VT_FOURCC_HVC1) == VDEC_CODEC_HEVC);
    CHECK(vt_vdec_codec_for_subtype(VT_FOURCC_HEV1) == VDEC_CODEC_HEVC);
    CHECK(vt_vdec_codec_for_subtype(VT_FOURCC_VP09) == 0);
    CHECK(vt_vdec_codec_for_subtype(VT_FOURCC_AV01) == 0);
    CHECK(vt_vdec_codec_for_subtype(0x61707631u /* apv1 */) == 0);
    CHECK(vt_vdec_config_nal_len(VDEC_CODEC_H264, AVCC, sizeof(AVCC)) == 4);
    CHECK(vt_vdec_config_nal_len(VDEC_CODEC_H264, AVCC, 3) < 0);
    hv[21] = 0xFD; /* lengthSizeMinusOne = 1 */
    CHECK(vt_vdec_config_nal_len(VDEC_CODEC_HEVC, hv, sizeof(hv)) == 2);
    hv[21] = 0xFE;
    CHECK(vt_vdec_config_nal_len(VDEC_CODEC_HEVC, hv, sizeof(hv)) < 0); /* 3 invalid */
    CHECK(vt_vdec_config_nal_len(VDEC_CODEC_HEVC, hv, 22) < 0);
    CHECK(vt_vdec_config_nal_len(7, hv, sizeof(hv)) < 0);
    CHECK(vt_vdec_cmtime_to_us(&t) == 1500000);
    CHECK(vt_vdec_cmtime_to_us(&bad) == INT64_MIN);
    CHECK(vt_vdec_cmtime_to_us(&inv) == INT64_MIN);
    /* 092 default when omitted (0) is BGRA; explicit 420v maps to NV12. */
    CHECK(vt_vdec_wire_fmt_for_cv(0) == VDEC_FMT_BGRA);
    CHECK(vt_vdec_wire_fmt_for_cv(VT_CV_BGRA) == VDEC_FMT_BGRA);
    CHECK(vt_vdec_wire_fmt_for_cv(VT_CV_420V) == VDEC_FMT_NV12);
    CHECK(vt_vdec_wire_fmt_for_cv(0x79343230u) == 0);
    CHECK(vt_vdec_status_from_bridge(VDEC_E_UNAVAILABLE) == -12906);
    CHECK(vt_vdec_status_from_bridge(VDEC_E_IO) == kVT_VideoDecoderMalfunctionErr);
}

static void test_codec_gate_and_unavailable(void) {
    vt_vdec_ops_t o = mk_ops();
    vt_vdec_session_t *s = calloc(1, sizeof(*s));
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    mfmt_t f = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    void *h = (void *)1;

    /* Unset socket -> HW decode unsupported for all codecs; fallback -12906. */
    vt_vdec_frontend_setup(&o, NULL, 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_AVC1) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_HVC1) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_HEV1) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_VP09) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_AV01) == 0);
    CHECK(vt_vdec_probe_helper(NULL) == 0);
    CHECK(vt_vdec_probe_helper("/tmp/opencode/vtvd-nonexistent.sock") == 0);

    /* Nonexistent socket path -> HW decode unsupported; fallback -12906. */
    unlink("/tmp/opencode/vtvd-nonexistent.sock");
    vt_vdec_frontend_setup(&o, "/tmp/opencode/vtvd-nonexistent.sock", 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_AVC1) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_HVC1) == 0);
    CHECK(vt_vdec_VTDecompressionSessionCreateWithOptions(NULL, &f, NULL, NULL, &rec, NULL, &h) == -12906);
    CHECK(h == NULL && g_alloc_live == 0 && g_cf_live == 0);

    /* Live helper socket -> ONLY avc1/hvc1/hev1 return true; VP9/AV1 MUST return false! */
    srv_start(MODE_OK);
    vt_vdec_frontend_setup(&o, g_path, 0);
    CHECK(vt_vdec_probe_helper(g_path) == 1);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_AVC1) == 1);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_HVC1) == 1);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_HEV1) == 1);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_VP09) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(VT_FOURCC_AV01) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(0x6d703476u /* mp4v */) == 0);
    CHECK(vt_vdec_VTIsHardwareDecodeSupported(0) == 0);
    srv_stop();

    /* Session-level unavailable checks. */
    CHECK(vt_vdec_session_init(s, &o, NULL, &f, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == -12906);
    CHECK(vt_vdec_session_init(s, &o, "", &f, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == -12906);
    CHECK(vt_vdec_session_init(s, &o, "/tmp/opencode/vtvd-nonexistent.sock", &f, 0, NULL, &rec, 0,
                               g_rx, RXCAP, g_tx, TXCAP) == -12906);
    CHECK(s->cli.fd == -1 && !s->valid);
    CHECK(vt_vdec_session_decode(s, NULL, 0, NULL, NULL) == kVT_InvalidSessionErr);
    CHECK(vt_vdec_session_wait(s) == kVT_InvalidSessionErr);
    vt_vdec_session_invalidate(s);
    vt_vdec_frontend_setup(&o, NULL, 0);
    CHECK(vt_vdec_VTDecompressionSessionCreate(NULL, &f, NULL, NULL, &rec, &h) == -12906);
    CHECK(h == NULL);
    CHECK(vt_vdec_VTDecompressionSessionDecodeFrame((void *)&f, NULL, 0, NULL, NULL) == kVT_InvalidSessionErr);
    CHECK(g_alloc_live == 0 && g_cf_live == 0 && g_pool_live == 0);
    free(s);
}

static void test_bad_format(void) {
    vt_vdec_ops_t o = mk_ops();
    vt_vdec_session_t *s = calloc(1, sizeof(*s));
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    mfmt_t vp9 = { VT_FOURCC_VP09, 64, 32, AVCC, sizeof(AVCC) };
    mfmt_t av1 = { VT_FOURCC_AV01, 64, 32, AVCC, sizeof(AVCC) };
    mfmt_t nocfg = { VT_FOURCC_AVC1, 64, 32, NULL, 0 };
    mfmt_t huge = { VT_FOURCC_AVC1, 8192, 32, AVCC, sizeof(AVCC) };
    mfmt_t ok = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    CHECK(vt_vdec_session_init(s, &o, "x", &vp9, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == -12906);
    CHECK(vt_vdec_session_init(s, &o, "x", &av1, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == -12906);
    CHECK(vt_vdec_session_init(s, &o, "x", &nocfg, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == kVT_VideoDecoderBadDataErr);
    CHECK(vt_vdec_session_init(s, &o, "x", &huge, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == kVT_VideoDecoderUnsupportedDataFormatErr);
    CHECK(vt_vdec_session_init(s, &o, "x", &ok, 0x79343230u, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == kVT_VideoDecoderUnsupportedDataFormatErr);
    CHECK(vt_vdec_session_init(s, &o, "x", &ok, 0, NULL, &rec, 0, g_rx, 8, g_tx, TXCAP) == kVT_ParameterErr);
    CHECK(vt_vdec_session_init(NULL, &o, "x", &ok, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == kVT_ParameterErr);
    free(s);
}

static void run_stream(uint32_t cvfmt, int n, uint32_t depth) {
    vt_vdec_ops_t o = mk_ops();
    vt_vdec_session_t *s = calloc(1, sizeof(*s));
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    mfmt_t f = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    mfmt_t f2 = { VT_FOURCC_AVC1, 64, 48, AVCC, sizeof(AVCC) };
    uint8_t au[8] = { 0, 0, 0, 4, 0x65, 1, 2, 3 };
    uint32_t info = 99;
    uint32_t expect_cv = (cvfmt == VT_CV_420V || cvfmt == VT_CV_420F) ? cvfmt : VT_CV_BGRA;
    uint32_t expect_wire = (cvfmt == VT_CV_420V || cvfmt == VT_CV_420F) ? VDEC_FMT_NV12 : VDEC_FMT_BGRA;
    int i, ok = 1;
    g_nrec = 0;
    srv_start(MODE_OK);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, cvfmt, NULL, &rec, depth, g_rx, RXCAP, g_tx, TXCAP) == 0);
    CHECK(s->valid && s->nal_len_size == 4 && s->codec == VDEC_CODEC_H264);
    CHECK(s->cv_fmt == expect_cv && s->wire_fmt == expect_wire);
    CHECK(g_pool_live == 1 && g_last_pool_min >= 6u && g_last_pool_fmt == expect_cv && g_last_pool_iosurface == 1);
    CHECK(vt_vdec_session_can_accept(s, &f) == 1);
    CHECK(vt_vdec_session_can_accept(s, &f2) == 0);
    /* decode order I P B B: pts 0 3 1 2 ... */
    for (i = 0; i < n; i++) {
        int64_t p = (i % 4 == 0) ? i : (i % 4 == 1) ? i + 2 : i - 1;
        msbuf_t b = { au, sizeof(au), T(p), T(1), i % 4 == 0 };
        CHECK(vt_vdec_session_decode(s, &b, VT_DECODE_ENABLE_ASYNC, (void *)(intptr_t)(1000 + p), &info) == 0);
        CHECK(info == VT_INFO_ASYNC);
    }
    CHECK(vt_vdec_session_wait(s) == 0);
    CHECK(s->inflight == 0);
    CHECK(g_nrec == n);
    /* Verify buffer pool actually reused buffers instead of allocating one per frame! */
    CHECK(g_last_pool_created <= 2u && g_last_pool_reused == (uint32_t)(n - (int)g_last_pool_created));
    for (i = 0; i < g_nrec; i++) {
        rec_t *r = &g_rec[i];
        if (r->st != 0 || !r->has_pb || !r->iosurface ||
            r->src != (void *)(intptr_t)(1000 + r->pts) || r->w != 64 ||
            r->h != 32 || r->fmt != expect_cv || r->locked != 0 ||
            r->y0 != (uint8_t)((r->pts * 1000000 / 30) & 0x7F) ||
            r->uv0 != (expect_cv == VT_CV_BGRA ? 0xEE : 0x80))
            ok = 0;
        if (i && g_rec[i].pts <= g_rec[i - 1].pts) ok = 0; /* reordered stream comes back sorted */
        if (!ok) {
            fprintf(stderr, "rec %d st=%d pb=%d pts=%lld src=%p w=%u h=%u fmt=%x y0=%u uv0=%u\n", i,
                    r->st, r->has_pb, (long long)r->pts, r->src, r->w, r->h, r->fmt, r->y0, r->uv0);
            break;
        }
    }
    CHECK(ok);
    CHECK(s->frames_out == (uint32_t)n && s->errors == 0);
    vt_vdec_session_invalidate(s);
    CHECK(!s->valid && s->cli.fd == -1 && g_pool_live == 0 && g_pb_live == 0);
    CHECK(vt_vdec_session_decode(s, &f, 0, NULL, NULL) == kVT_InvalidSessionErr);
    srv_stop();
    CHECK(g_srv.opens == 1 && g_srv.decodes == n && g_srv.flushes == 1 && g_srv.closes == 1);
    CHECK(g_srv.last_nls == 4 && g_srv.last_ext == sizeof(AVCC));
    CHECK(g_srv.last_fmt == expect_wire);
    CHECK(g_srv.keyframes == (n + 3) / 4);
    free(s);
}

static void test_refuse(void) {
    vt_vdec_ops_t o = mk_ops();
    vt_vdec_session_t *s = calloc(1, sizeof(*s));
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    mfmt_t f = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    srv_start(MODE_REFUSE);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == -12906);
    CHECK(!s->valid && s->cli.fd == -1 && g_pool_live == 0);
    srv_stop();
    free(s);
}

static void test_errors(void) {
    vt_vdec_ops_t o = mk_ops();
    vt_vdec_session_t *s = calloc(1, sizeof(*s));
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    mfmt_t f = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    uint8_t au[8] = { 0, 0, 0, 4, 0x65, 1, 2, 3 };
    int i, bad = 0, good = 0;

    /* ERROR on 2nd AU -> callback with BadData, stream continues. */
    g_nrec = 0;
    srv_start(MODE_ERR_ON_2);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, 0, NULL, &rec, 1, g_rx, RXCAP, g_tx, TXCAP) == 0);
    for (i = 0; i < 4; i++) {
        msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
        CHECK(vt_vdec_session_decode(s, &b, 0, (void *)(intptr_t)i, NULL) == 0);
    }
    CHECK(vt_vdec_session_wait(s) == 0);
    for (i = 0; i < g_nrec; i++) {
        if (g_rec[i].st == kVT_VideoDecoderBadDataErr && !g_rec[i].has_pb &&
            (g_rec[i].info & VT_INFO_FRAME_DROPPED)) bad++;
        if (g_rec[i].st == 0 && g_rec[i].has_pb) good++;
    }
    CHECK(bad == 1 && good == 3 && g_nrec == 4);
    vt_vdec_session_invalidate(s);
    srv_stop();

    /* Empty AU / bad sample + pixel buffer allocation failure. */
    srv_start(MODE_OK);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == 0);
    {
        msbuf_t b = { au, 0, T(0), T(1), 0 };
        CHECK(vt_vdec_session_decode(s, &b, 0, NULL, NULL) == kVT_VideoDecoderBadDataErr);
        CHECK(vt_vdec_session_decode(s, NULL, 0, NULL, NULL) == kVT_ParameterErr);
        CHECK(s->valid);
    }
    g_nrec = 0; g_pb_fail = 1;
    for (i = 0; i < 3; i++) {
        msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
        CHECK(vt_vdec_session_decode(s, &b, 0, NULL, NULL) == 0);
    }
    CHECK(vt_vdec_session_wait(s) == 0);
    CHECK(g_nrec == 3 && g_rec[0].st == kVT_AllocationFailedErr && !g_rec[0].has_pb);
    g_pb_fail = 0;
    vt_vdec_session_invalidate(s);
    srv_stop();

    /* Helper hangs up mid-stream -> pending frames fail, session dead, no hang. */
    g_nrec = 0;
    srv_start(MODE_HANGUP_ON_3);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, 0, NULL, &rec, 8, g_rx, RXCAP, g_tx, TXCAP) == 0);
    {
        int32_t st = 0;
        for (i = 0; i < 12 && st == 0; i++) {
            msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
            st = vt_vdec_session_decode(s, &b, 0, NULL, NULL);
        }
        if (st == 0) st = vt_vdec_session_wait(s);
        CHECK(st == kVT_VideoDecoderMalfunctionErr);
        CHECK(!s->valid && s->inflight == 0);
        CHECK(g_nrec >= 1 && g_rec[g_nrec - 1].st == kVT_VideoDecoderMalfunctionErr);
    }
    vt_vdec_session_invalidate(s);
    srv_stop();

    /* Decoder swallows AUs: wait() terminates; invalid pts synthesised. */
    g_nrec = 0;
    srv_start(MODE_SWALLOW_ODD);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, 0, NULL, &rec, 2, g_rx, RXCAP, g_tx, TXCAP) == 0);
    for (i = 0; i < 6; i++) {
        vt_cmtime_t inv = { 0, 0, 0, 0 };
        msbuf_t b = { au, sizeof(au), inv, inv, 0 };
        CHECK(vt_vdec_session_decode(s, &b, 0, NULL, NULL) == 0);
    }
    CHECK(vt_vdec_session_wait(s) == 0);
    for (i = 0, good = 0; i < g_nrec; i++) good += g_rec[i].has_pb;
    CHECK(good == 3 && s->inflight == 0);
    vt_vdec_session_invalidate(s);
    srv_stop();

    /* Decoder never outputs: ring fills, oldest reaped as dropped, no deadlock. */
    g_nrec = 0;
    srv_start(MODE_SWALLOW_ALL);
    CHECK(vt_vdec_session_init(s, &o, g_path, &f, 0, NULL, &rec, 0, g_rx, RXCAP, g_tx, TXCAP) == 0);
    for (i = 0; i < (int)VT_VDEC_PENDING + 3; i++) {
        msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
        CHECK(vt_vdec_session_decode(s, &b, 0, (void *)(intptr_t)(500 + i), NULL) == 0);
    }
    CHECK(g_nrec == 3 && g_rec[0].src == (void *)500 && g_rec[2].src == (void *)502);
    CHECK(g_rec[0].st == 0 && !g_rec[0].has_pb && (g_rec[0].info & VT_INFO_FRAME_DROPPED));
    CHECK(vt_vdec_session_wait(s) == 0);
    CHECK(s->inflight == 0 && g_nrec == (int)VT_VDEC_PENDING + 3);
    vt_vdec_session_invalidate(s);
    srv_stop();
    CHECK(g_pb_live == 0 && g_pool_live == 0);
    free(s);
}

static void test_cf_handle_and_properties(void) {
    vt_vdec_ops_t o = mk_ops();
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    mfmt_t f = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    uint8_t au[8] = { 0, 0, 0, 4, 0x65, 1, 2, 3 };
    void *h = NULL, *h2 = NULL;
    const void *prop_val = NULL;
    uint32_t info = 0;
    mcf_t k_rt = { MCF_STR, 1, 0, 0, 0, 0, "RealTime" };
    mcf_t k_tc = { MCF_STR, 1, 0, 0, 0, 0, "ThreadCount" };
    mcf_t k_pool = { MCF_STR, 1, 0, 0, 0, 0, "OutputPoolRequestedMinimumBufferCount" };
    mcf_t k_hw = { MCF_STR, 1, 0, 0, 0, 0, "UsingHardwareAcceleratedVideoDecoder" };
    mcf_t k_bad = { MCF_STR, 1, 0, 0, 0, 0, "SomeUnknownProperty" };
    int i, freed_before;
    uint64_t old_id;

    g_nrec = 0;
    srv_start(MODE_OK);
    vt_vdec_frontend_setup(&o, g_path, 0); /* 0 -> default BGRA! */

    /* 1. Create -> real CF object with rc=2 (1 caller + 1 shim table extra retain). */
    CHECK(vt_vdec_VTDecompressionSessionCreate(NULL, &f, NULL, NULL, &rec, &h) == 0);
    CHECK(h != NULL);
    CHECK(((mcf_t *)h)->kind == MCF_DATA);
    CHECK(m_cf_retain_count(NULL, h) == 2);
    CHECK(vt_vdec_is_shim_session(h) == 1);
    CHECK(vt_vdec_is_shim_session(&f) == 0);
    CHECK(vt_vdec_is_shim_session(NULL) == 0);
    CHECK(g_alloc_live == 2 && g_pool_live == 1 && g_last_pool_fmt == VT_CV_BGRA && g_last_pool_min >= 6u);

    /* Guest CFRetain/CFRelease works cleanly on the handle. */
    CHECK(m_cf_retain(NULL, h) == h && m_cf_retain_count(NULL, h) == 3);
    m_cf_release(NULL, h);
    CHECK(m_cf_retain_count(NULL, h) == 2);

    /* VTSessionSetProperty / VTSessionCopyProperty. */
    CHECK(vt_vdec_VTSessionSetProperty(h, &k_rt, &g_mock_bool_true) == VT_OK);
    CHECK(vt_vdec_VTSessionSetProperty(h, &k_tc, NULL) == VT_OK);
    CHECK(vt_vdec_VTSessionSetProperty(h, &k_pool, NULL) == VT_OK);
    CHECK(vt_vdec_VTSessionSetProperty(h, &k_bad, NULL) == kVT_PropertyNotSupportedErr);
    CHECK(vt_vdec_VTSessionCopyProperty(h, &k_hw, NULL, &prop_val) == VT_OK && prop_val == &g_mock_bool_true);
    CHECK(vt_vdec_VTSessionCopyProperty(h, &k_bad, NULL, &prop_val) == kVT_PropertyNotSupportedErr && prop_val == NULL);

    /* DecodeFrameWithOptions drops options and delivers BGRA frames. */
    CHECK(vt_vdec_VTDecompressionSessionCanAcceptFormatDescription(h, &f) == 1);
    for (i = 0; i < 5; i++) {
        msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
        CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOptions(
                  h, &b, 1, (const void *)0x1234, (void *)(intptr_t)(200 + i), &info) == 0);
    }
    CHECK(vt_vdec_VTDecompressionSessionFinishDelayedFrames(h) == 0);
    CHECK(vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(h) == 0);
    CHECK(g_nrec == 5 && g_rec[0].fmt == VT_CV_BGRA && g_rec[0].uv0 == 0xEE);

    /* Invalidate -> closes socket & frees rx/tx/pool, keeps zombie handle so CFRelease is safe! */
    vt_vdec_VTDecompressionSessionInvalidate(h);
    CHECK(g_alloc_live == 0 && g_pool_live == 0 && g_pb_live == 0);
    CHECK(vt_vdec_is_shim_session(h) == 1); /* zombie: still ours, never forwarded to Apple VT! */
    CHECK(vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(h) == kVT_InvalidSessionErr);
    CHECK(vt_vdec_VTDecompressionSessionDecodeFrame(h, &f, 0, NULL, NULL) == kVT_InvalidSessionErr);
    CHECK(vt_vdec_VTDecompressionSessionCanAcceptFormatDescription(h, &f) == 0);
    CHECK(vt_vdec_VTSessionSetProperty(h, &k_rt, NULL) == kVT_InvalidSessionErr);
    /* Second Invalidate on zombie is a safe no-op. */
    vt_vdec_VTDecompressionSessionInvalidate(h);
    CHECK(m_cf_retain_count(NULL, h) == 2);

    /* Guest drops its Create reference via CFRelease -> rc drops 2 -> 1 (safe, no crash!). */
    old_id = ((mcf_t *)h)->id;
    freed_before = g_cf_freed;
    m_cf_release(NULL, h);
    CHECK(m_cf_retain_count(NULL, h) == 1 && g_cf_freed == freed_before);

    /* Next Create lazily reaps the zombie slot (drops our extra retain, rc -> 0, frees CFData!). */
    CHECK(vt_vdec_VTDecompressionSessionCreate(NULL, &f, NULL, NULL, &rec, &h2) == 0);
    CHECK(h2 != NULL && ((mcf_t *)h2)->id != old_id && vt_vdec_is_shim_session(h2) == 1);
    CHECK(g_cf_freed == freed_before + 1 && g_cf_live == 1); /* old h freed; only h2 alive! */

    /* Forgot-Invalidate case: caller calls CFRelease(h2) directly without Invalidate -> reaped! */
    m_cf_release(NULL, h2);
    CHECK(m_cf_retain_count(NULL, h2) == 1);
    vt_vdec_frontend_reap();
    CHECK(vt_vdec_is_shim_session(h2) == 0 && g_cf_live == 0 && g_alloc_live == 0 && g_pool_live == 0);

    /* Slot reuse across > VT_VDEC_MAX_SESSIONS (12 sequential sessions, 0 leaks). */
    for (i = 0; i < (int)VT_VDEC_MAX_SESSIONS + 4; i++) {
        void *hs = NULL;
        CHECK(vt_vdec_VTDecompressionSessionCreate(NULL, &f, NULL, NULL, &rec, &hs) == 0);
        CHECK(hs != NULL);
        vt_vdec_VTDecompressionSessionInvalidate(hs);
        m_cf_release(NULL, hs);
    }
    vt_vdec_frontend_reap();
    CHECK(g_cf_live == 0 && g_alloc_live == 0 && g_pool_live == 0 && g_pb_live == 0);

    srv_stop();
    /* Frontend with helper refusing open releases buffers & CF objects cleanly. */
    srv_start(MODE_REFUSE);
    CHECK(vt_vdec_VTDecompressionSessionCreate(NULL, &f, NULL, NULL, &rec, &h) == -12906);
    CHECK(h == NULL && g_alloc_live == 0 && g_cf_live == 0 && g_pool_live == 0);
    srv_stop();
    vt_vdec_frontend_setup(NULL, NULL, 0);
}

static void test_block_variants_and_pixfmt_selection(void) {
    vt_vdec_ops_t o = mk_ops();
    mfmt_t f = { VT_FOURCC_AVC1, 64, 32, AVCC, sizeof(AVCC) };
    uint8_t au[8] = { 0, 0, 0, 4, 0x65, 1, 2, 3 };
    void *h = NULL;
    uint32_t info = 0;
    int i;

    srv_start(MODE_OK);
    vt_vdec_frontend_setup(&o, g_path, 0); /* default BGRA when caller omits pixel format */

    /* 1. CreateWithOptions with rec=NULL (AVFoundation/Fig pattern) + OutputHandler & MultiImage blocks. */
    CHECK(vt_vdec_VTDecompressionSessionCreateWithOptions(
              NULL, &f, NULL, NULL, NULL, (const void *)0x5678, &h) == 0);
    CHECK(h != NULL && g_srv.last_fmt == VDEC_FMT_BGRA);

    /* Plain DecodeFrame without a session callback returns kVT_ParameterErr. */
    {
        msbuf_t b = { au, sizeof(au), T(0), T(1), 1 };
        CHECK(vt_vdec_VTDecompressionSessionDecodeFrame(h, &b, 0, NULL, NULL) == kVT_ParameterErr);
        CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(h, &b, 0, NULL, NULL) == kVT_ParameterErr);
        CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(h, &b, 0, NULL, NULL) == kVT_ParameterErr);
    }

    g_nrec = 0;
    for (i = 0; i < 6; i++) {
        msbuf_t b = { au, sizeof(au), T(i), T(1), i == 0 };
        if (i < 2) {
            mblk_single_t blk = { { NULL, 1, 0, blk_single_invoke, NULL }, 100 + i, 0 };
            CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(h, &b, 1, &info, &blk) == 0);
        } else if (i < 4) {
            mblk_single_t blk = { { NULL, 1, 0, blk_single_invoke, NULL }, 200 + i, 0 };
            CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndOutputHandler(
                      h, &b, 1, (const void *)0x9999, &info, &blk) == 0);
        } else if (i == 4) {
            mblk_multi_t blk = { { NULL, 2, 0, blk_multi_invoke, NULL }, 300 + i, 0 };
            CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(
                      h, &b, 1, &info, &blk) == 0);
        } else {
            mblk_multi_t blk = { { NULL, 2, 0, blk_multi_invoke, NULL }, 400 + i, 0 };
            CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOptionsAndMultiImageCapableOutputHandler(
                      h, &b, 1, (const void *)0xABCD, &info, &blk) == 0);
        }
        CHECK(info == VT_INFO_ASYNC);
    }
    CHECK(vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(h) == 0);
    CHECK(g_nrec == 6 && g_blk_live == 0);
    for (i = 0; i < 6; i++) {
        int expect_tag = (i < 2) ? 100 + i : (i < 4) ? 200 + i : (i == 4) ? 304 : 405;
        CHECK(g_rec[i].st == 0 && g_rec[i].has_pb && g_rec[i].iosurface);
        CHECK(g_rec[i].fmt == VT_CV_BGRA && g_rec[i].uv0 == 0xEE);
        CHECK(g_rec[i].block_tag == expect_tag);
        if (i >= 4) CHECK(g_rec[i].is_multi == 1 && g_rec[i].tagged_group == NULL);
        else CHECK(g_rec[i].is_multi == 0);
    }
    vt_vdec_VTDecompressionSessionInvalidate(h);
    m_cf_release(NULL, h);
    vt_vdec_frontend_reap();
    CHECK(g_cf_live == 0 && g_blk_live == 0 && g_pool_live == 0 && g_pb_live == 0);

    /* 2. Explicit 420v request in destinationImageBufferAttributes MUST be honored (even if default is BGRA)! */
    {
        mcf_t *dest420 = mcf_new(MCF_DICT);
        dest420->req_pixfmt = VT_CV_420V;
        vt_vdec_frontend_setup(&o, g_path, VT_CV_BGRA);
        g_nrec = 0;
        CHECK(vt_vdec_VTDecompressionSessionCreateWithOptions(NULL, &f, NULL, dest420, NULL, NULL, &h) == 0);
        CHECK(g_srv.last_fmt == VDEC_FMT_NV12);
        CHECK(g_last_pool_fmt == VT_CV_420V && g_last_pool_min >= 6u);
        /* Caller releases dest_attrs right after Create: session retained its own ref! */
        m_cf_release(NULL, dest420);
        CHECK(dest420->refs == 1);
        for (i = 0; i < 3; i++) {
            msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
            mblk_single_t blk = { { NULL, 1, 0, blk_single_invoke, NULL }, 500 + i, 0 };
            CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(h, &b, 1, &info, &blk) == 0);
        }
        CHECK(vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(h) == 0);
        CHECK(g_nrec == 3 && g_rec[0].fmt == VT_CV_420V && g_rec[0].uv0 == 0x80);
        vt_vdec_VTDecompressionSessionInvalidate(h);
        m_cf_release(NULL, h);
        vt_vdec_frontend_reap();
        CHECK(g_cf_live == 0 && g_blk_live == 0 && g_pool_live == 0 && g_pb_live == 0);
    }
    srv_stop();

    /* 3. Invalidate with pending copied blocks (swallowed by server) -> zero block leaks! */
    srv_start(MODE_SWALLOW_ALL);
    vt_vdec_frontend_setup(&o, g_path, 0);
    CHECK(vt_vdec_VTDecompressionSessionCreateWithOptions(NULL, &f, NULL, NULL, NULL, NULL, &h) == 0);
    for (i = 0; i < 4; i++) {
        msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
        mblk_single_t blk = { { NULL, 1, 0, blk_single_invoke, NULL }, 600 + i, 0 };
        CHECK(vt_vdec_VTDecompressionSessionDecodeFrameWithOutputHandler(h, &b, 1, NULL, &blk) == 0);
    }
    CHECK(g_blk_live == 4);
    vt_vdec_VTDecompressionSessionInvalidate(h);
    CHECK(g_blk_live == 0);
    m_cf_release(NULL, h);
    vt_vdec_frontend_reap();
    CHECK(g_cf_live == 0 && g_alloc_live == 0 && g_pool_live == 0);
    srv_stop();

    /* 4. Hangup mid-stream with pending blocks -> blocks invoked with MalfunctionErr and released! */
    srv_start(MODE_HANGUP_ON_3);
    vt_vdec_frontend_setup(&o, g_path, 0);
    CHECK(vt_vdec_VTDecompressionSessionCreateWithOptions(NULL, &f, NULL, NULL, NULL, NULL, &h) == 0);
    g_nrec = 0;
    {
        int32_t st = 0;
        for (i = 0; i < 6 && st == 0; i++) {
            msbuf_t b = { au, sizeof(au), T(i), T(1), 0 };
            mblk_multi_t blk = { { NULL, 2, 0, blk_multi_invoke, NULL }, 700 + i, 0 };
            st = vt_vdec_VTDecompressionSessionDecodeFrameWithMultiImageCapableOutputHandler(h, &b, 1, NULL, &blk);
        }
        if (st == 0) st = vt_vdec_VTDecompressionSessionWaitForAsynchronousFrames(h);
        CHECK(st == kVT_VideoDecoderMalfunctionErr);
        CHECK(g_blk_live == 0);
        CHECK(g_nrec >= 1 && g_rec[g_nrec - 1].st == kVT_VideoDecoderMalfunctionErr);
    }
    vt_vdec_VTDecompressionSessionInvalidate(h);
    m_cf_release(NULL, h);
    vt_vdec_frontend_reap();
    CHECK(g_cf_live == 0 && g_blk_live == 0 && g_alloc_live == 0 && g_pool_live == 0 && g_pb_live == 0);
    srv_stop();
    vt_vdec_frontend_setup(NULL, NULL, 0);
}

/* ---- vt_vdec_ops_resolve with fake CoreMedia/CF/CV/Blocks ---- */

enum {
    FC_STR = 1, FC_DATA = 2, FC_ARR = 3, FC_NUM = 4, FC_DICT = 5, FC_BOOL = 6
};
typedef struct {
    int type;
    long refs;
    int64_t num;
    char str[64];
    uint8_t bytes[32];
    long len;
    const void *arr[4];
    long arr_cnt;
    const void *k[8];
    const void *v[8];
    int nkv;
} fcf_t;

static fcf_t FKEY_ATOMS = { FC_STR, 99, 0, "atoms", {0}, 0, {0}, 0, {0}, {0}, 0 };
static fcf_t FKEY_PIXFMT = { FC_STR, 99, 0, "PixelFormatType", {0}, 0, {0}, 0, {0}, {0}, 0 };
static fcf_t FKEY_WIDTH = { FC_STR, 99, 0, "Width", {0}, 0, {0}, 0, {0}, {0}, 0 };
static fcf_t FKEY_HEIGHT = { FC_STR, 99, 0, "Height", {0}, 0, {0}, 0, {0}, {0}, 0 };
static fcf_t FKEY_IOSURF = { FC_STR, 99, 0, "IOSurfaceProperties", {0}, 0, {0}, 0, {0}, {0}, 0 };
static fcf_t FKEY_MINBUF = { FC_STR, 99, 0, "MinimumBufferCount", {0}, 0, {0}, 0, {0}, {0}, 0 };
static fcf_t FBOOL_TRUE = { FC_BOOL, 99, 1, "", {0}, 0, {0}, 0, {0}, {0}, 0 };
static const void *g_key_atoms = &FKEY_ATOMS;
static const void *g_key_pixfmt = &FKEY_PIXFMT;
static const void *g_key_width = &FKEY_WIDTH;
static const void *g_key_height = &FKEY_HEIGHT;
static const void *g_key_iosurf = &FKEY_IOSURF;
static const void *g_key_minbuf = &FKEY_MINBUF;
static const void *g_bool_true = &FBOOL_TRUE;
static int g_dummy_cb_k, g_dummy_cb_v;
static int g_fcf_live;
static int g_fpool_saw_iosurf, g_fpool_saw_minbuf, g_fpool_live;

static fcf_t *fcf_new(int t) {
    fcf_t *o = calloc(1, sizeof(*o));
    o->type = t; o->refs = 1; g_fcf_live++;
    return o;
}
static const void *f_retain(const void *p) {
    fcf_t *o = (fcf_t *)p;
    if (o && o->refs < 50) o->refs++;
    return o;
}
static void f_release(const void *p) {
    fcf_t *o = (fcf_t *)p;
    if (!o || o->refs >= 50) return;
    if (--o->refs == 0) {
        if (o->type == FC_DICT) {
            for (int i = 0; i < o->nkv; i++) f_release(o->v[i]);
        }
        g_fcf_live--;
        free(o);
    }
}
static long f_rc(const void *p) { return p ? ((const fcf_t *)p)->refs : 0; }
static uint32_t f_subtype(const void *f) { (void)f; return VT_FOURCC_HVC1; }
static vt_dims_t f_dims(const void *f) { (void)f; vt_dims_t d = { 1920, 1080 }; return d; }
static uint8_t g_hvcc[23] = { 1, [21] = 0xFF };
static fcf_t g_hvcc_data = { FC_DATA, 99, 0, "", {0}, 23, {0}, 0, {0}, {0}, 0 };
static fcf_t g_hvcc_arr = { FC_ARR, 99, 0, "", {0}, 0, { &g_hvcc_data }, 1, {0}, {0}, 0 };
static fcf_t g_atoms_dict = { FC_DICT, 99, 0, "atoms_dict", {0}, 0, {0}, 0, {0}, {0}, 0 };

static const void *f_ext(const void *f, const void *k) { (void)f; return k == &FKEY_ATOMS ? &g_atoms_dict : NULL; }
static const void *f_strcreate(const void *a, const char *s, uint32_t e) {
    fcf_t *o = fcf_new(FC_STR); (void)a; CHECK(e == 0x08000100u);
    strncpy(o->str, s, sizeof(o->str) - 1); return o;
}
static uint8_t f_strget(const void *s, char *b, long cap, uint32_t e) {
    const fcf_t *o = s; (void)e;
    if (!o || o->type != FC_STR || (long)strlen(o->str) + 1 > cap) return 0;
    strcpy(b, o->str); return 1;
}
static const void *f_dictget(const void *d, const void *k) {
    const fcf_t *di = d, *ki = k;
    if (!di || !ki) return NULL;
    if (di == &g_atoms_dict) return strcmp(ki->str, "hvcC") == 0 ? &g_hvcc_arr : NULL;
    for (int i = 0; i < di->nkv; i++) if (di->k[i] == k) return di->v[i];
    return NULL;
}
static void *f_dictmut(const void *a, long cap, const void *kcb, const void *vcb) {
    (void)a; (void)cap; (void)kcb; (void)vcb; return fcf_new(FC_DICT);
}
static void *f_dictcopy(const void *a, long cap, const void *src) {
    const fcf_t *s = src; fcf_t *d = fcf_new(FC_DICT);
    (void)a; (void)cap;
    if (s && s->type == FC_DICT) {
        for (int i = 0; i < s->nkv; i++) {
            d->k[i] = s->k[i]; d->v[i] = f_retain(s->v[i]);
        }
        d->nkv = s->nkv;
    }
    return d;
}
static void f_dictset(void *d, const void *k, const void *v) {
    fcf_t *di = d;
    for (int i = 0; i < di->nkv; i++) {
        if (di->k[i] == k) { f_release(di->v[i]); di->v[i] = f_retain(v); return; }
    }
    if (di->nkv < 8) { di->k[di->nkv] = k; di->v[di->nkv] = f_retain(v); di->nkv++; }
}
static const void *f_numcreate(const void *a, long type, const void *vp) {
    fcf_t *o = fcf_new(FC_NUM); (void)a;
    o->num = (type == 3) ? (int64_t)(*(const int32_t *)vp) : *(const int64_t *)vp;
    return o;
}
static uint8_t f_numget(const void *n, long type, void *out) {
    const fcf_t *o = n;
    if (!o || o->type != FC_NUM) return 0;
    if (type == 4) *(int64_t *)out = o->num;
    else *(int32_t *)out = (int32_t)o->num;
    return 1;
}
static unsigned long f_typeid(const void *v) { return (unsigned long)((const fcf_t *)v)->type; }
static unsigned long f_dataid(void) { return FC_DATA; }
static unsigned long f_arrid(void) { return FC_ARR; }
static unsigned long f_numid(void) { return FC_NUM; }
static long f_arrcount(const void *a) { return ((const fcf_t *)a)->arr_cnt; }
static const void *f_arrget(const void *a, long i) { return ((const fcf_t *)a)->arr[i]; }
static const uint8_t *f_dataptr(const void *d) { return d == &g_hvcc_data ? g_hvcc : ((const fcf_t *)d)->bytes; }
static long f_datalen(const void *d) { return ((const fcf_t *)d)->len; }
static void *f_datamut(const void *a, long cap) { (void)a; (void)cap; return fcf_new(FC_DATA); }
static void f_datasetlen(void *d, long len) { ((fcf_t *)d)->len = len; }
static uint8_t *f_datamutptr(void *d) { return ((fcf_t *)d)->bytes; }
static void *f_databuf(const void *s) { return (void *)s; }
static vt_cmtime_t f_pts(const void *s) { (void)s; return T(42); }
static vt_cmtime_t f_dur(const void *s) { (void)s; return T(1); }
static size_t f_bblen(const void *b) { (void)b; return 5; }
static int32_t f_bbcopy(const void *b, size_t off, size_t n, void *out) { (void)off; memcpy(out, b, n); return 0; }
static int32_t f_pbcreate(const void *a, size_t w, size_t h, uint32_t f, const void *at, void **pb) {
    (void)a; (void)at; return m_pb_create(NULL, (uint32_t)w, (uint32_t)h, f, NULL, pb);
}
static int32_t f_lock(void *pb, uint64_t fl) { CHECK(fl == 0); return m_lock(NULL, pb); }
static int32_t f_unlock(void *pb, uint64_t fl) { CHECK(fl == 0); return m_unlock(NULL, pb); }
static uint8_t f_isplanar(void *pb) { return ((mpb_t *)pb)->fmt == VT_CV_420V ? 1u : 0u; }
static void *f_base_np(void *pb) { mpb_t *p = pb; return p->locked ? p->plane[0] : NULL; }
static size_t f_bpr_np(void *pb) { return ((mpb_t *)pb)->bpr[0]; }
static void *f_base_pl(void *pb, size_t i) {
    mpb_t *p = pb;
    /* Real CoreVideo returns NULL for non-planar buffers here! */
    if (p->fmt != VT_CV_420V) return NULL;
    return m_base(NULL, pb, i);
}
static size_t f_bpr_pl(void *pb, size_t i) {
    mpb_t *p = pb;
    if (p->fmt != VT_CV_420V) return 0;
    return m_bpr(NULL, pb, i);
}
static void f_pbrel(void *pb) { m_release(NULL, pb); }
static int32_t f_poolcreate(const void *a, const void *pool_attrs, const void *pb_attrs, void **out) {
    const fcf_t *minv = f_dictget(pool_attrs, &FKEY_MINBUF);
    const fcf_t *iosv = f_dictget(pb_attrs, &FKEY_IOSURF);
    const fcf_t *wv = f_dictget(pb_attrs, &FKEY_WIDTH);
    const fcf_t *hv = f_dictget(pb_attrs, &FKEY_HEIGHT);
    const fcf_t *fv = f_dictget(pb_attrs, &FKEY_PIXFMT);
    (void)a;
    g_fpool_saw_iosurf = (iosv != NULL);
    g_fpool_saw_minbuf = minv ? (int)minv->num : 0;
    g_fpool_live++;
    return m_pool_create(NULL, wv ? (uint32_t)wv->num : 32u, hv ? (uint32_t)hv->num : 16u,
                         fv ? (uint32_t)fv->num : VT_CV_BGRA,
                         minv ? (uint32_t)minv->num : 0u, NULL, out);
}
static int32_t f_poolalloc(const void *a, void *pool, void **pb) {
    (void)a; return m_pool_alloc(NULL, pool, pb);
}
static void f_poolrel(void *pool) { g_fpool_live--; m_pool_release(NULL, pool); }
static void *f_bcopy(const void *b) { return m_block_copy(NULL, b); }
static void f_brel(const void *b) { m_block_release(NULL, b); }

static int g_drop_sym;
static void *lookup(const char *n, void *ctx) {
    (void)ctx;
    if (g_drop_sym && strcmp(n, "CVPixelBufferRelease") == 0) return NULL;
#define S(name, fn) if (strcmp(n, name) == 0) return (void *)(fn)
    S("CMFormatDescriptionGetMediaSubType", f_subtype); S("CMVideoFormatDescriptionGetDimensions", f_dims);
    S("CMFormatDescriptionGetExtension", f_ext); S("CMSampleBufferGetDataBuffer", f_databuf);
    S("CMSampleBufferGetPresentationTimeStamp", f_pts); S("CMSampleBufferGetDuration", f_dur);
    S("CMBlockBufferGetDataLength", f_bblen); S("CMBlockBufferCopyDataBytes", f_bbcopy);
    S("CFStringCreateWithCString", f_strcreate); S("CFStringGetCString", f_strget);
    S("CFDictionaryGetValue", f_dictget); S("CFDictionaryCreateMutable", f_dictmut);
    S("CFDictionaryCreateMutableCopy", f_dictcopy); S("CFDictionarySetValue", f_dictset);
    S("CFNumberCreate", f_numcreate); S("CFNumberGetValue", f_numget); S("CFNumberGetTypeID", f_numid);
    S("CFGetTypeID", f_typeid); S("CFDataGetTypeID", f_dataid); S("CFArrayGetTypeID", f_arrid);
    S("CFArrayGetCount", f_arrcount); S("CFArrayGetValueAtIndex", f_arrget);
    S("CFDataGetBytePtr", f_dataptr); S("CFDataGetLength", f_datalen);
    S("CFDataCreateMutable", f_datamut); S("CFDataSetLength", f_datasetlen);
    S("CFDataGetMutableBytePtr", f_datamutptr);
    S("CFRetain", f_retain); S("CFRelease", f_release); S("CFGetRetainCount", f_rc);
    S("CVPixelBufferCreate", f_pbcreate); S("CVPixelBufferLockBaseAddress", f_lock);
    S("CVPixelBufferUnlockBaseAddress", f_unlock); S("CVPixelBufferIsPlanar", f_isplanar);
    S("CVPixelBufferGetBaseAddress", f_base_np); S("CVPixelBufferGetBytesPerRow", f_bpr_np);
    S("CVPixelBufferGetBaseAddressOfPlane", f_base_pl); S("CVPixelBufferGetBytesPerRowOfPlane", f_bpr_pl);
    S("CVPixelBufferRelease", f_pbrel);
    S("CVPixelBufferPoolCreate", f_poolcreate); S("CVPixelBufferPoolCreatePixelBuffer", f_poolalloc);
    S("CVPixelBufferPoolRelease", f_poolrel);
    S("_Block_copy", f_bcopy); S("_Block_release", f_brel);
    S("kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms", &g_key_atoms);
    S("kCFTypeDictionaryKeyCallBacks", &g_dummy_cb_k);
    S("kCFTypeDictionaryValueCallBacks", &g_dummy_cb_v);
    S("kCFBooleanTrue", &g_bool_true);
    S("kCVPixelBufferPixelFormatTypeKey", &g_key_pixfmt);
    S("kCVPixelBufferWidthKey", &g_key_width);
    S("kCVPixelBufferHeightKey", &g_key_height);
    S("kCVPixelBufferIOSurfacePropertiesKey", &g_key_iosurf);
    S("kCVPixelBufferPoolMinimumBufferCountKey", &g_key_minbuf);
#undef S
    return NULL;
}

static void test_resolve(void) {
    vt_vdec_ops_t o;
    uint8_t cfg[64], out[16];
    int32_t w, h;
    vt_cmtime_t p, d;
    void *pb = NULL, *pool = NULL, *cfh = NULL;
    char sbuf[32];

    g_drop_sym = 1;
    CHECK(vt_vdec_ops_resolve(lookup, NULL, &o) == 1);
    CHECK(o.fmt_subtype == NULL);
    g_drop_sym = 0;
    CHECK(vt_vdec_ops_resolve(NULL, NULL, &o) < 0);
    CHECK(vt_vdec_ops_resolve(lookup, NULL, &o) == 0);

    CHECK(o.fmt_subtype(NULL, "f") == VT_FOURCC_HVC1);
    CHECK(o.fmt_dims(NULL, "f", &w, &h) == 0 && w == 1920 && h == 1080);
    CHECK(o.fmt_config(NULL, "f", VDEC_CODEC_HEVC, cfg, sizeof(cfg)) == 23 && cfg[21] == 0xFF);
    CHECK(o.fmt_config(NULL, "f", VDEC_CODEC_H264, cfg, sizeof(cfg)) < 0);
    CHECK(o.fmt_config(NULL, "f", VDEC_CODEC_HEVC, cfg, 10) < 0);
    CHECK(vt_vdec_config_nal_len(VDEC_CODEC_HEVC, cfg, 23) == 4);
    CHECK(o.sbuf_au(NULL, "hello", out, sizeof(out)) == 5 && memcmp(out, "hello", 5) == 0);
    CHECK(o.sbuf_au(NULL, "hello", out, 4) < 0);
    o.sbuf_times(NULL, "s", &p, &d);
    CHECK(p.value == 42 && d.value == 1);

    /* Planar (420v) pixel buffer uses *OfPlane. */
    CHECK(o.pb_create(NULL, 32, 16, VT_CV_420V, NULL, &pb) == 0 && pb);
    CHECK(o.pb_lock(NULL, pb) == 0 && o.pb_plane_base(NULL, pb, 0) && o.pb_plane_base(NULL, pb, 1) &&
          o.pb_plane_bpr(NULL, pb, 0) == 64);
    CHECK(o.pb_unlock(NULL, pb) == 0);
    o.pb_release(NULL, pb);

    /* Non-planar (32BGRA) pixel buffer MUST use GetBaseAddress/GetBytesPerRow (not OfPlane)! */
    CHECK(o.pb_create(NULL, 32, 16, VT_CV_BGRA, NULL, &pb) == 0 && pb);
    CHECK(o.pb_lock(NULL, pb) == 0 && o.pb_plane_base(NULL, pb, 0) != NULL &&
          o.pb_plane_base(NULL, pb, 1) == NULL && o.pb_plane_bpr(NULL, pb, 0) == 128);
    CHECK(o.pb_unlock(NULL, pb) == 0);
    o.pb_release(NULL, pb);

    /* Pool creation adds IOSurfaceProperties + MinimumBufferCount >= 6 automatically! */
    CHECK(o.pb_pool_create && o.pb_pool_alloc && o.pb_pool_release);
    CHECK(o.pb_pool_create(NULL, 64, 32, VT_CV_BGRA, VT_VDEC_POOL_MIN_BUFFERS, NULL, &pool) == 0 && pool);
    CHECK(g_fpool_saw_iosurf == 1 && g_fpool_saw_minbuf == 6);
    CHECK(o.pb_pool_alloc(NULL, pool, &pb) == 0 && pb);
    o.pb_release(NULL, pb);
    o.pb_pool_release(NULL, pool);
    CHECK(g_fpool_live == 0 && g_pb_live == 0);

    /* dest_attrs_pixel_format parses single CFNumber and CFArray (preferring BGRA). */
    {
        fcf_t *d420 = fcf_new(FC_DICT);
        fcf_t *n420 = fcf_new(FC_NUM); n420->num = VT_CV_420V;
        f_dictset(d420, &FKEY_PIXFMT, n420); f_release(n420);
        CHECK(o.dest_attrs_pixel_format(NULL, d420) == VT_CV_420V);
        f_release(d420);

        fcf_t *darr = fcf_new(FC_DICT);
        fcf_t *arr = fcf_new(FC_ARR);
        fcf_t *a0 = fcf_new(FC_NUM); a0->num = VT_CV_420V;
        fcf_t *a1 = fcf_new(FC_NUM); a1->num = VT_CV_BGRA;
        arr->arr[0] = a0; arr->arr[1] = a1; arr->arr_cnt = 2;
        f_dictset(darr, &FKEY_PIXFMT, arr);
        CHECK(o.dest_attrs_pixel_format(NULL, darr) == VT_CV_BGRA);
        f_release(a0); f_release(a1); f_release(arr); f_release(darr);
    }

    /* CF handle + UTF-8 string + block ops resolved cleanly. */
    CHECK(o.cf_handle_create && o.cf_retain && o.cf_release && o.cf_retain_count);
    cfh = o.cf_handle_create(NULL, 3);
    CHECK(cfh && o.cf_retain_count(NULL, cfh) == 1);
    CHECK(*(const uintptr_t *)((const fcf_t *)cfh)->bytes == 3u);
    o.cf_retain(NULL, cfh);
    CHECK(o.cf_retain_count(NULL, cfh) == 2);
    o.cf_release(NULL, cfh);
    o.cf_release(NULL, cfh);
    CHECK(o.cf_str_get_utf8 && o.cf_str_get_utf8(NULL, &FKEY_ATOMS, sbuf, sizeof(sbuf)) &&
          strcmp(sbuf, "atoms") == 0);
    CHECK(o.cf_bool_true == &FBOOL_TRUE);
    CHECK(o.block_copy && o.block_release);
    CHECK(g_fcf_live == 0);
}

static int g_orig_create_calls, g_orig_decode_calls, g_orig_inval_calls, g_orig_setprop_calls, g_orig_hw_calls;

static int32_t fake_orig_create(void *a, const void *fmt, const void *ds, const void *da,
                                const vt_output_record_t *rec, const void *opts, void **out) {
    (void)a; (void)fmt; (void)ds; (void)da; (void)rec; (void)opts;
    g_orig_create_calls++;
    if (out) *out = (void *)(uintptr_t)0xFEEDFACEu;
    return 0;
}
static int32_t fake_orig_decode(void *s, const void *sb, uint32_t fl, const void *opts, void *rc, uint32_t *info) {
    (void)s; (void)sb; (void)fl; (void)opts; (void)rc; (void)info;
    g_orig_decode_calls++;
    return 77;
}
static void fake_orig_invalidate(void *s) { (void)s; g_orig_inval_calls++; }
static int32_t fake_orig_setprop(void *s, const void *k, const void *v) {
    (void)s; (void)k; (void)v;
    g_orig_setprop_calls++;
    return 88;
}
static uint8_t fake_orig_hw(uint32_t codec) { (void)codec; g_orig_hw_calls++; return 0u; }

static void test_hook_routing_and_420f(void) {
    vt_vdec_ops_t o = mk_ops();
    mfmt_t f = { VT_FOURCC_AVC1, 32, 16, AVCC, sizeof(AVCC) };
    mfmt_t vp9 = { VT_FOURCC_VP09, 32, 16, AVCC, sizeof(AVCC) };
    uint8_t au[8] = { 0, 0, 0, 4, 0x65, 1, 2, 3 };
    msbuf_t b = { au, sizeof(au), T(1), T(1), 1 };
    vt_output_record_t rec = { out_cb, (void *)0xC0FFEE };
    void *h = NULL, *foreign = (void *)(uintptr_t)0xFEEDFACEu;

    CHECK(vt_vdec_wire_fmt_for_cv(VT_CV_420F) == VDEC_FMT_NV12);
    run_stream(VT_CV_420F, 6, 0);

    memset(iosw_vt_orig_table, 0, sizeof(iosw_vt_orig_table));
    iosw_vt_orig_table[VT_ORIG_CREATE_WITH_OPTIONS] = (uint64_t)(uintptr_t)fake_orig_create;
    iosw_vt_orig_table[VT_ORIG_DECODE_WITH_OPTIONS] = (uint64_t)(uintptr_t)fake_orig_decode;
    iosw_vt_orig_table[VT_ORIG_INVALIDATE] = (uint64_t)(uintptr_t)fake_orig_invalidate;
    iosw_vt_orig_table[VT_ORIG_SET_PROPERTY] = (uint64_t)(uintptr_t)fake_orig_setprop;
    iosw_vt_orig_table[VT_ORIG_IS_HW_SUPPORTED] = (uint64_t)(uintptr_t)fake_orig_hw;
    g_orig_create_calls = g_orig_decode_calls = g_orig_inval_calls = g_orig_setprop_calls = g_orig_hw_calls = 0;

    srv_start(MODE_OK);
    vt_vdec_frontend_setup(&o, g_path, 0);

    /* Shim session routes through vt_vdec, never hitting orig. */
    CHECK(vt_vdec_hook_VTIsHardwareDecodeSupported(VT_FOURCC_AVC1) == 1);
    CHECK(vt_vdec_hook_VTIsHardwareDecodeSupported(VT_FOURCC_VP09) == 0);
    CHECK(g_orig_hw_calls == 0);
    CHECK(vt_vdec_hook_CreateWithOptions(NULL, &f, NULL, NULL, &rec, NULL, &h) == 0 && h != NULL && h != foreign);
    CHECK(g_orig_create_calls == 0);
    CHECK(vt_vdec_hook_DecodeFrameWithOptions(h, &b, 1, NULL, NULL, NULL) == 0);
    CHECK(vt_vdec_hook_WaitForAsynchronousFrames(h) == 0);
    CHECK(g_orig_decode_calls == 0);
    vt_vdec_hook_Invalidate(NULL); /* NULL must be a no-op */
    CHECK(g_orig_inval_calls == 0);
    vt_vdec_hook_Invalidate(h);
    CHECK(g_orig_inval_calls == 0);
    m_cf_release(NULL, h);
    vt_vdec_frontend_reap();

    /* Unsupported codec (VP9) falls back to orig CreateWithOptions; foreign handles fall back to orig. */
    CHECK(vt_vdec_hook_CreateWithOptions(NULL, &vp9, NULL, NULL, &rec, NULL, &h) == 0 && h == foreign);
    CHECK(g_orig_create_calls == 1);
    CHECK(vt_vdec_hook_DecodeFrameWithOptions(foreign, &b, 0, NULL, NULL, NULL) == 77 && g_orig_decode_calls == 1);
    CHECK(vt_vdec_hook_VTSessionSetProperty(foreign, NULL, NULL) == 88 && g_orig_setprop_calls == 1);
    vt_vdec_hook_Invalidate(foreign);
    CHECK(g_orig_inval_calls == 1);

    /* Without sock configured, VTIsHardwareDecodeSupported falls back to orig. */
    vt_vdec_frontend_setup(NULL, NULL, 0);
    CHECK(vt_vdec_hook_VTIsHardwareDecodeSupported(VT_FOURCC_AVC1) == 0 && g_orig_hw_calls == 1);
    memset(iosw_vt_orig_table, 0, sizeof(iosw_vt_orig_table));
    srv_stop();
}

int main(void) {
    g_rx = malloc(RXCAP); g_tx = malloc(TXCAP);
    test_pure();
    test_codec_gate_and_unavailable();
    test_bad_format();
    run_stream(VT_CV_420V, 12, 0);
    run_stream(VT_CV_BGRA, 9, 1);
    run_stream(0, 20, 4); /* 0 -> default BGRA with pool reuse */
    test_refuse();
    test_errors();
    test_cf_handle_and_properties();
    test_block_variants_and_pixfmt_selection();
    test_resolve();
    test_hook_routing_and_420f();
    free(g_rx); free(g_tx);
    printf("vt_vdec_shim_test: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
