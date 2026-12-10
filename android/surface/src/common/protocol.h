/*
 * ioswine-surface protocol, version 1.
 *
 * Shared by the Android presenter (server) and the iOS-side client.
 * Single header, C11, no bionic-only calls, usable on a plain Linux host
 * (for the unit test) and under the NDK.
 *
 * Wire format summary (see PROTOCOL.md for the authoritative spec):
 *   - Transport: AF_UNIX abstract socket "@ioswine-surface" (SOCK_STREAM).
 *   - Byte order: little-endian everywhere, including floats (IEEE-754).
 *   - Every message: 12-byte header + payload.
 *       u32 magic    = 0x49535753 ("ISWS")
 *       u16 type
 *       u16 flags    (per-message, see below; 0 unless stated)
 *       u32 length   = payload bytes after the header (0..65535)
 *   - The HELLO message is accompanied by one SCM_RIGHTS fd (a memfd
 *     holding both frame buffers). No other message carries an fd.
 *   - All structs in this header are *host-side API structs*, not wire
 *     layout: encode/decode functions in protocol.c serialise field by
 *     field, so host struct padding never leaks onto the wire.
 */
#ifndef IOSWINE_PROTOCOL_H
#define IOSWINE_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

#define ISWS_MAGIC          0x49535753u /* "ISWS" */
#define ISWS_VERSION        1u
#define ISWS_HEADER_SIZE    12u
#define ISWS_MAX_PAYLOAD    65535u

/* Pixel format. v1 supports exactly one. */
#define ISWS_FORMAT_BGRA8888_PREMUL 1u

/* Limits (see PROTOCOL.md). */
#define ISWS_MAX_WIDTH      8192u
#define ISWS_MAX_HEIGHT     8192u
#define ISWS_MAX_STRIDE     (ISWS_MAX_WIDTH * 4u)
#define ISWS_MAX_DAMAGE     16u
#define ISWS_MAX_POINTERS   10u
#define ISWS_NUM_BUFFERS    2u
#define ISWS_MAX_IN_FLIGHT  2u /* == ISWS_NUM_BUFFERS */

/* Abstract socket name (without the leading NUL byte). */
#define ISWS_SOCKET_NAME    "ioswine-surface"

/* ------------------------------------------------------------------ */
/* Message types                                                       */
/* ------------------------------------------------------------------ */

/* Client -> server */
#define ISWS_MSG_HELLO      1u
#define ISWS_MSG_PRESENT    2u
#define ISWS_MSG_GOODBYE    3u
#define ISWS_MSG_KEYBOARD   4u /* client asks server to show/hide the soft keyboard (019 lane 06) */
#define ISWS_MSG_HAPTIC     5u /* client requests haptic feedback (076) */
#define ISWS_MSG_SUBSCRIBE_VISIBILITY 6u /* empty payload, after READY advertises visibility */
#define ISWS_MSG_DOCPICKER_REQ 7u /* client requests Android SAF import for active picker */
#define ISWS_MSG_SAFARI_OPEN   8u /* client requests Android Custom Tab for http(s) URL */
/* 082 bridges. The spellings below match export_share_bridge.h and
 * photos_bridge.h token for token, so both headers may redefine them. */
#define ISWS_MSG_FILE_EXPORT_OPEN    9u    /* export/move staged Outbox files (ACTION_CREATE_DOCUMENT) */
#define ISWS_MSG_SHARE_OPEN          10u   /* share sheet: staged files, text, http(s) URLs */
#define ISWS_MSG_PHOTO_PICK_OPEN 0x0bu     /* Android Photo Picker into tmp/Inbox */
#define ISWS_MSG_MEDIA_SAVE 0x0cu          /* add-only MediaStore insert of one image/video */
#define ISWS_MSG_AUTH_OPEN 0x0du           /* client requests Android Auth Tab for web sign-in */
#define ISWS_MSG_STATUS_BAR 0x0eu          /* client reports its status bar style and visibility */
/* Server -> client */
#define ISWS_MSG_READY      0x81u
#define ISWS_MSG_FRAME_DONE 0x82u
#define ISWS_MSG_TOUCH      0x83u
#define ISWS_MSG_KEY        0x84u
#define ISWS_MSG_INFO       0x85u /* RESIZE / ROTATION / mapping update */
#define ISWS_MSG_FOCUS      0x86u
#define ISWS_MSG_ERROR      0x87u
#define ISWS_MSG_TEXT       0x88u /* committed / marked text, or delete (019 lane 06) */
#define ISWS_MSG_VISIBILITY 0x89u /* Activity START/STOP snapshot, independent of FOCUS */
#define ISWS_MSG_DOCPICKER_REPLY 0x8au /* document picker staged result / cancel / error */
#define ISWS_MSG_SAFARI_CLOSED   0x8bu /* Android Custom Tab closed / unavailable / error */
#define ISWS_MSG_FILE_EXPORT_RESULT  0x8cu /* reply to FILE_EXPORT_OPEN */
#define ISWS_MSG_SHARE_RESULT        0x8du /* reply to SHARE_OPEN */
#define ISWS_MSG_PHOTO_PICK_RESULT 0x8eu   /* reply to PHOTO_PICK_OPEN */
#define ISWS_MSG_MEDIA_SAVE_RESULT 0x8fu   /* reply to MEDIA_SAVE */
#define ISWS_MSG_AUTH_DONE         0x90u   /* reply to AUTH_OPEN (callback URL / cancel / error) */

/* ------------------------------------------------------------------ */
/* Payload structs (host-side API)                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    int32_t  x;      /* client pixels, may be negative before clipping */
    int32_t  y;
    uint32_t w;
    uint32_t h;
} isws_rect_t;

typedef struct {
    uint32_t version;   /* must be ISWS_VERSION */
    uint32_t width;     /* client frame width, pixels */
    uint32_t height;    /* client frame height, pixels */
    uint32_t stride;    /* bytes per row of one buffer, multiple of 4 */
    uint32_t format;    /* ISWS_FORMAT_* */
    uint32_t flags;     /* reserved, must be 0 */
} isws_hello_t;

typedef struct {
    uint64_t frame_id;              /* client-chosen, monotonically increasing */
    uint32_t buffer_index;          /* 0 or 1 */
    uint32_t damage_count;          /* 0..ISWS_MAX_DAMAGE; 0 = whole frame */
    isws_rect_t damage[ISWS_MAX_DAMAGE];
} isws_present_t;

/* READY capability flags (isws_ready_t.flags, 076). Older servers send 0.
 * Bit 0 advertises that the server accepts ISWS_MSG_HAPTIC without erroring;
 * bits 1..13 mirror supported ISWS_HAPTIC_EFFECT_* bits (1u << effect). */
#define ISWS_READY_FLAG_HAPTICS      0x00000001u
#define ISWS_READY_HAPTIC_CAPS_MASK  0x00003ffeu
#define ISWS_READY_FLAG_VISIBILITY   0x00004000u
#define ISWS_READY_FLAG_DOCPICKER    0x00008000u
#define ISWS_READY_FLAG_SAFARI       0x00010000u
/* 082: each bit is advertised only by a presenter with a working handler;
 * the guest never sends the matching request type without it. */
#define ISWS_READY_FLAG_FILE_EXPORT  0x00020000u
#define ISWS_READY_FLAG_SHARE        0x00040000u
#define ISWS_READY_FLAG_PHOTO_PICK 0x00080000u
#define ISWS_READY_FLAG_MEDIA_SAVE 0x00100000u
#define ISWS_READY_FLAG_AUTH_TAB   0x00200000u
#define ISWS_READY_FLAG_STATUS_BAR 0x00400000u

