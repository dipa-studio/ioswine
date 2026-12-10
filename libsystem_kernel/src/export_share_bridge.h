/*
 * export_share_bridge.h - Guest-side file export / share sheet bridge (082).
 *
 * Maps three UIKit/ShareSheet requests onto Android without a Files or
 * SharingUI view service:
 *   - UIDocumentPickerViewController export (mode 2, asCopy:YES) and move
 *     (mode 3, asCopy:NO, also the one-argument initForExportingURLs:)
 *     -> ISWS_MSG_FILE_EXPORT_OPEN -> Android ACTION_CREATE_DOCUMENT
 *        (one item) or ACTION_OPEN_DOCUMENT_TREE + createDocument (several).
 *   - UIDocumentPickerViewController folder pick (mode 1, one type equal to
 *     public.folder) -> honest cancel until tree sync exists; never on the wire.
 *   - UIActivityViewController and UIDocumentInteractionController's
 *     _UIDICActivityViewController -> ISWS_MSG_SHARE_OPEN -> Android
 *     ACTION_SEND / ACTION_SEND_MULTIPLE through the presenter's FileProvider.
 *
 * Files leave the guest only as a private snapshot copy staged at
 *   <container_home()>/tmp/Outbox/r<16 lowercase hex request_id>/<leaf>
 * after an O_NOFOLLOW walk proves the source is a regular file inside this
 * app's data container. The wire carries request_id, leaf, MIME and size,
 * never an absolute path, a file:// URL or an Android content:// URI.
 *
 * The state machine returns ESB_ACTION_* values; the caller (snapshot.c on
 * UIKit's main queue) performs the ObjC calls. No ObjC, no function-pointer
 * tables, no malloc.
 *
 * Builds:
 *   default            freestanding arm64e libsystem_kernel (raw syscalls)
 *   -DESB_HOST_TEST=1  host POSIX syscalls for tests/host/export_share_bridge_test.c
 *   -DESB_CODEC_ONLY=1 wire codecs/validators only (presenter side; no
 *                      container, filesystem or state machine)
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "protocol.h"

/* ------------------------------------------------------------------ */
/* Wire constants (provisional numbers; protocol.h owner reconciles).   */
/* Identical redefinitions in protocol.h are legal C; a different value */
/* is a compile error, so the two cannot silently diverge.             */
/* ------------------------------------------------------------------ */

#define ISWS_MSG_FILE_EXPORT_OPEN    9u    /* client -> server */
#define ISWS_MSG_SHARE_OPEN          10u   /* client -> server */
#define ISWS_MSG_FILE_EXPORT_RESULT  0x8cu /* server -> client */
#define ISWS_MSG_SHARE_RESULT        0x8du /* server -> client */

#define ISWS_READY_FLAG_FILE_EXPORT  0x00020000u
#define ISWS_READY_FLAG_SHARE        0x00040000u

#define ESB_MAX_ITEMS                8u
#define ESB_MAX_FILE_BYTES           (1024ull * 1024ull * 1024ull) /* per request, all files (1 GiB) */
#define ESB_MAX_MIME                 ISWS_DOCPICKER_MAX_MIME   /* 128 */
#define ESB_MAX_LEAF                 ISWS_DOCPICKER_MAX_LEAF   /* 255 */
#define ESB_SUBDIR_LEN               ISWS_DOCPICKER_SUBDIR_LEN /* 17 */
#define ESB_MAX_URL                  ISWS_SAFARI_MAX_URL       /* 2048 */
#define ESB_SHARE_MAX_DATA           16384u /* sum of all share item data bytes */

/* FILE_EXPORT_OPEN.mode */
#define ESB_EXPORT_MODE_COPY         0u /* UIDocumentPickerModeExportToService */
#define ESB_EXPORT_MODE_MOVE         1u /* UIDocumentPickerModeMoveToService; source is kept */

