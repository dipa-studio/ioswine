/*
 * Host test for media_export_bridge.c: admission, single-shot tickets,
 * session (generation) guard, replay suppression and the exact result
 * bytes, all through the guest's own codecs.
 */
#include <stdio.h>
#include <string.h>

#include "media_export_bridge.h"

static int checks, failures;
#define CHECK(cond) do { \
    ++checks; \
    if (!(cond)) { ++failures; fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- server.c and JNI doubles ------------------------------------ */

static bool g_live = true;
static int g_live_fd = 7;
bool meb_client_live(int fd) { return g_live && fd == g_live_fd; }

typedef struct { int fd; uint16_t type; uint8_t body[2048]; uint32_t len; } sent_t;
static sent_t g_sent[32];
static int g_nsent;
int meb_send(int fd, uint16_t type, const uint8_t *payload, uint32_t len) {
    if (g_nsent < 32 && len <= sizeof(g_sent[0].body)) {
        g_sent[g_nsent].fd = fd;
        g_sent[g_nsent].type = type;
        memcpy(g_sent[g_nsent].body, payload, len);
        g_sent[g_nsent].len = len;
    }
    ++g_nsent;
    return 0;
}

static bool g_open_ok = true;
static int g_opens;
static int64_t g_ticket;
static isws_app_t g_app;
static esb_export_open_t g_export;
static esb_share_open_t g_share;
static unsigned g_filter, g_limit;
static uint64_t g_pick_id;
static photo_message g_save;
static uint8_t g_save_bytes[PHOTO_INLINE_MAX];

bool meb_open_export(ANativeActivity *a, int64_t t, isws_app_t app, const esb_export_open_t *req) {
    (void)a; ++g_opens; g_ticket = t; g_app = app; g_export = *req;
    return g_open_ok;
}
bool meb_open_share(ANativeActivity *a, int64_t t, isws_app_t app, const esb_share_open_t *req) {
    (void)a; ++g_opens; g_ticket = t; g_app = app; g_share = *req;
    return g_open_ok;
}
bool meb_open_photo_pick(ANativeActivity *a, int64_t t, isws_app_t app, uint64_t id, unsigned filter, unsigned limit) {
    (void)a; ++g_opens; g_ticket = t; g_app = app; g_pick_id = id; g_filter = filter; g_limit = limit;
    return g_open_ok;
}
bool meb_open_media_save(ANativeActivity *a, int64_t t, isws_app_t app, const photo_message *req) {
    (void)a; ++g_opens; g_ticket = t; g_app = app; g_save = *req;
    if (req->bytes) {
        memcpy(g_save_bytes, req->bytes, req->bytes_len); /* the payload is borrowed */
        g_save.bytes = g_save_bytes;
    }
    return g_open_ok;
}

static ANativeActivity g_activity;

static void reset_all(void) {
    meb_reset();
    g_live = true;
    g_live_fd = 7;
    g_nsent = 0;
    g_opens = 0;
    g_open_ok = true;
    g_ticket = 0;
}

/* ---- request builders -------------------------------------------- */

static size_t export_open(uint8_t *buf, size_t cap, uint64_t id, unsigned count) {
    static esb_export_open_t m;
    memset(&m, 0, sizeof(m));
    m.request_id = id;
    m.mode = ESB_EXPORT_MODE_COPY;
    m.item_count = (uint16_t)count;
    for (unsigned i = 0; i < count; ++i) {
        esb_export_item_t *it = &m.items[i];
        it->size = 100 + i;
        it->mime_len = (uint16_t)snprintf(it->mime, sizeof(it->mime), "application/json");
        it->leaf_len = (uint16_t)snprintf(it->leaf, sizeof(it->leaf), "backup-%u.aib", i);
    }
    return esb_encode_export_open(buf, cap, &m);
}

static size_t share_open(uint8_t *buf, size_t cap, uint64_t id) {
    static esb_share_open_t m;
    static const char *const data[] = {"Hello \xf0\x9f\x93\x9a", "https://example.org/a?b=c", "notes.txt"};
    memset(&m, 0, sizeof(m));
    m.request_id = id;
    m.item_count = 3;
    for (unsigned i = 0; i < 3; ++i) {
        esb_share_item_t *it = &m.items[i];
        it->kind = i == 0 ? ESB_SHARE_KIND_TEXT : i == 1 ? ESB_SHARE_KIND_URL : ESB_SHARE_KIND_FILE;
        it->data_off = m.data_used;
        it->data_len = (uint32_t)strlen(data[i]);
        memcpy(m.data + m.data_used, data[i], it->data_len);
        m.data_used += it->data_len;
        if (it->kind == ESB_SHARE_KIND_FILE) {
            it->mime_len = (uint16_t)snprintf(it->mime, sizeof(it->mime), "text/plain");
            it->size = 42;
        }
    }
    return esb_encode_share_open(buf, cap, &m);
}

static size_t pick_open(uint8_t *buf, size_t cap, uint64_t id, unsigned filter, unsigned limit) {
    photo_message m;
    memset(&m, 0, sizeof(m));
    m.type = ISWS_MSG_PHOTO_PICK_OPEN;
    m.id = id;
    m.filter = (uint8_t)filter;
    m.limit = (uint8_t)limit;
    return photos_encode(&m, buf, cap);
}

static const uint8_t k_jpeg[] = {0xff, 0xd8, 0xff, 0xe0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0, 0xff, 0xd9};

static size_t save_open(uint8_t *buf, size_t cap, uint64_t id, bool inline_bytes) {
    photo_message m;
    memset(&m, 0, sizeof(m));
    m.type = ISWS_MSG_MEDIA_SAVE;
    m.id = id;
    m.count = 1;
    m.items[0].format = PHOTO_JPEG;
    m.items[0].size = sizeof(k_jpeg);
    snprintf(m.items[0].leaf, sizeof(m.items[0].leaf), "Image.jpg");
    if (inline_bytes) {
        m.bytes = k_jpeg;
        m.bytes_len = sizeof(k_jpeg);
    } else {
        m.items[0].size = 5u * 1024u * 1024u;
    }
    return photos_encode(&m, buf, cap);
}

static photo_item item(unsigned format, const char *leaf, uint32_t size) {
    photo_item it;
    memset(&it, 0, sizeof(it));
    it.format = (uint8_t)format;
    it.size = size;
    snprintf(it.leaf, sizeof(it.leaf), "%s", leaf);
    return it;
}

/* ---- tests ------------------------------------------------------- */

static uint8_t g_buf[ESB_SHARE_OPEN_MAX_SIZE + PHOTO_MAX_WIRE];

static void test_ready_flags(void) {
    CHECK(MEB_READY_FLAGS == 0x001e0000u);
    CHECK(ISWS_MSG_FILE_EXPORT_OPEN == 9 && ISWS_MSG_SHARE_OPEN == 10);
    CHECK(ISWS_MSG_PHOTO_PICK_OPEN == 11 && ISWS_MSG_MEDIA_SAVE == 12);
    CHECK(ISWS_MSG_FILE_EXPORT_RESULT == 0x8c && ISWS_MSG_SHARE_RESULT == 0x8d);
    CHECK(ISWS_MSG_PHOTO_PICK_RESULT == 0x8e && ISWS_MSG_MEDIA_SAVE_RESULT == 0x8f);
}

static void test_export_success_and_single_shot(void) {
    reset_all();
    size_t n = export_open(g_buf, sizeof(g_buf), 0x11, 1);
    CHECK(n > 0);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == 1);
    CHECK(g_opens == 1 && g_ticket > 0 && g_app == ISWS_APP_YATTEE);
    CHECK(g_export.request_id == 0x11 && g_export.item_count == 1);
    CHECK(strcmp(g_export.items[0].leaf, "backup-0.aib") == 0 && g_export.items[0].size == 100);
    CHECK(meb_busy() && meb_current_kind() == MEB_KIND_EXPORT && meb_valid(g_ticket));
    CHECK(g_nsent == 0);
    int64_t t = g_ticket;
    CHECK(!meb_finish_share(t, ESB_STATUS_OK)); /* wrong kind */
    CHECK(meb_finish_export(t, ESB_STATUS_OK, 1));
    CHECK(g_nsent == 1 && g_sent[0].fd == 7 && g_sent[0].type == ISWS_MSG_FILE_EXPORT_RESULT);
    esb_export_result_t r;
    CHECK(esb_decode_export_result(g_sent[0].body, g_sent[0].len, &r) == 0);
    CHECK(r.request_id == 0x11 && r.status == ESB_STATUS_OK && r.exported == 1);
    CHECK(!meb_finish_export(t, ESB_STATUS_OK, 1)); /* duplicate completion */
    CHECK(!meb_finish_export(t, ESB_STATUS_CANCELLED, 0));
    CHECK(g_nsent == 1 && !meb_busy() && !meb_valid(t));
    /* A replay of the answered request is ignored, not re-opened. */
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == 1);
    CHECK(g_opens == 1 && g_nsent == 1 && !meb_busy());
}