typedef struct {
    uint32_t version;       /* server protocol version */
    uint32_t flags;         /* ISWS_READY_FLAG_* | supported haptic effect bits */
    uint32_t max_in_flight; /* == ISWS_NUM_BUFFERS */
} isws_ready_t;

typedef struct {
    uint64_t frame_id;
    int64_t  vsync_ns;  /* CLOCK_MONOTONIC ns of the vsync the frame was posted on */
    uint32_t status;    /* 0 = presented, 1 = dropped (buffer still in flight) */
    uint32_t reserved;
} isws_frame_done_t;

/* Touch actions */
#define ISWS_TOUCH_DOWN     0u
#define ISWS_TOUCH_MOVE     1u
#define ISWS_TOUCH_UP       2u
#define ISWS_TOUCH_CANCEL   3u

typedef struct {
    uint32_t action;        /* ISWS_TOUCH_* */
    uint32_t pointer_id;    /* stable per contact, 0..ISWS_MAX_POINTERS-1 */
    uint32_t pointer_count; /* pointers currently down, including this one */
    float    x;             /* client pixels (after scale/letterbox mapping) */
    float    y;
    int64_t  timestamp_ns;  /* CLOCK_MONOTONIC */
} isws_touch_t;

/* Key codes: the v1 back key plus the hardware keys the keyboard
 * skeleton consumes (019 lane 06). Values are Android AKEYCODE
 * numbers, so the presenter forwards them unchanged. Printable
 * keys normally arrive as ISWS_MSG_TEXT, not as KEY events: the
 * Android IME delivers them through commitText, and only hardware
 * keyboards and the system back key produce KEY events. */
#define ISWS_KEY_BACK       4u
#define ISWS_KEY_DPAD_UP    19u
#define ISWS_KEY_DPAD_DOWN  20u
#define ISWS_KEY_DPAD_LEFT  21u
#define ISWS_KEY_DPAD_RIGHT 22u
#define ISWS_KEY_TAB        61u
#define ISWS_KEY_ENTER      66u
#define ISWS_KEY_DEL        67u
#define ISWS_KEY_ESC        111u
#define ISWS_KEY_ACTION_DOWN 0u
#define ISWS_KEY_ACTION_UP   1u

typedef struct {
    uint32_t keycode;       /* ISWS_KEY_* */
    uint32_t action;        /* ISWS_KEY_ACTION_* */
    int64_t  timestamp_ns;
} isws_key_t;

/* Text input (ISWS_MSG_TEXT, server -> client, 019 lane 06).
 * Wire payload: u32 kind, u32 count, then utf8_len = payload - 8
 * bytes of UTF-8 text (no NUL terminator). kind 0 = commit
 * (insertText:), 1 = marked composition (setMarkedText:), 2 =
 * unmark (count ignored, utf8 empty), 3 = delete (count =
 * characters to delete, utf8 empty). For kind 0/1, count is the
 * UTF-8 byte length and must equal payload - 8. The decoded utf8
 * pointer borrows the caller's buffer: copy it before the buffer
 * is reused. UTF-8 validity is checked by the consumer
 * (keyboard_validate_utf8), not by the decoder. */
#define ISWS_TEXT_COMMIT    0u
#define ISWS_TEXT_MARKED    1u
#define ISWS_TEXT_UNMARK    2u
#define ISWS_TEXT_DELETE    3u

typedef struct {
    uint32_t kind;          /* ISWS_TEXT_* */
    uint32_t count;         /* delete count (kind 3) or byte length (kind 0/1) */
    const uint8_t *utf8;    /* borrowed; NULL when utf8_len == 0 */
    size_t utf8_len;        /* payload bytes after the 8-byte fixed part */
} isws_text_t;

/* Keyboard visibility request (ISWS_MSG_KEYBOARD, client -> server,
 * 019 lane 06). The client sends it when a text field becomes or
 * resigns first responder. traits is the KB_TRAIT_* bitfield (see
 * keyboard.h): bit 0 secure, bit 1 no autocorrect, bits 8..15
 * keyboard type, bits 16..23 return key type. frame_h_pts is the
 * keyboard height in window points, or 0 when unknown (v1 always
 * sends 0: the client does not know the Android IME height). */
typedef struct {
    uint32_t show;          /* 0 = hide, 1 = show */
    uint32_t traits;        /* KB_TRAIT_* bitfield */
    float    frame_h_pts;   /* 0 = unknown */
    uint32_t reserved;      /* must be 0 */
} isws_keyboard_req_t;

/* Haptic feedback request (ISWS_MSG_HAPTIC, client -> server, 076).
 * Fixed 32-byte little-endian payload with standalone magic/version so
 * packets remain self-describing and strictly validated on both ends.
 * Wire bytes 0..3 are ASCII "HPTC" (0x43545048 little-endian). */
#define ISWS_HAPTIC_MAGIC                    0x43545048u /* LE ASCII "HPTC" */
#define ISWS_HAPTIC_VERSION                  1u
#define ISWS_HAPTIC_MAX_DURATION_MS          1000u
#define ISWS_HAPTIC_EFFECT_MAX               13u
#define ISWS_HAPTIC_SOURCE_MAX               6u

#define ISWS_HAPTIC_EFFECT_IMPACT_LIGHT      1u
#define ISWS_HAPTIC_EFFECT_IMPACT_MEDIUM     2u
#define ISWS_HAPTIC_EFFECT_IMPACT_HEAVY      3u
#define ISWS_HAPTIC_EFFECT_IMPACT_SOFT       4u
#define ISWS_HAPTIC_EFFECT_IMPACT_RIGID      5u
#define ISWS_HAPTIC_EFFECT_SELECTION         6u
#define ISWS_HAPTIC_EFFECT_NOTIFY_SUCCESS    7u
#define ISWS_HAPTIC_EFFECT_NOTIFY_WARNING    8u
#define ISWS_HAPTIC_EFFECT_NOTIFY_ERROR      9u
#define ISWS_HAPTIC_EFFECT_LEGACY_PEEK       10u
#define ISWS_HAPTIC_EFFECT_LEGACY_POP        11u
#define ISWS_HAPTIC_EFFECT_LEGACY_NOPE       12u
#define ISWS_HAPTIC_EFFECT_LEGACY_VIBRATE    13u

#define ISWS_HAPTIC_SOURCE_IMPACT            1u
#define ISWS_HAPTIC_SOURCE_SELECTION         2u
#define ISWS_HAPTIC_SOURCE_NOTIFICATION      3u
#define ISWS_HAPTIC_SOURCE_SYSTEM_SOUND      4u
#define ISWS_HAPTIC_SOURCE_CORE_HAPTICS      5u
#define ISWS_HAPTIC_SOURCE_DIRECT            6u

#define ISWS_HAPTIC_FLAG_FALLBACK                0x0001u
#define ISWS_HAPTIC_FLAG_RESPECT_SYSTEM_SETTINGS 0x0002u
#define ISWS_HAPTIC_FLAG_FROM_SYSTEM_SOUND       0x0004u
#define ISWS_HAPTIC_FLAG_KNOWN_MASK              0x0007u

typedef struct {
    uint32_t magic;            /* ISWS_HAPTIC_MAGIC */
    uint16_t version;          /* ISWS_HAPTIC_VERSION */
    uint16_t flags;            /* ISWS_HAPTIC_FLAG_* */
    uint8_t  effect;           /* effective resolved effect (1..13) */
    uint8_t  requested_effect; /* original iOS effect (1..13) */
    uint8_t  source;           /* ISWS_HAPTIC_SOURCE_* (1..6) */
    uint8_t  reserved;         /* must be 0 */
    float    intensity;        /* canonical [+0.0f, 1.0f] */
    uint32_t duration_ms;      /* fallback duration hint (0..1000) */
    uint32_t seq;              /* monotonic sequence number */
    int64_t  timestamp_ns;     /* CLOCK_MONOTONIC ns (>= 0) */
} isws_haptic_t;