/* Result status (FILE_EXPORT_RESULT and SHARE_RESULT). */
#define ESB_STATUS_OK                0u /* export: all bytes written; share: a target was chosen */
#define ESB_STATUS_CANCELLED         1u
#define ESB_STATUS_ERROR             2u
#define ESB_STATUS_UNAVAILABLE       3u /* no Activity / no handler / unsupported */

/* SHARE_OPEN item kinds. */
#define ESB_SHARE_KIND_FILE          1u /* data = staged leaf, mime required, size */
#define ESB_SHARE_KIND_TEXT          2u /* data = UTF-8 text */
#define ESB_SHARE_KIND_URL           3u /* data = ASCII http(s) URL */

/* Fixed wire sizes. */
#define ESB_EXPORT_OPEN_HDR_SIZE     20u /* u64 id, u32 mode, u32 flags, u16 count, u16 reserved */
#define ESB_EXPORT_ITEM_HDR_SIZE     12u /* u64 size, u16 mime_len, u16 leaf_len */
#define ESB_EXPORT_OPEN_MAX_SIZE     (ESB_EXPORT_OPEN_HDR_SIZE + \
                                      ESB_MAX_ITEMS * (ESB_EXPORT_ITEM_HDR_SIZE + ESB_MAX_MIME + ESB_MAX_LEAF))
#define ESB_EXPORT_RESULT_SIZE       16u /* u64 id, u32 status, u16 exported, u16 reserved */
#define ESB_SHARE_OPEN_HDR_SIZE      16u /* u64 id, u32 flags, u16 count, u16 reserved */
#define ESB_SHARE_ITEM_HDR_SIZE      16u /* u8 kind, u8 reserved, u16 mime_len, u32 data_len, u64 size */
#define ESB_SHARE_OPEN_MAX_SIZE      (ESB_SHARE_OPEN_HDR_SIZE + \
                                      ESB_MAX_ITEMS * (ESB_SHARE_ITEM_HDR_SIZE + ESB_MAX_MIME) + \
                                      ESB_SHARE_MAX_DATA)
#define ESB_SHARE_RESULT_SIZE        16u /* u64 id, u32 status, u32 reserved */

/* ------------------------------------------------------------------ */
/* Host-side API structs (wire layout is serialized field by field)    */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t size;
    uint16_t mime_len;
    uint16_t leaf_len;
    char     mime[ESB_MAX_MIME + 1];
    char     leaf[ESB_MAX_LEAF + 1];
} esb_export_item_t;

typedef struct {
    uint64_t request_id;
    uint32_t mode;      /* ESB_EXPORT_MODE_* */
    uint32_t flags;     /* reserved, 0 */
    uint16_t item_count;
    esb_export_item_t items[ESB_MAX_ITEMS];
} esb_export_open_t;

typedef struct {
    uint64_t request_id;
    uint32_t status;    /* ESB_STATUS_* */
    uint16_t exported;  /* OK: number of files written; otherwise 0 */
} esb_export_result_t;

typedef struct {
    uint8_t  kind;      /* ESB_SHARE_KIND_* */
    uint16_t mime_len;  /* FILE only */
    uint32_t data_off;  /* into esb_share_open_t.data */
    uint32_t data_len;
    uint64_t size;      /* FILE only */
    char     mime[ESB_MAX_MIME + 1];
} esb_share_item_t;

typedef struct {
    uint64_t request_id;
    uint32_t flags;     /* reserved, 0 */
    uint16_t item_count;
    uint32_t data_used;
    esb_share_item_t items[ESB_MAX_ITEMS];
    char     data[ESB_SHARE_MAX_DATA + 1]; /* item data, back to back, no NULs */
} esb_share_open_t;

typedef struct {
    uint64_t request_id;
    uint32_t status;    /* ESB_STATUS_* */
} esb_share_result_t;

/* ------------------------------------------------------------------ */
/* Validators and wire codecs (also built with ESB_CODEC_ONLY)         */
/* ------------------------------------------------------------------ */

/* UTF-8 share text: 1..ESB_SHARE_MAX_DATA bytes, well-formed, no NUL and no
 * C0/C1 controls except TAB, LF, CR. */
