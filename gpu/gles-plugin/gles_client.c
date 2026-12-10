/*
 * MIT License
 *
 * IWG1 UNIX socket client and command batcher for IOSwineGLEngine.
 * Builds freestanding for Darwin arm64 Mach-O (only libSystem imports) and
 * natively on Linux under IOSWINE_GLES_HOST_TEST=1.
 */
#include "gles_client.h"

#ifdef IOSWINE_GLES_HOST_TEST
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#define GLES_ERRNO errno
typedef pthread_mutex_t gles_lock_t;
#define GLES_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
static inline void gles_lock_acquire(gles_lock_t *l) { pthread_mutex_lock(l); }
static inline void gles_lock_release(gles_lock_t *l) { pthread_mutex_unlock(l); }
#else
/* SDK-free Darwin LP64 declarations (matching gpu/metal-plugin/wire.c). */
struct sockaddr_un {
    uint8_t sun_len;
    uint8_t sun_family;
    char    sun_path[104];
};
struct timeval {
    long tv_sec;
    int  tv_usec;
};
typedef struct {
    uint32_t _os_unfair_lock_opaque;
} os_unfair_lock;
extern void os_unfair_lock_lock(os_unfair_lock *lock);
extern void os_unfair_lock_unlock(os_unfair_lock *lock);
extern int  socket(int domain, int type, int protocol);
extern int  connect(int fd, const void *addr, unsigned len);
extern int  setsockopt(int fd, int level, int optname, const void *optval, unsigned optlen);
extern long sendto(int fd, const void *buf, size_t len, int flags, const void *addr, unsigned alen);
extern long read(int fd, void *buf, size_t count);
extern int  close(int fd);
extern int *__error(void);
extern void *realloc(void *ptr, size_t size);
extern void  free(void *ptr);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *s, int c, size_t n);
extern size_t strlen(const char *s);
extern char *getenv(const char *name);
#define GLES_ERRNO   (*__error())
#define AF_UNIX      1
#define SOCK_STREAM  1
#define SOL_SOCKET   0xffff
#define SO_SNDTIMEO  0x1005
#define SO_RCVTIMEO  0x1006
#define MSG_NOSIGNAL 0x80000 /* Darwin sendto flag; the kernel shim translates it. */
#define EINTR        4
typedef os_unfair_lock gles_lock_t;
#define GLES_LOCK_INIT { 0u }
static inline void gles_lock_acquire(gles_lock_t *l) { os_unfair_lock_lock(l); }
static inline void gles_lock_release(gles_lock_t *l) { os_unfair_lock_unlock(l); }
#endif

#define GLES_BATCH_MAX_CMDS  2048u
#define GLES_BATCH_MAX_BYTES (16u << 20) /* flush batch above 16 MiB */
#define GLES_OBJ_TABLE_CAP   4096u

typedef struct GlesObjEntry {
    uint32_t id;
    uint8_t  kind;
} GlesObjEntry;

typedef struct GlesClientState {
    int       fd;
    uint32_t  active_contexts;
    uint32_t  current_ctx_id;

    uint32_t  caps;
    uint32_t  max_tex_size;
    uint32_t  max_surface_dim;
    char      hello_info[256];

    uint8_t  *batch_buf;
    size_t    batch_size;
    size_t    batch_cap;
    uint32_t  batch_count;
    uint32_t  batch_ctx_id;
    int       batch_has_make_current;

    uint8_t  *reply_buf;
    size_t    reply_cap;

    uint64_t  batch_flushes;
    uint64_t  batched_cmds;
    uint64_t  direct_rpcs;

    GlesObjEntry objs[GLES_OBJ_TABLE_CAP];
} GlesClientState;

static gles_lock_t     g_lock = GLES_LOCK_INIT;
static GlesClientState g_client = { .fd = -1 };

const char *ioswine_gles_helper_sock_path(void) {
    const char *p = getenv("IOSWINE_GLES_HELPER_SOCK");
    if (!p || p[0] != '/') return NULL;
    return p;
}

static size_t cstr_append(char *dst, size_t cap, size_t pos, const char *s) {
    if (!s) return pos;
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    if (cap > 0) dst[pos] = '\0';
    return pos;
}