static void test_export_cancel_and_partial(void) {
    reset_all();
    size_t n = export_open(g_buf, sizeof(g_buf), 0x12, 3);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_export.item_count == 3);
    CHECK(meb_finish_export(g_ticket, ESB_STATUS_CANCELLED, 3));
    esb_export_result_t r;
    CHECK(esb_decode_export_result(g_sent[0].body, g_sent[0].len, &r) == 0);
    CHECK(r.status == ESB_STATUS_CANCELLED && r.exported == 0);

    n = export_open(g_buf, sizeof(g_buf), 0x13, 2);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_export(g_ticket, ESB_STATUS_OK, 3)); /* claims more than requested */
    CHECK(esb_decode_export_result(g_sent[1].body, g_sent[1].len, &r) == 0);
    CHECK(r.request_id == 0x13 && r.status == ESB_STATUS_ERROR && r.exported == 0);

    n = export_open(g_buf, sizeof(g_buf), 0x14, 2);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_export(g_ticket, ESB_STATUS_OK, 0));
    CHECK(esb_decode_export_result(g_sent[2].body, g_sent[2].len, &r) == 0);
    CHECK(r.status == ESB_STATUS_ERROR);
}

static void test_admission(void) {
    reset_all();
    size_t n = export_open(g_buf, sizeof(g_buf), 0x21, 1);
    /* No Activity / unknown container / another Android flow open. */
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_COUNT, NULL) == 1);
    CHECK(g_opens == 0 && g_nsent == 1 && g_sent[0].type == ISWS_MSG_FILE_EXPORT_RESULT);
    esb_export_result_t r;
    CHECK(esb_decode_export_result(g_sent[0].body, g_sent[0].len, &r) == 0);
    CHECK(r.request_id == 0x21 && r.status == ESB_STATUS_UNAVAILABLE);
    CHECK(!meb_busy());

    /* Opener failure: one UNAVAILABLE, slot free again. */
    g_open_ok = false;
    n = export_open(g_buf, sizeof(g_buf), 0x22, 1);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_opens == 1 && g_nsent == 2 && !meb_busy());
    CHECK(esb_decode_export_result(g_sent[1].body, g_sent[1].len, &r) == 0);
    CHECK(r.request_id == 0x22 && r.status == ESB_STATUS_UNAVAILABLE);
    CHECK(!meb_finish_export(g_ticket, ESB_STATUS_OK, 1));
    g_open_ok = true;

    /* One request at a time; a retransmission of the pending one is silent. */
    n = export_open(g_buf, sizeof(g_buf), 0x23, 1);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    int64_t t = g_ticket;
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_opens == 2 && g_nsent == 2);
    n = share_open(g_buf, sizeof(g_buf), 0x24);
    CHECK(meb_handle(7, ISWS_MSG_SHARE_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_opens == 2 && g_nsent == 3 && g_sent[2].type == ISWS_MSG_SHARE_RESULT);
    esb_share_result_t sr;
    CHECK(esb_decode_share_result(g_sent[2].body, g_sent[2].len, &sr) == 0);
    CHECK(sr.request_id == 0x24 && sr.status == ESB_STATUS_UNAVAILABLE);
    CHECK(meb_busy() && meb_valid(t));
    CHECK(meb_finish_export(t, ESB_STATUS_OK, 1));
}