/* Status bar appearance (ISWS_MSG_STATUS_BAR, client -> server), sent only
 * after a READY with ISWS_READY_FLAG_STATUS_BAR, once per connection and on
 * every change. The presenter draws the guest edge to edge with Android's
 * status bar over the guest's top safe area; style picks the glyph colour
 * the guest asked for (UIStatusBarStyle resolved against its interface
 * style), hidden mirrors prefersStatusBarHidden. reserved must be 0. */
#define ISWS_STATUS_BAR_DARK_CONTENT  1u /* dark glyphs: light content behind the bar */
#define ISWS_STATUS_BAR_LIGHT_CONTENT 2u /* light glyphs: dark content behind the bar */
#define ISWS_STATUS_BAR_FLAG_HIDDEN   0x1u

typedef struct {
    uint32_t style;    /* ISWS_STATUS_BAR_DARK_CONTENT or _LIGHT_CONTENT */
    uint32_t flags;    /* ISWS_STATUS_BAR_FLAG_* */
} isws_status_bar_t;

/* Screen <-> client mapping, sent in INFO and computed locally. */
typedef struct {
    uint32_t screen_w;  /* window size, physical pixels */
    uint32_t screen_h;
    uint32_t client_w;
    uint32_t client_h;
    float    scale;     /* aspect-fit scale, > 0 */
    float    offset_x;  /* screen px of the client frame's top-left corner */
    float    offset_y;
    uint32_t rotation;  /* 0, 90, 180, 270 degrees */
} isws_info_t;

typedef struct {
    uint32_t focused;   /* 0 = lost focus, 1 = gained focus */
    uint32_t reserved;
} isws_focus_t;

/* Keep HELLO (including its zero flags) unchanged. A capable client sends
 * SUBSCRIBE_VISIBILITY (header flags=0, length=0) once per connection, only
 * after a READY with ISWS_READY_FLAG_VISIBILITY. An unsubscribed peer never
 * receives VISIBILITY. The first subscription replays the most recent known
 * state; if not yet known, the first START/STOP supplies it. A repeated
 * subscription on the same connection is a no-op. For that connection only,
 * send subsequent changes in order; do not infer visibility from focus,
 * PAUSE/RESUME, window teardown or transport disconnect.
 *
 * epoch identifies one presenter incarnation (nonzero, stable across client
 * reattachments); revision starts at 1 and increases on changes only, even
 * while disconnected. The first packet is current state, not a request to
 * synthesize past transitions. Reconnect with identical state must not cause
 * another guest transition, even if the presenter epoch changed. */
#define ISWS_VISIBILITY_STOPPED 0u
#define ISWS_VISIBILITY_STARTED 1u
typedef struct {
    uint64_t epoch;
    uint64_t revision;
    uint32_t state;
} isws_visibility_t;

/* Presenter side: one zero-initialized cursor per accepted connection, not
 * per Activity event. A connection is scoped to one presenter epoch. */
typedef struct {
    int subscribed;
    uint64_t sent_revision;
} isws_visibility_peer_t;

/* Guest document picker bridge (081).
 * Enabled only when READY advertises ISWS_READY_FLAG_DOCPICKER.
 *
 * Security model:
 *   - The guest never sends a filesystem path; it sends only a nonzero
 *     monotonic request_id, the UIKit picker mode (IMPORT = asCopy:YES,
 *     OPEN = asCopy:NO), flags, and an optional ASCII MIME hint.
 *   - Android SAF copies only into the active guest app's own private
 *     <HOME>/tmp/Inbox/r<16-hex-request_id>/<leaf> with read-only permissions.
 *   - Open-in-place (ISWS_DOCPICKER_MODE_OPEN) is NOT silently faked with a
 *     copy: the presenter replies ISWS_DOCPICKER_STATUS_UNSUPPORTED and the
 *     guest rejects any OK reply for an open-in-place picker.
 *   - The reply carries only (request_id, status, flags, subdir, leaf), never
 *     an absolute path or Android content:// URI. On status == OK, subdir
 *     must equal "r" + 16 lowercase hex digits of request_id and leaf must be
 *     a single valid UTF-8 filename (1..255 bytes, no separators/controls/./..).
 *     On non-OK statuses, flags, subdir_len and leaf_len must be 0. */
#define ISWS_DOCPICKER_MODE_IMPORT          0u /* asCopy:YES */
#define ISWS_DOCPICKER_MODE_OPEN            1u /* asCopy:NO (open-in-place) */

#define ISWS_DOCPICKER_REQ_FLAG_MULTIPLE    0x0001u
#define ISWS_DOCPICKER_REQ_FLAG_KNOWN_MASK  0x0001u

#define ISWS_DOCPICKER_STATUS_OK            0u
#define ISWS_DOCPICKER_STATUS_CANCELLED     1u
#define ISWS_DOCPICKER_STATUS_ERROR         2u
#define ISWS_DOCPICKER_STATUS_UNSUPPORTED   3u

#define ISWS_DOCPICKER_REPLY_FLAG_READONLY  0x0001u
#define ISWS_DOCPICKER_REPLY_FLAG_KNOWN_MASK 0x0001u

#define ISWS_DOCPICKER_MAX_MIME             128u
#define ISWS_DOCPICKER_SUBDIR_LEN           17u /* "r" + 16 lowercase hex digits */
#define ISWS_DOCPICKER_MAX_LEAF             255u

#define ISWS_DOCPICKER_REQ_MIN_SIZE         18u
#define ISWS_DOCPICKER_REQ_MAX_SIZE         (ISWS_DOCPICKER_REQ_MIN_SIZE + ISWS_DOCPICKER_MAX_MIME)
#define ISWS_DOCPICKER_REPLY_MIN_SIZE       20u
#define ISWS_DOCPICKER_REPLY_MAX_SIZE       (ISWS_DOCPICKER_REPLY_MIN_SIZE + ISWS_DOCPICKER_SUBDIR_LEN + ISWS_DOCPICKER_MAX_LEAF)

typedef struct {
    uint64_t request_id;
    uint32_t mode;
    uint32_t flags;
    uint16_t mime_len;
    char     mime[ISWS_DOCPICKER_MAX_MIME + 1];
} isws_docpicker_req_t;

