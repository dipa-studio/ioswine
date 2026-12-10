/*
 * export_share_bridge_test.c - host tests for the 082 file export / share
 * bridge (libsystem_kernel/src/export_share_bridge.c built with
 * -DESB_HOST_TEST=1). Uses a real scratch container on disk.
 *
 *   make HOST_CLANG=/usr/bin/clang export-share-test
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "container.h"
#include "export_share_bridge.h"
#include "protocol.h"

/* container.c needs these on the host (no init.c / bsd.c). */
const char *lsk_getenv(const char *name) { return name ? getenv(name) : NULL; }
uint32_t _getuid(void) { return 501u; }

static int g_checks, g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Scratch container helpers                                           */
/* ------------------------------------------------------------------ */

static char g_root[PATH_MAX];  /* scratch root */
static char g_home[PATH_MAX];  /* app A container */
static char g_other[PATH_MAX]; /* app B container */

static void pathf(char *out, size_t cap, const char *fmt, const char *a, const char *b) {
    snprintf(out, cap, fmt, a, b);
}

static void mkdirs(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0700);
}

static void write_file(const char *path, const char *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        perror(path);
        exit(2);
    }
    if (len && write(fd, data, len) != (ssize_t)len) exit(2);
    close(fd);
}

static void sparse_file(const char *path, off_t size) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, size) != 0) exit(2);
    close(fd);
}

static int path_exists(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}

static int file_equals(const char *path, const char *data, size_t len) {
    char buf[4096];
    int fd = open(path, O_RDONLY);
    ssize_t n;
    if (fd < 0) return 0;
    n = read(fd, buf, sizeof(buf));
    close(fd);
    return n == (ssize_t)len && memcmp(buf, data, len) == 0;
}

static mode_t file_mode(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 ? (st.st_mode & 07777) : (mode_t)-1;
}

static void req_dir(uint64_t id, char *out, size_t cap) {
    char sub[ISWS_DOCPICKER_SUBDIR_LEN + 1];
    isws_docpicker_format_subdir(id, sub);
    snprintf(out, cap, "%s/tmp/Outbox/%s", g_home, sub);
}

static int outbox_empty(void) {
    char p[PATH_MAX];
    DIR *d;
    struct dirent *e;
    int n = 0;
    snprintf(p, sizeof(p), "%s/tmp/Outbox", g_home);
    d = opendir(p);
    if (!d) return 1;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    return n == 0;
}

static void rm_rf(const char *path) {
    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "chmod -R u+rwx '%s' 2>/dev/null; rm -rf '%s'", path, path);
    if (system(cmd) != 0) fprintf(stderr, "warning: cleanup of %s failed\n", path);
}

static void setup_container(void) {
    char p[PATH_MAX], base[PATH_MAX];
    mkdirs("build/tests/host");
    snprintf(base, sizeof(base), "build/tests/host/esb-XXXXXX");
    if (!mkdtemp(base) || !realpath(base, g_root)) {
        perror("mkdtemp");
        exit(2);
    }
    pathf(g_home, sizeof(g_home), "%s/%s", g_root, "home/appA");
    pathf(g_other, sizeof(g_other), "%s/%s", g_root, "home/appB");
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/sub");
    mkdirs(p);
    pathf(p, sizeof(p), "%s/%s", g_home, "tmp");
    mkdirs(p);
    pathf(p, sizeof(p), "%s/%s", g_other, "Documents");
    mkdirs(p);
    if (container_set_home(g_home) != XW_OK) exit(2);
}

/* ------------------------------------------------------------------ */
/* Codec tests                                                         */
/* ------------------------------------------------------------------ */

static void fill_export_item(esb_export_item_t *it, const char *leaf, const char *mime, uint64_t size) {
    memset(it, 0, sizeof(*it));
    it->leaf_len = (uint16_t)strlen(leaf);
    memcpy(it->leaf, leaf, it->leaf_len);
    it->mime_len = (uint16_t)strlen(mime);
    memcpy(it->mime, mime, it->mime_len);
    it->size = size;
}

static void test_export_codec(void) {
    static esb_export_open_t m, d;
    static uint8_t buf[ESB_EXPORT_OPEN_MAX_SIZE + 16];
    size_t n;
    memset(&m, 0, sizeof(m));
    m.request_id = 7;
    m.mode = ESB_EXPORT_MODE_COPY;
    m.item_count = 2;
    fill_export_item(&m.items[0], "Aidoku backup.aib", "application/json", 1234);
    fill_export_item(&m.items[1], "Feather_signed.ipa", "application/octet-stream", 99);
    n = esb_encode_export_open(buf, sizeof(buf), &m);
    CHECK(n == ESB_EXPORT_OPEN_HDR_SIZE + 2 * ESB_EXPORT_ITEM_HDR_SIZE + 17 + 16 + 18 + 24);
    CHECK(esb_decode_export_open(buf, n, &d) == 0);
    CHECK(d.request_id == 7 && d.mode == 0 && d.item_count == 2);
    CHECK(strcmp(d.items[0].leaf, "Aidoku backup.aib") == 0 && d.items[0].size == 1234);
    CHECK(strcmp(d.items[1].mime, "application/octet-stream") == 0);
    CHECK(esb_decode_export_open(buf, n - 1, &d) != 0);        /* truncated */
    buf[n] = 0;
    CHECK(esb_decode_export_open(buf, n + 1, &d) != 0);        /* trailing byte */
    buf[18] = 1;
    CHECK(esb_decode_export_open(buf, n, &d) != 0);            /* reserved */
    buf[18] = 0;
    buf[ESB_EXPORT_OPEN_HDR_SIZE + ESB_EXPORT_ITEM_HDR_SIZE + 16 + 3] = '\0'; /* NUL inside leaf */
    CHECK(esb_decode_export_open(buf, n, &d) != 0);
    CHECK(esb_encode_export_open(buf, n - 1, &m) == 0);        /* small cap */

    m.mode = ESB_EXPORT_MODE_MOVE;
    n = esb_encode_export_open(buf, sizeof(buf), &m);
    CHECK(n > 0 && esb_decode_export_open(buf, n, &d) == 0 && d.mode == ESB_EXPORT_MODE_MOVE);
    m.mode = 2;
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    m.mode = 0;
    m.flags = 1;
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    m.flags = 0;
    m.request_id = 0;
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    m.request_id = 7;
    m.item_count = 0;
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    m.item_count = ESB_MAX_ITEMS + 1;
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    m.item_count = 2;
    fill_export_item(&m.items[1], "../escape.ipa", "application/octet-stream", 1);
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[1], "a/b.ipa", "application/octet-stream", 1);
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[1], "..", "application/octet-stream", 1);
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[1], "Aidoku backup.aib", "application/json", 1); /* duplicate */
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[1], "x.ipa", "", 1);
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[1], "x.ipa", "bad mime", 1);
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[1], "x.ipa", "application/octet-stream", ESB_MAX_FILE_BYTES + 1ull);
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);
    fill_export_item(&m.items[0], "a.ipa", "application/octet-stream", ESB_MAX_FILE_BYTES);
    fill_export_item(&m.items[1], "b.ipa", "application/octet-stream", 1);   /* total > cap */
    CHECK(esb_encode_export_open(buf, sizeof(buf), &m) == 0);

    {
        esb_export_result_t r = {5, ESB_STATUS_OK, 2}, o;
        uint8_t rb[ESB_EXPORT_RESULT_SIZE];
        CHECK(esb_encode_export_result(rb, sizeof(rb), &r) == ESB_EXPORT_RESULT_SIZE);
        CHECK(esb_decode_export_result(rb, sizeof(rb), &o) == 0 && o.request_id == 5 && o.exported == 2);
        CHECK(esb_decode_export_result(rb, sizeof(rb) - 1, &o) != 0);
        rb[14] = 1;
        CHECK(esb_decode_export_result(rb, sizeof(rb), &o) != 0);
        r.exported = 0;
        CHECK(esb_encode_export_result(rb, sizeof(rb), &r) == 0);   /* OK with 0 files */
        r.status = ESB_STATUS_CANCELLED;
        CHECK(esb_encode_export_result(rb, sizeof(rb), &r) == ESB_EXPORT_RESULT_SIZE);
        r.exported = 1;
        CHECK(esb_encode_export_result(rb, sizeof(rb), &r) == 0);   /* cancel with files */
        r.exported = 0;
        r.status = 4;
        CHECK(esb_encode_export_result(rb, sizeof(rb), &r) == 0);
        r.status = ESB_STATUS_ERROR;
        r.request_id = 0;
        CHECK(esb_encode_export_result(rb, sizeof(rb), &r) == 0);
    }
}