static void test_malformed(void) {
    reset_all();
    size_t n = export_open(g_buf, sizeof(g_buf), 0x31, 1);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 0, g_buf, (uint32_t)n - 1, ISWS_APP_AIDOKU, &g_activity) == -1);
    CHECK(meb_handle(7, ISWS_MSG_FILE_EXPORT_OPEN, 1, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == -1);
    CHECK(meb_handle(7, ISWS_MSG_SHARE_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == -1);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == -1);
    CHECK(meb_handle(7, ISWS_MSG_SAFARI_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 0);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_RESULT, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 0);
    n = pick_open(g_buf, sizeof(g_buf), 0x32, PHOTO_IMAGES, 2);
    g_buf[11] = PHOTO_MAX_ITEMS + 1; /* limit */
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == -1);
    CHECK(g_opens == 0 && g_nsent == 0 && !meb_busy());
}

static void test_share(void) {
    reset_all();
    size_t n = share_open(g_buf, sizeof(g_buf), 0x41);
    CHECK(n > 0);
    CHECK(meb_handle(7, ISWS_MSG_SHARE_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_FEATHER, &g_activity) == 1);
    CHECK(g_opens == 1 && g_share.item_count == 3 && meb_current_kind() == MEB_KIND_SHARE);
    CHECK(g_share.items[0].kind == ESB_SHARE_KIND_TEXT && g_share.items[1].kind == ESB_SHARE_KIND_URL);
    CHECK(g_share.items[2].kind == ESB_SHARE_KIND_FILE && g_share.items[2].size == 42);
    CHECK(memcmp(g_share.data + g_share.items[2].data_off, "notes.txt", 9) == 0);
    CHECK(meb_finish_share(g_ticket, ESB_STATUS_OK));
    esb_share_result_t r;
    CHECK(g_nsent == 1 && esb_decode_share_result(g_sent[0].body, g_sent[0].len, &r) == 0);
    CHECK(r.request_id == 0x41 && r.status == ESB_STATUS_OK);
    CHECK(!meb_finish_share(g_ticket, ESB_STATUS_CANCELLED));

    n = share_open(g_buf, sizeof(g_buf), 0x42);
    CHECK(meb_handle(7, ISWS_MSG_SHARE_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_FEATHER, &g_activity) == 1);
    CHECK(meb_finish_share(g_ticket, 99)); /* out of range -> ERROR on the wire */
    CHECK(esb_decode_share_result(g_sent[1].body, g_sent[1].len, &r) == 0 && r.status == ESB_STATUS_ERROR);
}