typedef struct {
    uint64_t request_id;
    uint32_t status;
    uint32_t flags;
    uint16_t subdir_len;
    uint16_t leaf_len;
    char     subdir[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    char     leaf[ISWS_DOCPICKER_MAX_LEAF + 1];
} isws_docpicker_reply_t;

/* Guest Safari Custom Tabs URL bridge (081).
 * Enabled only when READY advertises ISWS_READY_FLAG_SAFARI.
 *
 * Security model:
 *   - ONLY strict RFC 3986 ASCII http:// and https:// URLs with non-empty host
 *     and length <= ISWS_SAFARI_MAX_URL (2048) are permitted. Non-HTTP schemes
 *     (file://, content://, javascript:, intent:, data:, etc.), whitespace,
 *     control bytes, NUL bytes, and non-ASCII bytes are rejected on both sides.
 *   - At most one Safari Custom Tab request may be in flight per session.
 *   - Neither guest nor presenter logs private URL contents or cookies. */
#define ISWS_SAFARI_OPEN_FLAG_KNOWN_MASK 0x0000u

#define ISWS_SAFARI_STATUS_CLOSED        0u /* user closed Custom Tab / returned */
#define ISWS_SAFARI_STATUS_UNAVAILABLE   1u /* no browser / Activity unavailable */
#define ISWS_SAFARI_STATUS_ERROR         2u /* busy / internal / interrupted */

#define ISWS_SAFARI_MAX_URL              2048u
#define ISWS_SAFARI_OPEN_MIN_SIZE        14u
#define ISWS_SAFARI_OPEN_MAX_SIZE        (ISWS_SAFARI_OPEN_MIN_SIZE + ISWS_SAFARI_MAX_URL)
#define ISWS_SAFARI_CLOSED_PAYLOAD_SIZE  16u

typedef struct {
    uint64_t request_id;
    uint32_t flags;
    uint16_t url_len;
    char     url[ISWS_SAFARI_MAX_URL + 1];
} isws_safari_open_t;

typedef struct {
    uint64_t request_id;
    uint32_t status;
    uint32_t reserved;
} isws_safari_closed_t;

/* Guest Web Authentication (ASWebAuthenticationSession -> Android Auth Tab, 083).
 * Enabled only when READY advertises ISWS_READY_FLAG_AUTH_TAB.
 *
 * Security model:
 *   - Initial URL uses strict isws_safari_url_valid_ascii (http:// or https://,
 *     printable ASCII RFC 3986, non-empty host, <= 2048 B).
 *   - Callback is either a custom scheme (RFC 3986 ALPHA *(ALPHA/DIGIT/+-.)
 *     <= 253 B (Google's com.googleusercontent.apps.<id>-<hash> is 72-73 B), rejecting http/https/file/content/intent/javascript/data/about/
 *     tel/mailto/sms/chrome/blob/ftp/market/android-app) or an HTTPS host
 *     (<= 253 B) + path (starts with '/', <= 255 B).
 *   - ISWS_MSG_AUTH_DONE is the only message allowed to carry a URL back to
 *     the guest, only when status == ISWS_AUTH_STATUS_OK, after exact callback
 *     matching on both Android and guest. Non-OK statuses must have url_len == 0. */
#define ISWS_AUTH_OPEN_FLAG_EPHEMERAL    0x0001u
#define ISWS_AUTH_OPEN_FLAG_KNOWN_MASK   0x0001u

#define ISWS_AUTH_CALLBACK_CUSTOM_SCHEME 0u
#define ISWS_AUTH_CALLBACK_HTTPS         1u

#define ISWS_AUTH_STATUS_OK              0u /* matched callback URL returned */
#define ISWS_AUTH_STATUS_CANCELED        1u /* user canceled/closed Auth Tab */
#define ISWS_AUTH_STATUS_UNAVAILABLE     2u /* no Auth Tab / ephemeral unsupported / verification failed */
#define ISWS_AUTH_STATUS_ERROR           3u /* busy / Activity destroyed / mismatch / internal */

/* Callback URLs (Google OIDC code + long scope list + state, or a fragment
 * id_token) routinely exceed 2048 B, so AUTH_OPEN/AUTH_DONE carry up to
 * 8192 B. The initial AUTH_OPEN authorize URL uses the same 8192 B bound
 * (isws_auth_open_url_valid_ascii); SAFARI_OPEN stays at ISWS_SAFARI_MAX_URL.
 * Guest and presenter must ship together. */
#define ISWS_AUTH_MAX_URL                8192u
#define ISWS_AUTH_MAX_HOST               253u
#define ISWS_AUTH_MAX_SCHEME             ISWS_AUTH_MAX_HOST /* callback_a carries either */
#define ISWS_AUTH_MAX_PATH               255u

#define ISWS_AUTH_OPEN_MIN_SIZE          20u
#define ISWS_AUTH_OPEN_MAX_SIZE          (ISWS_AUTH_OPEN_MIN_SIZE + ISWS_AUTH_MAX_URL + ISWS_AUTH_MAX_HOST + ISWS_AUTH_MAX_PATH)
#define ISWS_AUTH_DONE_MIN_SIZE          16u
#define ISWS_AUTH_DONE_MAX_SIZE          (ISWS_AUTH_DONE_MIN_SIZE + ISWS_AUTH_MAX_URL)

typedef struct {
    uint64_t request_id;
    uint32_t flags;
    uint8_t  callback_type;
    uint8_t  reserved;
    uint16_t url_len;
    uint16_t callback_a_len; /* scheme (CUSTOM_SCHEME) or host (HTTPS) */
    uint16_t callback_b_len; /* 0 (CUSTOM_SCHEME) or path (HTTPS) */
    char     url[ISWS_AUTH_MAX_URL + 1];
    char     callback_a[ISWS_AUTH_MAX_HOST + 1];
    char     callback_b[ISWS_AUTH_MAX_PATH + 1];
} isws_auth_open_t;

typedef struct {
    uint64_t request_id;
    uint32_t status;
    uint16_t url_len;
    uint16_t reserved;
    char     url[ISWS_AUTH_MAX_URL + 1];
} isws_auth_done_t;

/* File export / share (082, export_share_bridge.h) and gallery pick / media
 * save (082, photos_bridge.h). The body codecs live in those modules
 * (presenter builds: -DESB_CODEC_ONLY=1, -DPHOTOS_WIRE_ONLY); here are only
 * the envelope payload bounds both sides check before buffering a body.
 * Header flags must be 0 and no fd is ever attached. */
#define ISWS_FILE_EXPORT_OPEN_MIN_SIZE   34u    /* 20 + one item (12 + 1 mime + 1 leaf) */
#define ISWS_FILE_EXPORT_OPEN_MAX_SIZE   3180u  /* 20 + 8 * (12 + 128 + 255) */
#define ISWS_FILE_EXPORT_RESULT_SIZE     16u
#define ISWS_SHARE_OPEN_MIN_SIZE         33u    /* 16 + one item (16 + 1 data byte) */
#define ISWS_SHARE_OPEN_MAX_SIZE         17552u /* 16 + 8 * (16 + 128) + 16384 */
#define ISWS_SHARE_RESULT_SIZE           16u
#define ISWS_PHOTO_PICK_OPEN_SIZE        16u
#define ISWS_PHOTO_PICK_RESULT_MIN_SIZE  16u    /* non-OK status: no items */
#define ISWS_PHOTO_PICK_RESULT_MAX_SIZE  832u   /* 16 + 8 * (6 + 96) */
#define ISWS_MEDIA_SAVE_MIN_SIZE         23u    /* 16 + one item (6 + 1 leaf) */
#define ISWS_MEDIA_SAVE_MAX_SIZE         32886u /* 16 + 6 + 96 + 32768 inline */
#define ISWS_MEDIA_SAVE_RESULT_SIZE      16u

/* Payload length bounds of a message type, for an envelope reader that must
 * reject a body before buffering it. Returns 1 and fills *min and *max for the
 * 082 bridge types (9..12, 0x8c..0x8f), 0 for any other type (whose decoder
 * checks the length itself). */
int isws_bridge_payload_bounds(uint16_t type, uint32_t *min, uint32_t *max);
/* 1 if len is acceptable for type: inside isws_bridge_payload_bounds for the
 * 082 types, <= ISWS_MAX_PAYLOAD for any other type. */
int isws_payload_len_ok(uint16_t type, uint32_t len);

typedef struct {
    uint32_t code;      /* ISWS_ERR_* */
    /* message text follows the fixed part as raw bytes (not NUL-terminated
     * unless the sender includes it); length = payload - 4. */
} isws_error_t;

/* Error codes */
#define ISWS_ERR_NONE           0u
#define ISWS_ERR_VERSION        1u /* unsupported protocol version */
#define ISWS_ERR_BAD_HELLO      2u /* invalid width/height/stride/format */
#define ISWS_ERR_BAD_MESSAGE    3u /* unknown type / bad magic / bad length */
#define ISWS_ERR_BAD_PRESENT    4u /* bad buffer index / damage / no HELLO yet */
#define ISWS_ERR_NO_FD          5u /* HELLO arrived without the memfd */
#define ISWS_ERR_INTERNAL       6u

/* ------------------------------------------------------------------ */
/* Little-endian helpers (unaligned-safe, host-independent)            */
/* ------------------------------------------------------------------ */

uint16_t isws_rd_u16le(const uint8_t *p);
uint32_t isws_rd_u32le(const uint8_t *p);
uint64_t isws_rd_u64le(const uint8_t *p);
int64_t  isws_rd_i64le(const uint8_t *p);
float    isws_rd_f32le(const uint8_t *p);
void isws_wr_u16le(uint8_t *p, uint16_t v);
void isws_wr_u32le(uint8_t *p, uint32_t v);
void isws_wr_u64le(uint8_t *p, uint64_t v);
void isws_wr_i64le(uint8_t *p, int64_t v);
void isws_wr_f32le(uint8_t *p, float v);

/* ------------------------------------------------------------------ */
/* Header encode/decode                                                */
/*                                                                     */
/* isws_encode_header: writes 12 bytes. Returns ISWS_HEADER_SIZE.      */
/* isws_decode_header: validates magic + length bounds. Returns 0 on   */
/*   success, -1 on bad magic, -2 on length > ISWS_MAX_PAYLOAD.        */
/*   On success fills *type, *flags, *length.                          */
/* ------------------------------------------------------------------ */

size_t isws_encode_header(uint8_t *out, uint16_t type, uint16_t flags,
                          uint32_t length);
int isws_decode_header(const uint8_t *buf, size_t len,
                       uint16_t *type, uint16_t *flags, uint32_t *length);

/* ------------------------------------------------------------------ */
/* Per-message encode/decode.                                          */
/* Encode returns payload bytes written, or 0 if the output buffer is  */
/* too small. Decode returns 0 on success, -1 on bad length/content.   */
/* Payload sizes (fixed part):                                         */
/*   HELLO 24, PRESENT 16 + 16*damage_count, READY 12, FRAME_DONE 24,  */
/*   TOUCH 28, KEY 16, INFO 32, FOCUS 8, ERROR 4 + message bytes,
 *   TEXT 8 + utf8 bytes, KEYBOARD 16, SUBSCRIBE_VISIBILITY 0, VISIBILITY 20. */
/* ------------------------------------------------------------------ */

#define ISWS_HELLO_PAYLOAD_SIZE       24u
#define ISWS_READY_PAYLOAD_SIZE       12u
#define ISWS_FRAME_DONE_PAYLOAD_SIZE  24u
#define ISWS_TOUCH_PAYLOAD_SIZE       28u
#define ISWS_KEY_PAYLOAD_SIZE         16u
#define ISWS_INFO_PAYLOAD_SIZE        32u
#define ISWS_FOCUS_PAYLOAD_SIZE       8u
#define ISWS_VISIBILITY_PAYLOAD_SIZE  20u
#define ISWS_TEXT_PAYLOAD_MIN         8u
#define ISWS_KEYBOARD_PAYLOAD_SIZE    16u
#define ISWS_HAPTIC_PAYLOAD_SIZE      32u
#define ISWS_STATUS_BAR_PAYLOAD_SIZE  8u

size_t isws_encode_hello(uint8_t *out, size_t cap, const isws_hello_t *m);
int    isws_decode_hello(const uint8_t *buf, size_t len, isws_hello_t *m);

size_t isws_encode_present(uint8_t *out, size_t cap, const isws_present_t *m);
int    isws_decode_present(const uint8_t *buf, size_t len, isws_present_t *m);

size_t isws_encode_ready(uint8_t *out, size_t cap, const isws_ready_t *m);
int    isws_decode_ready(const uint8_t *buf, size_t len, isws_ready_t *m);

size_t isws_encode_frame_done(uint8_t *out, size_t cap, const isws_frame_done_t *m);
int    isws_decode_frame_done(const uint8_t *buf, size_t len, isws_frame_done_t *m);

size_t isws_encode_touch(uint8_t *out, size_t cap, const isws_touch_t *m);
int    isws_decode_touch(const uint8_t *buf, size_t len, isws_touch_t *m);

size_t isws_encode_key(uint8_t *out, size_t cap, const isws_key_t *m);
int    isws_decode_key(const uint8_t *buf, size_t len, isws_key_t *m);

size_t isws_encode_text(uint8_t *out, size_t cap, const isws_text_t *m);
int    isws_decode_text(const uint8_t *buf, size_t len, isws_text_t *m);

size_t isws_encode_keyboard_req(uint8_t *out, size_t cap, const isws_keyboard_req_t *m);
int    isws_decode_keyboard_req(const uint8_t *buf, size_t len, isws_keyboard_req_t *m);

size_t isws_encode_haptic(uint8_t *out, size_t cap, const isws_haptic_t *m);
int    isws_decode_haptic(const uint8_t *buf, size_t len, isws_haptic_t *m);

size_t isws_encode_status_bar(uint8_t *out, size_t cap, const isws_status_bar_t *m);
int    isws_decode_status_bar(const uint8_t *buf, size_t len, isws_status_bar_t *m);

size_t isws_encode_info(uint8_t *out, size_t cap, const isws_info_t *m);
int    isws_decode_info(const uint8_t *buf, size_t len, isws_info_t *m);

size_t isws_encode_focus(uint8_t *out, size_t cap, const isws_focus_t *m);
int    isws_decode_focus(const uint8_t *buf, size_t len, isws_focus_t *m);

size_t isws_encode_visibility(uint8_t *out, size_t cap, const isws_visibility_t *m);
int    isws_decode_visibility(const uint8_t *buf, size_t len, isws_visibility_t *m);
/* In the post-HELLO SUBSCRIBE_VISIBILITY branch: accept a supported, empty,
 * unflagged request; reject all others without changing the cursor (-1).
 * A duplicate request is valid and does not reset sent_revision. */
int isws_subscribe_visibility(isws_visibility_peer_t *peer, uint32_t ready_flags,
                              uint16_t header_flags, size_t payload_length);
/* Call on successful subscribe and on each visibility update, serialized with
 * the state change and send. Return 0 for no publication; otherwise send all
 * returned bytes as one VISIBILITY payload or close this connection on error.
 * A fresh peer receives the current snapshot even if it didn't see the edge. */
size_t isws_encode_pending_visibility(uint8_t *out, size_t cap, isws_visibility_peer_t *peer,
                                      const isws_visibility_t *current);
/* Server: initialize epoch once and revision to 0 (unknown). Return 1 for a
 * new state, 0 for a duplicate, -1 on invalid input or revision overflow. */
int isws_set_visibility(isws_visibility_t *current, uint32_t state);
/* Receiver: retain last across connections to the same guest. On an ordered
 * stream from the current presenter only, adopt a new epoch/baseline or a
 * newer revision. Return 1 for first observation/state change, 0 for same
 * state/replay/stale, -1 for malformed or contradictory same-revision data. */
int isws_apply_visibility(isws_visibility_t *last, const isws_visibility_t *incoming);

/* Document picker validation and wire codecs (081). */
int    isws_docpicker_format_subdir(uint64_t request_id, char out[ISWS_DOCPICKER_SUBDIR_LEN + 1]);
int    isws_docpicker_subdir_valid(const char *s, size_t len);
int    isws_docpicker_leaf_valid(const char *s, size_t len);
int    isws_docpicker_mime_valid(const char *s, size_t len);
size_t isws_encode_docpicker_req(uint8_t *out, size_t cap, const isws_docpicker_req_t *m);
int    isws_decode_docpicker_req(const uint8_t *buf, size_t len, isws_docpicker_req_t *m);
size_t isws_encode_docpicker_reply(uint8_t *out, size_t cap, const isws_docpicker_reply_t *m);
int    isws_decode_docpicker_reply(const uint8_t *buf, size_t len, isws_docpicker_reply_t *m);

/* Strict ASCII RFC 3986 http:// and https:// URL validator shared inline so
 * freestanding snapshot host tests without protocol.c share the exact same
 * rules as protocol.c, present.c, server.c and hostpresent.c. */
static inline int isws_http_url_valid_ascii_max(const char *s, size_t len, size_t max_len) {
    size_t i, pos, auth_end, host_start, host_end, at_pos;
    int at_count = 0, hash_count = 0;
    if (!s || len < 8u || len > max_len) return 0;

    /* Printable ASCII only; reject whitespace, controls, NUL, DEL, non-ASCII,
     * and unsafe RFC 3986 / shell delimiters that must be percent-encoded.
     * A '%' must start a complete pct-encoded triplet and a fragment
     * cannot contain a second '#' (RFC 3986 sections 2.1 and 3.5). */
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7eu) return 0;
        if (c == '<' || c == '>' || c == '"' || c == '\\' ||
            c == '^' || c == '`' || c == '{' || c == '|' || c == '}')
            return 0;
        if (c == '#' && ++hash_count > 1) return 0;
        if (c == '%') {
            size_t k;
            if (i + 2u >= len) return 0;
            for (k = i + 1u; k <= i + 2u; k++) {
                unsigned char h = (unsigned char)s[k];
                if (!((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                      (h >= 'A' && h <= 'F')))
                    return 0;
            }
        }
    }

    /* Case-insensitive ASCII scheme check: strictly "http://" or "https://". */
    {
        unsigned char c0 = (unsigned char)s[0];
        unsigned char c1 = (unsigned char)s[1];
        unsigned char c2 = (unsigned char)s[2];
        unsigned char c3 = (unsigned char)s[3];
        if (c0 >= 'A' && c0 <= 'Z') c0 = (unsigned char)(c0 + ('a' - 'A'));
        if (c1 >= 'A' && c1 <= 'Z') c1 = (unsigned char)(c1 + ('a' - 'A'));
        if (c2 >= 'A' && c2 <= 'Z') c2 = (unsigned char)(c2 + ('a' - 'A'));
        if (c3 >= 'A' && c3 <= 'Z') c3 = (unsigned char)(c3 + ('a' - 'A'));
        if (c0 != 'h' || c1 != 't' || c2 != 't' || c3 != 'p') return 0;
        if (s[4] == ':' && s[5] == '/' && s[6] == '/') {
            pos = 7u;
        } else {
            unsigned char c4 = (unsigned char)s[4];
            if (c4 >= 'A' && c4 <= 'Z') c4 = (unsigned char)(c4 + ('a' - 'A'));
            if (c4 != 's' || len < 9u ||
                s[5] != ':' || s[6] != '/' || s[7] != '/')
                return 0;
            pos = 8u;
        }
    }

    /* Authority ends at first '/', '?', '#' or end of string; must be non-empty. */
    auth_end = pos;
    while (auth_end < len && s[auth_end] != '/' &&
           s[auth_end] != '?' && s[auth_end] != '#') {
        auth_end++;
    }
    if (auth_end <= pos) return 0;

    /* '[' and ']' are gen-delims reserved for an IP-literal host; they are
     * never valid unencoded in path, query or fragment (RFC 3986 3.2.2). */
    for (i = auth_end; i < len; i++) {
        if (s[i] == '[' || s[i] == ']') return 0;
    }

    /* Optional userinfo (at most one '@' in authority). */
    at_pos = auth_end;
    for (i = pos; i < auth_end; i++) {
        if (s[i] == '@') {
            at_count++;
            at_pos = i;
        }
    }
    if (at_count > 1) return 0;
    host_start = (at_count == 1) ? (at_pos + 1u) : pos;
    if (host_start >= auth_end) return 0;

    if (s[host_start] == '[') {
        /* IPv6 literal: "[...]" with optional ":port". */
        size_t close = host_start + 1u;
        int has_colon = 0;
        while (close < auth_end && s[close] != ']') close++;
        if (close >= auth_end || close <= host_start + 2u) return 0;
        for (i = host_start + 1u; i < close; i++) {
            unsigned char c = (unsigned char)s[i];
            int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                     (c >= 'A' && c <= 'F') || c == ':' || c == '.';
            if (!ok) return 0;
            if (c == ':') has_colon = 1;
        }
        if (!has_colon) return 0;
        if (close + 1u < auth_end) {
            size_t port_start = close + 2u;
            uint32_t port = 0u;
            if (s[close + 1u] != ':' || port_start >= auth_end ||
                auth_end - port_start > 5u)
                return 0;
            for (i = port_start; i < auth_end; i++) {
                if (s[i] < '0' || s[i] > '9') return 0;
                port = port * 10u + (uint32_t)(s[i] - '0');
            }
            if (port == 0u || port > 65535u) return 0;
        }
        return 1;
    }

    /* Regular hostname / IPv4 with optional ":port". */
    host_end = auth_end;
    for (i = host_start; i < auth_end; i++) {
        if (s[i] == '[' || s[i] == ']') return 0;
        if (s[i] == ':') {
            host_end = i;
            break;
        }
    }
    if (host_end <= host_start) return 0;
    if ((host_end - host_start == 1u && s[host_start] == '.') ||
        (host_end - host_start == 2u && s[host_start] == '.' && s[host_start + 1u] == '.'))
        return 0;
    for (i = host_start; i < host_end; i++) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                 (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_';
        if (!ok) return 0;
    }
    if (host_end < auth_end) {
        size_t port_start = host_end + 1u;
        uint32_t port = 0u;
        if (port_start >= auth_end || auth_end - port_start > 5u) return 0;
        for (i = port_start; i < auth_end; i++) {
            if (s[i] < '0' || s[i] > '9') return 0;
            port = port * 10u + (uint32_t)(s[i] - '0');
        }
        if (port == 0u || port > 65535u) return 0;
    }
    return 1;
}