static void share_add(esb_share_open_t *m, uint8_t kind, const char *data, const char *mime, uint64_t size) {
    esb_share_item_t *it = &m->items[m->item_count++];
    size_t len = strlen(data);
    memset(it, 0, sizeof(*it));
    it->kind = kind;
    it->data_off = m->data_used;
    it->data_len = (uint32_t)len;
    memcpy(m->data + m->data_used, data, len);
    m->data_used += (uint32_t)len;
    it->mime_len = (uint16_t)strlen(mime);
    memcpy(it->mime, mime, it->mime_len);
    it->size = size;
}

static int share_encodes(const char *kind_data, uint8_t kind) {
    static esb_share_open_t m;
    static uint8_t buf[ESB_SHARE_OPEN_MAX_SIZE];
    memset(&m, 0, sizeof(m));
    m.request_id = 3;
    share_add(&m, kind, kind_data, "", 0);
    return esb_encode_share_open(buf, sizeof(buf), &m) != 0;
}

static void test_share_codec(void) {
    static esb_share_open_t m, d;
    static uint8_t buf[ESB_SHARE_OPEN_MAX_SIZE + 8];
    size_t n;
    memset(&m, 0, sizeof(m));
    m.request_id = 42;
    share_add(&m, ESB_SHARE_KIND_TEXT, "Watch this \xc3\xa9pisode\n", "", 0);
    share_add(&m, ESB_SHARE_KIND_URL, "https://www.youtube.com/watch?v=dQw4w9WgXcQ", "", 0);
    share_add(&m, ESB_SHARE_KIND_FILE, "subscriptions.opml", "text/x-opml", 512);
    n = esb_encode_share_open(buf, sizeof(buf), &m);
    CHECK(n > 0);
    CHECK(esb_decode_share_open(buf, n, &d) == 0);
    CHECK(d.item_count == 3 && d.request_id == 42);
    CHECK(d.items[1].kind == ESB_SHARE_KIND_URL &&
          memcmp(d.data + d.items[1].data_off, "https://www.youtube.com/", 24) == 0);
    CHECK(d.items[2].size == 512 && strcmp(d.items[2].mime, "text/x-opml") == 0);
    CHECK(esb_decode_share_open(buf, n - 1, &d) != 0);
    buf[n] = 0;
    CHECK(esb_decode_share_open(buf, n + 1, &d) != 0);
    buf[ESB_SHARE_OPEN_HDR_SIZE + 1] = 1;                       /* item reserved */
    CHECK(esb_decode_share_open(buf, n, &d) != 0);
    buf[ESB_SHARE_OPEN_HDR_SIZE + 1] = 0;
    buf[ESB_SHARE_OPEN_HDR_SIZE] = 9;                           /* unknown kind */
    CHECK(esb_decode_share_open(buf, n, &d) != 0);

    /* URL scheme policy: http(s) only. */
    CHECK(share_encodes("http://example.com/a", ESB_SHARE_KIND_URL));
    CHECK(share_encodes("HTTPS://example.com/", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("file:///etc/passwd", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("javascript:alert(1)", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("content://com.android.providers/x", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("intent://scan/#Intent;scheme=zxing;end", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("data:text/html,<b>x</b>", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("http://", ESB_SHARE_KIND_URL));
    CHECK(!share_encodes("https://exa mple.com/", ESB_SHARE_KIND_URL));
    /* Text policy. */
    CHECK(share_encodes("tab\tline\r\n", ESB_SHARE_KIND_TEXT));
    CHECK(!share_encodes("bell\x07", ESB_SHARE_KIND_TEXT));
    CHECK(!share_encodes("bad \xff utf8", ESB_SHARE_KIND_TEXT));
    CHECK(!share_encodes("\xc2\x85 C1", ESB_SHARE_KIND_TEXT));
    CHECK(!share_encodes("", ESB_SHARE_KIND_TEXT));
    CHECK(!share_encodes("../x", ESB_SHARE_KIND_FILE));            /* no mime, bad leaf */
    {
        static esb_share_open_t t;
        static uint8_t tb[ESB_SHARE_OPEN_MAX_SIZE];
        memset(&t, 0, sizeof(t));
        t.request_id = 1;
        share_add(&t, ESB_SHARE_KIND_TEXT, "hi", "text/plain", 0); /* mime on text */
        CHECK(esb_encode_share_open(tb, sizeof(tb), &t) == 0);
        memset(&t, 0, sizeof(t));
        t.request_id = 1;
        share_add(&t, ESB_SHARE_KIND_FILE, "a.txt", "text/plain", 1);
        share_add(&t, ESB_SHARE_KIND_FILE, "a.txt", "text/plain", 1); /* duplicate leaf */
        CHECK(esb_encode_share_open(tb, sizeof(tb), &t) == 0);
        memset(&t, 0, sizeof(t));
        t.request_id = 1;
        share_add(&t, ESB_SHARE_KIND_FILE, "a/b.txt", "text/plain", 1);
        CHECK(esb_encode_share_open(tb, sizeof(tb), &t) == 0);
        /* Embedded NUL inside a decoded text item. */
        memset(&t, 0, sizeof(t));
        t.request_id = 1;
        share_add(&t, ESB_SHARE_KIND_TEXT, "abc", "", 0);
        n = esb_encode_share_open(tb, sizeof(tb), &t);
        CHECK(n > 0);
        tb[n - 2] = '\0';
        CHECK(esb_decode_share_open(tb, n, &d) != 0);
        /* Max data accepted exactly, one more refused. */
        memset(&t, 0, sizeof(t));
        t.request_id = 1;
        t.item_count = 1;
        t.items[0].kind = ESB_SHARE_KIND_TEXT;
        t.items[0].data_len = ESB_SHARE_MAX_DATA;
        memset(t.data, 'a', ESB_SHARE_MAX_DATA);
        t.data_used = ESB_SHARE_MAX_DATA;
        n = esb_encode_share_open(tb, sizeof(tb), &t);
        CHECK(n == ESB_SHARE_OPEN_HDR_SIZE + ESB_SHARE_ITEM_HDR_SIZE + ESB_SHARE_MAX_DATA);
        CHECK(n <= ISWS_MAX_PAYLOAD && ESB_SHARE_OPEN_MAX_SIZE <= ISWS_MAX_PAYLOAD);
        CHECK(esb_decode_share_open(tb, n, &d) == 0);
        t.items[0].data_len = ESB_SHARE_MAX_DATA + 1;
        t.data_used = ESB_SHARE_MAX_DATA + 1;
        CHECK(esb_encode_share_open(tb, sizeof(tb), &t) == 0);
    }
    {
        esb_share_result_t r = {9, ESB_STATUS_OK}, o;
        uint8_t rb[ESB_SHARE_RESULT_SIZE];
        CHECK(esb_encode_share_result(rb, sizeof(rb), &r) == ESB_SHARE_RESULT_SIZE);
        CHECK(esb_decode_share_result(rb, sizeof(rb), &o) == 0 && o.request_id == 9 && o.status == 0);
        rb[12] = 1;
        CHECK(esb_decode_share_result(rb, sizeof(rb), &o) != 0);
        r.status = 4;
        CHECK(esb_encode_share_result(rb, sizeof(rb), &r) == 0);
        r.status = 1;
        r.request_id = 0;
        CHECK(esb_encode_share_result(rb, sizeof(rb), &r) == 0);
    }
    CHECK(ESB_EXPORT_OPEN_MAX_SIZE <= ISWS_MAX_PAYLOAD);
}

/* ------------------------------------------------------------------ */
/* Names, MIME, URLs, classification                                    */
/* ------------------------------------------------------------------ */

static int sanitized_is(const char *in, const char *want) {
    char out[ESB_MAX_LEAF + 1];
    size_t n = esb_sanitize_leaf(in, strlen(in), out, sizeof(out));
    if (n == 0 || strcmp(out, want) != 0) {
        fprintf(stderr, "  sanitize(%s) -> %s (want %s)\n", in, n ? out : "<fail>", want);
        return 0;
    }
    return isws_docpicker_leaf_valid(out, n);
}

static void test_names(void) {
    char longname[600], out[ESB_MAX_LEAF + 1], url[64];
    size_t n;
    CHECK(sanitized_is("Aidoku_2026-12-07.aib", "Aidoku_2026-12-07.aib"));
    CHECK(sanitized_is(".hidden", "_hidden"));
    CHECK(sanitized_is("a:b?c*.json", "a_b_c_.json"));
    CHECK(sanitized_is("x\\y<z>|\".txt", "x_y_z___.txt"));
    CHECK(sanitized_is("tab\there", "tab_here"));
    CHECK(sanitized_is("bad\xff.bin", "bad_.bin"));
    CHECK(sanitized_is("\xc3\x9cnic\xc3\xb6" "de.opml", "\xc3\x9cnic\xc3\xb6" "de.opml"));
    CHECK(sanitized_is("trailing. . ", "trailing"));
    CHECK(sanitized_is("...", "file"));
    CHECK(sanitized_is("..", "file"));
    CHECK(sanitized_is("", "file"));
    memset(longname, 'a', 400);
    memcpy(longname + 400, ".aib", 5);
    n = esb_sanitize_leaf(longname, strlen(longname), out, sizeof(out));
    CHECK(n == ESB_MAX_LEAF && strcmp(out + n - 4, ".aib") == 0);
    /* Multi-byte truncation never splits a sequence. */
    for (int i = 0; i < 200; i++) memcpy(longname + 2 * i, "\xc3\xa9", 2);
    memcpy(longname + 400, ".json", 6);
    n = esb_sanitize_leaf(longname, strlen(longname), out, sizeof(out));
    CHECK(n > 0 && n <= ESB_MAX_LEAF && isws_docpicker_leaf_valid(out, n) &&
          strcmp(out + n - 5, ".json") == 0);
    n = esb_sanitize_leaf("abcdefgh.txt", 12, out, 8);
    CHECK(n == 7 && strcmp(out, "abc.txt") == 0);

    CHECK(strcmp(esb_mime_for_leaf("a.IPA", 5), "application/octet-stream") == 0);
    CHECK(strcmp(esb_mime_for_leaf("b.aib", 5), "application/json") == 0);
    CHECK(strcmp(esb_mime_for_leaf("s.opml", 6), "text/x-opml") == 0);
    CHECK(strcmp(esb_mime_for_leaf("v.JSON", 6), "application/json") == 0);
    CHECK(strcmp(esb_mime_for_leaf("c.cbz", 5), "application/vnd.comicbook+zip") == 0);
    CHECK(strcmp(esb_mime_for_leaf(".bashrc", 7), "application/octet-stream") == 0);
    CHECK(strcmp(esb_mime_for_leaf("noext", 5), "application/octet-stream") == 0);

    CHECK(esb_file_url_to_path("file:///a/b%20c.aib", 19, url, sizeof(url)) && strcmp(url, "/a/b c.aib") == 0);
    CHECK(esb_file_url_to_path("FILE://localhost/x/y", 20, url, sizeof(url)) && strcmp(url, "/x/y") == 0);
    CHECK(esb_file_url_to_path("file:///x/y?z#w", 15, url, sizeof(url)) && strcmp(url, "/x/y") == 0);
    CHECK(!esb_file_url_to_path("file://evil.host/x", 18, url, sizeof(url)));
    CHECK(!esb_file_url_to_path("file:///x%00y", 13, url, sizeof(url)));
    CHECK(!esb_file_url_to_path("file:///x%zz", 12, url, sizeof(url)));
    CHECK(!esb_file_url_to_path("file:///x%2", 11, url, sizeof(url)));
    CHECK(!esb_file_url_to_path("file:relative", 13, url, sizeof(url)));
    CHECK(!esb_file_url_to_path("https://a.b/", 12, url, sizeof(url)));
    CHECK(!esb_file_url_to_path("file:///a b", 11, url, sizeof(url)));

    CHECK(esb_classify_picker(0, 1, "public.zip-archive") == ESB_PICKER_IMPORT);
    CHECK(esb_classify_picker(1, 1, "public.folder") == ESB_PICKER_FOLDER);
    CHECK(esb_classify_picker(1, 2, "public.folder") == ESB_PICKER_OPEN_IN_PLACE);
    CHECK(esb_classify_picker(1, 1, "public.item") == ESB_PICKER_OPEN_IN_PLACE);
    CHECK(esb_classify_picker(1, 1, NULL) == ESB_PICKER_OPEN_IN_PLACE);
    CHECK(esb_classify_picker(2, 0, NULL) == ESB_PICKER_EXPORT);
    CHECK(esb_classify_picker(3, 0, NULL) == ESB_PICKER_MOVE);
    CHECK(esb_classify_picker(4, 0, NULL) == ESB_PICKER_UNKNOWN);
    CHECK(esb_reason_text(ESB_REASON_FOLDER)[0] != '\0');
}

/* ------------------------------------------------------------------ */
/* Export state machine                                                */
/* ------------------------------------------------------------------ */

#define FLAGS_ALL (ISWS_READY_FLAG_FILE_EXPORT | ISWS_READY_FLAG_SHARE)

static int g_picker_a, g_pres_a, g_pres_b, g_picker_b;
#define PICKER (&g_picker_a)
#define PRES   (&g_pres_a)

static esb_export_open_t g_ereq;
static esb_share_open_t g_sreq;

static void test_export_single(void) {
    char src[PATH_MAX], staged[PATH_MAX], dir[PATH_MAX];
    const char *paths[1];
    static uint8_t wire[ESB_EXPORT_OPEN_MAX_SIZE];
    esb_export_result_t r;
    esb_session_t s;
    const char body[] = "{\"backup\":true}";

    esb_reset();
    pathf(src, sizeof(src), "%s/%s", g_home, "Documents/Aidoku backup.aib");
    write_file(src, body, sizeof(body) - 1);
    paths[0] = src;
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 5, &g_ereq) == ESB_ACTION_SEND);
    CHECK(esb_export_tracked(PICKER, PRES));
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 5, &g_ereq) == ESB_ACTION_NONE);
    CHECK(g_ereq.request_id == 1 && g_ereq.item_count == 1 && g_ereq.mode == ESB_EXPORT_MODE_COPY);
    CHECK(strcmp(g_ereq.items[0].leaf, "Aidoku backup.aib") == 0);
    CHECK(strcmp(g_ereq.items[0].mime, "application/json") == 0);
    CHECK(g_ereq.items[0].size == sizeof(body) - 1);
    CHECK(esb_encode_export_open(wire, sizeof(wire), &g_ereq) > 0);
    req_dir(1, dir, sizeof(dir));
    pathf(staged, sizeof(staged), "%s/%s", dir, "Aidoku backup.aib");
    CHECK(file_equals(staged, body, sizeof(body) - 1));
    CHECK(file_mode(staged) == 0400);
    CHECK(file_mode(dir) == 0700);

    /* Stale / forged results never touch the live request. */
    r = (esb_export_result_t){99, ESB_STATUS_OK, 1};
    CHECK(esb_export_handle_result(&r, PICKER, PRES, 5) == ESB_ACTION_NONE);
    r = (esb_export_result_t){1, ESB_STATUS_OK, 1};
    CHECK(esb_export_handle_result(&r, &g_picker_b, PRES, 5) == ESB_ACTION_NONE);
    CHECK(path_exists(staged));
    CHECK(esb_export_sync(PICKER, PRES, 1, 5) == ESB_ACTION_NONE);

    CHECK(esb_export_handle_result(&r, PICKER, PRES, 5) == ESB_ACTION_DELIVER);
    CHECK(!path_exists(dir));            /* staging gone after Android finished */
    CHECK(path_exists(src));             /* source untouched */
    CHECK(esb_export_handle_result(&r, PICKER, PRES, 5) == ESB_ACTION_NONE); /* duplicate */
    CHECK(esb_export_mark_local_cancel(PICKER, PRES) == 0);                  /* double dismiss */
    esb_get_export_session(&s);
    CHECK(s.finished && s.reason == ESB_REASON_DONE);

    /* Dismiss watchdog: one FORCE_DISMISS after the UIKit path stalls. */
    for (unsigned i = 1; i < ESB_DISMISS_WATCHDOG_TICKS; i++)
        CHECK(esb_export_sync(PICKER, PRES, 1, 5) == ESB_ACTION_NONE);
    CHECK(esb_export_sync(PICKER, PRES, 1, 5) == ESB_ACTION_FORCE_DISMISS);
    CHECK(esb_export_sync(PICKER, PRES, 1, 5) == ESB_ACTION_NONE);
    /* Picker gone: session ends. */
    CHECK(esb_export_sync(NULL, NULL, 0, 5) == ESB_ACTION_NONE);
    CHECK(!esb_export_tracked(PICKER, PRES));
    /* Retained picker presented again = new presentation = new request. */
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 5, &g_ereq) == ESB_ACTION_SEND);
    CHECK(g_ereq.request_id == 2);
    CHECK(esb_export_mark_local_cancel(PICKER, &g_pres_b) == 1);
    CHECK(esb_export_mark_local_cancel(PICKER, &g_pres_b) == 0);
    r = (esb_export_result_t){2, ESB_STATUS_OK, 1};
    CHECK(esb_export_handle_result(&r, PICKER, &g_pres_b, 5) == ESB_ACTION_NONE); /* late after cancel */
    CHECK(outbox_empty());
    unlink(src);
}