int    esb_text_valid(const char *s, size_t len);
/* Returns 1 for an allowed share URL: strict ASCII http(s) only, so file:,
 * content:, intent:, javascript:, data: and custom schemes are refused. */
int    esb_share_url_valid(const char *s, size_t len);

size_t esb_encode_export_open(uint8_t *out, size_t cap, const esb_export_open_t *m);
int    esb_decode_export_open(const uint8_t *buf, size_t len, esb_export_open_t *m);
size_t esb_encode_export_result(uint8_t *out, size_t cap, const esb_export_result_t *m);
int    esb_decode_export_result(const uint8_t *buf, size_t len, esb_export_result_t *m);
size_t esb_encode_share_open(uint8_t *out, size_t cap, const esb_share_open_t *m);
int    esb_decode_share_open(const uint8_t *buf, size_t len, esb_share_open_t *m);
size_t esb_encode_share_result(uint8_t *out, size_t cap, const esb_share_result_t *m);
int    esb_decode_share_result(const uint8_t *buf, size_t len, esb_share_result_t *m);

/* MIME type for a leaf name from its extension (".ipa", ".aib", ".json",
 * ".opml", ...). Always returns a valid static ASCII type; unknown ->
 * "application/octet-stream". */
const char *esb_mime_for_leaf(const char *leaf, size_t len);

/* Sanitize a source file name into a leaf that passes
 * isws_docpicker_leaf_valid and is safe for Android DocumentsProvider
 * display names: separators, controls, invalid UTF-8 and <>:"|?* become '_',
 * a leading '.' becomes '_', trailing spaces/dots are dropped, length is cut
 * to <= cap-1 and ESB_MAX_LEAF on a UTF-8 boundary keeping the extension.
 * Empty results become "file". Returns the length written (>0) or 0. */
size_t esb_sanitize_leaf(const char *name, size_t len, char *out, size_t cap);

#ifndef ESB_CODEC_ONLY

/* ------------------------------------------------------------------ */
/* Classification                                                      */
/* ------------------------------------------------------------------ */

/* UIDocumentPickerMode values in 23G90 (documentPickerMode ivar). */
#define ESB_UIKIT_MODE_IMPORT        0u
#define ESB_UIKIT_MODE_OPEN          1u
#define ESB_UIKIT_MODE_EXPORT        2u
#define ESB_UIKIT_MODE_MOVE          3u

typedef enum {
    ESB_PICKER_UNKNOWN = 0,
    ESB_PICKER_IMPORT,        /* document_picker_delivery owns it */
    ESB_PICKER_OPEN_IN_PLACE, /* document_picker_delivery owns it (honest cancel) */
    ESB_PICKER_FOLDER,        /* this bridge: honest cancel */
    ESB_PICKER_EXPORT,        /* this bridge */
    ESB_PICKER_MOVE           /* this bridge */
} esb_picker_kind_t;

/* mode = -documentPickerMode; type_count = documentTypes.count; first_type is
 * documentTypes.firstObject as UTF-8 (may be NULL). Mirrors
 * -[UIDocumentPickerViewController _commonInitWithDocumentTypes:]
 * (0x18a0f5a7c): mode 1 with exactly one type equal to public.folder uses
 * +[DOCConfiguration configurationForFolderPicking]. */
esb_picker_kind_t esb_classify_picker(uint64_t mode, uint64_t type_count,
                                      const char *first_type);

/* ------------------------------------------------------------------ */
/* Actions for the ObjC caller                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    ESB_ACTION_NONE = 0,
    /* Encode *out_req and send it (FILE_EXPORT_OPEN or SHARE_OPEN). If the send
     * fails, call esb_*_send_failed() and perform its returned action. */
    ESB_ACTION_SEND = 1,
    /* Export: -[picker _callDelegateWithSelectedURLsAndDismiss:picker.uploadURLs] */
    ESB_ACTION_DELIVER = 2,
    /* Share: -[avc mainPresenter:nil didCompleteActivity:nil withSuccess:YES
     * returnedItems:nil error:nil], then -[avc _cancel]. */
    ESB_ACTION_COMPLETE = 3,
    /* Picker: -[picker _didTapCancel]. Share: -[avc _cancel]. */
    ESB_ACTION_CANCEL = 4,
    /* The UIKit cancel path did not take the sheet down: send
     * -[vc.presentingViewController dismissViewControllerAnimated:NO completion:nil]
     * (share: preceded by the completion call with success NO). */
    ESB_ACTION_FORCE_DISMISS = 5
} esb_action_t;