static inline int isws_safari_url_valid_ascii(const char *s, size_t len) {
    return isws_http_url_valid_ascii_max(s, len, ISWS_SAFARI_MAX_URL);
}

/* AUTH_OPEN initial authorize URLs (PKCE + long scope/state/nonce/login_hint)
 * can exceed 2048 B; same strict http(s) rules, bounded by ISWS_AUTH_MAX_URL. */
static inline int isws_auth_open_url_valid_ascii(const char *s, size_t len) {
    return isws_http_url_valid_ascii_max(s, len, ISWS_AUTH_MAX_URL);
}

/* Safari Custom Tabs URL bridge validation and wire codecs (081). */
int    isws_safari_url_valid(const char *s, size_t len);
size_t isws_encode_safari_open(uint8_t *out, size_t cap, const isws_safari_open_t *m);
int    isws_decode_safari_open(const uint8_t *buf, size_t len, isws_safari_open_t *m);
size_t isws_encode_safari_closed(uint8_t *out, size_t cap, const isws_safari_closed_t *m);
int    isws_decode_safari_closed(const uint8_t *buf, size_t len, isws_safari_closed_t *m);

/* Freestanding ASCII helpers shared by guest, presenter, hostpresent and tests
 * for ASWebAuthenticationSession -> Android Auth Tab validation (083). */