static void build_context_strings(IOSwineGLContext *ctx, const char *helper_renderer) {
    size_t pos = 0;
    ctx->renderer_str[0] = '\0';
    pos = cstr_append(ctx->renderer_str, sizeof(ctx->renderer_str), pos,
                      ctx->is_es3 ? "IOSwine GLES 3.0" : "IOSwine GLES 2.0");
    if (helper_renderer && helper_renderer[0]) {
        pos = cstr_append(ctx->renderer_str, sizeof(ctx->renderer_str), pos, " (");
        pos = cstr_append(ctx->renderer_str, sizeof(ctx->renderer_str), pos, helper_renderer);
        pos = cstr_append(ctx->renderer_str, sizeof(ctx->renderer_str), pos, ")");
    }

    pos = 0;
    ctx->extensions_str[0] = '\0';
    pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                      "GL_OES_rgb8_rgba8 GL_OES_texture_npot GL_EXT_discard_framebuffer");
    if (ctx->helper_caps & IWG_CAP_VAO) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_OES_vertex_array_object");
    }
    if (ctx->helper_caps & IWG_CAP_SRGB) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_EXT_sRGB");
    }
    if (ctx->helper_caps & IWG_CAP_MULTISAMPLE) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_APPLE_framebuffer_multisample");
    }
    if (ctx->helper_caps & IWG_CAP_TEX_RG) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_EXT_texture_rg");
    }
    if (ctx->helper_caps & IWG_CAP_TEX_BGRA) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_EXT_texture_format_BGRA8888");
    }
    if (ctx->helper_caps & IWG_CAP_DEPTH_STENCIL) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_OES_packed_depth_stencil");
    }
    if (ctx->helper_caps & IWG_CAP_DEPTH24) {
        pos = cstr_append(ctx->extensions_str, sizeof(ctx->extensions_str), pos,
                          " GL_OES_depth24");
    }
    ioswine_gles_rebuild_ext_tokens(ctx);
}