typedef enum {
    ESB_REASON_NONE = 0,
    ESB_REASON_NO_PRESENTER,     /* disconnected or peer lacks READY flag */
    ESB_REASON_FOLDER,           /* folder pick: tree access not bridged */
    ESB_REASON_BAD_SOURCE,       /* path outside container, symlink, not regular */
    ESB_REASON_OVERSIZE,         /* > ESB_MAX_FILE_BYTES */
    ESB_REASON_BAD_ITEM,         /* refused scheme / invalid text / too many items */
    ESB_REASON_STAGE_FAILED,     /* Outbox copy failed */
    ESB_REASON_SEND_FAILED,
    ESB_REASON_PRESENTER_LOST,   /* epoch changed while Android was showing UI */
    ESB_REASON_CANCELLED,        /* Android user cancelled / local cancel */
    ESB_REASON_ANDROID_ERROR,    /* ERROR / UNAVAILABLE / partial export */
    ESB_REASON_DONE
} esb_reason_t;

/* Short English subtitle for a local placeholder or log line. */
const char *esb_reason_text(esb_reason_t r);

/* Ticks (snapshot frames) after a CANCEL/DELIVER/COMPLETE action before a
 * still-presented controller gets one FORCE_DISMISS. */
#define ESB_DISMISS_WATCHDOG_TICKS   90u

/* ------------------------------------------------------------------ */
/* Container-safe staging                                              */
/* ------------------------------------------------------------------ */

#define ESB_OK                0
#define ESB_ERR_INVALID      -1
#define ESB_ERR_NO_CONTAINER -2
#define ESB_ERR_ESCAPE       -3 /* outside container, "..", symlink component */
#define ESB_ERR_NOT_REGULAR  -4
#define ESB_ERR_SIZE         -5
#define ESB_ERR_IO           -6

/* Validate abs_path (absolute, normalized lexically, strictly below
 * container_home(), every component opened with O_NOFOLLOW on the container
 * device, final S_ISREG) and copy it to
 * <home>/tmp/Outbox/r<hex>/<sanitized unique leaf> (dirs 0700, file 0400).
 * *budget is the remaining byte allowance and is decreased on success.
 * On success fills leaf/mime/size. A failed copy leaves no partial file. */
int esb_stage_file(uint64_t request_id, const char *abs_path, uint64_t *budget,
                   char leaf_out[ESB_MAX_LEAF + 1], uint16_t *leaf_len,
                   char mime_out[ESB_MAX_MIME + 1], uint16_t *mime_len,
                   uint64_t *size_out);

/* Convert a file URL string (NSURL.absoluteString) to a path: "file://" or
 * "file://localhost" + absolute percent-encoded path; query/fragment are
 * dropped; %00, bad escapes and non-ASCII bytes are refused. Returns 1 on
 * success. Any other scheme returns 0. */
int esb_file_url_to_path(const char *url, size_t len, char *out, size_t cap);

/* Remove <home>/tmp/Outbox/r<hex>/ (entries directly inside, then the dir),
 * never following symlinks. */
void esb_cleanup_request_dir(uint64_t request_id);

/* ------------------------------------------------------------------ */
/* Export picker session (UIDocumentPickerViewController, modes 1-3)   */
/* ------------------------------------------------------------------ */

/* 1 when (picker, presentation) is the tracked export/folder session. Lets
 * the caller skip reading uploadURLs every frame. */
int esb_export_tracked(void *picker, void *presentation);