static void test_export_multi_and_move(void) {
    char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX], dir[PATH_MAX], p[PATH_MAX];
    const char *paths[3];
    esb_export_result_t r;

    esb_reset();
    pathf(a, sizeof(a), "%s/%s", g_home, "Documents/subs.json");
    pathf(b, sizeof(b), "%s/%s", g_home, "Documents/sub/subs.json");
    pathf(c, sizeof(c), "%s/%s", g_home, "Documents/sub/..hidden:1.opml");
    write_file(a, "A", 1);
    write_file(b, "BB", 2);
    write_file(c, "CCC", 3);
    paths[0] = a;
    paths[1] = b;
    paths[2] = c;
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 3, FLAGS_ALL, 8, &g_ereq) == ESB_ACTION_SEND);
    CHECK(g_ereq.item_count == 3);
    CHECK(strcmp(g_ereq.items[0].leaf, "subs.json") == 0);
    CHECK(strcmp(g_ereq.items[1].leaf, "subs (2).json") == 0);
    CHECK(strcmp(g_ereq.items[2].leaf, "_.hidden_1.opml") == 0);
    CHECK(strcmp(g_ereq.items[2].mime, "text/x-opml") == 0);
    req_dir(g_ereq.request_id, dir, sizeof(dir));
    pathf(p, sizeof(p), "%s/%s", dir, "subs (2).json");
    CHECK(file_equals(p, "BB", 2));
    /* Partial export is not success. */
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_OK, 2};
    CHECK(esb_export_handle_result(&r, PICKER, PRES, 8) == ESB_ACTION_CANCEL);
    CHECK(!path_exists(dir));
    esb_session_t s;
    esb_get_export_session(&s);
    CHECK(s.reason == ESB_REASON_ANDROID_ERROR);

    /* Move: same staging, mode MOVE, source kept, all exported -> DELIVER. */
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_MOVE, paths, 2, FLAGS_ALL, 8, &g_ereq) == ESB_ACTION_SEND);
    CHECK(g_ereq.mode == ESB_EXPORT_MODE_MOVE);
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_OK, 2};
    CHECK(esb_export_handle_result(&r, PICKER, &g_pres_b, 8) == ESB_ACTION_DELIVER);
    CHECK(path_exists(a) && path_exists(b));

    /* Android cancel and Android error. */
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 8, &g_ereq) == ESB_ACTION_SEND);
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_CANCELLED, 0};
    CHECK(esb_export_handle_result(&r, PICKER, PRES, 8) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_CANCELLED);
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 8, &g_ereq) == ESB_ACTION_SEND);
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_UNAVAILABLE, 0};
    CHECK(esb_export_handle_result(&r, PICKER, &g_pres_b, 8) == ESB_ACTION_CANCEL);

    /* Too many URLs. */
    {
        const char *many[ESB_MAX_ITEMS + 1];
        for (unsigned i = 0; i <= ESB_MAX_ITEMS; i++) many[i] = a;
        CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, many, ESB_MAX_ITEMS + 1, FLAGS_ALL, 8,
                               &g_ereq) == ESB_ACTION_CANCEL);
        CHECK(esb_last_reason() == ESB_REASON_BAD_ITEM);
    }
    CHECK(outbox_empty());
    unlink(a);
    unlink(b);
    unlink(c);
}

