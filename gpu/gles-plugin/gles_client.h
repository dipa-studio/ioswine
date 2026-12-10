/*
 * MIT License
 *
 * IWG1 UNIX socket client and command batcher connecting IOSwineGLEngine
 * to gpu/gles-helper over IOSWINE_GLES_HELPER_SOCK.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "gles_abi.h"
#include "gles_wire.h"

/* Returns IOSWINE_GLES_HELPER_SOCK if set to an absolute path ('/...'), else NULL. */
const char *ioswine_gles_helper_sock_path(void);

/* Context & process lifecycle. */
int  ioswine_gles_client_create_context(IOSwineGLContext *ctx, uint32_t share_ctx_id);
void ioswine_gles_client_destroy_context(IOSwineGLContext *ctx);
void ioswine_gles_client_terminate(void);

/* Batched command queueing (auto-switches context and auto-flushes on capacity). */
int  ioswine_gles_client_enqueue(IOSwineGLContext *ctx, uint32_t op,
                                 const void *payload, size_t len);
int  ioswine_gles_client_enqueue2(IOSwineGLContext *ctx, uint32_t op,
                                  const void *hdr, size_t hdr_len,
                                  const void *body, size_t body_len);
/* Flushes queued batch commands. Returns:
 *   0  : all commands succeeded
 *   1  : transport/context intact, but one or more GL calls recorded a non-fatal GL error
 *  -1  : fatal transport, protocol, or context error */
int  ioswine_gles_client_flush(IOSwineGLContext *ctx);

/* Synchronous RPCs (auto-flush pending batch and ensure ctx is current). */
int  ioswine_gles_client_rpc(IOSwineGLContext *ctx, uint32_t op,
                             const void *req, size_t req_len,
                             void *out_buf, size_t *out_len,
                             uint32_t *out_status);
int  ioswine_gles_client_rpc2(IOSwineGLContext *ctx, uint32_t op,
                              const void *hdr, size_t hdr_len,
                              const void *body, size_t body_len,
                              void *out_buf, size_t *out_len,
                              uint32_t *out_status);

/* Surface allocation & pixel readback helpers (zero extra frame allocation). */
int  ioswine_gles_client_set_surface(IOSwineGLContext *ctx, uint32_t width, uint32_t height,
                                     uint32_t flags);
/* store runs only with a complete reply, under the client lock. It must not issue GL calls. */
typedef int (*IOSwineStoreBGRA)(void *arg, const uint8_t *pixels);
int  ioswine_gles_client_readback_bgra(IOSwineGLContext *ctx, const IwgReadbackReq *req,
                                       IOSwineStoreBGRA store, void *arg);
int  ioswine_gles_client_read_pixels(IOSwineGLContext *ctx,
                                     int32_t x, int32_t y, int32_t width, int32_t height,
                                     uint32_t format, uint32_t type,
                                     void *dst_pixels);

/* Shared shader/program handle kind registry (slot 591 glDeleteShader/glDeleteProgram). */
enum {
    IOSWINE_OBJ_UNKNOWN = 0,
    IOSWINE_OBJ_SHADER  = 1,
    IOSWINE_OBJ_PROGRAM = 2,
};
void    ioswine_gles_client_track_obj(uint32_t id, uint8_t kind);
uint8_t ioswine_gles_client_lookup_obj(uint32_t id, int remove_entry);

/* Observability for host tests & diagnostics. */
typedef struct IOSwineGlesClientStats {
    int      connected;
    uint32_t active_contexts;
    uint32_t current_ctx_id;
    uint64_t batch_flushes;
    uint64_t batched_cmds;
    uint64_t direct_rpcs;
} IOSwineGlesClientStats;

void ioswine_gles_client_get_stats(IOSwineGlesClientStats *out);
void ioswine_gles_client_reset_stats(void);