static inline int isws_ascii_ieq(const char *a, size_t a_len,
                                 const char *b, size_t b_len) {
    size_t i;
    if (!a || !b || a_len != b_len) return 0;
    for (i = 0; i < a_len; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return 1;
}

static inline int isws_auth_scheme_valid_ascii(const char *s, size_t len) {
    size_t i;
    if (!s || len == 0u || len > ISWS_AUTH_MAX_SCHEME) return 0;
    {
        unsigned char c0 = (unsigned char)s[0];
        if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z'))) return 0;
    }
    for (i = 1u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
        if (!ok) return 0;
    }
    /* Reject standard/privileged/browser schemes as custom OAuth callbacks. */
    if (isws_ascii_ieq(s, len, "http", 4u) ||
        isws_ascii_ieq(s, len, "https", 5u) ||
        isws_ascii_ieq(s, len, "file", 4u) ||
        isws_ascii_ieq(s, len, "content", 7u) ||
        isws_ascii_ieq(s, len, "intent", 6u) ||
        isws_ascii_ieq(s, len, "javascript", 10u) ||
        isws_ascii_ieq(s, len, "data", 4u) ||
        isws_ascii_ieq(s, len, "about", 5u) ||
        isws_ascii_ieq(s, len, "tel", 3u) ||
        isws_ascii_ieq(s, len, "mailto", 6u) ||
        isws_ascii_ieq(s, len, "sms", 3u) ||
        isws_ascii_ieq(s, len, "chrome", 6u) ||
        isws_ascii_ieq(s, len, "blob", 4u) ||
        isws_ascii_ieq(s, len, "ftp", 3u) ||
        isws_ascii_ieq(s, len, "market", 6u) ||
        isws_ascii_ieq(s, len, "android-app", 11u))
        return 0;
    return 1;
}

static inline int isws_auth_host_valid_ascii(const char *s, size_t len) {
    size_t i, label_len = 0u;
    int has_alnum = 0;
    if (!s || len == 0u || len > ISWS_AUTH_MAX_HOST) return 0;
    if (s[0] == '.' || s[len - 1u] == '.') return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (label_len == 0u || s[i - 1u] == '-') return 0;
            label_len = 0u;
            continue;
        }
        int is_alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                       (c >= 'A' && c <= 'Z');
        if (!is_alnum && c != '-') return 0;
        if (label_len == 0u && c == '-') return 0;
        if (is_alnum) has_alnum = 1;
        label_len++;
        if (label_len > 63u) return 0;
    }
    if (label_len == 0u || s[len - 1u] == '-') return 0;
    return has_alnum;
}