static void test_export_folder_and_fallbacks(void) {
    char a[PATH_MAX];
    const char *paths[1];
    esb_export_result_t r;

    esb_reset();
    /* Folder pick: honest cancel, never on the wire. */
    memset(&g_ereq, 0x5a, sizeof(g_ereq));
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_FOLDER, NULL, 0, FLAGS_ALL, 3, &g_ereq) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_FOLDER);
    CHECK(((unsigned char *)&g_ereq)[0] == 0x5a); /* no request written */
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_FOLDER, NULL, 0, FLAGS_ALL, 3, &g_ereq) == ESB_ACTION_NONE);
    CHECK(esb_export_mark_local_cancel(PICKER, PRES) == 0);
    /* Import/open-in-place belong to document_picker_delivery. */
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_IMPORT, NULL, 0, FLAGS_ALL, 3, &g_ereq) == ESB_ACTION_NONE);
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_OPEN_IN_PLACE, NULL, 0, FLAGS_ALL, 3, &g_ereq) == ESB_ACTION_NONE);

    pathf(a, sizeof(a), "%s/%s", g_home, "Documents/Feather.ipa");
    write_file(a, "PK", 2);
    paths[0] = a;
    /* No presenter: disconnected (gen 0) or no READY flag. */
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 0, &g_ereq) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_NO_PRESENTER);
    CHECK(esb_export_begin(&g_picker_b, PRES, ESB_PICKER_EXPORT, paths, 1, ISWS_READY_FLAG_SHARE, 4, &g_ereq) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_NO_PRESENTER);
    CHECK(outbox_empty());
    CHECK(esb_export_mark_local_cancel(&g_picker_b, PRES) == 0);

    /* Send failure: one CANCEL, staging removed. */
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 4, &g_ereq) == ESB_ACTION_SEND);
    CHECK(!outbox_empty());
    CHECK(esb_export_send_failed(PICKER, PRES) == ESB_ACTION_CANCEL);
    CHECK(esb_export_send_failed(PICKER, PRES) == ESB_ACTION_NONE);
    CHECK(outbox_empty());

    /* Presenter restarted while Android showed its UI. */
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 4, &g_ereq) == ESB_ACTION_SEND);
    CHECK(esb_export_sync(PICKER, &g_pres_b, 1, 4) == ESB_ACTION_NONE);
    CHECK(esb_export_sync(PICKER, &g_pres_b, 1, 5) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_PRESENTER_LOST);
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_OK, 1};
    CHECK(esb_export_handle_result(&r, PICKER, &g_pres_b, 5) == ESB_ACTION_NONE);
    CHECK(outbox_empty());
    /* Result tagged to an old epoch arriving before any sync. */
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 6, &g_ereq) == ESB_ACTION_SEND);
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_OK, 1};
    CHECK(esb_export_handle_result(&r, PICKER, PRES, 7) == ESB_ACTION_CANCEL);
    /* Picker replaced mid-request: staging cleaned, late result ignored. */
    CHECK(esb_export_begin(PICKER, &g_pres_b, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 6, &g_ereq) == ESB_ACTION_SEND);
    CHECK(esb_export_sync(&g_picker_b, PRES, 1, 6) == ESB_ACTION_NONE);
    CHECK(outbox_empty());
    r = (esb_export_result_t){g_ereq.request_id, ESB_STATUS_OK, 1};
    CHECK(esb_export_handle_result(&r, PICKER, &g_pres_b, 6) == ESB_ACTION_NONE);
    /* Watchdog resets when the sheet is no longer presented. */
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_FOLDER, NULL, 0, FLAGS_ALL, 6, &g_ereq) == ESB_ACTION_CANCEL);
    for (unsigned i = 0; i < 3 * ESB_DISMISS_WATCHDOG_TICKS; i++)
        CHECK(esb_export_sync(PICKER, PRES, 0, 6) == ESB_ACTION_NONE);
    unlink(a);
}

