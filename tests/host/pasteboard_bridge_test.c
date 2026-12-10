/*
 * pasteboard_bridge_test.c - Comprehensive host unit & integration tests for
 * the IWPB v1 Android <-> iOS guest clipboard bridge, native server, and
 * guest pasted bridge_adapter.
 *
 * Runs plain and under -fsanitize=address,undefined -fno-sanitize-recover=all.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "pasteboard_bridge.h"
#include "clipboard_bridge_server.h"
#include "bridge_adapter.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Privacy log capture: verifies ZERO clipboard text in any log line  */
/* ------------------------------------------------------------------ */

typedef struct {
    pthread_mutex_t mu;
    char   buf[65536];
    size_t used;
    uint64_t events;
} log_capture_t;

static void capture_log_cb(void *ctx, const char *event,
                           uint16_t op, uint16_t status,
                           uint32_t payload_len, uint64_t change_count,
                           uint32_t peer_uid) {
    log_capture_t *lc = (log_capture_t *)ctx;
    char line[256];
    int n = snprintf(line, sizeof(line),
                     "%s op=0x%x status=%u len=%u count=%llu uid=%u\n",
                     event ? event : "?", (unsigned)op, (unsigned)status,
                     (unsigned)payload_len, (unsigned long long)change_count,
                     (unsigned)peer_uid);
    if (n <= 0) return;
    pthread_mutex_lock(&lc->mu);
    lc->events++;
    if (lc->used + (size_t)n < sizeof(lc->buf) - 1u) {
        memcpy(lc->buf + lc->used, line, (size_t)n);
        lc->used += (size_t)n;
        lc->buf[lc->used] = '\0';
    }
    pthread_mutex_unlock(&lc->mu);
}

static void assert_log_privacy(log_capture_t *lc, const char *needle) {
    pthread_mutex_lock(&lc->mu);
    CHECK(strstr(lc->buf, needle) == NULL);
    pthread_mutex_unlock(&lc->mu);
}

