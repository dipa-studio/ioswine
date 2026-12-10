/*
 * bridge_adapter.h - Opt-in Android clipboard bridge adapter for the guest
 * pasted service (general pasteboard only; named private boards never sync).
 *
 * Pure C11 with zero libc allocation so it compiles identically in:
 *   - arm64 Mach-O guest pasted (-DPASTEBOARD_BRIDGE_GUEST_DARWIN)
 *   - Linux host unit tests (plain + ASan/UBSan)
 *
 * Privacy invariant: clipboard text bytes are NEVER logged.
 */
#pragma once

#include "pasteboard_bridge.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PASTED_BRIDGE_UNAVAILABLE   = 0, /* Disabled, absent, unfocused-no-cache, oversize, or error */
    PASTED_BRIDGE_UNCHANGED     = 1, /* Host state matches last synced state */
    PASTED_BRIDGE_UPDATED_TEXT  = 2, /* Host has new UTF-8 text (out_buf[0..out_len)) */
    PASTED_BRIDGE_UPDATED_EMPTY = 3  /* Host clipboard became empty or non-text */
} pasted_bridge_action_t;

typedef struct {
    int           enabled;
    iwpb_client_t client;
    int           has_synced;
    int           last_empty;
    uint64_t      last_bridge_count;
    uint64_t      last_hash;
    size_t        last_len;
    int64_t       guest_change_count;
} pasted_bridge_t;

/*
 * Configures the adapter from opt-in environment values:
 *   enable_env: value of getenv(IWPB_ENV_ENABLE)  ("1" enables)
 *   socket_env: value of getenv(IWPB_ENV_SOCKET)  (non-empty enables & overrides "@ioswine-clipboard")
 * Returns 1 if bridge is enabled and initialized, 0 otherwise.
 */
int  pasted_bridge_init_from_env(pasted_bridge_t *b,
                                 const char *enable_env,
                                 const char *socket_env,
                                 int timeout_ms);

void pasted_bridge_close(pasted_bridge_t *b);
int  pasted_bridge_is_enabled(const pasted_bridge_t *b);

/*
 * Pulls latest Android clipboard state for PBGeneralPasteboardName.
 * On PASTED_BRIDGE_UPDATED_TEXT, out_buf[0..*out_len) receives valid UTF-8 bytes,
 * *out_is_url is 1 if the text is a clean http/https URL, and *out_guest_count
 * holds the strictly monotonic guest changeCount.
 */
pasted_bridge_action_t pasted_bridge_pull_general(pasted_bridge_t *b,
                                                  int64_t current_guest_count,
                                                  uint8_t *out_buf, size_t out_cap,
                                                  size_t *out_len,
                                                  int64_t *out_guest_count,
                                                  int *out_is_url,
                                                  uint16_t *out_flags,
                                                  uint16_t *out_status);

/*
 * Pushes guest PBGeneralPasteboardName text (len == 0 clears) to Android.
 * Tracks pushed (bridge_count, hash, len) so an immediate subsequent pull does
 * not falsely treat our own write as an external Android change.
 * Returns IWPB_OK on accepted sync, or negative iwpb_err_t on fallback.
 */
int pasted_bridge_push_general(pasted_bridge_t *b,
                               const uint8_t *utf8, size_t len,
                               int64_t current_guest_count,
                               int64_t *out_guest_count,
                               int *out_unchanged,
                               uint16_t *out_status);

#ifdef __cplusplus
}
#endif