static photo_message decoded(int i, uint16_t type) {
    photo_message m;
    memset(&m, 0, sizeof(m));
    CHECK(g_sent[i].type == type);
    CHECK(photos_decode(type, g_sent[i].body, g_sent[i].len, &m) == 1);
    return m;
}

static void test_photo_pick(void) {
    reset_all();
    size_t n = pick_open(g_buf, sizeof(g_buf), 0x51, PHOTO_IMAGES, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_opens == 1 && g_pick_id == 0x51 && g_filter == PHOTO_IMAGES && g_limit == 2);
    photo_item items[3] = {item(PHOTO_JPEG, "Selection-1.jpg", 1000), item(PHOTO_PNG, "Selection-2.png", 2000),
                           item(PHOTO_JPEG, "Selection-3.jpg", 10)};
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_OK, 2, items));
    photo_message m = decoded(0, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.id == 0x51 && m.status == PHOTO_OK && m.count == 2);
    CHECK(strcmp(m.items[1].leaf, "Selection-2.png") == 0 && m.items[1].size == 2000 && m.items[1].format == PHOTO_PNG);
    CHECK(!meb_finish_photo_pick(g_ticket, PHOTO_OK, 2, items));

    /* Single selection is a 1-item OK. */
    n = pick_open(g_buf, sizeof(g_buf), 0x52, PHOTO_BOTH, 1);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    photo_item video = item(PHOTO_MP4, "Selection-1.mp4", 4096);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_OK, 1, &video));
    m = decoded(1, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_OK && m.count == 1 && m.items[0].format == PHOTO_MP4);

    /* More than the limit, outside the filter, or OK without items: INVALID, no items. */
    n = pick_open(g_buf, sizeof(g_buf), 0x53, PHOTO_IMAGES, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_OK, 3, items));
    m = decoded(2, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_INVALID && m.count == 0);
    n = pick_open(g_buf, sizeof(g_buf), 0x54, PHOTO_IMAGES, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_OK, 1, &video));
    m = decoded(3, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_INVALID && m.count == 0);
    n = pick_open(g_buf, sizeof(g_buf), 0x55, PHOTO_IMAGES, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_OK, 0, NULL));
    m = decoded(4, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_INVALID && m.count == 0);
    /* An invalid leaf (wrong extension) cannot be encoded: INVALID instead. */
    n = pick_open(g_buf, sizeof(g_buf), 0x56, PHOTO_IMAGES, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    photo_item bad = item(PHOTO_JPEG, "../x.png", 10);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_OK, 1, &bad));
    m = decoded(5, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_INVALID && m.count == 0);

    /* Cancel and IO carry no items even if some are passed. */
    n = pick_open(g_buf, sizeof(g_buf), 0x57, PHOTO_BOTH, 8);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_CANCEL, 2, items));
    m = decoded(6, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_CANCEL && m.count == 0);
    n = pick_open(g_buf, sizeof(g_buf), 0x58, PHOTO_BOTH, 8);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_photo_pick(g_ticket, 200, 0, NULL));
    m = decoded(7, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.status == PHOTO_IO);

    /* Busy: a second pick is UNAVAILABLE at once. */
    n = pick_open(g_buf, sizeof(g_buf), 0x59, PHOTO_BOTH, 8);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    int64_t t = g_ticket;
    n = pick_open(g_buf, sizeof(g_buf), 0x5a, PHOTO_BOTH, 8);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    m = decoded(8, ISWS_MSG_PHOTO_PICK_RESULT);
    CHECK(m.id == 0x5a && m.status == PHOTO_UNAVAILABLE);
    CHECK(meb_finish_photo_pick(t, PHOTO_CANCEL, 0, NULL));
}