/* Raw Unix socket helper for malformed/truncated packet tests. */
static int raw_connect_unix(const char *path) {
    struct sockaddr_un sa;
    size_t len = strlen(path);
    socklen_t alen;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (path[0] == '@') {
        size_t nlen = len - 1u;
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path + 1, nlen);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + nlen);
    } else {
        memcpy(sa.sun_path, path, len + 1u);
        alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1u);
    }
    if (connect(fd, (const struct sockaddr *)&sa, alen) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static ssize_t raw_recv_some(int fd, uint8_t *buf, size_t cap) {
    size_t got = 0;
    while (got < cap) {
        ssize_t n = recv(fd, buf + got, cap - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

/* ------------------------------------------------------------------ */
/* 1. Pure codec, UTF-8, URL, and peer UID unit tests                 */
/* ------------------------------------------------------------------ */

static void test_codec_and_validators(void) {
    uint8_t buf[IWPB_HDR_SIZE];
    iwpb_hdr_t in, out;

    memset(&in, 0, sizeof(in));
    in.version = IWPB_VERSION;
    in.op = IWPB_OP_SET_TEXT;
    in.status = 0u;
    in.flags = 0u;
    in.change_count = 0x1122334455667788ULL;
    in.payload_len = 1234u;
    CHECK(iwpb_encode_hdr(buf, &in) == IWPB_HDR_SIZE);
    CHECK(buf[0] == 'I' && buf[1] == 'W' && buf[2] == 'P' && buf[3] == 'B');
    CHECK(iwpb_decode_hdr(buf, IWPB_HDR_SIZE, &out) == IWPB_OK);
    CHECK(out.version == IWPB_VERSION);
    CHECK(out.op == IWPB_OP_SET_TEXT);
    CHECK(out.change_count == 0x1122334455667788ULL);
    CHECK(out.payload_len == 1234u);
    CHECK(iwpb_validate_request_hdr(&out) == IWPB_OK);

    /* Truncated header decode */
    CHECK(iwpb_decode_hdr(buf, IWPB_HDR_SIZE - 1u, &out) == IWPB_ERR_PROTO);

    /* Bad magic */
    buf[0] = 'X';
    CHECK(iwpb_decode_hdr(buf, IWPB_HDR_SIZE, &out) == IWPB_ERR_PROTO);
    buf[0] = 'I';

    /* Bad version */
    buf[4] = 2u;
    CHECK(iwpb_decode_hdr(buf, IWPB_HDR_SIZE, &out) == IWPB_ERR_PROTO);
    buf[4] = 1u;

    /* Exact 256 KiB boundary vs +1 oversize */
    in.payload_len = IWPB_MAX_TEXT_BYTES;
    iwpb_encode_hdr(buf, &in);
    CHECK(iwpb_decode_hdr(buf, IWPB_HDR_SIZE, &out) == IWPB_OK);
    CHECK(iwpb_validate_request_hdr(&out) == IWPB_OK);

    in.payload_len = IWPB_MAX_TEXT_BYTES + 1u;
    iwpb_encode_hdr(buf, &in);
    CHECK(iwpb_decode_hdr(buf, IWPB_HDR_SIZE, &out) == IWPB_ERR_TOO_LARGE);

    /* Non-zero status/flags or GET_TEXT with payload rejected */
    memset(&in, 0, sizeof(in));
    in.version = IWPB_VERSION;
    in.op = IWPB_OP_GET_TEXT;
    in.payload_len = 1u;
    CHECK(iwpb_validate_request_hdr(&in) == IWPB_ERR_PROTO);
    in.payload_len = 0u;
    in.status = 1u;
    CHECK(iwpb_validate_request_hdr(&in) == IWPB_ERR_PROTO);
    in.status = 0u;
    in.flags = 1u;
    CHECK(iwpb_validate_request_hdr(&in) == IWPB_ERR_PROTO);

    /* Reply validation */
    memset(&in, 0, sizeof(in));
    in.version = IWPB_VERSION;
    in.op = IWPB_OP_GET_TEXT_REPLY;
    in.status = IWPB_STATUS_OK;
    in.payload_len = 0u; /* OK reply for GET_TEXT must have >0 bytes */
    CHECK(iwpb_validate_reply_hdr(&in, IWPB_OP_GET_TEXT_REPLY) == IWPB_ERR_PROTO);
    in.payload_len = 5u;
    CHECK(iwpb_validate_reply_hdr(&in, IWPB_OP_GET_TEXT_REPLY) == IWPB_OK);
    in.flags = 0x8000u; /* unknown flag bit */
    CHECK(iwpb_validate_reply_hdr(&in, IWPB_OP_GET_TEXT_REPLY) == IWPB_ERR_PROTO);

    /* Strict RFC 3629 UTF-8 tests */
    {
        const char *hu = "Árvíztűrő tükörfúrógép — éáőúűöüóí 🍐🧑‍🔬\nSor 2";
        CHECK(iwpb_utf8_valid(NULL, 0u) == 1);
        CHECK(iwpb_utf8_valid((const uint8_t *)hu, strlen(hu)) == 1);
        /* Boundary valid 2/3/4 byte sequences */
        const uint8_t valid_bounds[] = {
            0xC2, 0x80,                   /* U+0080 */
            0xE0, 0xA0, 0x80,             /* U+0800 */
            0xED, 0x9F, 0xBF,             /* U+D7FF */
            0xEE, 0x80, 0x80,             /* U+E000 */
            0xF0, 0x90, 0x80, 0x80,       /* U+10000 */
            0xF4, 0x8F, 0xBF, 0xBF        /* U+10FFFF */
        };
        CHECK(iwpb_utf8_valid(valid_bounds, sizeof(valid_bounds)) == 1);

        const uint8_t overlong_nul[] = { 0xC0, 0x80 };
        const uint8_t overlong_3[]   = { 0xE0, 0x80, 0x80 };
        const uint8_t surrogate[]    = { 0xED, 0xA0, 0x80 }; /* U+D800 */
        const uint8_t above_max[]    = { 0xF4, 0x90, 0x80, 0x80 }; /* U+110000 */
        const uint8_t trunc_3[]      = { 0xE2, 0x82 };
        const uint8_t stray_cont[]   = { 0x80 };
        CHECK(iwpb_utf8_valid(overlong_nul, sizeof(overlong_nul)) == 0);
        CHECK(iwpb_utf8_valid(overlong_3, sizeof(overlong_3)) == 0);
        CHECK(iwpb_utf8_valid(surrogate, sizeof(surrogate)) == 0);
        CHECK(iwpb_utf8_valid(above_max, sizeof(above_max)) == 0);
        CHECK(iwpb_utf8_valid(trunc_3, sizeof(trunc_3)) == 0);
        CHECK(iwpb_utf8_valid(stray_cont, sizeof(stray_cont)) == 0);
    }

    /* URL detection */
    {
        const char *u1 = "https://yattee.stream/watch?v=abc_123";
        const char *u2 = "http://localhost:8080/repo.json";
        const char *u3 = "HTTPS://hu.wikipedia.org/wiki/Árvíztűrő";
        const char *bad1 = "https://";
        const char *bad2 = "https://example.com/with space";
        const char *bad3 = "https://example.com\nline2";
        const char *bad4 = "javascript:alert(1)";
        const char *bad5 = "file:///etc/passwd";
        CHECK(iwpb_is_http_url((const uint8_t *)u1, strlen(u1)) == 1);
        CHECK(iwpb_is_http_url((const uint8_t *)u2, strlen(u2)) == 1);
        CHECK(iwpb_is_http_url((const uint8_t *)u3, strlen(u3)) == 1);
        CHECK(iwpb_is_http_url((const uint8_t *)bad1, strlen(bad1)) == 0);
        CHECK(iwpb_is_http_url((const uint8_t *)bad2, strlen(bad2)) == 0);
        CHECK(iwpb_is_http_url((const uint8_t *)bad3, strlen(bad3)) == 0);
        CHECK(iwpb_is_http_url((const uint8_t *)bad4, strlen(bad4)) == 0);
        CHECK(iwpb_is_http_url((const uint8_t *)bad5, strlen(bad5)) == 0);
    }

    /* Peer UID policy */
    CHECK(iwpb_uid_allowed(10234u, 10234u) == 1);
    CHECK(iwpb_uid_allowed(2000u, 10234u) == 1);
    CHECK(iwpb_uid_allowed(0u, 10234u) == 1);
    CHECK(iwpb_uid_allowed(2990u, 10234u) == 1);
    CHECK(iwpb_uid_allowed(10235u, 10234u) == 0);
    CHECK(iwpb_uid_allowed(60001u, 10234u) == 0);
}

/* ------------------------------------------------------------------ */
/* 2. Full client <-> server tests over abstract & filesystem sockets */
/* ------------------------------------------------------------------ */

static void test_clipboard_roundtrip_and_focus(const char *sock_path) {
    iwpb_focus_store_t store;
    iwpb_server_t srv;
    iwpb_server_cfg_t cfg;
    iwpb_client_t cli;
    log_capture_t logs;
    uint8_t *buf = (uint8_t *)malloc(IWPB_MAX_TEXT_BYTES + 16u);
    size_t len = 0;
    uint64_t count = 0, count2 = 0, reads = 0, writes = 0;
    uint16_t flags = 0, status = 0;

    CHECK(buf != NULL);
    memset(&logs, 0, sizeof(logs));
    pthread_mutex_init(&logs.mu, NULL);
    CHECK(iwpb_focus_store_init(&store) == 0);

    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_path = sock_path;
    cfg.io_timeout_ms = 1000;
    cfg.ops = iwpb_focus_store_ops();
    cfg.ops_ctx = &store;
    cfg.log_fn = capture_log_cb;
    cfg.log_ctx = &logs;

    CHECK(iwpb_server_start(&srv, &cfg) == 0);
    CHECK(iwpb_client_init(&cli, sock_path, 1000) == IWPB_OK);

    /* (a) Cold start unfocused: Android 10+ forbids reading ClipboardManager -> UNAVAILABLE, reads=0 */
    {
        const char *secret = "CANARY_SECRET_9f3c7e_unfocused_árvíz";
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)secret, strlen(secret), 0) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE);
        CHECK(len == 0u);
        iwpb_focus_store_snapshot_android(&store, NULL, 0u, NULL, &reads, &writes);
        CHECK(reads == 0u);
        assert_log_privacy(&logs, "CANARY_SECRET");
    }

    /* (b) Gain window focus with an Android 13+ sensitive clip -> denied, never copied; then
     *     the same text unmarked -> live read succeeds, advances changeCount, CACHED=0 */
    {
        const char *hu = "CANARY_HU_Árvíztűrő tükörfúrógép 🍐🧑‍🔬\nMásodik sor";
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)hu, strlen(hu), 1) == 0);
        iwpb_focus_store_set_focus(&store, 1);
        memset(buf, 0x5A, 64u);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAUTHORIZED);
        CHECK(len == 0u);
        CHECK(buf[0] == 0x5A); /* no payload bytes were delivered */
        CHECK((flags & IWPB_FLAG_SENSITIVE) != 0u);
        CHECK(count == 1u);
        CHECK(!iwpb_focus_store_holds_text(&store));
        CHECK(iwpb_client_get_meta(&cli, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAUTHORIZED && (flags & IWPB_FLAG_SENSITIVE) != 0u && count2 == count);

        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)hu, strlen(hu), 0) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(len == strlen(hu) && memcmp(buf, hu, len) == 0);
        CHECK(count == 2u);
        CHECK((flags & IWPB_FLAG_CACHED) == 0u);
        CHECK((flags & IWPB_FLAG_SENSITIVE) == 0u);
        CHECK((flags & IWPB_FLAG_IS_URL) == 0u);
        iwpb_focus_store_snapshot_android(&store, NULL, 0u, NULL, &reads, &writes);
        CHECK(reads == 2u);
        assert_log_privacy(&logs, "CANARY_HU");
        assert_log_privacy(&logs, "Árvíztűrő");
    }

    /* (c) Lose window focus while Android clipboard changes externally -> returns CACHED value, reads stays 2! */
    {
        const char *hu = "CANARY_HU_Árvíztűrő tükörfúrógép 🍐🧑‍🔬\nMásodik sor";
        const char *bg = "CANARY_BG_EXTERNAL_URL https://example.org/new";
        iwpb_focus_store_set_focus(&store, 0);
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)bg, strlen(bg), 0) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK((flags & IWPB_FLAG_CACHED) != 0u);
        CHECK(count2 == count);
        CHECK(len == strlen(hu) && memcmp(buf, hu, len) == 0);
        iwpb_focus_store_snapshot_android(&store, NULL, 0u, NULL, &reads, &writes);
        CHECK(reads == 2u); /* NEVER called Android getPrimaryClip() while unfocused! */
        assert_log_privacy(&logs, "CANARY_BG");
    }

    /* (d) Regain focus with clean URL -> live read fetches URL, advances changeCount, IS_URL=1 */
    {
        const char *url = "https://aidoku.app/sources/canary-url-42?lang=hu";
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)url, strlen(url), 0) == 0);
        iwpb_focus_store_set_focus(&store, 1);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(len == strlen(url) && memcmp(buf, url, len) == 0);
        CHECK(count2 == count + 1u);
        CHECK((flags & IWPB_FLAG_IS_URL) != 0u);
        CHECK((flags & IWPB_FLAG_CACHED) == 0u);
        count = count2;
        assert_log_privacy(&logs, "canary-url-42");

        /* GET_META reflects same count and IS_URL without payload */
        CHECK(iwpb_client_get_meta(&cli, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(count2 == count);
        CHECK((flags & IWPB_FLAG_IS_URL) != 0u);
    }

    /* (e) Empty and non-text Android clipboard */
    {
        iwpb_focus_store_set_android_empty(&store);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_EMPTY);
        CHECK(len == 0u);
        CHECK((flags & IWPB_FLAG_NON_TEXT) == 0u);
        CHECK(count2 == count + 1u);
        count = count2;

        iwpb_focus_store_set_android_non_text(&store);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_EMPTY);
        CHECK(len == 0u);
        CHECK((flags & IWPB_FLAG_NON_TEXT) != 0u);
        count = count2;
    }

    /* (f) Exact 256 KiB payload and oversize (> 256 KiB) rejection */
    {
        memset(buf, 'A', IWPB_MAX_TEXT_BYTES);
        CHECK(iwpb_focus_store_set_android_text(&store, buf, IWPB_MAX_TEXT_BYTES, 0) == 0);
        uint8_t *rx = (uint8_t *)calloc(1u, IWPB_MAX_TEXT_BYTES);
        CHECK(rx != NULL);
        CHECK(iwpb_client_get_text(&cli, rx, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(len == IWPB_MAX_TEXT_BYTES);
        CHECK(memcmp(rx, buf, IWPB_MAX_TEXT_BYTES) == 0);
        CHECK(count2 == count + 1u);
        count = count2;

        /* Caller buffer too small returns IWPB_ERR_TOO_LARGE cleanly */
        CHECK(iwpb_client_get_text(&cli, rx, 1024u, &len, &count2, &flags, &status) == IWPB_ERR_TOO_LARGE);
        CHECK(status == IWPB_STATUS_TOO_LARGE);
        CHECK(len == IWPB_MAX_TEXT_BYTES);
        free(rx);

        /* Android clipboard > 256 KiB returns IWPB_STATUS_TOO_LARGE */
        iwpb_focus_store_set_android_oversize(&store);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_TOO_LARGE);
        CHECK(len == 0u);
    }

    /* (g) Guest -> Android SET_TEXT: advance count, idempotent repeat write, empty clear, reject bad UTF-8 & oversize */
    {
        const char *g1 = "CANARY_GUEST_WRITE_https://feather.example/source.json";
        uint8_t android_snap[256];
        size_t snap_len = 0;

        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)g1, strlen(g1), &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(count2 == count + 1u);
        CHECK((flags & IWPB_FLAG_UNCHANGED) == 0u);
        count = count2;
        iwpb_focus_store_snapshot_android(&store, android_snap, sizeof(android_snap), &snap_len, &reads, &writes);
        CHECK(snap_len == strlen(g1) && memcmp(android_snap, g1, snap_len) == 0);
        uint64_t writes_after_first = writes;

        /* Idempotent repeat write: UNCHANGED=1, changeCount does NOT advance, no redundant write! */
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)g1, strlen(g1), &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(count2 == count);
        CHECK((flags & IWPB_FLAG_UNCHANGED) != 0u);
        iwpb_focus_store_snapshot_android(&store, NULL, 0u, NULL, &reads, &writes);
        CHECK(writes == writes_after_first);

        /* Distinct write with URL advances changeCount and sets IS_URL */
        const char *g2 = "https://yattee.stream/channel/CANARY_CH_77";
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)g2, strlen(g2), &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(count2 == count + 1u);
        CHECK((flags & IWPB_FLAG_UNCHANGED) == 0u);
        CHECK((flags & IWPB_FLAG_IS_URL) != 0u);
        count = count2;

        /* Empty write clears clipboard and advances count; repeat empty is idempotent */
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"", 0u, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(count2 == count + 1u);
        count = count2;
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"", 0u, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(count2 == count);
        CHECK((flags & IWPB_FLAG_UNCHANGED) != 0u);

        /* Oversize SET_TEXT rejected before I/O */
        CHECK(iwpb_client_set_text(&cli, buf, IWPB_MAX_TEXT_BYTES + 1u, &count2, &flags, &status) == IWPB_ERR_TOO_LARGE);
        CHECK(status == IWPB_STATUS_TOO_LARGE);

        /* Invalid UTF-8 rejected */
        const uint8_t bad_utf8[] = { 'o', 'k', 0xED, 0xA0, 0x80 };
        CHECK(iwpb_client_set_text(&cli, bad_utf8, sizeof(bad_utf8), &count2, &flags, &status) == IWPB_ERR_BAD_UTF8);
        CHECK(status == IWPB_STATUS_BAD_UTF8);

        /* Backend unavailable while focused degrades cleanly to IWPB_STATUS_UNAVAILABLE */
        iwpb_focus_store_set_unavailable(&store, 1);
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"fail-closed", 11u, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE);
        CHECK(count2 == count);
        iwpb_focus_store_set_android_text(&store, (const uint8_t *)"ignored", 7u, 0);
        CHECK(iwpb_client_get_text(&cli, buf, IWPB_MAX_TEXT_BYTES, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE && len == 0u);
        iwpb_focus_store_set_unavailable(&store, 0);

        assert_log_privacy(&logs, "CANARY_GUEST_WRITE");
        assert_log_privacy(&logs, "CANARY_CH_77");
        CHECK(logs.events > 0u);
    }

    iwpb_client_close(&cli);
    iwpb_server_stop(&srv);
    iwpb_focus_store_destroy(&store);
    pthread_mutex_destroy(&logs.mu);
    free(buf);
}