static esb_action_t export_one(const char *path) {
    const char *paths[1] = { path };
    esb_action_t act;
    static int pres_seq[64];
    static unsigned pres_i;
    act = esb_export_begin(PICKER, &pres_seq[pres_i++ % 64], ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 9, &g_ereq);
    if (act == ESB_ACTION_SEND) (void)esb_export_send_failed(PICKER, &pres_seq[(pres_i - 1) % 64]);
    return act;
}

static void test_path_escape(void) {
    char p[PATH_MAX], q[PATH_MAX], secret[PATH_MAX];
    esb_reset();
    pathf(secret, sizeof(secret), "%s/%s", g_other, "Documents/secret.p12");
    write_file(secret, "SECRET", 6);

    CHECK(export_one("/etc/passwd") == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_BAD_SOURCE);
    CHECK(export_one(secret) == ESB_ACTION_CANCEL);
    pathf(p, sizeof(p), "%s/%s", g_home, "../appB/Documents/secret.p12");
    CHECK(export_one(p) == ESB_ACTION_CANCEL);
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/./../../appB/Documents/secret.p12");
    CHECK(export_one(p) == ESB_ACTION_CANCEL);
    CHECK(export_one("relative/path.txt") == ESB_ACTION_CANCEL);
    CHECK(export_one(g_home) == ESB_ACTION_CANCEL);
    pathf(p, sizeof(p), "%s%s", g_home, "evil/Documents/x"); /* prefix trick: /home/appAevil */
    CHECK(export_one(p) == ESB_ACTION_CANCEL);

    /* Symlink leaf and symlinked directory component. */
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/link.p12");
    CHECK(symlink(secret, p) == 0);
    CHECK(export_one(p) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_BAD_SOURCE);
    pathf(q, sizeof(q), "%s/%s", g_home, "Documents/linkdir");
    pathf(p, sizeof(p), "%s/%s", g_other, "Documents");
    CHECK(symlink(p, q) == 0);
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/linkdir/secret.p12");
    CHECK(export_one(p) == ESB_ACTION_CANCEL);

    /* Directory and FIFO are not regular files (FIFO must not block). */
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/sub");
    CHECK(export_one(p) == ESB_ACTION_CANCEL);
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/fifo");
    CHECK(mkfifo(p, 0600) == 0);
    CHECK(export_one(p) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_BAD_SOURCE);
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/missing.json");
    CHECK(export_one(p) == ESB_ACTION_CANCEL);

    /* Hard link inside the container is a regular file; it is copied, so the
     * Android side never sees the shared inode. */
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/hard.json");
    pathf(q, sizeof(q), "%s/%s", g_home, "Documents/orig.json");
    write_file(q, "{}", 2);
    CHECK(link(q, p) == 0);
    CHECK(export_one(p) == ESB_ACTION_SEND);

    /* Group/world-writable Outbox is refused. */
    pathf(p, sizeof(p), "%s/%s", g_home, "tmp/Outbox");
    mkdirs(p);
    CHECK(chmod(p, 0777) == 0);
    CHECK(export_one(q) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_STAGE_FAILED);
    CHECK(chmod(p, 0700) == 0);
    /* Symlinked Outbox is refused (never written through). */
    CHECK(rmdir(p) == 0);
    pathf(secret, sizeof(secret), "%s/%s", g_other, "Documents");
    CHECK(symlink(secret, p) == 0);
    CHECK(export_one(q) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_STAGE_FAILED);
    unlink(p);
    {
        DIR *d = opendir(secret);
        int n = 0;
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) n += e->d_name[0] != '.';
        if (d) closedir(d);
        CHECK(n == 1); /* only secret.p12; nothing staged into app B */
    }
    CHECK(path_exists(secret));
    CHECK(outbox_empty());
}