static int sock_write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        long w = sendto(fd, p, n, MSG_NOSIGNAL, NULL, 0);
        if (w < 0) {
            if (GLES_ERRNO == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

static int sock_read_all(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        long r = read(fd, p, n);
        if (r < 0) {
            if (GLES_ERRNO == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        p += (size_t)r;
        n -= (size_t)r;
    }
    return 0;
}

static void disconnect_locked(void) {
    if (g_client.fd >= 0) {
        close(g_client.fd);
        g_client.fd = -1;
    }
    g_client.current_ctx_id = 0;
    g_client.batch_size = 0;
    g_client.batch_count = 0;
    g_client.batch_ctx_id = 0;
    g_client.batch_has_make_current = 0;
    if (g_client.active_contexts == 0) {
        free(g_client.batch_buf);
        g_client.batch_buf = NULL;
        g_client.batch_cap = 0;
        free(g_client.reply_buf);
        g_client.reply_buf = NULL;
        g_client.reply_cap = 0;
        memset(g_client.objs, 0, sizeof(g_client.objs));
    }
}

static int reserve_buf(uint8_t **buf, size_t *cap, size_t need) {
    if (need > IWG_MAX_MESSAGE) return -1;
    if (need <= *cap) return 0;
    size_t nc = *cap ? *cap : 4096u;
    while (nc < need) {
        if (nc > IWG_MAX_MESSAGE / 2u) {
            nc = IWG_MAX_MESSAGE;
            break;
        }
        nc *= 2u;
    }
    if (nc < need) return -1;
    uint8_t *p = (uint8_t *)realloc(*buf, nc);
    if (!p) return -1;
    *buf = p;
    *cap = nc;
    return 0;
}

/* Raw IWG1 RPC on g_client.fd; reply bytes land in g_client.reply_buf[0..*out_len]. */
static int rpc_raw_locked(uint32_t op,
                          const void *part1, size_t len1,
                          const void *part2, size_t len2,
                          size_t *out_len, uint32_t *out_status) {
    if (g_client.fd < 0) return -1;
    if (len1 > IWG_MAX_MESSAGE || len2 > IWG_MAX_MESSAGE - len1) return -1;
    size_t total = len1 + len2;
    if ((len1 && !part1) || (len2 && !part2)) return -1;

    IwgHeader req_hdr = {
        .magic   = IWG_MAGIC,
        .version = IWG_VERSION,
        .op      = op,
        .size    = (uint32_t)total,
        .status  = 0u,
        .flags   = 0u,
    };
    if (sock_write_all(g_client.fd, &req_hdr, sizeof(req_hdr)) != 0 ||
        (len1 && sock_write_all(g_client.fd, part1, len1) != 0) ||
        (len2 && sock_write_all(g_client.fd, part2, len2) != 0)) {
        ioswine_gles_trace_log("gles-client: write failed, disconnecting");
        disconnect_locked();
        return -1;
    }

    IwgHeader rep_hdr;
    if (sock_read_all(g_client.fd, &rep_hdr, sizeof(rep_hdr)) != 0) {
        ioswine_gles_trace_log("gles-client: read header failed, disconnecting");
        disconnect_locked();
        return -1;
    }
    if (rep_hdr.magic != IWG_MAGIC || rep_hdr.version != IWG_VERSION ||
        rep_hdr.op != op || rep_hdr.size > IWG_MAX_MESSAGE) {
        ioswine_gles_trace_log("gles-client: invalid reply header, disconnecting");
        disconnect_locked();
        return -1;
    }

    if (rep_hdr.size > 0) {
        if (reserve_buf(&g_client.reply_buf, &g_client.reply_cap, (size_t)rep_hdr.size + 1u) != 0) {
            disconnect_locked();
            return -1;
        }
        if (sock_read_all(g_client.fd, g_client.reply_buf, rep_hdr.size) != 0) {
            ioswine_gles_trace_log("gles-client: read payload failed, disconnecting");
            disconnect_locked();
            return -1;
        }
        g_client.reply_buf[rep_hdr.size] = '\0';
    }

    if (out_len) *out_len = rep_hdr.size;
    if (out_status) *out_status = rep_hdr.status;
    return 0;
}

static int connect_locked(const char *path) {
    if (g_client.fd >= 0) return 0;
    if (!path || path[0] != '/') return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t plen = strlen(path);
    if (plen == 0 || plen >= sizeof(addr.sun_path)) {
        ioswine_gles_trace_log("gles-client: socket path too long");
        return -1;
    }
    memcpy(addr.sun_path, path, plen + 1u);
    unsigned alen = (unsigned)(offsetof(struct sockaddr_un, sun_path) + plen + 1u);
#ifndef IOSWINE_GLES_HOST_TEST
    addr.sun_len = (uint8_t)alen;
#endif

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv = { .tv_sec = 120, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, (unsigned)sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, (unsigned)sizeof(tv));

    if (connect(fd, (const void *)&addr, alen) != 0) {
        close(fd);
        ioswine_gles_trace_log("gles-client: connect failed");
        return -1;
    }

    g_client.fd = fd;
    g_client.current_ctx_id = 0;
    g_client.batch_size = 0;
    g_client.batch_count = 0;
    g_client.batch_ctx_id = 0;
    g_client.batch_has_make_current = 0;

    size_t rlen = 0;
    uint32_t st = 0;
    if (rpc_raw_locked(IWG_OP_HELLO, NULL, 0, NULL, 0, &rlen, &st) != 0 ||
        st != IWG_OK || rlen < sizeof(IwgHelloReply)) {
        disconnect_locked();
        ioswine_gles_trace_log("gles-client: HELLO failed");
        return -1;
    }

    IwgHelloReply hello;
    memcpy(&hello, g_client.reply_buf, sizeof(hello));
    if (hello.version != IWG_VERSION) {
        disconnect_locked();
        return -1;
    }
    g_client.caps = hello.caps;
    g_client.max_tex_size = hello.max_tex_size ? hello.max_tex_size : 2048u;
    g_client.max_surface_dim = hello.max_surface_dim ? hello.max_surface_dim : IWG_MAX_SURFACE_DIM;

    size_t info_avail = rlen - sizeof(hello);
    if (hello.info_len < info_avail) info_avail = hello.info_len;
    if (info_avail >= sizeof(g_client.hello_info)) info_avail = sizeof(g_client.hello_info) - 1u;
    if (info_avail > 0) memcpy(g_client.hello_info, g_client.reply_buf + sizeof(hello), info_avail);
    g_client.hello_info[info_avail] = '\0';

    ioswine_gles_trace_log("gles-client: connected IWG1");
    return 0;
}

/* Flush queued batch commands.
 * Returns:
 *   0 : all commands succeeded
 *   1 : transport/context intact, but one or more GL sub-commands returned a
 *       non-fatal GL error (e.g. INVALID_ENUM/VALUE/HANDLE/OP_GL)
 *  -1 : transport error, batch error, malformed reply, failed MAKE_CURRENT, or
 *       fatal sub-command error (NO_CONTEXT/EGL/OOM/PROTOCOL/LIMIT/INVALID_OP). */
static int flush_locked(void) {
    if (g_client.batch_count == 0) return 0;
    if (g_client.fd < 0) {
        g_client.batch_count = 0;
        g_client.batch_size = 0;
        g_client.batch_ctx_id = 0;
        g_client.batch_has_make_current = 0;
        return -1;
    }

    uint32_t sent_count = g_client.batch_count;
    uint32_t target_ctx_id = g_client.batch_ctx_id;
    int had_make_current = g_client.batch_has_make_current;

    IwgBatchReq breq = {
        .count = sent_count,
        .flags = IWG_BATCH_CONTINUE_ON_ERROR,
    };
    memcpy(g_client.batch_buf, &breq, sizeof(breq));
    size_t send_len = g_client.batch_size;
    g_client.batch_count = 0;
    g_client.batch_size = 0;
    g_client.batch_ctx_id = 0;
    g_client.batch_has_make_current = 0;

    size_t rlen = 0;
    uint32_t st = 0;
    int rc = rpc_raw_locked(IWG_OP_BATCH, g_client.batch_buf, send_len, NULL, 0, &rlen, &st);
    g_client.batch_flushes++;
    if (rc != 0) return -1;
    if (st != IWG_OK) {
        if (had_make_current) g_client.current_ctx_id = 0;
        if (ioswine_gles_trace_enabled()) {
            ioswine_gles_trace_log("gles-client: BATCH returned non-OK status");
        }
        return -1;
    }
    if (rlen < sizeof(IwgBatchReply)) {
        if (ioswine_gles_trace_enabled()) {
            ioswine_gles_trace_log("gles-client: BATCH reply truncated");
        }
        disconnect_locked();
        return -1;
    }

    IwgBatchReply brep;
    memcpy(&brep, g_client.reply_buf, sizeof(brep));
    size_t off = sizeof(brep);
    int make_current_ok = 0;
    int make_current_err = 0;
    int fatal_err = 0;
    int gl_err = 0;

    for (uint32_t i = 0; i < brep.executed; i++) {
        if (rlen - off < sizeof(IwgBatchSubReply)) {
            disconnect_locked();
            return -1;
        }
        IwgBatchSubReply srep;
        memcpy(&srep, g_client.reply_buf + off, sizeof(srep));
        off += sizeof(srep);
        if (srep.size > rlen - off) {
            disconnect_locked();
            return -1;
        }
        off += srep.size;

        if (srep.op == IWG_OP_MAKE_CURRENT) {
            if (srep.status == IWG_OK) {
                make_current_ok = 1;
            } else {
                make_current_err = 1;
                fatal_err = 1;
            }
        } else if (srep.status != IWG_OK) {
            if (srep.status == IWG_ERR_INVALID_HANDLE ||
                srep.status == IWG_ERR_INVALID_ENUM ||
                srep.status == IWG_ERR_INVALID_VALUE ||
                srep.status == IWG_ERR_INVALID_OP_GL) {
                gl_err = 1;
            } else {
                fatal_err = 1;
            }
        }
    }

    if (off != rlen || brep.executed != sent_count) {
        if (had_make_current) g_client.current_ctx_id = 0;
        disconnect_locked();
        return -1;
    }

    if (had_make_current) {
        if (make_current_ok && !make_current_err) {
            g_client.current_ctx_id = target_ctx_id;
        } else {
            g_client.current_ctx_id = 0;
        }
    }

    if (fatal_err) {
        if (ioswine_gles_trace_enabled()) {
            ioswine_gles_trace_log("gles-client: BATCH sub-command fatal error");
        }
        return -1;
    }
    if (gl_err) {
        if (ioswine_gles_trace_enabled()) {
            ioswine_gles_trace_log("gles-client: BATCH sub-command GL error");
        }
        return 1;
    }
    return 0;
}

static int ensure_current_direct_locked(uint32_t ctx_id) {
    if (g_client.fd < 0 || ctx_id == 0) return -1;
    if (g_client.current_ctx_id == ctx_id) return 0;
    IwgU32Req req = { .value = ctx_id };
    size_t rlen = 0;
    uint32_t st = 0;
    g_client.direct_rpcs++;
    if (rpc_raw_locked(IWG_OP_MAKE_CURRENT, &req, sizeof(req), NULL, 0, &rlen, &st) != 0) {
        return -1;
    }
    if (st != IWG_OK) return -1;
    g_client.current_ctx_id = ctx_id;
    return 0;
}

static int batch_append_raw_locked(uint32_t op,
                                   const void *part1, size_t len1,
                                   const void *part2, size_t len2) {
    size_t payload = len1 + len2;
    size_t need = g_client.batch_size + sizeof(IwgBatchCmd) + payload;
    if (reserve_buf(&g_client.batch_buf, &g_client.batch_cap, need) != 0) return -1;
    IwgBatchCmd cmd = { .op = op, .size = (uint32_t)payload };
    memcpy(g_client.batch_buf + g_client.batch_size, &cmd, sizeof(cmd));
    g_client.batch_size += sizeof(cmd);
    if (len1 > 0) {
        memcpy(g_client.batch_buf + g_client.batch_size, part1, len1);
        g_client.batch_size += len1;
    }
    if (len2 > 0) {
        memcpy(g_client.batch_buf + g_client.batch_size, part2, len2);
        g_client.batch_size += len2;
    }
    g_client.batch_count++;
    g_client.batched_cmds++;
    return 0;
}

static int enqueue_locked(IOSwineGLContext *ctx, uint32_t op,
                          const void *hdr, size_t hdr_len,
                          const void *body, size_t body_len) {
    if (!ctx || !ctx->remote || ctx->helper_ctx_id == 0 || g_client.fd < 0) return -1;
    if (hdr_len > IWG_MAX_MESSAGE || body_len > IWG_MAX_MESSAGE - hdr_len) return -1;
    size_t payload = hdr_len + body_len;

    /* Very large payloads (e.g. > 16 MiB VBO/texture) bypass the batch buffer. */
    if (payload + sizeof(IwgBatchCmd) + sizeof(IwgBatchReq) + 64u > GLES_BATCH_MAX_BYTES) {
        if (flush_locked() < 0) return -1;
        if (ensure_current_direct_locked(ctx->helper_ctx_id) != 0) return -1;
        size_t rlen = 0;
        uint32_t st = 0;
        g_client.direct_rpcs++;
        if (rpc_raw_locked(op, hdr, hdr_len, body, body_len, &rlen, &st) != 0 || st != IWG_OK) {
            return -1;
        }
        return 0;
    }

    if (g_client.batch_count > 0 && g_client.batch_ctx_id != ctx->helper_ctx_id) {
        if (flush_locked() < 0) return -1;
    }

    int need_make_current = (g_client.batch_count == 0 &&
                             g_client.current_ctx_id != ctx->helper_ctx_id);
    size_t extra = sizeof(IwgBatchCmd) + payload +
                   (need_make_current
                        ? (sizeof(IwgBatchCmd) + sizeof(IwgU32Req))
                        : 0u);
    if (g_client.batch_count >= GLES_BATCH_MAX_CMDS - 2u ||
        (g_client.batch_count > 0 && g_client.batch_size + extra > GLES_BATCH_MAX_BYTES)) {
        if (flush_locked() < 0) return -1;
        need_make_current = (g_client.current_ctx_id != ctx->helper_ctx_id);
        extra = sizeof(IwgBatchCmd) + payload +
                (need_make_current ? (sizeof(IwgBatchCmd) + sizeof(IwgU32Req)) : 0u);
    }

    if (g_client.batch_count == 0) {
        if (reserve_buf(&g_client.batch_buf, &g_client.batch_cap, sizeof(IwgBatchReq) + extra) != 0) {
            return -1;
        }
        g_client.batch_size = sizeof(IwgBatchReq);
        g_client.batch_ctx_id = ctx->helper_ctx_id;
        g_client.batch_has_make_current = 0;
    }

    int appended_mc = 0;
    if (need_make_current) {
        IwgU32Req mc = { .value = ctx->helper_ctx_id };
        if (batch_append_raw_locked(IWG_OP_MAKE_CURRENT, &mc, sizeof(mc), NULL, 0) != 0) {
            g_client.batch_size = 0;
            g_client.batch_ctx_id = 0;
            return -1;
        }
        g_client.batch_has_make_current = 1;
        appended_mc = 1;
    }

    if (batch_append_raw_locked(op, hdr, hdr_len, body, body_len) != 0) {
        if (appended_mc) {
            g_client.batch_size = 0;
            g_client.batch_count = 0;
            g_client.batch_ctx_id = 0;
            g_client.batch_has_make_current = 0;
            g_client.batched_cmds--;
        }
        return -1;
    }
    return 0;
}

static int rpc_ctx_locked(IOSwineGLContext *ctx, uint32_t op,
                          const void *hdr, size_t hdr_len,
                          const void *body, size_t body_len,
                          size_t *out_len, uint32_t *out_status) {
    if (!ctx || !ctx->remote || ctx->helper_ctx_id == 0 || g_client.fd < 0) return -1;
    if (flush_locked() < 0) return -1;
    if (ensure_current_direct_locked(ctx->helper_ctx_id) != 0) return -1;
    g_client.direct_rpcs++;
    return rpc_raw_locked(op, hdr, hdr_len, body, body_len, out_len, out_status);
}

int ioswine_gles_client_create_context(IOSwineGLContext *ctx, uint32_t share_ctx_id) {
    const char *path = ioswine_gles_helper_sock_path();
    if (!ctx || !path) return -1;

    gles_lock_acquire(&g_lock);

    if (connect_locked(path) != 0) {
        gles_lock_release(&g_lock);
        return -1;
    }

    if (flush_locked() < 0) {
        gles_lock_release(&g_lock);
        return -1;
    }

    IwgCreateContextReq creq = {
        .share_ctx_id = share_ctx_id,
        .flags        = (ctx->api_flags & IOSWINE_GLI_CTX_FLAG_ES3) ? IWG_CTX_FLAG_ES3 : 0u,
    };
    size_t rlen = 0;
    uint32_t st = 0;
    g_client.direct_rpcs++;
    if (rpc_raw_locked(IWG_OP_CREATE_CONTEXT, &creq, sizeof(creq), NULL, 0, &rlen, &st) != 0 ||
        st != IWG_OK || rlen != sizeof(IwgU32Reply)) {
        if (g_client.active_contexts == 0) disconnect_locked();
        gles_lock_release(&g_lock);
        return -1;
    }

    IwgU32Reply crep;
    memcpy(&crep, g_client.reply_buf, sizeof(crep));
    if (crep.value == 0) {
        if (g_client.active_contexts == 0) disconnect_locked();
        gles_lock_release(&g_lock);
        return -1;
    }

    g_client.current_ctx_id = crep.value;
    g_client.active_contexts++;

    ctx->remote = 1;
    ctx->is_es3 = ((ctx->api_flags & IOSWINE_GLI_CTX_FLAG_ES3) != 0 &&
                   (g_client.caps & IWG_CAP_GLES3) != 0) ? 1 : 0;
    ctx->helper_ctx_id = crep.value;
    ctx->helper_caps = g_client.caps;
    ctx->helper_max_tex_size = g_client.max_tex_size;
    ctx->helper_max_surf_dim = g_client.max_surface_dim;
    ctx->helper_max_samples = 0;

    /* Allocate a small initial default offscreen surface so early GL calls
     * (e.g. glClear before CAEAGLLayer bind) succeed without INVALID_FRAMEBUFFER_OPERATION. */
    IwgSetSurfaceReq sreq = {
        .width  = 64u,
        .height = 64u,
        .flags  = IWG_SURF_DEPTH | IWG_SURF_STENCIL,
    };
    g_client.direct_rpcs++;
    if (rpc_raw_locked(IWG_OP_SET_SURFACE, &sreq, sizeof(sreq), NULL, 0, &rlen, &st) == 0 &&
        st == IWG_OK) {
        ctx->surface_w = 64u;
        ctx->surface_h = 64u;
        ctx->viewport[0] = 0;
        ctx->viewport[1] = 0;
        ctx->viewport[2] = 64;
        ctx->viewport[3] = 64;
        ctx->scissor[0] = 0;
        ctx->scissor[1] = 0;
        ctx->scissor[2] = 64;
        ctx->scissor[3] = 64;
    }

    /* Query host GL_RENDERER once for informative diagnostics. */
    char rend_tmp[96];
    rend_tmp[0] = '\0';
    IwgU32Req gstr = { .value = GL_RENDERER };
    g_client.direct_rpcs++;
    if (rpc_raw_locked(IWG_OP_GET_STRING, &gstr, sizeof(gstr), NULL, 0, &rlen, &st) == 0 &&
        st == IWG_OK && rlen > 0) {
        size_t n = rlen < sizeof(rend_tmp) - 1u ? rlen : sizeof(rend_tmp) - 1u;
        memcpy(rend_tmp, g_client.reply_buf, n);
        rend_tmp[n] = '\0';
    }
    if (g_client.caps & IWG_CAP_MULTISAMPLE) {
        IwgU32Req ms_req = { .value = GL_MAX_SAMPLES };
        g_client.direct_rpcs++;
        if (rpc_raw_locked(IWG_OP_GET_INTEGERV, &ms_req, sizeof(ms_req), NULL, 0, &rlen, &st) == 0 &&
            st == IWG_OK && rlen >= sizeof(IwgIntvReply) + sizeof(int32_t)) {
            int32_t ms_val = 0;
            memcpy(&ms_val, g_client.reply_buf + sizeof(IwgIntvReply), sizeof(ms_val));
            if (ms_val > 0) ctx->helper_max_samples = ms_val;
        }
    }
    if (g_client.fd < 0) {
        ctx->remote = 0;
        ctx->is_es3 = 0;
        ctx->helper_ctx_id = 0;
        if (g_client.active_contexts > 0) g_client.active_contexts--;
        if (g_client.active_contexts == 0) disconnect_locked();
        gles_lock_release(&g_lock);
        return -1;
    }
    build_context_strings(ctx, rend_tmp);

    gles_lock_release(&g_lock);
    return 0;
}

void ioswine_gles_client_destroy_context(IOSwineGLContext *ctx) {
    if (!ctx || !ctx->remote) return;

    gles_lock_acquire(&g_lock);

    if (ctx->helper_ctx_id != 0 && g_client.fd >= 0) {
        if (ctx->scratch_vbo != 0 || ctx->scratch_ebo != 0) {
            uint32_t del[3];
            uint32_t cnt = 0;
            del[0] = 0;
            if (ctx->scratch_vbo) del[++cnt] = ctx->scratch_vbo;
            if (ctx->scratch_ebo) del[++cnt] = ctx->scratch_ebo;
            del[0] = cnt;
            (void)enqueue_locked(ctx, IWG_OP_DELETE_BUFFERS, del, (size_t)(cnt + 1u) * 4u, NULL, 0);
            ctx->scratch_vbo = 0;
            ctx->scratch_ebo = 0;
        }
        (void)flush_locked();
        if (g_client.fd >= 0) {
            IwgU32Req dreq = { .value = ctx->helper_ctx_id };
            size_t rlen = 0;
            uint32_t st = 0;
            g_client.direct_rpcs++;
            (void)rpc_raw_locked(IWG_OP_DESTROY_CONTEXT, &dreq, sizeof(dreq), NULL, 0, &rlen, &st);
            if (g_client.current_ctx_id == ctx->helper_ctx_id) {
                g_client.current_ctx_id = 0;
            }
        }
    }

    ctx->helper_ctx_id = 0;
    ctx->remote = 0;

    if (g_client.active_contexts > 0) {
        g_client.active_contexts--;
    }
    if (g_client.active_contexts == 0) {
        disconnect_locked();
    }

    gles_lock_release(&g_lock);
}

void ioswine_gles_client_terminate(void) {
    gles_lock_acquire(&g_lock);
    if (g_client.fd >= 0) {
        (void)flush_locked();
    }
    g_client.active_contexts = 0;
    disconnect_locked();
    gles_lock_release(&g_lock);
}

int ioswine_gles_client_enqueue(IOSwineGLContext *ctx, uint32_t op,
                                const void *payload, size_t len) {
    gles_lock_acquire(&g_lock);
    int rc = enqueue_locked(ctx, op, payload, len, NULL, 0);
    gles_lock_release(&g_lock);
    return rc;
}

int ioswine_gles_client_enqueue2(IOSwineGLContext *ctx, uint32_t op,
                                 const void *hdr, size_t hdr_len,
                                 const void *body, size_t body_len) {
    gles_lock_acquire(&g_lock);
    int rc = enqueue_locked(ctx, op, hdr, hdr_len, body, body_len);
    gles_lock_release(&g_lock);
    return rc;
}

int ioswine_gles_client_flush(IOSwineGLContext *ctx) {
    (void)ctx;
    gles_lock_acquire(&g_lock);
    int rc = flush_locked();
    gles_lock_release(&g_lock);
    return rc;
}

int ioswine_gles_client_rpc2(IOSwineGLContext *ctx, uint32_t op,
                             const void *hdr, size_t hdr_len,
                             const void *body, size_t body_len,
                             void *out_buf, size_t *out_len,
                             uint32_t *out_status) {
    gles_lock_acquire(&g_lock);
    size_t rlen = 0;
    uint32_t st = IWG_ERR_PROTOCOL;
    int rc = rpc_ctx_locked(ctx, op, hdr, hdr_len, body, body_len, &rlen, &st);
    if (rc == 0) {
        if (out_status) *out_status = st;
        if (out_buf && out_len) {
            size_t cap = *out_len;
            size_t copy = rlen < cap ? rlen : cap;
            if (copy > 0) memcpy(out_buf, g_client.reply_buf, copy);
            *out_len = rlen;
        } else if (out_len) {
            *out_len = rlen;
        }
    }
    gles_lock_release(&g_lock);
    return rc;
}

int ioswine_gles_client_rpc(IOSwineGLContext *ctx, uint32_t op,
                            const void *req, size_t req_len,
                            void *out_buf, size_t *out_len,
                            uint32_t *out_status) {
    return ioswine_gles_client_rpc2(ctx, op, req, req_len, NULL, 0,
                                    out_buf, out_len, out_status);
}

int ioswine_gles_client_set_surface(IOSwineGLContext *ctx, uint32_t width, uint32_t height,
                                    uint32_t flags) {
    IwgSetSurfaceReq req = {
        .width  = width,
        .height = height,
        .flags  = flags,
    };
    IwgSetSurfaceReply rep;
    size_t rlen = sizeof(rep);
    uint32_t st = IWG_ERR_PROTOCOL;
    if (ioswine_gles_client_rpc(ctx, IWG_OP_SET_SURFACE, &req, sizeof(req),
                                &rep, &rlen, &st) != 0 ||
        st != IWG_OK || rlen != sizeof(rep)) {
        return -1;
    }
    ctx->surface_w = rep.width;
    ctx->surface_h = rep.height;
    return 0;
}

int ioswine_gles_client_readback_bgra(IOSwineGLContext *ctx, const IwgReadbackReq *req,
                                      IOSwineStoreBGRA store, void *arg) {
    if (!ctx || !ctx->remote || !store || !req || !req->width || !req->height) return -1;

    gles_lock_acquire(&g_lock);
    size_t rlen = 0;
    uint32_t st = IWG_ERR_PROTOCOL;
    int rc = rpc_ctx_locked(ctx, IWG_OP_READBACK_BGRA, req, sizeof(*req), NULL, 0, &rlen, &st);
    size_t expect = (size_t)req->width * 4u * req->height;
    if (rc != 0 || st != IWG_OK || rlen != expect) {
        gles_lock_release(&g_lock);
        return -1;
    }

    rc = store(arg, g_client.reply_buf);
    gles_lock_release(&g_lock);
    return rc;
}

static uint32_t read_pixels_bpp(uint32_t format, uint32_t type) {
    uint32_t comps = 0;
    switch (format) {
    case GL_ALPHA:    comps = 1; break;
    case GL_RGB:      comps = 3; break;
    case GL_RGBA:
    case GL_BGRA_EXT: comps = 4; break;
    default:          return 0;
    }
    switch (type) {
    case GL_UNSIGNED_BYTE:          return comps;
    case GL_UNSIGNED_SHORT_5_6_5:   return (format == GL_RGB) ? 2u : 0u;
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1: return (format == GL_RGBA) ? 2u : 0u;
    case GL_HALF_FLOAT_OES:
    case GL_HALF_FLOAT:             return comps * 2u;
    case GL_FLOAT:                  return comps * 4u;
    default:                        return 0;
    }
}

int ioswine_gles_client_read_pixels(IOSwineGLContext *ctx,
                                    int32_t x, int32_t y, int32_t width, int32_t height,
                                    uint32_t format, uint32_t type,
                                    void *dst_pixels) {
    if (!ctx || !ctx->remote || !dst_pixels || width <= 0 || height <= 0) return -1;
    IwgReadPixelsReq req = {
        .x      = x,
        .y      = y,
        .width  = width,
        .height = height,
        .format = format,
        .type   = type,
    };

    gles_lock_acquire(&g_lock);
    size_t rlen = 0;
    uint32_t st = IWG_ERR_PROTOCOL;
    int rc = rpc_ctx_locked(ctx, IWG_OP_READ_PIXELS, &req, sizeof(req), NULL, 0, &rlen, &st);
    if (rc != 0 || st != IWG_OK || rlen == 0) {
        gles_lock_release(&g_lock);
        return -1;
    }

    /* Copy row-by-row up to row_bytes on the final row so callers allocating
     * only pack-aligned (h-1) rows + exact last row never overrun. */
    uint32_t bpp = read_pixels_bpp(format, type);
    int32_t align = ctx->pack_alignment;
    if (align != 1 && align != 2 && align != 4 && align != 8) align = 4;
    if (bpp > 0) {
        size_t row = (size_t)width * (size_t)bpp;
        size_t a = (size_t)align;
        size_t stride = (row + a - 1u) & ~(a - 1u);
        size_t min_bytes = stride * (size_t)(height - 1) + row;
        if (rlen >= min_bytes) {
            memcpy(dst_pixels, g_client.reply_buf, min_bytes);
            gles_lock_release(&g_lock);
            return 0;
        }
    }
    memcpy(dst_pixels, g_client.reply_buf, rlen);
    gles_lock_release(&g_lock);
    return 0;
}

void ioswine_gles_client_track_obj(uint32_t id, uint8_t kind) {
    if (id == 0 || kind == IOSWINE_OBJ_UNKNOWN) return;
    gles_lock_acquire(&g_lock);
    size_t free_idx = GLES_OBJ_TABLE_CAP;
    for (size_t i = 0; i < GLES_OBJ_TABLE_CAP; i++) {
        if (g_client.objs[i].id == id) {
            g_client.objs[i].kind = kind;
            gles_lock_release(&g_lock);
            return;
        }
        if (free_idx == GLES_OBJ_TABLE_CAP && g_client.objs[i].id == 0) {
            free_idx = i;
        }
    }
    if (free_idx < GLES_OBJ_TABLE_CAP) {
        g_client.objs[free_idx].id = id;
        g_client.objs[free_idx].kind = kind;
    }
    gles_lock_release(&g_lock);
}

uint8_t ioswine_gles_client_lookup_obj(uint32_t id, int remove_entry) {
    if (id == 0) return IOSWINE_OBJ_UNKNOWN;
    gles_lock_acquire(&g_lock);
    uint8_t kind = IOSWINE_OBJ_UNKNOWN;
    for (size_t i = 0; i < GLES_OBJ_TABLE_CAP; i++) {
        if (g_client.objs[i].id == id) {
            kind = g_client.objs[i].kind;
            if (remove_entry) {
                g_client.objs[i].id = 0;
                g_client.objs[i].kind = IOSWINE_OBJ_UNKNOWN;
            }
            break;
        }
    }
    gles_lock_release(&g_lock);
    return kind;
}

void ioswine_gles_client_get_stats(IOSwineGlesClientStats *out) {
    if (!out) return;
    gles_lock_acquire(&g_lock);
    out->connected       = (g_client.fd >= 0) ? 1 : 0;
    out->active_contexts = g_client.active_contexts;
    out->current_ctx_id  = g_client.current_ctx_id;
    out->batch_flushes   = g_client.batch_flushes;
    out->batched_cmds    = g_client.batched_cmds;
    out->direct_rpcs     = g_client.direct_rpcs;
    gles_lock_release(&g_lock);
}

void ioswine_gles_client_reset_stats(void) {
    gles_lock_acquire(&g_lock);
    g_client.batch_flushes = 0;
    g_client.batched_cmds  = 0;
    g_client.direct_rpcs   = 0;
    gles_lock_release(&g_lock);
}