/* ------------------------------------------------------------------ */
/* 2b. Foreground-only access and the user-visible payload matrix     */
/* ------------------------------------------------------------------ */

static void test_foreground_and_payloads(const char *sock_path) {
    static const char *const samples[] = {
        "árvíztűrő tükörfúrógép ÁRVÍZTŰRŐ TÜKÖRFÚRÓGÉP",
        "😀",
        "első sor\nmásodik sor\r\nharmadik 😀\n",
        "http://example.com/a?b=c&d=%20#frag",
        "https://hu.wikipedia.org/wiki/Árvíztűrő_tükörfúrógép",
        "https://example.com\nhttps://example.org",
        "  https://example.com",
    };
    static const int is_url[] = { 0, 0, 0, 1, 1, 0, 0 };
    iwpb_focus_store_t store;
    iwpb_server_t srv;
    iwpb_server_cfg_t cfg;
    iwpb_client_t cli;
    log_capture_t logs;
    uint8_t buf[512];
    uint8_t snap[512];
    size_t len = 0, snap_len = 0;
    uint64_t count = 0, count2 = 0, reads = 0, writes = 0, writes2 = 0;
    uint16_t flags = 0, status = 0;

    memset(&logs, 0, sizeof(logs));
    pthread_mutex_init(&logs.mu, NULL);
    CHECK(iwpb_focus_store_init(&store) == 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_path = sock_path;
    cfg.io_timeout_ms = 1000;
    cfg.ops = iwpb_focus_store_ops();
    cfg.ops_ctx = &store;
    cfg.log_fn = capture_log_cb;
    cfg.log_ctx = &logs;
    CHECK(iwpb_server_start(&srv, &cfg) == 0);
    CHECK(iwpb_client_init(&cli, sock_path, 1000) == IWPB_OK);

    /* Never started: no read, no write. */
    CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)"FG_CANARY_before", 16u, 0) == 0);
    CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"guest", 5u, &count, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_UNAVAILABLE);
    iwpb_focus_store_snapshot_android(&store, snap, sizeof snap, &snap_len, &reads, &writes);
    CHECK(reads == 0u && writes == 0u && snap_len == 16u && memcmp(snap, "FG_CANARY_before", 16u) == 0);

    /* Every sample: Android -> guest exact bytes and URL classification, then guest -> Android. */
    iwpb_focus_store_set_foreground(&store, 1);
    iwpb_focus_store_set_focus(&store, 1);
    for (size_t i = 0; i < sizeof(samples) / sizeof(*samples); i++) {
        size_t n = strlen(samples[i]);
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)samples[i], n, 0) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && len == n && memcmp(buf, samples[i], n) == 0);
        CHECK(((flags & IWPB_FLAG_IS_URL) != 0u) == (is_url[i] != 0));
        CHECK(count2 > count);
        count = count2;
        CHECK(iwpb_client_get_meta(&cli, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && count2 == count && ((flags & IWPB_FLAG_IS_URL) != 0u) == (is_url[i] != 0));

        iwpb_focus_store_set_android_empty(&store);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_EMPTY && len == 0u);
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)samples[i], n, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && count2 == count + 1u && (flags & IWPB_FLAG_UNCHANGED) == 0u);
        CHECK(((flags & IWPB_FLAG_IS_URL) != 0u) == (is_url[i] != 0));
        count = count2;
        iwpb_focus_store_snapshot_android(&store, snap, sizeof snap, &snap_len, NULL, NULL);
        CHECK(snap_len == n && memcmp(snap, samples[i], n) == 0);
    }

    /* A sensitive clip stays denied while unfocused, too, and holds no bytes. */
    {
        const char *pin = "FG_CANARY_otp 482913";
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)pin, strlen(pin), 1) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAUTHORIZED && len == 0u && (flags & IWPB_FLAG_SENSITIVE) != 0u);
        CHECK(count2 == count + 1u);
        count = count2;
        iwpb_focus_store_set_focus(&store, 0);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAUTHORIZED && len == 0u && count2 == count);
        CHECK((flags & (IWPB_FLAG_SENSITIVE | IWPB_FLAG_CACHED)) == (IWPB_FLAG_SENSITIVE | IWPB_FLAG_CACHED));
        CHECK(!iwpb_focus_store_holds_text(&store));
        /* Replacing it by a guest write is allowed in the foreground and clears the mark. */
        iwpb_focus_store_set_focus(&store, 1);
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"replaced", 8u, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && count2 == count + 1u);
        count = count2;
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && len == 8u && (flags & IWPB_FLAG_SENSITIVE) == 0u);
    }

    /* Background (Activity stopped): cache wiped, reads and writes refused, Android untouched. */
    {
        const char *before = "FG_CANARY_foreground_text";
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)before, strlen(before), 0) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && iwpb_focus_store_holds_text(&store));
        iwpb_focus_store_set_foreground(&store, 0);
        CHECK(!iwpb_focus_store_holds_text(&store));
        iwpb_focus_store_snapshot_android(&store, NULL, 0u, NULL, &reads, &writes);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE && len == 0u && count2 == count);
        CHECK(iwpb_client_get_meta(&cli, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE);
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"FG_CANARY_hijack", 16u, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE && count2 == count);
        iwpb_focus_store_snapshot_android(&store, snap, sizeof snap, &snap_len, &reads, &writes2);
        CHECK(writes2 == writes && snap_len == strlen(before) && memcmp(snap, before, snap_len) == 0);

        /* Started again but not focused: nothing cached to serve. */
        iwpb_focus_store_set_foreground(&store, 1);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_UNAVAILABLE);
        /* Focus: one fresh read; the dropped cache counts as a change for the guest. */
        iwpb_focus_store_set_focus(&store, 1);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && len == strlen(before) && count2 == count + 1u);
    }

    /* Oversized Android clip replaces (not keeps serving) the cached text. */
    iwpb_focus_store_set_android_oversize(&store);
    CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_TOO_LARGE && len == 0u && !iwpb_focus_store_holds_text(&store));
    iwpb_focus_store_set_focus(&store, 0);
    CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, &len, &count2, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_UNAVAILABLE && len == 0u);

    assert_log_privacy(&logs, "FG_CANARY");
    assert_log_privacy(&logs, "árvíztűrő");
    assert_log_privacy(&logs, "482913");
    iwpb_client_close(&cli);
    iwpb_server_stop(&srv);
    iwpb_focus_store_destroy(&store);
    pthread_mutex_destroy(&logs.mu);
}