static void test_oversize(void) {
    char big[PATH_MAX], half1[PATH_MAX], half2[PATH_MAX], dir[PATH_MAX];
    const char *paths[2];
    esb_reset();
    pathf(big, sizeof(big), "%s/%s", g_home, "Documents/huge.ipa");
    sparse_file(big, (off_t)ESB_MAX_FILE_BYTES + 1);
    CHECK(export_one(big) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_OVERSIZE);
    sparse_file(big, (off_t)(65ull * 1024ull * 1024ull));
    CHECK(export_one(big) == ESB_ACTION_SEND);   /* >64 MiB accepted up to 1 GiB */
    CHECK(outbox_empty());
    unlink(big);

    pathf(half1, sizeof(half1), "%s/%s", g_home, "Documents/h1.bin");
    pathf(half2, sizeof(half2), "%s/%s", g_home, "Documents/h2.bin");
    sparse_file(half1, 4 * 1024 * 1024);
    sparse_file(half2, (off_t)ESB_MAX_FILE_BYTES);
    paths[0] = half1;
    paths[1] = half2;
    CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 2, FLAGS_ALL, 2, &g_ereq) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_OVERSIZE);
    {
        esb_session_t s;
        esb_get_export_session(&s);
        req_dir(s.request_id, dir, sizeof(dir));
        CHECK(s.request_id != 0 && !path_exists(dir)); /* first staged copy removed */
    }
    CHECK(outbox_empty());
    unlink(half1);
    unlink(half2);
}

/* ------------------------------------------------------------------ */
/* Share state machine                                                 */
/* ------------------------------------------------------------------ */

static esb_share_input_t in_(uint32_t type, const char *s) {
    esb_share_input_t i = { type, s, s ? strlen(s) : 0 };
    return i;
}

#define AVC (&g_picker_b)