/* Start a session for a newly visible export/move/folder picker whose Files
 * service is unavailable. paths are -[NSURL path] UTF-8 strings of
 * picker.uploadURLs (ignored for FOLDER). ready_flags = presenter READY flags
 * (0 when disconnected), session_gen = present_session_gen().
 * Returns SEND (with *out_req filled), CANCEL (honest immediate fallback; see
 * esb_last_reason) or NONE (already tracked / not ours). */
esb_action_t esb_export_begin(void *picker, void *presentation, esb_picker_kind_t kind,
                              const char *const *paths, size_t path_count,
                              uint32_t ready_flags, uint64_t session_gen,
                              esb_export_open_t *out_req);

/* The SEND for the current session failed: returns CANCEL once. */
esb_action_t esb_export_send_failed(void *picker, void *presentation);

/* Per-frame check while the tracked picker is visible. Detects a presenter
 * reconnect mid-request (CANCEL once) and runs the dismiss watchdog. A NULL
 * or different picker ends the session and cleans its staging. */
esb_action_t esb_export_sync(void *picker, void *presentation, int still_presented,
                             uint64_t session_gen);

/* One decoded FILE_EXPORT_RESULT. DELIVER only for status OK with every item
 * exported, matching id, same session epoch, not yet dismissed. */
esb_action_t esb_export_handle_result(const esb_export_result_t *r, void *picker,
                                      void *presentation, uint64_t session_gen);

/* Local Cancel tap / interactive dismissal. 1 = proceed with _didTapCancel,
 * 0 = a callback was already delivered (double-dismiss protection). */
int esb_export_mark_local_cancel(void *picker, void *presentation);

/* ------------------------------------------------------------------ */
/* Share session (UIActivityViewController, _UIDICActivityViewController) */
/* ------------------------------------------------------------------ */

#define ESB_IN_TEXT       1u /* NSString / NSAttributedString.string */
#define ESB_IN_URL        2u /* NSURL.absoluteString (http, https or file) */
#define ESB_IN_FILE_PATH  3u /* NSURL.path of a file URL */
#define ESB_IN_OTHER      4u /* UIImage, NSData, item providers: skipped */

typedef struct {
    uint32_t    type; /* ESB_IN_* */
    const char *s;
    size_t      len;
} esb_share_input_t;

int esb_share_tracked(void *vc, void *presentation);

/* Classify and stage items. Unsupported items (ESB_IN_OTHER) and empty
 * strings are skipped; text control characters become spaces, over-budget
 * text is cut at a UTF-8 boundary, and non-ASCII http(s) links go out as
 * text. Any other refused file/URL/text item makes the whole share CANCEL.
 * No usable item -> CANCEL. */
esb_action_t esb_share_begin(void *vc, void *presentation,
                             const esb_share_input_t *inputs, size_t input_count,
                             uint32_t ready_flags, uint64_t session_gen,
                             esb_share_open_t *out_req);
esb_action_t esb_share_send_failed(void *vc, void *presentation);
esb_action_t esb_share_sync(void *vc, void *presentation, int still_presented,
                            uint64_t session_gen);
/* COMPLETE for OK, CANCEL for everything else, NONE for stale/duplicate. */
esb_action_t esb_share_handle_result(const esb_share_result_t *r, void *vc,
                                     void *presentation, uint64_t session_gen);
int esb_share_mark_local_cancel(void *vc, void *presentation);

/* ------------------------------------------------------------------ */
/* Diagnostics / tests                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    void    *vc;
    void    *presentation;
    uint64_t request_id;
    uint64_t presenter_epoch;
    uint32_t kind;          /* esb_picker_kind_t for export; 0 for share */
    uint16_t item_count;
    int      active;
    int      sent;
    int      finished;      /* a callback action was handed out */
    uint32_t watchdog;      /* ticks since finished while still presented */
    int      forced;        /* FORCE_DISMISS already handed out */
    esb_reason_t reason;
} esb_session_t;

void esb_get_export_session(esb_session_t *out);
void esb_get_share_session(esb_session_t *out);
esb_reason_t esb_last_reason(void);
void esb_reset(void);

#endif /* !ESB_CODEC_ONLY */