/* ------------------------------------------------------------------ */
/* 3. Peer UID rejection (real kernel SO_PEERCRED), truncated frames, */
/*    malformed headers, and clean reconnect                          */
/* ------------------------------------------------------------------ */

static int reject_server(int fd) { (void)fd; return 0; }

static void test_security_truncation_and_reconnect(const char *sock_path) {
    iwpb_focus_store_t store;
    iwpb_server_t srv;
    iwpb_server_cfg_t cfg;
    iwpb_server_stats_t st;
    iwpb_client_t cli;
    uint8_t buf[256];
    size_t len = 0;
    uint64_t count = 0;
    uint16_t flags = 0, status = 0;

    CHECK(iwpb_focus_store_init(&store) == 0);
    iwpb_focus_store_set_focus(&store, 1);
    CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)"TOP_SECRET_UID_CHECK", 20u, 0) == 0);

    /* (a) Real kernel SO_PEERCRED rejection: configure presenter_uid != geteuid() and disallow shell/root */
    {
        uint32_t my_uid = (uint32_t)geteuid();
        memset(&cfg, 0, sizeof(cfg));
        cfg.socket_path = sock_path;
        cfg.io_timeout_ms = 500;
        cfg.use_explicit_uid = 1;
        cfg.presenter_uid = (my_uid == 12345u) ? 12346u : 12345u;
        cfg.allow_shell = 0;
        cfg.allow_root = 0;
        cfg.ops = iwpb_focus_store_ops();
        cfg.ops_ctx = &store;

        CHECK(iwpb_server_start(&srv, &cfg) == 0);
        CHECK(iwpb_client_init(&cli, sock_path, 500) == IWPB_OK);
        int rc = iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &count, &flags, &status);
        CHECK(rc == IWPB_ERR_UNAUTHORIZED || rc == IWPB_ERR_DISCONN);
        CHECK(len == 0u);
        iwpb_client_close(&cli);
        iwpb_server_stop(&srv);
        iwpb_server_get_stats(&srv, &st);
        CHECK(st.rejected_peers == 1u);
        CHECK(st.accepted_peers == 0u);
        CHECK(st.get_requests == 0u);
    }

    /* (b) Truncated header, truncated payload, bad magic, oversize header -> server rejects & stays healthy */
    {
        memset(&cfg, 0, sizeof(cfg));
        cfg.socket_path = sock_path;
        cfg.io_timeout_ms = 500;
        cfg.ops = iwpb_focus_store_ops();
        cfg.ops_ctx = &store;
        CHECK(iwpb_server_start(&srv, &cfg) == 0);

        /* A listening process at the expected address is not proof of its
         * identity. Neither GET nor SET may send a frame before verification. */
        CHECK(iwpb_client_init(&cli, sock_path, 500) == IWPB_OK);
        cli.accept_peer = reject_server;
        CHECK(iwpb_client_set_text(&cli, (const uint8_t *)"test", 4, NULL, NULL, NULL) == IWPB_ERR_UNAUTHORIZED);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof buf, NULL, NULL, NULL, NULL) == IWPB_ERR_UNAUTHORIZED);
        CHECK(!iwpb_client_is_connected(&cli) && !cli.connection_generation);
        iwpb_server_get_stats(&srv, &st);
        CHECK(!st.get_requests && !st.set_requests);

        /* Truncated 10-byte header + EOF */
        int fd = raw_connect_unix(sock_path);
        CHECK(fd >= 0);
        uint8_t partial[10] = { 'I', 'W', 'P', 'B', 1, 0, 1, 0, 0, 0 };
        CHECK(send(fd, partial, sizeof(partial), MSG_NOSIGNAL) == (ssize_t)sizeof(partial));
        shutdown(fd, SHUT_WR);
        CHECK(raw_recv_some(fd, buf, sizeof(buf)) == 0);
        close(fd);

        /* Valid SET_TEXT header claiming 100 bytes, only 20 bytes sent + EOF */
        fd = raw_connect_unix(sock_path);
        CHECK(fd >= 0);
        iwpb_hdr_t h;
        uint8_t hbuf[IWPB_HDR_SIZE];
        memset(&h, 0, sizeof(h));
        h.version = IWPB_VERSION;
        h.op = IWPB_OP_SET_TEXT;
        h.payload_len = 100u;
        iwpb_encode_hdr(hbuf, &h);
        CHECK(send(fd, hbuf, sizeof(hbuf), MSG_NOSIGNAL) == (ssize_t)sizeof(hbuf));
        CHECK(send(fd, "01234567890123456789", 20u, MSG_NOSIGNAL) == 20);
        shutdown(fd, SHUT_WR);
        CHECK(raw_recv_some(fd, buf, sizeof(buf)) == 0);
        close(fd);

        /* Oversize SET_TEXT header (300000 > 262144) rejected immediately with TOO_LARGE */
        fd = raw_connect_unix(sock_path);
        CHECK(fd >= 0);
        h.payload_len = 300000u;
        iwpb_encode_hdr(hbuf, &h);
        CHECK(send(fd, hbuf, sizeof(hbuf), MSG_NOSIGNAL) == (ssize_t)sizeof(hbuf));
        ssize_t rn = raw_recv_some(fd, buf, sizeof(buf));
        CHECK(rn == (ssize_t)IWPB_HDR_SIZE);
        if (rn == (ssize_t)IWPB_HDR_SIZE) {
            iwpb_hdr_t rep;
            CHECK(iwpb_decode_hdr(buf, (size_t)rn, &rep) == IWPB_OK);
            CHECK(rep.op == IWPB_OP_ERROR && rep.status == IWPB_STATUS_TOO_LARGE);
        }
        close(fd);

        /* Bad magic rejected with BAD_REQUEST */
        fd = raw_connect_unix(sock_path);
        CHECK(fd >= 0);
        memset(hbuf, 0xAB, sizeof(hbuf));
        CHECK(send(fd, hbuf, sizeof(hbuf), MSG_NOSIGNAL) == (ssize_t)sizeof(hbuf));
        rn = raw_recv_some(fd, buf, sizeof(buf));
        CHECK(rn == (ssize_t)IWPB_HDR_SIZE);
        if (rn == (ssize_t)IWPB_HDR_SIZE) {
            iwpb_hdr_t rep;
            CHECK(iwpb_decode_hdr(buf, (size_t)rn, &rep) == IWPB_OK);
            CHECK(rep.op == IWPB_OP_ERROR && rep.status == IWPB_STATUS_BAD_REQUEST);
        }
        close(fd);

        /* Invalid raw UTF-8 on SET_TEXT returns BAD_UTF8 over the wire cleanly */
        fd = raw_connect_unix(sock_path);
        CHECK(fd >= 0);
        h.payload_len = 3u;
        iwpb_encode_hdr(hbuf, &h);
        CHECK(send(fd, hbuf, sizeof(hbuf), MSG_NOSIGNAL) == (ssize_t)sizeof(hbuf));
        uint8_t badu[3] = { 0xED, 0xA0, 0x80 };
        CHECK(send(fd, badu, 3u, MSG_NOSIGNAL) == 3);
        shutdown(fd, SHUT_WR);
        rn = raw_recv_some(fd, buf, sizeof(buf));
        CHECK(rn == (ssize_t)IWPB_HDR_SIZE);
        if (rn == (ssize_t)IWPB_HDR_SIZE) {
            iwpb_hdr_t rep;
            CHECK(iwpb_decode_hdr(buf, (size_t)rn, &rep) == IWPB_OK);
            CHECK(rep.op == IWPB_OP_SET_TEXT_REPLY && rep.status == IWPB_STATUS_BAD_UTF8);
        }
        close(fd);

        /* Legitimate client still works right after malformed peers */
        CHECK(iwpb_client_init(&cli, sock_path, 500) == IWPB_OK);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && len == 20u && memcmp(buf, "TOP_SECRET_UID_CHECK", 20u) == 0);

        /* (c) Clean reconnect: stop server -> client fails cleanly -> restart server -> auto reconnects */
        iwpb_server_stop(&srv);
        int rc_down = iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &count, &flags, &status);
        CHECK(rc_down == IWPB_ERR_NOHELPER || rc_down == IWPB_ERR_DISCONN);
        CHECK(!iwpb_client_is_connected(&cli));

        CHECK(iwpb_server_start(&srv, &cfg) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && len == 20u);
        CHECK(iwpb_client_is_connected(&cli));

        /* Restart server while client still holds old fd -> transparent single reconnect on next call */
        iwpb_server_stop(&srv);
        CHECK(iwpb_server_start(&srv, &cfg) == 0);
        CHECK(iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &count, &flags, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK && len == 20u);

        iwpb_client_close(&cli);
        iwpb_server_stop(&srv);
        iwpb_server_get_stats(&srv, &st);
        CHECK(st.accepted_peers >= 1u);
    }

    iwpb_focus_store_destroy(&store);
}