static void test_share(void) {
    char file[PATH_MAX], url[PATH_MAX + 16], dir[PATH_MAX], p[PATH_MAX];
    static uint8_t wire[ESB_SHARE_OPEN_MAX_SIZE];
    static esb_share_open_t dec;
    esb_share_input_t in[ESB_MAX_ITEMS + 2];
    esb_share_result_t r;
    size_t n;

    esb_reset();
    /* Text + URL (Yattee "Share" of a video link). */
    in[0] = in_(ESB_IN_TEXT, "Never Gonna Give You Up");
    in[1] = in_(ESB_IN_URL, "https://www.youtube.com/watch?v=dQw4w9WgXcQ");
    in[2] = in_(ESB_IN_OTHER, NULL); /* e.g. UIImage thumbnail: skipped */
    CHECK(esb_share_begin(AVC, PRES, in, 3, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(g_sreq.item_count == 2 && g_sreq.items[0].kind == ESB_SHARE_KIND_TEXT &&
          g_sreq.items[1].kind == ESB_SHARE_KIND_URL);
    n = esb_encode_share_open(wire, sizeof(wire), &g_sreq);
    CHECK(n > 0 && esb_decode_share_open(wire, n, &dec) == 0 && dec.request_id == g_sreq.request_id);
    CHECK(esb_share_tracked(AVC, PRES));
    CHECK(esb_share_begin(AVC, PRES, in, 3, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_NONE);
    r = (esb_share_result_t){g_sreq.request_id, ESB_STATUS_OK};
    CHECK(esb_share_handle_result(&r, AVC, PRES, 11) == ESB_ACTION_COMPLETE);
    CHECK(esb_share_handle_result(&r, AVC, PRES, 11) == ESB_ACTION_NONE);
    CHECK(esb_share_mark_local_cancel(AVC, PRES) == 0);
    for (unsigned i = 1; i < ESB_DISMISS_WATCHDOG_TICKS; i++)
        CHECK(esb_share_sync(AVC, PRES, 1, 11) == ESB_ACTION_NONE);
    CHECK(esb_share_sync(AVC, PRES, 1, 11) == ESB_ACTION_FORCE_DISMISS);
    CHECK(esb_share_sync(AVC, PRES, 1, 11) == ESB_ACTION_NONE);

    /* File by file URL (percent-encoded) and by path; request ids are shared
     * with export so Outbox dirs never collide. */
    pathf(file, sizeof(file), "%s/%s", g_home, "Documents/My Export.opml");
    write_file(file, "<opml/>", 7);
    snprintf(url, sizeof(url), "file://%s", g_home);
    strncat(url, "/Documents/My%20Export.opml", sizeof(url) - strlen(url) - 1);
    in[0] = in_(ESB_IN_URL, url);
    pathf(p, sizeof(p), "%s/%s", g_home, "Documents/sub/x.ipa");
    write_file(p, "PK\003\004", 4);
    in[1] = in_(ESB_IN_FILE_PATH, p);
    {
        const char *paths[1] = { file };
        CHECK(esb_export_begin(PICKER, PRES, ESB_PICKER_EXPORT, paths, 1, FLAGS_ALL, 11, &g_ereq) == ESB_ACTION_SEND);
    }
    CHECK(esb_share_begin(AVC, &g_pres_b, in, 2, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(g_sreq.request_id != g_ereq.request_id);
    CHECK(g_sreq.item_count == 2 && g_sreq.items[0].kind == ESB_SHARE_KIND_FILE);
    CHECK(memcmp(g_sreq.data + g_sreq.items[0].data_off, "My Export.opml", 14) == 0);
    CHECK(strcmp(g_sreq.items[0].mime, "text/x-opml") == 0 && g_sreq.items[0].size == 7);
    CHECK(strcmp(g_sreq.items[1].mime, "application/octet-stream") == 0);
    n = esb_encode_share_open(wire, sizeof(wire), &g_sreq);
    CHECK(n > 0);
    req_dir(g_sreq.request_id, dir, sizeof(dir));
    pathf(p, sizeof(p), "%s/%s", dir, "My Export.opml");
    CHECK(file_equals(p, "<opml/>", 7) && file_mode(p) == 0400);
    r = (esb_share_result_t){g_sreq.request_id, ESB_STATUS_CANCELLED};
    CHECK(esb_share_handle_result(&r, AVC, &g_pres_b, 11) == ESB_ACTION_CANCEL);
    CHECK(!path_exists(dir));
    CHECK(esb_export_send_failed(PICKER, PRES) == ESB_ACTION_CANCEL); /* export staging unaffected until now */
    CHECK(outbox_empty());

    /* Refused items cancel the whole share; nothing is staged or sent. */
    {
        const char *bad[] = {
            "javascript:alert(document.cookie)", "content://media/external/images/1",
            "intent://x#Intent;end", "data:text/plain,hi", "file:///etc/passwd",
            "ftp://example.com/x", "mailto:a@b.c", "http://"
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            static int pres[16];
            in[0] = in_(ESB_IN_TEXT, "hello");
            in[1] = in_(ESB_IN_URL, bad[i]);
            memset(&g_sreq, 0x5a, sizeof(g_sreq));
            CHECK(esb_share_begin(AVC, &pres[i], in, 2, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
            CHECK(g_sreq.item_count == 0 && g_sreq.request_id == 0);
        }
        CHECK(esb_last_reason() == ESB_REASON_BAD_ITEM);
    }
    {
        static int pres[8];
        char esc[PATH_MAX];
        snprintf(esc, sizeof(esc), "file://%s/Documents/secret.p12", g_other);
        in[0] = in_(ESB_IN_URL, esc);
        CHECK(esb_share_begin(AVC, &pres[0], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
        CHECK(esb_last_reason() == ESB_REASON_BAD_SOURCE);
        snprintf(esc, sizeof(esc), "file://%s/Documents/..%%2F..%%2FappB/Documents/secret.p12", g_home);
        in[0] = in_(ESB_IN_URL, esc);
        CHECK(esb_share_begin(AVC, &pres[1], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
        CHECK(esb_last_reason() == ESB_REASON_BAD_SOURCE);
        in[0] = in_(ESB_IN_TEXT, "nul\x01");
        CHECK(esb_share_begin(AVC, &pres[2], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
        CHECK(g_sreq.items[0].data_len == 4 && memcmp(g_sreq.data, "nul ", 4) == 0);
        CHECK(esb_share_send_failed(AVC, &pres[2]) == ESB_ACTION_CANCEL);
        in[0] = in_(ESB_IN_TEXT, "bad\xc3");
        CHECK(esb_share_begin(AVC, &pres[7], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
        in[0] = in_(ESB_IN_OTHER, NULL);
        CHECK(esb_share_begin(AVC, &pres[3], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
        CHECK(esb_last_reason() == ESB_REASON_BAD_ITEM);
        for (unsigned i = 0; i < ESB_MAX_ITEMS + 1; i++) in[i] = in_(ESB_IN_TEXT, "t");
        CHECK(esb_share_begin(AVC, &pres[4], in, ESB_MAX_ITEMS + 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
        for (unsigned i = 0; i < ESB_MAX_ITEMS; i++) in[i] = in_(ESB_IN_TEXT, "t");
        CHECK(esb_share_begin(AVC, &pres[5], in, ESB_MAX_ITEMS, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
        CHECK(esb_share_send_failed(AVC, &pres[5]) == ESB_ACTION_CANCEL);
        CHECK(esb_share_send_failed(AVC, &pres[5]) == ESB_ACTION_NONE);
        in[0] = in_(ESB_IN_FILE_PATH, file);
        in[1] = in_(ESB_IN_TEXT, NULL);
        CHECK(esb_share_begin(AVC, &pres[6], in, 2, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
    }
    CHECK(outbox_empty());

    /* No presenter / presenter lost / local cancel. */
    in[0] = in_(ESB_IN_TEXT, "hi");
    CHECK(esb_share_begin(AVC, PRES, in, 1, 0, 11, &g_sreq) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_NO_PRESENTER);
    CHECK(esb_share_begin(AVC, &g_pres_b, in, 1, ISWS_READY_FLAG_FILE_EXPORT, 11, &g_sreq) == ESB_ACTION_CANCEL);
    CHECK(esb_share_begin(AVC, PRES, in, 1, FLAGS_ALL, 12, &g_sreq) == ESB_ACTION_SEND);
    CHECK(esb_share_sync(AVC, PRES, 1, 0) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_PRESENTER_LOST);
    CHECK(esb_share_sync(AVC, PRES, 1, 0) == ESB_ACTION_NONE);
    CHECK(esb_share_begin(AVC, &g_pres_b, in, 1, FLAGS_ALL, 12, &g_sreq) == ESB_ACTION_SEND);
    CHECK(esb_share_mark_local_cancel(AVC, &g_pres_b) == 1);
    CHECK(esb_share_mark_local_cancel(AVC, &g_pres_b) == 0);
    r = (esb_share_result_t){g_sreq.request_id, ESB_STATUS_OK};
    CHECK(esb_share_handle_result(&r, AVC, &g_pres_b, 12) == ESB_ACTION_NONE);
    CHECK(esb_share_begin(AVC, PRES, in, 1, FLAGS_ALL, 12, &g_sreq) == ESB_ACTION_SEND);
    r = (esb_share_result_t){g_sreq.request_id, ESB_STATUS_ERROR};
    CHECK(esb_share_handle_result(&r, AVC, PRES, 12) == ESB_ACTION_CANCEL);
    CHECK(esb_last_reason() == ESB_REASON_ANDROID_ERROR);
    CHECK(esb_share_sync(NULL, NULL, 0, 12) == ESB_ACTION_NONE);
    CHECK(!esb_share_tracked(AVC, PRES));
    CHECK(esb_share_begin(NULL, PRES, in, 1, FLAGS_ALL, 12, &g_sreq) == ESB_ACTION_NONE);
    CHECK(esb_share_mark_local_cancel(NULL, NULL) == 0);
    unlink(file);
}

static void test_share_text_parity(void) {
    static int pres[8];
    static char big[ESB_SHARE_MAX_DATA + 64];
    esb_share_input_t in[4];
    const char *hu = "\xc3\xa1rv\xc3\xadzt\xc5\xb1r\xc5\x91 t\xc3\xbck\xc3\xb6rf\xc3\xbar\xc3\xb3g\xc3\xa9p \xf0\x9f\x98\x80\nline2";
    esb_reset();
    /* Hungarian + emoji + newline pass through byte-exact. */
    in[0] = in_(ESB_IN_TEXT, hu);
    CHECK(esb_share_begin(AVC, &pres[0], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(g_sreq.items[0].data_len == strlen(hu) && memcmp(g_sreq.data, hu, strlen(hu)) == 0);
    CHECK(esb_share_send_failed(AVC, &pres[0]) == ESB_ACTION_CANCEL);
    /* Terminal output with ESC sequences (OpenCode) is sanitized, not refused. */
    in[0] = in_(ESB_IN_TEXT, "\x1b[31mred\x1b[0m");
    CHECK(esb_share_begin(AVC, &pres[1], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(memcmp(g_sreq.data, " [31mred [0m", 12) == 0);
    CHECK(esb_share_send_failed(AVC, &pres[1]) == ESB_ACTION_CANCEL);
    /* Empty strings are skipped like iOS; the URL still goes out. */
    in[0] = in_(ESB_IN_TEXT, "");
    in[1] = in_(ESB_IN_URL, "https://example.com/");
    CHECK(esb_share_begin(AVC, &pres[2], in, 2, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(g_sreq.item_count == 1 && g_sreq.items[0].kind == ESB_SHARE_KIND_URL);
    CHECK(esb_share_send_failed(AVC, &pres[2]) == ESB_ACTION_CANCEL);
    /* Only empty items: nothing to share. */
    in[0] = in_(ESB_IN_TEXT, "");
    CHECK(esb_share_begin(AVC, &pres[3], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_CANCEL);
    /* Non-ASCII link falls back to text. */
    in[0] = in_(ESB_IN_URL, "https://hu.wikipedia.org/wiki/\xc3\x81rv\xc3\xadzt\xc5\xb1r\xc5\x91");
    CHECK(esb_share_begin(AVC, &pres[4], in, 1, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(g_sreq.items[0].kind == ESB_SHARE_KIND_TEXT);
    CHECK(esb_share_send_failed(AVC, &pres[4]) == ESB_ACTION_CANCEL);
    /* Oversize text is cut at a UTF-8 boundary and still encodes. */
    for (size_t i = 0; i + 2 <= sizeof(big) - 1; i += 2) { big[i] = (char)0xc3; big[i + 1] = (char)0xa1; }
    big[sizeof(big) - 1] = '\0';
    in[0] = in_(ESB_IN_TEXT, "x");
    in[1] = in_(ESB_IN_TEXT, big);
    CHECK(esb_share_begin(AVC, &pres[5], in, 2, FLAGS_ALL, 11, &g_sreq) == ESB_ACTION_SEND);
    CHECK(g_sreq.item_count == 2 && g_sreq.data_used <= ESB_SHARE_MAX_DATA);
    CHECK(g_sreq.items[1].data_len % 2 == 0 && g_sreq.data_used >= ESB_SHARE_MAX_DATA - 1);
    {
        static uint8_t wire[ESB_SHARE_OPEN_MAX_SIZE];
        static esb_share_open_t dec;
        size_t n = esb_encode_share_open(wire, sizeof(wire), &g_sreq);
        CHECK(n > 0 && esb_decode_share_open(wire, n, &dec) == 0);
    }
    CHECK(esb_share_send_failed(AVC, &pres[5]) == ESB_ACTION_CANCEL);
    CHECK(outbox_empty());
}

int main(void) {
    setup_container();
    test_export_codec();
    test_share_codec();
    test_names();
    test_export_single();
    test_export_multi_and_move();
    test_export_folder_and_fallbacks();
    test_path_escape();
    test_oversize();
    test_share();
    test_share_text_parity();
    rm_rf(g_root);
    printf("export_share_bridge_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
