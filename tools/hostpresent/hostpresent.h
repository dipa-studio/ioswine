/*
 * hostpresent.h - Host presenter stub for qemu / host tests.
 *
 * Plain Linux C interface. Standalone binary built without -DHOSTPRESENT_LIB;
 * host tests compile hostpresent.c with -DHOSTPRESENT_LIB to run the real
 * server and control FIFO in-process under ASan/UBSan.
 */
#pragma once

#include <stdint.h>
#include "protocol.h"

typedef struct {
    const char *socket_name;     /* NULL -> ISWS_SOCKET_NAME ("ioswine-surface") */
    const char *ctl_path;        /* NULL -> "/data/local/tmp/ioswine/hostpresent.ctl" */
    const char *out_path;        /* NULL -> "/data/local/tmp/ioswine/host-frame.png" */
    uint32_t win_w;              /* 0 -> 1440 */
    uint32_t win_h;              /* 0 -> 3200 */
    uint32_t vsync_hz;           /* 0 -> 60 */
    const char *haptic_log_path; /* NULL -> stderr only (or ctl `haptics [path]`) */
    int disable_haptics;         /* non-zero -> emulate older peer (READY.flags = 0) */
    int haptic_caps_set;         /* non-zero -> advertise haptic_caps mask in READY */
    uint32_t haptic_caps;        /* ISWS_READY_HAPTIC_CAPS_MASK subset */
    int enable_docpicker;        /* non-zero -> advertise ISWS_READY_FLAG_DOCPICKER */
    int enable_safari;           /* non-zero -> advertise ISWS_READY_FLAG_SAFARI */
    int enable_auth;             /* non-zero -> advertise ISWS_READY_FLAG_AUTH_TAB */
} hostpresent_cfg_t;

typedef struct hostpresent_ctx hostpresent_ctx_t;

/* Bind the abstract socket, create the control FIFO, and start background
 * threads. Returns NULL on setup failure. */
hostpresent_ctx_t *hostpresent_start(const hostpresent_cfg_t *cfg);

/* Stop background threads, close sockets/FDs, unlink the control FIFO, and
 * free ctx. Safe to pass NULL. */
void hostpresent_stop(hostpresent_ctx_t *ctx);

/* Headless haptic inspection helpers (thread-safe). */
uint64_t hostpresent_haptic_count(hostpresent_ctx_t *ctx);
int hostpresent_last_haptic(hostpresent_ctx_t *ctx, isws_haptic_t *out);

/* Headless document picker helpers (thread-safe, 081). */
uint64_t hostpresent_docpicker_req_count(hostpresent_ctx_t *ctx);
int hostpresent_last_docpicker_req(hostpresent_ctx_t *ctx, isws_docpicker_req_t *out);
int hostpresent_send_docpicker_reply(hostpresent_ctx_t *ctx, const isws_docpicker_reply_t *reply);

/* Headless Safari URL bridge helpers (thread-safe, 081). */
uint64_t hostpresent_safari_open_count(hostpresent_ctx_t *ctx);
int hostpresent_last_safari_open(hostpresent_ctx_t *ctx, isws_safari_open_t *out);
int hostpresent_send_safari_closed(hostpresent_ctx_t *ctx, const isws_safari_closed_t *closed);

/* Headless Web Authentication (Auth Tab) bridge helpers (thread-safe, 083). */
uint64_t hostpresent_auth_open_count(hostpresent_ctx_t *ctx);
int hostpresent_last_auth_open(hostpresent_ctx_t *ctx, isws_auth_open_t *out);
int hostpresent_send_auth_done(hostpresent_ctx_t *ctx, const isws_auth_done_t *done);