/* ------------------------------------------------------------------ */
/* 4. Guest pasted bridge_adapter end-to-end sync tests               */
/* ------------------------------------------------------------------ */

static void test_pasted_bridge_adapter(const char *sock_path) {
    iwpb_focus_store_t store;
    iwpb_server_t srv;
    iwpb_server_cfg_t cfg;
    pasted_bridge_t adapter;
    uint8_t buf[4096];
    size_t len = 0;
    int64_t guest_count = 0;
    int is_url = 0, unchanged = 0;
    uint16_t flags = 0, status = 0;

    /* Opt-in gating check */
    CHECK(pasted_bridge_init_from_env(&adapter, NULL, NULL, 500) == 0);
    CHECK(pasted_bridge_init_from_env(&adapter, "0", NULL, 500) == 0);
    CHECK(!pasted_bridge_is_enabled(&adapter));
    CHECK(pasted_bridge_pull_general(&adapter, 0, buf, sizeof(buf), &len,
                                     &guest_count, &is_url, &flags, &status) == PASTED_BRIDGE_UNAVAILABLE);

    CHECK(iwpb_focus_store_init(&store) == 0);
    iwpb_focus_store_set_focus(&store, 1);

    memset(&cfg, 0, sizeof(cfg));
    cfg.socket_path = sock_path;
    cfg.io_timeout_ms = 1000;
    cfg.ops = iwpb_focus_store_ops();
    cfg.ops_ctx = &store;
    CHECK(iwpb_server_start(&srv, &cfg) == 0);

    CHECK(pasted_bridge_init_from_env(&adapter, "1", sock_path, 1000) == 1);
    CHECK(pasted_bridge_is_enabled(&adapter));

    /* (a) Android URL -> guest pasted pull sees UPDATED_TEXT + is_url=1 */
    {
        const char *url = "https://invidious.example/watch?v=999";
        CHECK(iwpb_focus_store_set_android_text(&store, (const uint8_t *)url, strlen(url), 0) == 0);
        pasted_bridge_action_t act = pasted_bridge_pull_general(
            &adapter, guest_count, buf, sizeof(buf), &len, &guest_count, &is_url, &flags, &status);
        CHECK(act == PASTED_BRIDGE_UPDATED_TEXT);
        CHECK(len == strlen(url) && memcmp(buf, url, len) == 0);
        CHECK(is_url == 1);
        CHECK(guest_count == 1);

        /* Repeated pull with no Android change -> UNCHANGED, count stays 1 */
        act = pasted_bridge_pull_general(
            &adapter, guest_count, buf, sizeof(buf), &len, &guest_count, &is_url, &flags, &status);
        CHECK(act == PASTED_BRIDGE_UNCHANGED);
        CHECK(guest_count == 1);
    }

    /* (b) Guest pasted push -> Android updates, count advances to 2; immediate pull is UNCHANGED! */
    {
        const char *g = "Másolva iOS appból 🍐";
        CHECK(pasted_bridge_push_general(&adapter, (const uint8_t *)g, strlen(g),
                                         guest_count, &guest_count, &unchanged, &status) == IWPB_OK);
        CHECK(status == IWPB_STATUS_OK);
        CHECK(unchanged == 0);
        CHECK(guest_count == 2);

        /* Immediate pull sees our own pushed value -> UNCHANGED (no double bump!) */
        pasted_bridge_action_t act = pasted_bridge_pull_general(
            &adapter, guest_count, buf, sizeof(buf), &len, &guest_count, &is_url, &flags, &status);
        CHECK(act == PASTED_BRIDGE_UNCHANGED);
        CHECK(guest_count == 2);

        /* Idempotent repeat push -> unchanged=1, count stays 2 */
        CHECK(pasted_bridge_push_general(&adapter, (const uint8_t *)g, strlen(g),
                                         guest_count, &guest_count, &unchanged, &status) == IWPB_OK);
        CHECK(unchanged == 1);
        CHECK(guest_count == 2);
    }

    /* (c) External Android clear -> pull sees UPDATED_EMPTY, count advances to 3 */
    {
        iwpb_focus_store_set_android_empty(&store);
        pasted_bridge_action_t act = pasted_bridge_pull_general(
            &adapter, guest_count, buf, sizeof(buf), &len, &guest_count, &is_url, &flags, &status);
        CHECK(act == PASTED_BRIDGE_UPDATED_EMPTY);
        CHECK(guest_count == 3);
        act = pasted_bridge_pull_general(
            &adapter, guest_count, buf, sizeof(buf), &len, &guest_count, &is_url, &flags, &status);
        CHECK(act == PASTED_BRIDGE_UNCHANGED);
        CHECK(guest_count == 3);
    }

    /* (d) Server disappears -> adapter degrades gracefully to UNAVAILABLE without corrupting count */
    iwpb_server_stop(&srv);
    {
        int64_t saved = guest_count;
        pasted_bridge_action_t act = pasted_bridge_pull_general(
            &adapter, guest_count, buf, sizeof(buf), &len, &guest_count, &is_url, &flags, &status);
        CHECK(act == PASTED_BRIDGE_UNAVAILABLE);
        CHECK(guest_count == saved);
    }

    pasted_bridge_close(&adapter);
    iwpb_focus_store_destroy(&store);
}

