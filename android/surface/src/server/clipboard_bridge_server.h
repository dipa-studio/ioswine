/*
 * clipboard_bridge_server.h - Peer-authenticated Unix socket server for the
 * IWPB v1 Android <-> iOS guest clipboard bridge.
 *
 * Host Linux / Android NDK only (!__APPLE__).
 * Verifies SO_PEERCRED.uid before reading any bytes from a client socket.
 * Never logs clipboard text contents.
 */
#pragma once

#include "pasteboard_bridge.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Metadata-only logger callback. Text payloads are intentionally excluded by type. */
typedef void (*iwpb_log_fn)(void *ctx,
                            const char *event,
                            uint16_t op,
                            uint16_t status,
                            uint32_t payload_len,
                            uint64_t change_count,
                            uint32_t peer_uid);

typedef struct {
    uint16_t (*get_text)(void *ctx,
                         uint8_t *out_buf, size_t out_cap,
                         size_t *out_len,
                         uint64_t *out_change_count,
                         uint16_t *out_flags);
    uint16_t (*set_text)(void *ctx,
                         const uint8_t *utf8, size_t len,
                         uint64_t *out_change_count,
                         uint16_t *out_flags);
    uint16_t (*get_meta)(void *ctx,
                         uint64_t *out_change_count,
                         uint16_t *out_flags);
} iwpb_backend_ops_t;

typedef struct {
    const char         *socket_path;      /* NULL -> "@ioswine-clipboard" */
    int                 io_timeout_ms;    /* <= 0 -> 2000 ms */
    int                 use_explicit_uid; /* 0 -> presenter_uid = geteuid() */
    uint32_t            presenter_uid;
    int                 allow_shell;      /* default 1 when use_explicit_uid == 0 */
    int                 allow_root;       /* default 1 when use_explicit_uid == 0 */
    iwpb_backend_ops_t  ops;
    void               *ops_ctx;
    iwpb_log_fn         log_fn;
    void               *log_ctx;
} iwpb_server_cfg_t;

typedef struct {
    uint64_t accepted_peers;
    uint64_t rejected_peers;
    uint64_t get_requests;
    uint64_t set_requests;
    uint64_t meta_requests;
    uint64_t proto_errors;
} iwpb_server_stats_t;

typedef struct {
    int                 listen_fd;
    int                 wake_rd;
    int                 wake_wr;
    int                 is_abstract;
    int                 running;
    int                 io_timeout_ms;
    uint32_t            presenter_uid;
    int                 allow_shell;
    int                 allow_root;
    char                socket_path[IWPB_SOCKET_PATH_MAX];
    iwpb_backend_ops_t  ops;
    void               *ops_ctx;
    iwpb_log_fn         log_fn;
    void               *log_ctx;
    pthread_t           thread;
    pthread_mutex_t     stats_mu;
    iwpb_server_stats_t stats;
    uint8_t            *scratch; /* IWPB_MAX_TEXT_BYTES reusable buffer */
} iwpb_server_t;

int  iwpb_server_start(iwpb_server_t *srv, const iwpb_server_cfg_t *cfg);
void iwpb_server_stop(iwpb_server_t *srv);
void iwpb_server_get_stats(iwpb_server_t *srv, iwpb_server_stats_t *out);

/*
 * Thread-safe focus-aware in-memory clipboard store modeling Android 10+
 * ClipboardManager rules (focus-gated reads, cached fallback while unfocused,
 * monotonic changeCount only on actual content changes, idempotent writes,
 * non-text & oversize handling, zeroing on destroy). It mirrors
 * ClipboardBridgeCore: a stopped presenter (foreground == 0) answers
 * UNAVAILABLE, refuses writes and wipes its cache; a sensitive Android clip is
 * answered UNAUTHORIZED + IWPB_FLAG_SENSITIVE and its bytes are never cached.
 */
typedef struct {
    pthread_mutex_t mu;
    int             window_focused;
    int             foreground;   /* focus implies foreground */
    int             backend_unavailable;
    int             dirty;

    /* Simulated Android ClipboardManager primary clip state. */
    int             sys_has_clip;
    int             sys_non_text;
    int             sys_oversize;
    int             sys_sensitive;
    uint8_t        *sys_buf;
    size_t          sys_len;
    uint64_t        sys_read_calls;
    uint64_t        sys_write_calls;

    /* In-memory focus cache owned by the presenter bridge. */
    int             cache_valid;
    int             cache_empty;
    int             cache_non_text;
    int             cache_sensitive;
    uint8_t        *cache_buf;
    size_t          cache_len;
    uint64_t        change_count;
} iwpb_focus_store_t;

int                iwpb_focus_store_init(iwpb_focus_store_t *s);
void               iwpb_focus_store_destroy(iwpb_focus_store_t *s);
void               iwpb_focus_store_set_focus(iwpb_focus_store_t *s, int focused);
void               iwpb_focus_store_set_foreground(iwpb_focus_store_t *s, int started);
int                iwpb_focus_store_holds_text(iwpb_focus_store_t *s);
void               iwpb_focus_store_set_unavailable(iwpb_focus_store_t *s, int unavailable);
int                iwpb_focus_store_set_android_text(iwpb_focus_store_t *s,
                                                     const uint8_t *utf8, size_t len,
                                                     int sensitive);
void               iwpb_focus_store_set_android_empty(iwpb_focus_store_t *s);
void               iwpb_focus_store_set_android_non_text(iwpb_focus_store_t *s);
void               iwpb_focus_store_set_android_oversize(iwpb_focus_store_t *s);
void               iwpb_focus_store_snapshot_android(iwpb_focus_store_t *s,
                                                     uint8_t *out_buf, size_t out_cap,
                                                     size_t *out_len,
                                                     uint64_t *out_reads,
                                                     uint64_t *out_writes);
iwpb_backend_ops_t iwpb_focus_store_ops(void);

#ifdef __cplusplus
}
#endif