static void test_media_save(void) {
    reset_all();
    size_t n = save_open(g_buf, sizeof(g_buf), 0x61, true);
    CHECK(n == 16 + 6 + 9 + sizeof(k_jpeg));
    CHECK(meb_handle(7, ISWS_MSG_MEDIA_SAVE, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == 1);
    CHECK(g_opens == 1 && g_save.id == 0x61 && g_save.count == 1 && g_save.items[0].format == PHOTO_JPEG);
    CHECK(g_save.bytes_len == sizeof(k_jpeg) && memcmp(g_save.bytes, k_jpeg, sizeof(k_jpeg)) == 0);
    CHECK(meb_current_kind() == MEB_KIND_MEDIA_SAVE);
    CHECK(meb_finish_media_save(g_ticket, PHOTO_OK));
    photo_message m = decoded(0, ISWS_MSG_MEDIA_SAVE_RESULT);
    CHECK(m.id == 0x61 && m.status == PHOTO_OK && m.count == 0 && g_sent[0].len == 16);
    /* (epoch, id) dedupe before any second insert. */
    CHECK(meb_handle(7, ISWS_MSG_MEDIA_SAVE, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == 1);
    CHECK(g_opens == 1 && g_nsent == 1);

    n = save_open(g_buf, sizeof(g_buf), 0x62, false);
    CHECK(meb_handle(7, ISWS_MSG_MEDIA_SAVE, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == 1);
    CHECK(g_opens == 2 && !g_save.bytes && g_save.items[0].size == 5u * 1024u * 1024u);
    CHECK(meb_finish_media_save(g_ticket, PHOTO_DENIED));
    m = decoded(1, ISWS_MSG_MEDIA_SAVE_RESULT);
    CHECK(m.status == PHOTO_DENIED);
    n = save_open(g_buf, sizeof(g_buf), 0x63, false);
    CHECK(meb_handle(7, ISWS_MSG_MEDIA_SAVE, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == 1);
    CHECK(meb_finish_media_save(g_ticket, PHOTO_IO));
    m = decoded(2, ISWS_MSG_MEDIA_SAVE_RESULT);
    CHECK(m.status == PHOTO_IO);
    /* Malformed: bytes that do not match the declared JPEG. */
    n = save_open(g_buf, sizeof(g_buf), 0x64, true);
    g_buf[n - sizeof(k_jpeg)] = 0;
    CHECK(meb_handle(7, ISWS_MSG_MEDIA_SAVE, 0, g_buf, (uint32_t)n, ISWS_APP_YATTEE, &g_activity) == -1);
}

static void test_generation_guard(void) {
    reset_all();
    size_t n = pick_open(g_buf, sizeof(g_buf), 0x71, PHOTO_BOTH, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    int64_t old = g_ticket;
    CHECK(meb_valid(old));
    g_live = false; /* the client left; the ticket is no longer usable */
    CHECK(!meb_valid(old));
    g_live = true;
    /* Session end (disconnect, Activity detach, presenter stop). */
    meb_reset();
    CHECK(!meb_valid(old) && !meb_busy());
    CHECK(!meb_finish_photo_pick(old, PHOTO_CANCEL, 0, NULL));
    CHECK(g_nsent == 0);
    /* A new guest on the same fd number restarts its ids: accepted again
     * with a fresh, larger ticket; the old ticket still cannot answer it. */
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    int64_t fresh = g_ticket;
    CHECK(fresh > old && g_opens == 2);
    CHECK(!meb_finish_photo_pick(old, PHOTO_CANCEL, 0, NULL));
    CHECK(!meb_valid(old) && meb_valid(fresh));
    g_live_fd = 9; /* a different live client */
    CHECK(!meb_valid(fresh));
    CHECK(meb_finish_photo_pick(fresh, PHOTO_CANCEL, 0, NULL));
    CHECK(g_nsent == 1 && g_sent[0].fd == 7);
    /* Answered ids are only remembered for their own session. */
    n = pick_open(g_buf, sizeof(g_buf), 0x72, PHOTO_BOTH, 2);
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(meb_finish_photo_pick(g_ticket, PHOTO_CANCEL, 0, NULL));
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_opens == 3 && !meb_busy());
    meb_reset();
    CHECK(meb_handle(7, ISWS_MSG_PHOTO_PICK_OPEN, 0, g_buf, (uint32_t)n, ISWS_APP_AIDOKU, &g_activity) == 1);
    CHECK(g_opens == 4 && meb_busy());
    meb_reset();
}

int main(void) {
    test_ready_flags();
    test_export_success_and_single_shot();
    test_export_cancel_and_partial();
    test_admission();
    test_malformed();
    test_share();
    test_photo_pick();
    test_media_save();
    test_generation_guard();
    if (failures) {
        fprintf(stderr, "media_export_bridge: %d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("media_export_bridge: %d checks passed\n", checks);
    return 0;
}