/* ------------------------------------------------------------------ */
/* 5. Client resilience against truncated / bad-UTF8 server replies   */
/* ------------------------------------------------------------------ */

typedef struct {
    int  listen_fd;
    int  mode; /* 0 = truncated header, 1 = truncated payload, 2 = invalid UTF-8 payload,
                  3 = oversized SET_TEXT reply */
} bad_server_ctx_t;

static void *bad_server_thread(void *arg) {
    bad_server_ctx_t *ctx = (bad_server_ctx_t *)arg;
    int cfd = accept(ctx->listen_fd, NULL, NULL);
    if (cfd < 0) return NULL;
    uint8_t req[IWPB_HDR_SIZE];
    ssize_t rn = raw_recv_some(cfd, req, sizeof(req));
    (void)rn;
    if (ctx->mode == 0) {
        /* Send only 12 bytes of a 24-byte reply header, then EOF. */
        uint8_t part[12] = { 'I', 'W', 'P', 'B', 1, 0, 0x81, 0, 0, 0, 0, 0 };
        (void)send(cfd, part, sizeof(part), MSG_NOSIGNAL);
    } else if (ctx->mode == 1) {
        /* Claim 50 payload bytes, send only 10, then EOF. */
        iwpb_hdr_t rep;
        uint8_t hbuf[IWPB_HDR_SIZE];
        memset(&rep, 0, sizeof(rep));
        rep.version = IWPB_VERSION;
        rep.op = IWPB_OP_GET_TEXT_REPLY;
        rep.status = IWPB_STATUS_OK;
        rep.change_count = 1u;
        rep.payload_len = 50u;
        iwpb_encode_hdr(hbuf, &rep);
        (void)send(cfd, hbuf, sizeof(hbuf), MSG_NOSIGNAL);
        (void)send(cfd, "0123456789", 10u, MSG_NOSIGNAL);
    } else if (ctx->mode == 3) {
        /* SET_TEXT reply claiming an oversized payload. */
        iwpb_hdr_t rep;
        uint8_t hbuf[IWPB_HDR_SIZE];
        memset(&rep, 0, sizeof(rep));
        rep.version = IWPB_VERSION;
        rep.op = IWPB_OP_SET_TEXT_REPLY;
        rep.payload_len = IWPB_MAX_TEXT_BYTES + 1u;
        iwpb_encode_hdr(hbuf, &rep);
        (void)send(cfd, hbuf, sizeof(hbuf), MSG_NOSIGNAL);
    } else {
        /* Valid header + invalid UTF-8 surrogate bytes. */
        iwpb_hdr_t rep;
        uint8_t hbuf[IWPB_HDR_SIZE];
        const uint8_t bad[4] = { 'A', 0xED, 0xA0, 0x80 };
        memset(&rep, 0, sizeof(rep));
        rep.version = IWPB_VERSION;
        rep.op = IWPB_OP_GET_TEXT_REPLY;
        rep.status = IWPB_STATUS_OK;
        rep.change_count = 1u;
        rep.payload_len = sizeof(bad);
        iwpb_encode_hdr(hbuf, &rep);
        (void)send(cfd, hbuf, sizeof(hbuf), MSG_NOSIGNAL);
        (void)send(cfd, bad, sizeof(bad), MSG_NOSIGNAL);
    }
    close(cfd);
    return NULL;
}

