/*
 * pasteboard_bridge.h - IWPB v1 Android <-> iOS guest clipboard bridge protocol
 * and freestanding guest client.
 *
 * Transport: dedicated peer-authenticated Unix domain stream socket
 * (default Linux abstract socket "@ioswine-clipboard").
 *
 * Security & privacy invariants:
 *   - Peer authentication via SO_PEERCRED.uid (presenter UID / shell 2000 / root 0).
 *   - Bounded UTF-8 payload (<= 256 KiB).
 *   - Clipboard text bytes are NEVER logged or formatted into error strings.
 *   - Opt-in via IOSWINE_CLIPBOARD_BRIDGE=1 (or explicit IOSWINE_CLIPBOARD_SOCKET).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IWPB_DEFAULT_SOCKET      "@ioswine-clipboard"
#define IWPB_ENV_ENABLE          "IOSWINE_CLIPBOARD_BRIDGE"
#define IWPB_ENV_SOCKET          "IOSWINE_CLIPBOARD_SOCKET"

/* Little-endian ASCII "IWPB" ('I'=0x49, 'W'=0x57, 'P'=0x50, 'B'=0x42). */
#define IWPB_MAGIC               0x42505749u
#define IWPB_VERSION             1u
#define IWPB_HDR_SIZE            24u
#define IWPB_MAX_TEXT_BYTES      262144u /* 256 KiB */
#define IWPB_SOCKET_PATH_MAX     104u
#define IWPB_DEFAULT_TIMEOUT_MS  1500

/* Standard Android UIDs allowed alongside the presenter Activity's own UID.
 * 2990 is launch.sh's non-root guest UID for WebKit-linked apps (092; 2000
 * is its fallback). Nothing else on the device runs as 2990. */
#define IWPB_UID_ROOT            0u
#define IWPB_UID_SHELL           2000u
#define IWPB_UID_GUEST           2990u

/* Wire opcodes (requests 0x0001..0x0003, replies 0x0081..0x0083, error 0x00FF). */
typedef enum {
    IWPB_OP_GET_TEXT       = 0x0001u,
    IWPB_OP_SET_TEXT       = 0x0002u,
    IWPB_OP_GET_META       = 0x0003u,
    IWPB_OP_GET_TEXT_REPLY = 0x0081u,
    IWPB_OP_SET_TEXT_REPLY = 0x0082u,
    IWPB_OP_GET_META_REPLY = 0x0083u,
    IWPB_OP_ERROR          = 0x00FFu
} iwpb_op_t;

/* Wire reply status codes (requests MUST set status = 0). */
typedef enum {
    IWPB_STATUS_OK           = 0u,
    IWPB_STATUS_EMPTY        = 1u,
    IWPB_STATUS_UNAVAILABLE  = 2u,
    IWPB_STATUS_TOO_LARGE    = 3u,
    IWPB_STATUS_BAD_UTF8     = 4u,
    IWPB_STATUS_BAD_REQUEST  = 5u,
    IWPB_STATUS_UNAUTHORIZED = 6u,
    IWPB_STATUS_INTERNAL     = 7u
} iwpb_status_t;

/* Wire reply flags (requests MUST set flags = 0). */
#define IWPB_FLAG_CACHED         0x0001u /* Served from in-memory focus cache (window unfocused). */
#define IWPB_FLAG_NON_TEXT       0x0002u /* Android clipboard currently holds non-text data. */
#define IWPB_FLAG_IS_URL         0x0004u /* UTF-8 payload is a clean http:// or https:// URL. */
#define IWPB_FLAG_UNCHANGED      0x0008u /* SET_TEXT matched existing content; count unchanged. */
#define IWPB_FLAG_SENSITIVE      0x0010u /* Android ClipDescription.EXTRA_IS_SENSITIVE was set. */
#define IWPB_FLAG_VALID_MASK     0x001Fu

/* Client transport return codes. */
typedef enum {
    IWPB_OK               =  0,
    IWPB_ERR_INVAL        = -1,
    IWPB_ERR_NOHELPER     = -2,
    IWPB_ERR_TIMEOUT      = -3,
    IWPB_ERR_DISCONN      = -4,
    IWPB_ERR_PROTO        = -5,
    IWPB_ERR_TOO_LARGE    = -6,
    IWPB_ERR_BAD_UTF8     = -7,
    IWPB_ERR_UNAUTHORIZED = -8,
    IWPB_ERR_IO           = -9
} iwpb_err_t;

