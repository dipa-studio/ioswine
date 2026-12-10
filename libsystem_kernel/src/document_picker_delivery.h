/*
 * document_picker_delivery.h - Guest-side UIDocumentPickerViewController URL
 * delivery validation, per-request Inbox cleanup, and single-callback state
 * machine (081).
 *
 * Freestanding C11 (no libc, no malloc, no static function-pointer tables).
 * Compiled into libsystem_kernel.dylib (arm64e) and into host unit tests
 * (-DDOCPICK_HOST_TEST=1).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "protocol.h"

#define DOCPICK_MAX_FILE_BYTES (1024ull * 1024ull * 1024ull)

/* Validation return codes. */
#define DOCPICK_OK               0
#define DOCPICK_ERR_INVALID     -1
#define DOCPICK_ERR_NO_CONTAINER -2
#define DOCPICK_ERR_OPEN        -3
#define DOCPICK_ERR_STAT        -4
#define DOCPICK_ERR_PERMS       -5
#define DOCPICK_ERR_SIZE        -6
#define DOCPICK_ERR_NOSPACE     -7

typedef enum {
    DOCPICK_ACTION_NONE = 0,
    DOCPICK_ACTION_DELIVER_URL = 1,
    DOCPICK_ACTION_CANCEL = 2
} docpick_action_t;

typedef struct {
    void *picker;
    void *presentation;
    uint64_t request_id;
    uint64_t presenter_epoch;
    uint32_t mode;
    uint32_t req_flags;
    int active;
    int unsupported_mode;
    int presenter_lost;
    int callback_delivered;
    int delivered_url;
} docpick_session_t;

/* Validate a staged Inbox copy strictly inside THIS guest's container:
 *   <container_home()>/tmp/Inbox/<subdir>/<leaf>
 * Enforces:
 *   - nonzero request_id and subdir == "r" + 16 lowercase hex of request_id
 *   - valid single UTF-8 leaf (no separators, controls, ., ..)
 *   - O_NOFOLLOW walk from container_home() -> tmp -> Inbox -> subdir -> leaf
 *   - same filesystem device as container_home()
 *   - directories and leaf are never group/world writable
 *   - leaf is S_ISREG, st_nlink == 1, 0 <= size <= 64 MiB
 *   - if reply_flags includes ISWS_DOCPICKER_REPLY_FLAG_READONLY, leaf has no
 *     write bits (0222 == 0)
 * On DOCPICK_OK writes the canonical NUL-terminated path into out_path.
 * On any error out_path is left untouched. */
int docpick_validate_staged_file(uint64_t request_id,
                                 const char *subdir,
                                 const char *leaf,
                                 uint32_t reply_flags,
                                 char *out_path,
                                 size_t out_cap);

/* Best-effort safe cleanup of <container_home()>/tmp/Inbox/r<16-hex(request_id)>.
 * Never follows symlinks on any component; only unlinks non-directory entries
 * inside that single per-request directory and removes the directory itself. */
void docpick_cleanup_request_dir(uint64_t request_id);

/* Synchronize active presentation with UIKit's current top picker. If a
 * previously pending presentation disappeared, invalidates it and cleans up
 * its per-request Inbox directory. If the presenter session epoch changed
 * mid-pick, marks the pending session lost and cleans up its directory. */
void docpick_sync_presentation(void *picker, void *presentation,
                               uint64_t current_session_gen);

/* Begin tracking a presented picker when the presenter supports docpicker.
 * Returns:
 *    1 -> new IMPORT request created and written to *out_req (caller should send)
 *    0 -> this (picker, presentation) is already tracked
 *   -1 -> open-in-place (ISWS_DOCPICKER_MODE_OPEN) refused honestly; tracked as
 *         unsupported so any forged OK reply is rejected */
int docpick_begin_presentation(void *picker, void *presentation,
                               uint32_t mode, uint32_t req_flags,
                               uint64_t presenter_epoch,
                               isws_docpicker_req_t *out_req);

/* Handle one decoded ISWS_MSG_DOCPICKER_REPLY from the presenter.
 * Enforces request_id matching, single-callback latch, open-in-place honesty,
 * session-epoch check, staged-file validation, and cleanup on cancel/error/
 * rejection/stale replies (while never deleting an already-delivered file). */
docpick_action_t docpick_handle_reply(const isws_docpicker_reply_t *reply,
                                      void *active_picker,
                                      void *active_presentation,
                                      uint64_t current_session_gen,
                                      char *out_path,
                                      size_t out_cap);

/* Latch local Cancel tap for (picker, presentation). Returns 1 if UIKit's
 * _didTapCancel should proceed, 0 if a callback was already delivered for
 * this presentation. Cleans up any pending per-request Inbox directory. */
int docpick_mark_local_cancel(void *picker, void *presentation);

/* Read-only snapshot of the current session (for diagnostics / host tests). */
void docpick_get_session(docpick_session_t *out);

/* Optional ObjC retain/release hooks so picker stays alive across async Android picker reply. */
typedef void *(*docpick_retain_fn)(void *);
typedef void (*docpick_release_fn)(void *);
void docpick_set_object_hooks(docpick_retain_fn retain, docpick_release_fn release);

/* Reset all state (used by host tests between scenarios). */
void docpick_reset(void);