static void test_client_against_malformed_server(void) {
    int mode;
    for (mode = 0; mode < 4; mode++) {
        char path[96];
        struct sockaddr_un sa;
        int lfd;
        pthread_t th;
        bad_server_ctx_t ctx;
        iwpb_client_t cli;
        uint8_t buf[64];
        size_t len = 99u;
        uint64_t count = 0;
        uint16_t flags = 0, status = 0;

        snprintf(path, sizeof(path), "@ioswine-clip-bad-%ld-%d", (long)getpid(), mode);
        lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(lfd >= 0);
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        sa.sun_path[0] = '\0';
        size_t nlen = strlen(path) - 1u;
        memcpy(sa.sun_path + 1, path + 1, nlen);
        socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + nlen);
        CHECK(bind(lfd, (const struct sockaddr *)&sa, alen) == 0);
        CHECK(listen(lfd, 2) == 0);

        ctx.listen_fd = lfd;
        ctx.mode = mode;
        CHECK(pthread_create(&th, NULL, bad_server_thread, &ctx) == 0);

        memset(buf, 0x55, sizeof(buf));
        CHECK(iwpb_client_init(&cli, path, 500) == IWPB_OK);
        int rc;
        if (mode == 3) {
            /* Hungarian + emoji copy must surface a real status, never INTERNAL. */
            static const char hu[] = "\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91 \xf0\x9f\x98\x80";
            rc = iwpb_client_set_text(&cli, (const uint8_t *)hu, sizeof(hu) - 1u, &count, &flags, &status);
            CHECK(rc == IWPB_ERR_TOO_LARGE);
            CHECK(status == IWPB_STATUS_TOO_LARGE);
            CHECK(count == 0u);
        } else {
            rc = iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &count, &flags, &status);
        }
        if (mode == 3) {
        } else if (mode == 2) {
            CHECK(rc == IWPB_ERR_BAD_UTF8);
            CHECK(status == IWPB_STATUS_BAD_UTF8);
            /* Invalid UTF-8 payload buffer must be wiped. */
            CHECK(buf[0] == 0u && buf[1] == 0u && buf[2] == 0u && buf[3] == 0u);
        } else {
            CHECK(rc == IWPB_ERR_PROTO);
            if (mode == 1) {
                /* Partial truncated payload bytes must be wiped on mid-frame EOF. */
                for (size_t k = 0; k < 10u; k++) CHECK(buf[k] == 0u);
            }
        }
        CHECK(!iwpb_client_is_connected(&cli));
        iwpb_client_close(&cli);
        pthread_join(th, NULL);
        close(lfd);
    }
}