static inline int isws_auth_path_valid_ascii(const char *s, size_t len) {
    size_t i, seg_start;
    if (!s || len == 0u || len > ISWS_AUTH_MAX_PATH || s[0] != '/') return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7eu) return 0;
        if (c == '?' || c == '#' || c == '\\' || c == '<' || c == '>' ||
            c == '"' || c == '^' || c == '`' || c == '{' || c == '|' ||
            c == '}' || c == '[' || c == ']')
            return 0;
        if (c == '%') {
            size_t k;
            if (i + 2u >= len) return 0;
            for (k = i + 1u; k <= i + 2u; k++) {
                unsigned char h = (unsigned char)s[k];
                if (!((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                      (h >= 'A' && h <= 'F')))
                    return 0;
            }
        }
    }
    /* Reject "." and ".." path segments to prevent normalization drift. */
    seg_start = 1u;
    for (i = 1u; i <= len; i++) {
        if (i == len || s[i] == '/') {
            size_t seg_len = i - seg_start;
            if ((seg_len == 1u && s[seg_start] == '.') ||
                (seg_len == 2u && s[seg_start] == '.' && s[seg_start + 1u] == '.'))
                return 0;
            seg_start = i + 1u;
        }
    }
    return 1;
}

static inline int isws_auth_callback_url_valid_ascii(const char *s, size_t len) {
    size_t i, colon = 0u;
    int found_colon = 0, hash_count = 0;
    if (!s || len < 3u || len > ISWS_AUTH_MAX_URL) return 0;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7eu) return 0;
        if (c == '<' || c == '>' || c == '"' || c == '\\' ||
            c == '^' || c == '`' || c == '{' || c == '|' || c == '}')
            return 0;
        if (c == '#' && ++hash_count > 1) return 0;
        if (c == '%') {
            size_t k;
            if (i + 2u >= len) return 0;
            for (k = i + 1u; k <= i + 2u; k++) {
                unsigned char h = (unsigned char)s[k];
                if (!((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                      (h >= 'A' && h <= 'F')))
                    return 0;
            }
        }
        if (!found_colon && c == ':') {
            colon = i;
            found_colon = 1;
        }
    }
    if (!found_colon || colon == 0u || colon + 1u >= len || colon > ISWS_AUTH_MAX_SCHEME)
        return 0;
    if (isws_ascii_ieq(s, colon, "https", 5u)) {
        return isws_http_url_valid_ascii_max(s, len, ISWS_AUTH_MAX_URL);
    }
    if (!isws_auth_scheme_valid_ascii(s, colon)) return 0;
    for (i = colon + 1u; i < len; i++) {
        if (s[i] == '[' || s[i] == ']') return 0;
    }
    return 1;
}

static inline int isws_auth_url_matches_callback(const isws_auth_open_t *req,
                                                 const char *url, size_t url_len) {
    size_t i;
    if (!req || !isws_auth_callback_url_valid_ascii(url, url_len)) return 0;
    if (req->callback_type == ISWS_AUTH_CALLBACK_CUSTOM_SCHEME) {
        size_t colon = 0u;
        if (req->callback_b_len != 0u ||
            !isws_auth_scheme_valid_ascii(req->callback_a, req->callback_a_len))
            return 0;
        while (colon < url_len && url[colon] != ':') colon++;
        return isws_ascii_ieq(url, colon, req->callback_a, req->callback_a_len);
    }
    if (req->callback_type == ISWS_AUTH_CALLBACK_HTTPS) {
        size_t auth_end, path_end, rlen, elen;
        const char *rpath;
        if (!isws_auth_host_valid_ascii(req->callback_a, req->callback_a_len) ||
            !isws_auth_path_valid_ascii(req->callback_b, req->callback_b_len))
            return 0;
        if (url_len < 9u || !isws_ascii_ieq(url, 8u, "https://", 8u)) return 0;
        auth_end = 8u;
        while (auth_end < url_len && url[auth_end] != '/' &&
               url[auth_end] != '?' && url[auth_end] != '#') {
            if (url[auth_end] == '@' || url[auth_end] == ':' ||
                url[auth_end] == '[' || url[auth_end] == ']')
                return 0;
            auth_end++;
        }
        if (auth_end <= 8u) return 0;
        if (!isws_ascii_ieq(url + 8u, auth_end - 8u,
                            req->callback_a, req->callback_a_len))
            return 0;
        path_end = auth_end;
        while (path_end < url_len && url[path_end] != '?' && url[path_end] != '#')
            path_end++;
        if (path_end == auth_end) {
            rpath = "/";
            rlen = 1u;
        } else {
            rpath = url + auth_end;
            rlen = path_end - auth_end;
        }
        elen = req->callback_b_len;
        if (rlen > 1u && rpath[rlen - 1u] == '/') rlen--;
        if (elen > 1u && req->callback_b[elen - 1u] == '/') elen--;
        if (rlen != elen) return 0;
        for (i = 0; i < rlen; i++) {
            if (rpath[i] != req->callback_b[i]) return 0;
        }
        return 1;
    }
    return 0;
}

