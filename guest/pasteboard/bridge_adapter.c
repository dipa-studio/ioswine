/*
 * bridge_adapter.c - Guest pasted <-> IWPB v1 Android clipboard sync state machine.
 *
 * Privacy invariant: NEVER logs or prints clipboard text contents.
 */
#include "bridge_adapter.h"

static void pa_zero(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    size_t i;
    if (!v) return;
    for (i = 0; i < n; i++) v[i] = 0u;
}

static uint64_t pa_fnv1a_64(const uint8_t *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    size_t i;
    if (!data) return h;
    for (i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int64_t pa_max_i64(int64_t a, int64_t b) {
    return (a > b) ? a : b;
}

int pasted_bridge_init_from_env(pasted_bridge_t *b,
                                const char *enable_env,
                                const char *socket_env,
                                int timeout_ms) {
    int want_enable = 0;
    const char *sock = NULL;
    if (!b) return 0;
    pa_zero(b, sizeof(*b));
    b->client.fd = -1;

    if (enable_env && enable_env[0] == '1' && enable_env[1] == '\0') {
        want_enable = 1;
    }
    if (socket_env && socket_env[0] != '\0') {
        want_enable = 1;
        sock = socket_env;
    }
    if (!want_enable) {
        return 0;
    }
    if (iwpb_client_init(&b->client, sock, timeout_ms) != IWPB_OK) {
        return 0;
    }
    b->enabled = 1;
    return 1;
}

void pasted_bridge_close(pasted_bridge_t *b) {
    if (!b) return;
    iwpb_client_close(&b->client);
    b->enabled = 0;
    b->has_synced = 0;
    b->last_hash = 0u;
    b->last_len = 0u;
}

int pasted_bridge_is_enabled(const pasted_bridge_t *b) {
    return (b && b->enabled) ? 1 : 0;
}

pasted_bridge_action_t pasted_bridge_pull_general(pasted_bridge_t *b,
                                                  int64_t current_guest_count,
                                                  uint8_t *out_buf, size_t out_cap,
                                                  size_t *out_len,
                                                  int64_t *out_guest_count,
                                                  int *out_is_url,
                                                  uint16_t *out_flags,
                                                  uint16_t *out_status) {
    size_t len = 0u;
    uint64_t bcount = 0u;
    uint16_t flags = 0u;
    uint16_t status = IWPB_STATUS_UNAVAILABLE;
    int rc;

    if (out_len) *out_len = 0u;
    if (out_guest_count) *out_guest_count = current_guest_count;
    if (out_is_url) *out_is_url = 0;
    if (out_flags) *out_flags = 0u;
    if (out_status) *out_status = IWPB_STATUS_UNAVAILABLE;

    if (!b || !b->enabled) {
        return PASTED_BRIDGE_UNAVAILABLE;
    }

    rc = iwpb_client_get_text(&b->client, out_buf, out_cap,
                              &len, &bcount, &flags, &status);
    if (out_flags) *out_flags = flags;
    if (out_status) *out_status = status;
    if (rc != IWPB_OK) {
        return PASTED_BRIDGE_UNAVAILABLE;
    }

    if (status == IWPB_STATUS_EMPTY) {
        int64_t next_count;
        if (b->has_synced && b->last_empty && b->last_bridge_count == bcount) {
            return PASTED_BRIDGE_UNCHANGED;
        }
        next_count = pa_max_i64(current_guest_count, b->guest_change_count);
        if ((b->has_synced && !b->last_empty) || current_guest_count > 0) {
            next_count += 1;
        }
        b->has_synced = 1;
        b->last_empty = 1;
        b->last_bridge_count = bcount;
        b->last_len = 0u;
        b->last_hash = 0u;
        b->guest_change_count = next_count;
        if (out_guest_count) *out_guest_count = next_count;
        return PASTED_BRIDGE_UPDATED_EMPTY;
    }

    if (status == IWPB_STATUS_OK && len > 0u) {
        uint64_t h = pa_fnv1a_64(out_buf, len);
        int64_t next_count;
        if (b->has_synced && !b->last_empty &&
            b->last_bridge_count == bcount &&
            b->last_len == len &&
            b->last_hash == h) {
            if (out_len) *out_len = len;
            if (out_is_url) {
                *out_is_url = ((flags & IWPB_FLAG_IS_URL) != 0u ||
                               iwpb_is_http_url(out_buf, len)) ? 1 : 0;
            }
            return PASTED_BRIDGE_UNCHANGED;
        }
        next_count = pa_max_i64(current_guest_count, b->guest_change_count) + 1;
        b->has_synced = 1;
        b->last_empty = 0;
        b->last_bridge_count = bcount;
        b->last_len = len;
        b->last_hash = h;
        b->guest_change_count = next_count;
        if (out_len) *out_len = len;
        if (out_guest_count) *out_guest_count = next_count;
        if (out_is_url) {
            *out_is_url = ((flags & IWPB_FLAG_IS_URL) != 0u ||
                           iwpb_is_http_url(out_buf, len)) ? 1 : 0;
        }
        return PASTED_BRIDGE_UPDATED_TEXT;
    }

    /* UNAVAILABLE, TOO_LARGE, or error: preserve local guest general board cleanly. */
    return PASTED_BRIDGE_UNAVAILABLE;
}

int pasted_bridge_push_general(pasted_bridge_t *b,
                               const uint8_t *utf8, size_t len,
                               int64_t current_guest_count,
                               int64_t *out_guest_count,
                               int *out_unchanged,
                               uint16_t *out_status) {
    uint64_t bcount = 0u;
    uint16_t flags = 0u;
    uint16_t status = IWPB_STATUS_UNAVAILABLE;
    int unchanged;
    int64_t next_count;
    int rc;

    if (out_guest_count) *out_guest_count = current_guest_count;
    if (out_unchanged) *out_unchanged = 0;
    if (out_status) *out_status = IWPB_STATUS_UNAVAILABLE;

    if (!b || !b->enabled) return IWPB_ERR_NOHELPER;
    if (len > IWPB_MAX_TEXT_BYTES) {
        if (out_status) *out_status = IWPB_STATUS_TOO_LARGE;
        return IWPB_ERR_TOO_LARGE;
    }
    if (!iwpb_utf8_valid(utf8, len)) {
        if (out_status) *out_status = IWPB_STATUS_BAD_UTF8;
        return IWPB_ERR_BAD_UTF8;
    }

    rc = iwpb_client_set_text(&b->client, utf8, len, &bcount, &flags, &status);
    if (out_status) *out_status = status;
    if (rc != IWPB_OK) return rc;
    if (status != IWPB_STATUS_OK) return IWPB_ERR_IO;

    unchanged = ((flags & IWPB_FLAG_UNCHANGED) != 0u) ? 1 : 0;
    next_count = pa_max_i64(current_guest_count, b->guest_change_count);
    if (!unchanged || !b->has_synced) {
        next_count += 1;
    }

    b->has_synced = 1;
    b->last_empty = (len == 0u) ? 1 : 0;
    b->last_bridge_count = bcount;
    b->last_len = len;
    b->last_hash = (len == 0u) ? 0u : pa_fnv1a_64(utf8, len);
    b->guest_change_count = next_count;

    if (out_guest_count) *out_guest_count = next_count;
    if (out_unchanged) *out_unchanged = unchanged;
    return IWPB_OK;
}