/* ------------------------------------------------------------------ */
/* 6. Live cross-language interop mode (C client <-> Java server)     */
/* ------------------------------------------------------------------ */

static int run_java_interop_client(const char *sock_path) {
    iwpb_client_t cli;
    uint8_t buf[4096];
    size_t len = 0;
    uint64_t c1 = 0, c2 = 0, c3 = 0, cm = 0;
    uint16_t flags = 0, status = 0;
    const char *expected_hu = "Árvíz 🍐 https://yattee.stream/watch?v=1";
    const char *guest_url = "https://aidoku.app/interop/ok?x=1";

    CHECK(iwpb_client_init(&cli, sock_path, 2000) == IWPB_OK);

    /* 1. Read Hungarian + emoji seeded in Java ClipboardBridgeCore */
    CHECK(iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &c1, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_OK);
    CHECK(len == strlen(expected_hu) && memcmp(buf, expected_hu, len) == 0);
    CHECK(c1 >= 1u);

    /* 2. Push URL from C guest -> Java ClipboardBridgeCore */
    CHECK(iwpb_client_set_text(&cli, (const uint8_t *)guest_url, strlen(guest_url),
                               &c2, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_OK);
    CHECK(c2 == c1 + 1u);
    CHECK((flags & IWPB_FLAG_UNCHANGED) == 0u);
    CHECK((flags & IWPB_FLAG_IS_URL) != 0u);

    /* 3. Idempotent repeat write from C -> Java keeps changeCount unchanged */
    CHECK(iwpb_client_set_text(&cli, (const uint8_t *)guest_url, strlen(guest_url),
                               &c3, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_OK);
    CHECK(c3 == c2);
    CHECK((flags & IWPB_FLAG_UNCHANGED) != 0u);

    /* 4. GET_META from C -> Java */
    CHECK(iwpb_client_get_meta(&cli, &cm, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_OK);
    CHECK(cm == c2);
    CHECK((flags & IWPB_FLAG_IS_URL) != 0u);

    /* 5. Disconnect & reconnect cleanly to Java server and read back URL */
    iwpb_client_close(&cli);
    CHECK(iwpb_client_get_text(&cli, buf, sizeof(buf), &len, &c3, &flags, &status) == IWPB_OK);
    CHECK(status == IWPB_STATUS_OK);
    CHECK(c3 == c2);
    CHECK(len == strlen(guest_url) && memcmp(buf, guest_url, len) == 0);
    CHECK((flags & IWPB_FLAG_IS_URL) != 0u);

    iwpb_client_close(&cli);
    if (g_failures != 0) {
        fprintf(stderr, "pasteboard_bridge_interop: FAILED (%d failures / %d checks)\n",
                g_failures, g_checks);
        return 1;
    }
    printf("pasteboard_bridge_interop: PASS (%d checks)\n", g_checks);
    return 0;
}

int main(int argc, char **argv) {
    char abs_sock[96];
    char fs_sock[100];
    pid_t pid = getpid();
    const char *scratch_dir = (argc > 1 && argv[1] && argv[1][0] != '\0') ? argv[1] : ".";

    signal(SIGPIPE, SIG_IGN);

    if (argc == 3 && strcmp(argv[1], "--interop") == 0) {
        return run_java_interop_client(argv[2]);
    }

    snprintf(abs_sock, sizeof(abs_sock), "@ioswine-clipboard-test-%ld", (long)pid);
    snprintf(fs_sock, sizeof(fs_sock), "%s/clip-%ld.sock", scratch_dir, (long)pid);

    test_codec_and_validators();
    test_clipboard_roundtrip_and_focus(abs_sock);
    test_clipboard_roundtrip_and_focus(fs_sock);
    test_foreground_and_payloads(abs_sock);
    test_security_truncation_and_reconnect(abs_sock);
    test_pasted_bridge_adapter(abs_sock);
    test_client_against_malformed_server();

    unlink(fs_sock);
    if (g_failures != 0) {
        fprintf(stderr, "pasteboard_bridge_test: FAILED (%d failures / %d checks)\n",
                g_failures, g_checks);
        return 1;
    }
    printf("pasteboard_bridge_test: PASS (%d checks)\n", g_checks);
    return 0;
}