/* Android Auth Tab lowercases the redirect scheme/host it matches, but
 * AppAuth's -[OIDAuthorizationSession shouldHandleURL:] compares scheme and
 * host case-sensitively against the registered redirectURL and silently
 * drops a mismatch. After isws_auth_url_matches_callback() succeeds, copy
 * the guest-registered spelling back over the case-insensitively equal
 * scheme (custom) or host (https). Query, fragment and path stay untouched. */
static inline void isws_auth_restore_callback_case(const isws_auth_open_t *req,
                                                   char *url, size_t url_len) {
    size_t i;
    if (!req || !url) return;
    if (req->callback_type == ISWS_AUTH_CALLBACK_CUSTOM_SCHEME) {
        if (url_len <= req->callback_a_len || url[req->callback_a_len] != ':' ||
            !isws_ascii_ieq(url, req->callback_a_len, req->callback_a, req->callback_a_len))
            return;
        for (i = 0; i < req->callback_a_len; i++) url[i] = req->callback_a[i];
    } else if (req->callback_type == ISWS_AUTH_CALLBACK_HTTPS) {
        size_t end = 8u + req->callback_a_len;
        if (url_len < end || !isws_ascii_ieq(url, 8u, "https://", 8u) ||
            (end < url_len && url[end] != '/' && url[end] != '?' && url[end] != '#') ||
            !isws_ascii_ieq(url + 8u, req->callback_a_len, req->callback_a, req->callback_a_len))
            return;
        for (i = 0; i < req->callback_a_len; i++) url[8u + i] = req->callback_a[i];
    }
}

/* Web Authentication (Auth Tab) wire codecs (083). */
size_t isws_encode_auth_open(uint8_t *out, size_t cap, const isws_auth_open_t *m);
int    isws_decode_auth_open(const uint8_t *buf, size_t len, isws_auth_open_t *m);
size_t isws_encode_auth_done(uint8_t *out, size_t cap, const isws_auth_done_t *m);
int    isws_decode_auth_done(const uint8_t *buf, size_t len, isws_auth_done_t *m);

/* ERROR: message text is raw bytes; encode copies at most cap-4 of it. */
size_t isws_encode_error(uint8_t *out, size_t cap, uint32_t code,
                         const char *msg, size_t msg_len);
int    isws_decode_error(const uint8_t *buf, size_t len, uint32_t *code,
                         const uint8_t **msg, size_t *msg_len);

/* ------------------------------------------------------------------ */
/* Validation                                                          */
/* ------------------------------------------------------------------ */

/* Validate a HELLO's geometry. Returns 0 or an ISWS_ERR_* code. */
uint32_t isws_validate_hello(const isws_hello_t *m);

/* Memfd size for a HELLO: stride * height * ISWS_NUM_BUFFERS. Returns 0
 * on overflow / invalid geometry. */
uint64_t isws_memfd_size(const isws_hello_t *m);

/* ------------------------------------------------------------------ */
/* Geometry helpers                                                    */
/* ------------------------------------------------------------------ */

/* Aspect-fit letterbox mapping. scale = min(sw/cw, sh/ch), computed in
 * double precision; the destination size is client * scale rounded to
 * the nearest whole pixel (clamped to the screen), and the offsets
 * centre that rounded destination in the window. When the aspects
 * match exactly the destination covers the whole screen and both
 * offsets are exactly 0, so no 1 px bar can appear from float
 * truncation (019: the old float computation could leave the last
 * column/row unpainted). rotation is recorded, not applied: the
 * client frame is always presented upright in the window's current
 * orientation (the server re-sends INFO on rotation). Returns 0, or
 * -1 if any dimension is 0, rotation is not 0/90/180/270, or out is
 * NULL. */
int isws_compute_mapping(uint32_t screen_w, uint32_t screen_h,
                         uint32_t client_w, uint32_t client_h,
                         uint32_t rotation, isws_info_t *out);

/* Integer destination rect of a mapping: the screen pixels the client
 * frame occupies, [x0,x1) x [y0,y1), derived from one mapping by the
 * same rounding as isws_compute_mapping. The rect is always inside
 * [0,screen_w] x [0,screen_h], never negative, and at least 1 px in
 * each axis when the screen has that axis (an extreme downscale
 * rounds to 1 px, never 0). The presenter blit and the letterbox
 * fill both use this one rect, so they can never disagree by a
 * pixel. NULL map or NULL outputs give an empty rect (all zeros). */
void isws_dest_rect(const isws_info_t *map, int32_t *x0, int32_t *y0,
                    int32_t *x1, int32_t *y1);

/* Effective mapping for the window buffer about to be written (020).
 * The stored mapping is computed from the window size at the last
 * HELLO / INIT_WINDOW / CONFIG_CHANGED, but the window can change
 * size afterwards without any of those firing (a resize after
 * creation, or a window created before the display reached full
 * size): the stored screen size then disagrees with the buffer the
 * presenter is about to lock, and the stale dest rect paints only
 * part of the buffer, leaving a black margin and bar. When buf_w /
 * buf_h match the mapping's screen size the mapping is returned
 * unchanged; otherwise the mapping is recomputed from the buffer
 * size and the same client size, so the dest rect always covers
 * the buffer that is actually written. Returns 0, or -1 on a NULL
 * map/out, a zero buffer dimension, or a recompute failure (out is
 * left untouched then, so the caller keeps the old mapping). */
int isws_effective_mapping(const isws_info_t *map, uint32_t buf_w,
                           uint32_t buf_h, isws_info_t *out);

/* Nearest-neighbour source coordinate for a destination coordinate:
 * dst lies in [dst0, dst0+dst_len), which maps onto
 * [src0, src0+src_len). Integer math (64-bit intermediate), exact
 * identity at 1:1, monotone, and clamped into the source range.
 * Returns src0 when dst_len or src_len is 0. */
int32_t isws_nn_index(int32_t dst, int32_t dst0, int32_t dst_len,
                      int32_t src0, int32_t src_len);

/* BGRA8888 premultiplied -> RGBA8888 opaque: byte-swizzle plus
 * composite over opaque white. Opaque source pixels are bit-identical
 * to a plain swizzle; a transparent source pixel (alpha 0) becomes
 * white instead of black, so a region the renderer never painted
 * shows as window background, not as a black smudge. The alpha of
 * the result is always 255. */
uint32_t isws_bgra_to_rgba_opaque(uint32_t bgra);

/* Screen (window) px -> client px, through the integer destination
 * rect of the mapping (the same rect isws_dest_rect returns and the
 * presenter blit uses). Returns 0 if inside the client frame,
 * -1 if the point falls in a letterbox bar (out still clamped into
 * the client frame). */
int isws_screen_to_client(const isws_info_t *map, float sx, float sy,
                          float *cx, float *cy);

/* Client px -> screen px, the exact inverse of
 * isws_screen_to_client through the same destination rect. */
void isws_client_to_screen(const isws_info_t *map, float cx, float cy,
                           float *sx, float *sy);

/* Clip a damage rect to [0,0,w,h). Returns 0 if the (possibly clipped)
 * rect is non-empty, -1 if it is empty / fully outside. */
int isws_clip_damage(const isws_rect_t *in, uint32_t w, uint32_t h,
                     isws_rect_t *out);

/* Expand a PRESENT's damage list: damage_count == 0 means the whole
 * frame; otherwise clip each rect and drop empties. Returns the number
 * of rects written to out (<= ISWS_MAX_DAMAGE). */
size_t isws_expand_damage(const isws_present_t *p, uint32_t w, uint32_t h,
                          isws_rect_t *out);

#ifdef __cplusplus
}
#endif

#endif /* IOSWINE_PROTOCOL_H */