/* Decoded 24-byte IWPB v1 frame header. */
typedef struct {
    uint16_t version;
    uint16_t op;
    uint16_t status;
    uint16_t flags;
    uint64_t change_count;
    uint32_t payload_len;
} iwpb_hdr_t;

/* Stateful Unix-socket client (freestanding, zero heap allocations). */
typedef struct {
    int  fd;
    int  timeout_ms;
    char socket_path[IWPB_SOCKET_PATH_MAX];
    /* Optional transport policy. The ordinary guest requires a matching
     * SO_PEERCRED uid; private codec fixtures may leave this unset. */
    int (*accept_peer)(int fd);
    uint64_t connection_generation;
} iwpb_client_t;

/* Wire codec & validation helpers. */
size_t iwpb_encode_hdr(uint8_t out[IWPB_HDR_SIZE], const iwpb_hdr_t *hdr);
int    iwpb_decode_hdr(const uint8_t *buf, size_t len, iwpb_hdr_t *out);
int    iwpb_validate_request_hdr(const iwpb_hdr_t *hdr);
int    iwpb_validate_reply_hdr(const iwpb_hdr_t *hdr, uint16_t expected_op);

/* Strict RFC 3629 UTF-8 validator (rejects overlong, surrogates, > U+10FFFF). */
int    iwpb_utf8_valid(const uint8_t *data, size_t len);

/* Returns 1 if data[0..len) is a clean single-line http:// or https:// URL. */
int    iwpb_is_http_url(const uint8_t *data, size_t len);

/* Peer UID policy: allows presenter_uid, shell (2000), root (0) and the
 * non-root WebKit guest (2990). */
int    iwpb_uid_allowed(uint32_t peer_uid, uint32_t presenter_uid);

/* Client lifecycle and RPCs. */
int    iwpb_client_init(iwpb_client_t *c, const char *socket_path, int timeout_ms);
int    iwpb_client_connect(iwpb_client_t *c);
void   iwpb_client_close(iwpb_client_t *c);
int    iwpb_client_is_connected(const iwpb_client_t *c);

/*
 * GET_TEXT: fetches (change_count, utf8_bytes) from the bridge.
 *
 * Returns IWPB_OK when a valid IWPB reply was received (check *out_status:
 *   IWPB_STATUS_OK          -> out_buf[0..*out_len) has valid UTF-8 bytes
 *   IWPB_STATUS_EMPTY       -> clipboard empty or non-text (*out_len = 0)
 *   IWPB_STATUS_UNAVAILABLE -> unfocused with no cache or backend unavailable
 *   IWPB_STATUS_TOO_LARGE   -> Android clipboard exceeded 256 KiB
 * ).
 * Returns negative iwpb_err_t on transport/protocol/auth/capacity errors.
 */
int    iwpb_client_get_text(iwpb_client_t *c,
                            uint8_t *out_buf, size_t out_cap,
                            size_t *out_len,
                            uint64_t *out_change_count,
                            uint16_t *out_flags,
                            uint16_t *out_status);

/*
 * SET_TEXT: pushes UTF-8 bytes (0..IWPB_MAX_TEXT_BYTES) to Android clipboard.
 * Empty payload (len == 0) clears the clipboard.
 * Returns IWPB_OK on valid reply (*out_change_count holds monotonic count;
 * *out_flags & IWPB_FLAG_UNCHANGED indicates idempotent repeat write).
 */
int    iwpb_client_set_text(iwpb_client_t *c,
                            const uint8_t *utf8, size_t len,
                            uint64_t *out_change_count,
                            uint16_t *out_flags,
                            uint16_t *out_status);

/* GET_META: fetches (change_count, flags, status) without text bytes. */
int    iwpb_client_get_meta(iwpb_client_t *c,
                            uint64_t *out_change_count,
                            uint16_t *out_flags,
                            uint16_t *out_status);

#ifdef __cplusplus
}
#endif
