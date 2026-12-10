/*
 * export_share_bridge.c - Guest-side file export / share sheet bridge (082).
 * See export_share_bridge.h for the wire contract.
 *
 * Freestanding C11 for libsystem_kernel.dylib (arm64e, raw syscalls, no
 * malloc). -DESB_HOST_TEST=1 swaps in host POSIX calls so the same code runs
 * in tests/host/export_share_bridge_test.c. -DESB_CODEC_ONLY=1 keeps only the
 * validators and wire codecs for the presenter side.
 */
#if defined(ESB_HOST_TEST) && !defined(ESB_CODEC_ONLY)
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#elif !defined(ESB_CODEC_ONLY)
#include "linux.h"
#endif

#include "export_share_bridge.h"
#include "protocol.h"
#ifndef ESB_CODEC_ONLY
#include "container.h"
#endif

/* ------------------------------------------------------------------ */
/* Freestanding helpers                                                */
/* ------------------------------------------------------------------ */

static size_t esb_strnlen(const char *s, size_t max_len) {
    size_t n = 0;
    if (!s) return 0;
    while (n < max_len && s[n] != '\0') n++;
    return n;
}

static void esb_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static void esb_memzero(void *dst, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) d[i] = 0;
}

static int esb_memeq(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++)
        if (pa[i] != pb[i]) return 0;
    return 1;
}

static unsigned char esb_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

/* Case-insensitive ASCII compare of s[0..n) against lowercase literal lit. */
static int esb_ieq(const char *s, size_t n, const char *lit) {
    size_t i = 0;
    for (; i < n; i++) {
        if (lit[i] == '\0' || esb_lower((unsigned char)s[i]) != (unsigned char)lit[i]) return 0;
    }
    return lit[i] == '\0';
}

#ifndef ESB_CODEC_ONLY
static int esb_iprefix(const char *s, size_t n, const char *lit) {
    size_t i = 0;
    for (; lit[i] != '\0'; i++) {
        if (i >= n || esb_lower((unsigned char)s[i]) != (unsigned char)lit[i]) return 0;
    }
    return 1;
}
#endif

/* Length of one well-formed UTF-8 sequence at s[i] (1..4), 0 if malformed.
 * *cp receives the code point. Same rules as isws_docpicker_leaf_valid. */
static size_t esb_utf8_seq(const char *s, size_t len, size_t i, uint32_t *cp) {
    unsigned char b0 = (unsigned char)s[i];
    if (b0 < 0x80u) {
        *cp = b0;
        return 1;
    }
    if (b0 >= 0xc2u && b0 <= 0xdfu) {
        unsigned char b1;
        if (i + 1 >= len) return 0;
        b1 = (unsigned char)s[i + 1];
        if ((b1 & 0xc0u) != 0x80u) return 0;
        *cp = ((uint32_t)(b0 & 0x1fu) << 6) | (uint32_t)(b1 & 0x3fu);
        return 2;
    }
    if (b0 >= 0xe0u && b0 <= 0xefu) {
        unsigned char b1, b2;
        if (i + 2 >= len) return 0;
        b1 = (unsigned char)s[i + 1];
        b2 = (unsigned char)s[i + 2];
        if ((b1 & 0xc0u) != 0x80u || (b2 & 0xc0u) != 0x80u) return 0;
        if (b0 == 0xe0u && b1 < 0xa0u) return 0;
        if (b0 == 0xedu && b1 > 0x9fu) return 0;
        *cp = ((uint32_t)(b0 & 0x0fu) << 12) | ((uint32_t)(b1 & 0x3fu) << 6) | (uint32_t)(b2 & 0x3fu);
        return 3;
    }
    if (b0 >= 0xf0u && b0 <= 0xf4u) {
        unsigned char b1, b2, b3;
        if (i + 3 >= len) return 0;
        b1 = (unsigned char)s[i + 1];
        b2 = (unsigned char)s[i + 2];
        b3 = (unsigned char)s[i + 3];
        if ((b1 & 0xc0u) != 0x80u || (b2 & 0xc0u) != 0x80u || (b3 & 0xc0u) != 0x80u) return 0;
        if (b0 == 0xf0u && b1 < 0x90u) return 0;
        if (b0 == 0xf4u && b1 > 0x8fu) return 0;
        *cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(b1 & 0x3fu) << 12) |
              ((uint32_t)(b2 & 0x3fu) << 6) | (uint32_t)(b3 & 0x3fu);
        return 4;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Validators                                                          */
/* ------------------------------------------------------------------ */

int esb_text_valid(const char *s, size_t len) {
    size_t i = 0;
    if (!s || len == 0 || len > ESB_SHARE_MAX_DATA) return 0;
    while (i < len) {
        uint32_t cp = 0;
        size_t n = esb_utf8_seq(s, len, i, &cp);
        if (n == 0) return 0;
        if (cp < 0x20u && cp != '\t' && cp != '\n' && cp != '\r') return 0;
        if (cp == 0x7fu || (cp >= 0x80u && cp <= 0x9fu)) return 0;
        i += n;
    }
    return 1;
}

int esb_share_url_valid(const char *s, size_t len) {
    return isws_safari_url_valid_ascii(s, len);
}

static int esb_mime_ok(const char *mime, size_t len) {
    return len > 0 && len <= ESB_MAX_MIME && isws_docpicker_mime_valid(mime, len);
}

static int esb_leaf_ok(const char *leaf, size_t len) {
    return isws_docpicker_leaf_valid(leaf, len);
}

/* ------------------------------------------------------------------ */
/* Wire codecs                                                         */
/* ------------------------------------------------------------------ */

static int export_open_valid(const esb_export_open_t *m) {
    uint64_t total = 0;
    if (!m || m->request_id == 0) return 0;
    if (m->mode > ESB_EXPORT_MODE_MOVE || m->flags != 0u) return 0;
    if (m->item_count == 0 || m->item_count > ESB_MAX_ITEMS) return 0;
    for (uint16_t i = 0; i < m->item_count; i++) {
        const esb_export_item_t *it = &m->items[i];
        if (it->mime_len != esb_strnlen(it->mime, ESB_MAX_MIME + 1)) return 0;
        if (it->leaf_len != esb_strnlen(it->leaf, ESB_MAX_LEAF + 1)) return 0;
        if (!esb_mime_ok(it->mime, it->mime_len) || !esb_leaf_ok(it->leaf, it->leaf_len)) return 0;
        if (it->size > ESB_MAX_FILE_BYTES) return 0;
        total += it->size;
        if (total > ESB_MAX_FILE_BYTES) return 0;
        for (uint16_t j = 0; j < i; j++) {
            if (m->items[j].leaf_len == it->leaf_len &&
                esb_memeq(m->items[j].leaf, it->leaf, it->leaf_len)) return 0;
        }
    }
    return 1;
}

size_t esb_encode_export_open(uint8_t *out, size_t cap, const esb_export_open_t *m) {
    size_t need = ESB_EXPORT_OPEN_HDR_SIZE, pos;
    if (!out || !export_open_valid(m)) return 0;
    for (uint16_t i = 0; i < m->item_count; i++)
        need += ESB_EXPORT_ITEM_HDR_SIZE + m->items[i].mime_len + m->items[i].leaf_len;
    if (cap < need) return 0;
    isws_wr_u64le(out + 0, m->request_id);
    isws_wr_u32le(out + 8, m->mode);
    isws_wr_u32le(out + 12, m->flags);
    isws_wr_u16le(out + 16, m->item_count);
    isws_wr_u16le(out + 18, 0);
    pos = ESB_EXPORT_OPEN_HDR_SIZE;
    for (uint16_t i = 0; i < m->item_count; i++) {
        const esb_export_item_t *it = &m->items[i];
        isws_wr_u64le(out + pos, it->size);
        isws_wr_u16le(out + pos + 8, it->mime_len);
        isws_wr_u16le(out + pos + 10, it->leaf_len);
        pos += ESB_EXPORT_ITEM_HDR_SIZE;
        esb_memcpy(out + pos, it->mime, it->mime_len);
        pos += it->mime_len;
        esb_memcpy(out + pos, it->leaf, it->leaf_len);
        pos += it->leaf_len;
    }
    return pos;
}

int esb_decode_export_open(const uint8_t *buf, size_t len, esb_export_open_t *m) {
    esb_export_open_t tmp; /* *m is untouched on failure */
    size_t pos;
    if (!buf || !m || len < ESB_EXPORT_OPEN_HDR_SIZE || len > ESB_EXPORT_OPEN_MAX_SIZE) return -1;
    esb_memzero(&tmp, sizeof(tmp));
    tmp.request_id = isws_rd_u64le(buf + 0);
    tmp.mode = isws_rd_u32le(buf + 8);
    tmp.flags = isws_rd_u32le(buf + 12);
    tmp.item_count = isws_rd_u16le(buf + 16);
    if (isws_rd_u16le(buf + 18) != 0) return -1;
    if (tmp.item_count == 0 || tmp.item_count > ESB_MAX_ITEMS) return -1;
    pos = ESB_EXPORT_OPEN_HDR_SIZE;
    for (uint16_t i = 0; i < tmp.item_count; i++) {
        esb_export_item_t *it = &tmp.items[i];
        if (len - pos < ESB_EXPORT_ITEM_HDR_SIZE) return -1;
        it->size = isws_rd_u64le(buf + pos);
        it->mime_len = isws_rd_u16le(buf + pos + 8);
        it->leaf_len = isws_rd_u16le(buf + pos + 10);
        pos += ESB_EXPORT_ITEM_HDR_SIZE;
        if (it->mime_len > ESB_MAX_MIME || it->leaf_len > ESB_MAX_LEAF) return -1;
        if (len - pos < (size_t)it->mime_len + it->leaf_len) return -1;
        esb_memcpy(it->mime, buf + pos, it->mime_len);
        pos += it->mime_len;
        esb_memcpy(it->leaf, buf + pos, it->leaf_len);
        pos += it->leaf_len;
    }
    if (pos != len) return -1;
    if (!export_open_valid(&tmp)) return -1; /* embedded NUL fails the length check */
    *m = tmp;
    return 0;
}

static int export_result_valid(const esb_export_result_t *m) {
    if (!m || m->request_id == 0 || m->status > ESB_STATUS_UNAVAILABLE) return 0;
    if (m->status == ESB_STATUS_OK) return m->exported >= 1 && m->exported <= ESB_MAX_ITEMS;
    return m->exported == 0;
}

size_t esb_encode_export_result(uint8_t *out, size_t cap, const esb_export_result_t *m) {
    if (!out || cap < ESB_EXPORT_RESULT_SIZE || !export_result_valid(m)) return 0;
    isws_wr_u64le(out + 0, m->request_id);
    isws_wr_u32le(out + 8, m->status);
    isws_wr_u16le(out + 12, m->exported);
    isws_wr_u16le(out + 14, 0);
    return ESB_EXPORT_RESULT_SIZE;
}

int esb_decode_export_result(const uint8_t *buf, size_t len, esb_export_result_t *m) {
    esb_export_result_t tmp;
    if (!buf || !m || len != ESB_EXPORT_RESULT_SIZE) return -1;
    tmp.request_id = isws_rd_u64le(buf + 0);
    tmp.status = isws_rd_u32le(buf + 8);
    tmp.exported = isws_rd_u16le(buf + 12);
    if (isws_rd_u16le(buf + 14) != 0 || !export_result_valid(&tmp)) return -1;
    *m = tmp;
    return 0;
}

static int share_open_valid(const esb_share_open_t *m) {
    uint64_t total = 0, data_sum = 0;
    if (!m || m->request_id == 0 || m->flags != 0u) return 0;
    if (m->item_count == 0 || m->item_count > ESB_MAX_ITEMS) return 0;
    if (m->data_used > ESB_SHARE_MAX_DATA) return 0;
    for (uint16_t i = 0; i < m->item_count; i++) {
        const esb_share_item_t *it = &m->items[i];
        const char *d;
        if ((uint64_t)it->data_off + it->data_len > m->data_used) return 0;
        data_sum += it->data_len;
        if (data_sum > ESB_SHARE_MAX_DATA) return 0;
        d = m->data + it->data_off;
        if (it->mime_len != esb_strnlen(it->mime, ESB_MAX_MIME + 1)) return 0;
        switch (it->kind) {
        case ESB_SHARE_KIND_FILE:
            if (!esb_mime_ok(it->mime, it->mime_len) || !esb_leaf_ok(d, it->data_len)) return 0;
            if (it->size > ESB_MAX_FILE_BYTES) return 0;
            total += it->size;
            if (total > ESB_MAX_FILE_BYTES) return 0;
            for (uint16_t j = 0; j < i; j++) {
                const esb_share_item_t *o = &m->items[j];
                if (o->kind == ESB_SHARE_KIND_FILE && o->data_len == it->data_len &&
                    esb_memeq(m->data + o->data_off, d, it->data_len)) return 0;
            }
            break;
        case ESB_SHARE_KIND_TEXT:
            if (it->mime_len != 0 || it->size != 0 || !esb_text_valid(d, it->data_len)) return 0;
            break;
        case ESB_SHARE_KIND_URL:
            if (it->mime_len != 0 || it->size != 0 || !esb_share_url_valid(d, it->data_len)) return 0;
            break;
        default:
            return 0;
        }
    }
    return 1;
}

size_t esb_encode_share_open(uint8_t *out, size_t cap, const esb_share_open_t *m) {
    size_t need = ESB_SHARE_OPEN_HDR_SIZE, pos;
    if (!out || !share_open_valid(m)) return 0;
    for (uint16_t i = 0; i < m->item_count; i++)
        need += ESB_SHARE_ITEM_HDR_SIZE + m->items[i].mime_len + m->items[i].data_len;
    if (cap < need) return 0;
    isws_wr_u64le(out + 0, m->request_id);
    isws_wr_u32le(out + 8, m->flags);
    isws_wr_u16le(out + 12, m->item_count);
    isws_wr_u16le(out + 14, 0);
    pos = ESB_SHARE_OPEN_HDR_SIZE;
    for (uint16_t i = 0; i < m->item_count; i++) {
        const esb_share_item_t *it = &m->items[i];
        out[pos] = it->kind;
        out[pos + 1] = 0;
        isws_wr_u16le(out + pos + 2, it->mime_len);
        isws_wr_u32le(out + pos + 4, it->data_len);
        isws_wr_u64le(out + pos + 8, it->size);
        pos += ESB_SHARE_ITEM_HDR_SIZE;
        esb_memcpy(out + pos, it->mime, it->mime_len);
        pos += it->mime_len;
        esb_memcpy(out + pos, m->data + it->data_off, it->data_len);
        pos += it->data_len;
    }
    return pos;
}

int esb_decode_share_open(const uint8_t *buf, size_t len, esb_share_open_t *m) {
    esb_share_open_t tmp; /* ~18 KiB of stack; *m is untouched on failure */
    size_t pos;
    if (!buf || !m || len < ESB_SHARE_OPEN_HDR_SIZE || len > ESB_SHARE_OPEN_MAX_SIZE) return -1;
    esb_memzero(&tmp, sizeof(tmp));
    tmp.request_id = isws_rd_u64le(buf + 0);
    tmp.flags = isws_rd_u32le(buf + 8);
    tmp.item_count = isws_rd_u16le(buf + 12);
    if (isws_rd_u16le(buf + 14) != 0) return -1;
    if (tmp.item_count == 0 || tmp.item_count > ESB_MAX_ITEMS) return -1;
    pos = ESB_SHARE_OPEN_HDR_SIZE;
    for (uint16_t i = 0; i < tmp.item_count; i++) {
        esb_share_item_t *it = &tmp.items[i];
        uint32_t dlen;
        if (len - pos < ESB_SHARE_ITEM_HDR_SIZE) return -1;
        it->kind = buf[pos];
        if (buf[pos + 1] != 0) return -1;
        it->mime_len = isws_rd_u16le(buf + pos + 2);
        dlen = isws_rd_u32le(buf + pos + 4);
        it->size = isws_rd_u64le(buf + pos + 8);
        pos += ESB_SHARE_ITEM_HDR_SIZE;
        if (it->mime_len > ESB_MAX_MIME || dlen > ESB_SHARE_MAX_DATA - tmp.data_used) return -1;
        if (len - pos < (size_t)it->mime_len + dlen) return -1;
        esb_memcpy(it->mime, buf + pos, it->mime_len);
        pos += it->mime_len;
        it->data_off = tmp.data_used;
        it->data_len = dlen;
        esb_memcpy(tmp.data + tmp.data_used, buf + pos, dlen);
        tmp.data_used += dlen;
        pos += dlen;
    }
    if (pos != len || !share_open_valid(&tmp)) return -1;
    *m = tmp;
    return 0;
}

size_t esb_encode_share_result(uint8_t *out, size_t cap, const esb_share_result_t *m) {
    if (!out || cap < ESB_SHARE_RESULT_SIZE || !m || m->request_id == 0 ||
        m->status > ESB_STATUS_UNAVAILABLE) return 0;
    isws_wr_u64le(out + 0, m->request_id);
    isws_wr_u32le(out + 8, m->status);
    isws_wr_u32le(out + 12, 0);
    return ESB_SHARE_RESULT_SIZE;
}

int esb_decode_share_result(const uint8_t *buf, size_t len, esb_share_result_t *m) {
    esb_share_result_t tmp;
    if (!buf || !m || len != ESB_SHARE_RESULT_SIZE) return -1;
    tmp.request_id = isws_rd_u64le(buf + 0);
    tmp.status = isws_rd_u32le(buf + 8);
    if (isws_rd_u32le(buf + 12) != 0 || tmp.request_id == 0 || tmp.status > ESB_STATUS_UNAVAILABLE)
        return -1;
    *m = tmp;
    return 0;
}

/* ------------------------------------------------------------------ */
/* MIME and leaf sanitizing                                            */
/* ------------------------------------------------------------------ */

const char *esb_mime_for_leaf(const char *leaf, size_t len) {
    size_t dot = len, n;
    const char *e;
    if (!leaf) return "application/octet-stream";
    for (size_t i = len; i > 0; i--) {
        if (leaf[i - 1] == '.') { dot = i - 1; break; }
    }
    if (dot == len || dot == 0) return "application/octet-stream";
    e = leaf + dot + 1;
    n = len - dot - 1;
    if (esb_ieq(e, n, "json") || esb_ieq(e, n, "aib")) return "application/json";
    if (esb_ieq(e, n, "opml")) return "text/x-opml";
    if (esb_ieq(e, n, "xml")) return "application/xml";
    if (esb_ieq(e, n, "txt") || esb_ieq(e, n, "log")) return "text/plain";
    if (esb_ieq(e, n, "csv")) return "text/csv";
    if (esb_ieq(e, n, "html") || esb_ieq(e, n, "htm")) return "text/html";
    if (esb_ieq(e, n, "zip")) return "application/zip";
    if (esb_ieq(e, n, "cbz")) return "application/vnd.comicbook+zip";
    if (esb_ieq(e, n, "cbr")) return "application/vnd.comicbook-rar";
    if (esb_ieq(e, n, "epub")) return "application/epub+zip";
    if (esb_ieq(e, n, "pdf")) return "application/pdf";
    if (esb_ieq(e, n, "png")) return "image/png";
    if (esb_ieq(e, n, "jpg") || esb_ieq(e, n, "jpeg")) return "image/jpeg";
    if (esb_ieq(e, n, "gif")) return "image/gif";
    if (esb_ieq(e, n, "webp")) return "image/webp";
    if (esb_ieq(e, n, "heic")) return "image/heic";
    if (esb_ieq(e, n, "mp4") || esb_ieq(e, n, "m4v")) return "video/mp4";
    if (esb_ieq(e, n, "mov")) return "video/quicktime";
    if (esb_ieq(e, n, "m4a")) return "audio/mp4";
    if (esb_ieq(e, n, "mp3")) return "audio/mpeg";
    if (esb_ieq(e, n, "m3u8")) return "application/vnd.apple.mpegurl";
    if (esb_ieq(e, n, "plist")) return "application/x-plist";
    /* .ipa/.tipa/.p12/.mobileprovision and unknown: opaque bytes. */
    return "application/octet-stream";
}

static int esb_leaf_bad_ascii(unsigned char c) {
    return c < 0x20u || c == 0x7fu || c == '/' || c == '\\' || c == '<' || c == '>' ||
           c == ':' || c == '"' || c == '|' || c == '?' || c == '*';
}

/* Back off to a UTF-8 sequence start at or before n. */
static size_t esb_utf8_floor(const char *s, size_t n) {
    while (n > 0 && ((unsigned char)s[n] & 0xc0u) == 0x80u) n--;
    return n;
}

size_t esb_sanitize_leaf(const char *name, size_t len, char *out, size_t cap) {
    char tmp[4 * ESB_MAX_LEAF + 8];
    size_t t = 0, i = 0, limit, dot, ext_len, base_len;
    if (!name || !out || cap < 6) return 0;
    limit = cap - 1;
    if (limit > ESB_MAX_LEAF) limit = ESB_MAX_LEAF;
    while (i < len && name[i] != '\0' && t + 4 < sizeof(tmp)) {
        uint32_t cp = 0;
        size_t n = esb_utf8_seq(name, len, i, &cp);
        if (n == 0) {
            tmp[t++] = '_';
            i++;
            continue;
        }
        if (n == 1) {
            tmp[t++] = esb_leaf_bad_ascii((unsigned char)name[i]) ? '_' : name[i];
        } else if (cp <= 0x9fu) {
            tmp[t++] = '_'; /* C1 controls */
        } else {
            esb_memcpy(tmp + t, name + i, n);
            t += n;
        }
        i += n;
    }
    while (t > 0 && (tmp[t - 1] == ' ' || tmp[t - 1] == '.')) t--;
    if (t > 0 && tmp[0] == '.') tmp[0] = '_';
    if (t == 0) {
        esb_memcpy(out, "file", 5);
        return 4;
    }
    if (t > limit) {
        dot = t;
        for (size_t k = t; k > 1; k--) {
            if (tmp[k - 1] == '.') { dot = k - 1; break; }
        }
        ext_len = (dot < t && t - dot <= 16u) ? t - dot : 0;
        base_len = esb_utf8_floor(tmp, limit - ext_len);
        if (ext_len) esb_memcpy(tmp + base_len, tmp + dot, ext_len);
        t = base_len + ext_len;
        while (t > 0 && (tmp[t - 1] == ' ' || tmp[t - 1] == '.')) t--;
        if (t == 0) {
            esb_memcpy(out, "file", 5);
            return 4;
        }
    }
    if (!esb_leaf_ok(tmp, t)) return 0;
    esb_memcpy(out, tmp, t);
    out[t] = '\0';
    return t;
}

#ifndef ESB_CODEC_ONLY

/* ------------------------------------------------------------------ */
/* Platform filesystem primitives                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t dev;
    uint32_t mode;
    int64_t  size;
} esb_stat_t;

#define ESB_S_IFMT   0170000u
#define ESB_S_IFDIR  0040000u
#define ESB_S_IFREG  0100000u
#define ESB_S_IWGRP  0000020u
#define ESB_S_IWOTH  0000002u

#ifdef ESB_HOST_TEST

static int esb_open_dir(int dirfd, const char *name) {
    return openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}
static int esb_open_src(int dirfd, const char *name) {
    return openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
}
static int esb_create_excl(int dirfd, const char *name) {
    int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) return fd;
    return errno == EEXIST ? -2 : -1;
}
/* 0 created, 1 exists, -1 error */
static int esb_mkdir_at(int dirfd, const char *name) {
    if (mkdirat(dirfd, name, 0700) == 0) return 0;
    return errno == EEXIST ? 1 : -1;
}
static int esb_fstat(int fd, esb_stat_t *out) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    out->dev = (uint64_t)st.st_dev;
    out->mode = (uint32_t)st.st_mode;
    out->size = (int64_t)st.st_size;
    return 0;
}
static long esb_read(int fd, void *buf, size_t n) {
    ssize_t r;
    do { r = read(fd, buf, n); } while (r < 0 && errno == EINTR);
    return (long)r;
}
static long esb_write(int fd, const void *buf, size_t n) {
    ssize_t r;
    do { r = write(fd, buf, n); } while (r < 0 && errno == EINTR);
    return (long)r;
}
static int esb_fchmod(int fd, uint32_t mode) { return fchmod(fd, (mode_t)mode) == 0 ? 0 : -1; }
static void esb_close(int fd) { if (fd >= 0) close(fd); }
static void esb_unlink_at(int dirfd, const char *name) { (void)unlinkat(dirfd, name, 0); }
static void esb_rmdir_at(int dirfd, const char *name) { (void)unlinkat(dirfd, name, AT_REMOVEDIR); }
static void esb_unlink_children(int dir_fd) {
    int dup_fd = fcntl(dir_fd, F_DUPFD_CLOEXEC, 0);
    DIR *d;
    struct dirent *ent;
    if (dup_fd < 0) return;
    d = fdopendir(dup_fd);
    if (!d) {
        close(dup_fd);
        return;
    }
    while ((ent = readdir(d)) != NULL) {
        const char *n = ent->d_name;
        if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0'))) continue;
        (void)unlinkat(dir_fd, n, 0); /* never recurses; a subdirectory stays */
    }
    closedir(d);
}

#else /* freestanding arm64 */

#define ESB_O_WRONLY     01
#define ESB_O_CREAT      0100
#define ESB_O_EXCL       0200
#define ESB_O_NONBLOCK   04000
#define ESB_O_DIRECTORY  040000   /* aarch64 values, not x86_64 */
#define ESB_O_NOFOLLOW   0100000
#define ESB_O_CLOEXEC    02000000
#define ESB_AT_REMOVEDIR 0x200
#define ESB_EEXIST       17
#define ESB_EINTR        4

struct esb_arm64_stat {
    unsigned long st_dev;
    unsigned long st_ino;
    unsigned int  st_mode;
    unsigned int  st_nlink;
    unsigned int  st_uid;
    unsigned int  st_gid;
    unsigned long st_rdev;
    unsigned long __pad1;
    long          st_size;
    int           st_blksize;
    int           __pad2;
    long          st_blocks;
    long          st_atime_;
    unsigned long st_atimensec;
    long          st_mtime_;
    unsigned long st_mtimensec;
    long          st_ctime_;
    unsigned long st_ctimensec;
    unsigned int  __unused[2];
};

struct esb_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

static int esb_open_dir(int dirfd, const char *name) {
    long r = sys4(SYS_openat, dirfd, name, O_RDONLY | ESB_O_DIRECTORY | ESB_O_NOFOLLOW | ESB_O_CLOEXEC, 0);
    return r < 0 ? -1 : (int)r;
}
static int esb_open_src(int dirfd, const char *name) {
    long r = sys4(SYS_openat, dirfd, name, O_RDONLY | ESB_O_NOFOLLOW | ESB_O_NONBLOCK | ESB_O_CLOEXEC, 0);
    return r < 0 ? -1 : (int)r;
}
static int esb_create_excl(int dirfd, const char *name) {
    long r = sys4(SYS_openat, dirfd, name,
                  ESB_O_WRONLY | ESB_O_CREAT | ESB_O_EXCL | ESB_O_NOFOLLOW | ESB_O_CLOEXEC, 0600);
    if (r >= 0) return (int)r;
    return r == -ESB_EEXIST ? -2 : -1;
}
static int esb_mkdir_at(int dirfd, const char *name) {
    long r = sys3(SYS_mkdirat, dirfd, name, 0700);
    if (r == 0) return 0;
    return r == -ESB_EEXIST ? 1 : -1;
}
static int esb_fstat(int fd, esb_stat_t *out) {
    struct esb_arm64_stat st;
    if (sys2(SYS_fstat, fd, &st) < 0) return -1;
    out->dev = (uint64_t)st.st_dev;
    out->mode = (uint32_t)st.st_mode;
    out->size = (int64_t)st.st_size;
    return 0;
}
static long esb_read(int fd, void *buf, size_t n) {
    long r;
    do { r = sys3(SYS_read, fd, buf, n); } while (r == -ESB_EINTR);
    return r;
}
static long esb_write(int fd, const void *buf, size_t n) {
    long r;
    do { r = sys3(SYS_write, fd, buf, n); } while (r == -ESB_EINTR);
    return r;
}
static int esb_fchmod(int fd, uint32_t mode) { return sys2(SYS_fchmod, fd, mode) < 0 ? -1 : 0; }
static void esb_close(int fd) { if (fd >= 0) (void)sys1(SYS_close, fd); }
static void esb_unlink_at(int dirfd, const char *name) { (void)sys3(SYS_unlinkat, dirfd, name, 0); }
static void esb_rmdir_at(int dirfd, const char *name) { (void)sys3(SYS_unlinkat, dirfd, name, ESB_AT_REMOVEDIR); }
static void esb_unlink_children(int dir_fd) {
    uint8_t buf[2048];
    for (;;) {
        long n = sys3(SYS_getdents64, dir_fd, buf, sizeof(buf)), off = 0;
        if (n <= 0) break;
        while (off < n) {
            struct esb_dirent64 *ent = (struct esb_dirent64 *)(buf + off);
            const char *nm = ent->d_name;
            if (ent->d_reclen == 0 || off + ent->d_reclen > n) break;
            if (!(nm[0] == '.' && (nm[1] == '\0' || (nm[1] == '.' && nm[2] == '\0'))))
                (void)sys3(SYS_unlinkat, dir_fd, nm, 0);
            off += ent->d_reclen;
        }
    }
}

#endif /* ESB_HOST_TEST */

/* ------------------------------------------------------------------ */
/* Container-safe staging                                              */
/* ------------------------------------------------------------------ */

static const char *esb_home(void) {
    const char *home = container_home();
    if (!home) {
        (void)container_setup();
        home = container_home();
    }
    return home;
}

static int esb_dir_private(const esb_stat_t *st, uint64_t dev) {
    return (st->mode & ESB_S_IFMT) == ESB_S_IFDIR && st->dev == dev &&
           (st->mode & (ESB_S_IWGRP | ESB_S_IWOTH)) == 0u;
}

/* Open (creating 0700 if missing) a private subdirectory of parent_fd. */
static int esb_private_subdir(int parent_fd, const char *name, uint64_t dev) {
    esb_stat_t st;
    int fd;
    if (esb_mkdir_at(parent_fd, name) < 0) return -1;
    fd = esb_open_dir(parent_fd, name);
    if (fd < 0) return -1;
    if (esb_fstat(fd, &st) != 0 || !esb_dir_private(&st, dev)) {
        esb_close(fd);
        return -1;
    }
    return fd;
}

/* Lexically normalize abs_path ("//" and "." dropped, ".." refused) and
 * return the offset of the container-relative part, or -1. */
static long esb_container_rel(const char *abs_path, const char *home, char *norm, size_t cap) {
    size_t i = 0, o = 0, plen, hlen;
    if (!abs_path || abs_path[0] != '/') return -1;
    plen = esb_strnlen(abs_path, CONTAINER_MAX_PATH + 1);
    if (plen > CONTAINER_MAX_PATH) return -1;
    while (i < plen) {
        size_t s, n;
        while (i < plen && abs_path[i] == '/') i++;
        s = i;
        while (i < plen && abs_path[i] != '/') i++;
        n = i - s;
        if (n == 0 || (n == 1 && abs_path[s] == '.')) continue;
        if (n == 2 && abs_path[s] == '.' && abs_path[s + 1] == '.') return -1;
        if (o + 1 + n + 1 > cap) return -1;
        norm[o++] = '/';
        esb_memcpy(norm + o, abs_path + s, n);
        o += n;
    }
    norm[o] = '\0';
    hlen = esb_strnlen(home, CONTAINER_MAX_PATH + 1);
    if (hlen == 0 || hlen > CONTAINER_MAX_PATH) return -1;
    if (o <= hlen + 1 || !esb_memeq(norm, home, hlen) || norm[hlen] != '/') return -1;
    return (long)(hlen + 1);
}

static uint8_t esb_copy_buf[64 * 1024];

static int esb_copy_fd(int src, int dst, uint64_t expect) {
    uint64_t copied = 0;
    for (;;) {
        size_t want = sizeof(esb_copy_buf);
        long r;
        if (expect - copied + 1u < want) want = (size_t)(expect - copied + 1u);
        r = esb_read(src, esb_copy_buf, want);
        if (r < 0) return ESB_ERR_IO;
        if (r == 0) break;
        if (copied + (uint64_t)r > expect) return ESB_ERR_SIZE; /* grew while copying */
        for (long off = 0; off < r;) {
            long w = esb_write(dst, esb_copy_buf + off, (size_t)(r - off));
            if (w <= 0) return ESB_ERR_IO;
            off += w;
        }
        copied += (uint64_t)r;
    }
    return copied == expect ? ESB_OK : ESB_ERR_IO;
}

/* Build "<base> (n)<ext>" into out, bounded by ESB_MAX_LEAF. */
static size_t esb_numbered_leaf(const char *leaf, size_t len, unsigned n, char *out) {
    char suffix[8];
    size_t sl = 0, dot = len, base, ext;
    suffix[sl++] = ' ';
    suffix[sl++] = '(';
    if (n >= 10) suffix[sl++] = (char)('0' + n / 10);
    suffix[sl++] = (char)('0' + n % 10);
    suffix[sl++] = ')';
    for (size_t k = len; k > 1; k--) {
        if (leaf[k - 1] == '.') { dot = k - 1; break; }
    }
    ext = (dot < len && len - dot <= 16u) ? len - dot : 0;
    base = ext ? dot : len;
    if (base + sl + ext > ESB_MAX_LEAF) base = esb_utf8_floor(leaf, ESB_MAX_LEAF - sl - ext);
    esb_memcpy(out, leaf, base);
    esb_memcpy(out + base, suffix, sl);
    esb_memcpy(out + base + sl, leaf + len - ext, ext);
    out[base + sl + ext] = '\0';
    return base + sl + ext;
}

int esb_stage_file(uint64_t request_id, const char *abs_path, uint64_t *budget,
                   char leaf_out[ESB_MAX_LEAF + 1], uint16_t *leaf_len,
                   char mime_out[ESB_MAX_MIME + 1], uint16_t *mime_len,
                   uint64_t *size_out) {
    char norm[CONTAINER_MAX_PATH + 2];
    char comp[ESB_MAX_LEAF + 1];
    char subdir[ESB_SUBDIR_LEN + 1];
    char leaf[ESB_MAX_LEAF + 1], cand[ESB_MAX_LEAF + 1];
    const char *home, *rel, *mime;
    long rel_off;
    size_t pos, llen = 0, clen;
    int cur = -1, next = -1, src = -1, tmp_fd = -1, outbox_fd = -1, req_fd = -1, dst = -1;
    esb_stat_t home_st, st;
    int rc = ESB_ERR_ESCAPE;

    if (request_id == 0 || !abs_path || !budget || !leaf_out || !leaf_len ||
        !mime_out || !mime_len || !size_out) return ESB_ERR_INVALID;
    if (isws_docpicker_format_subdir(request_id, subdir) != 0) return ESB_ERR_INVALID;
    home = esb_home();
    if (!home) return ESB_ERR_NO_CONTAINER;
    rel_off = esb_container_rel(abs_path, home, norm, sizeof(norm));
    if (rel_off < 0) return ESB_ERR_ESCAPE;
    rel = norm + rel_off;

    cur = esb_open_dir(AT_FDCWD, home);
    if (cur < 0 || esb_fstat(cur, &home_st) != 0 || (home_st.mode & ESB_S_IFMT) != ESB_S_IFDIR) {
        rc = ESB_ERR_NO_CONTAINER;
        goto out;
    }
    /* Walk every component below home with O_NOFOLLOW on the same device. */
    pos = 0;
    for (;;) {
        size_t s = pos, n;
        while (rel[pos] != '\0' && rel[pos] != '/') pos++;
        n = pos - s;
        if (n == 0 || n > ESB_MAX_LEAF) goto out;
        esb_memcpy(comp, rel + s, n);
        comp[n] = '\0';
        if (rel[pos] == '\0') break;
        pos++;
        next = esb_open_dir(cur, comp);
        if (next < 0) goto out; /* symlink, missing or not a directory */
        esb_close(cur);
        cur = next;
        next = -1;
        if (esb_fstat(cur, &st) != 0 || st.dev != home_st.dev) goto out;
    }
    src = esb_open_src(cur, comp);
    if (src < 0) goto out;
    if (esb_fstat(src, &st) != 0 || st.dev != home_st.dev) goto out;
    if ((st.mode & ESB_S_IFMT) != ESB_S_IFREG) {
        rc = ESB_ERR_NOT_REGULAR;
        goto out;
    }
    if (st.size < 0 || (uint64_t)st.size > ESB_MAX_FILE_BYTES || (uint64_t)st.size > *budget) {
        rc = ESB_ERR_SIZE;
        goto out;
    }

    llen = esb_sanitize_leaf(comp, esb_strnlen(comp, sizeof(comp)), leaf, sizeof(leaf));
    if (llen == 0) {
        rc = ESB_ERR_INVALID;
        goto out;
    }

    rc = ESB_ERR_IO;
    esb_close(cur);
    cur = esb_open_dir(AT_FDCWD, home);
    if (cur < 0) goto out;
    tmp_fd = esb_private_subdir(cur, "tmp", home_st.dev);
    if (tmp_fd < 0) goto out;
    outbox_fd = esb_private_subdir(tmp_fd, "Outbox", home_st.dev);
    if (outbox_fd < 0) goto out;
    req_fd = esb_private_subdir(outbox_fd, subdir, home_st.dev);
    if (req_fd < 0) goto out;

    esb_memcpy(cand, leaf, llen + 1);
    clen = llen;
    for (unsigned n = 2; ; n++) {
        dst = esb_create_excl(req_fd, cand);
        if (dst >= 0) break;
        if (dst != -2 || n > 99) {
            dst = -1;
            goto out;
        }
        clen = esb_numbered_leaf(leaf, llen, n, cand);
    }
    rc = esb_copy_fd(src, dst, (uint64_t)st.size);
    if (rc == ESB_OK && esb_fchmod(dst, 0400) != 0) rc = ESB_ERR_IO;
    esb_close(dst);
    dst = -1;
    if (rc != ESB_OK) {
        esb_unlink_at(req_fd, cand);
        goto out;
    }

    mime = esb_mime_for_leaf(cand, clen);
    *mime_len = (uint16_t)esb_strnlen(mime, ESB_MAX_MIME + 1);
    esb_memcpy(mime_out, mime, (size_t)*mime_len + 1);
    esb_memcpy(leaf_out, cand, clen + 1);
    *leaf_len = (uint16_t)clen;
    *size_out = (uint64_t)st.size;
    *budget -= (uint64_t)st.size;
    rc = ESB_OK;

out:
    esb_close(dst);
    esb_close(req_fd);
    esb_close(outbox_fd);
    esb_close(tmp_fd);
    esb_close(src);
    esb_close(next);
    esb_close(cur);
    return rc;
}

static int esb_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int esb_file_url_to_path(const char *url, size_t len, char *out, size_t cap) {
    size_t i, o = 0;
    if (!url || !out || cap < 2 || len > CONTAINER_MAX_PATH * 3u) return 0;
    if (!esb_iprefix(url, len, "file://")) return 0;
    i = 7;
    if (esb_iprefix(url + i, len - i, "localhost/")) i += 9;
    if (i >= len || url[i] != '/') return 0; /* remote host or relative */
    while (i < len) {
        unsigned char c = (unsigned char)url[i];
        if (c == '?' || c == '#') break;
        if (c < 0x21u || c > 0x7eu) return 0;
        if (c == '%') {
            int hi, lo;
            if (i + 2 >= len) return 0;
            hi = esb_hexval(url[i + 1]);
            lo = esb_hexval(url[i + 2]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) return 0;
            c = (unsigned char)(hi * 16 + lo);
            i += 3;
        } else {
            i++;
        }
        if (o + 1 >= cap) return 0;
        out[o++] = (char)c;
    }
    out[o] = '\0';
    return o > 0;
}

void esb_cleanup_request_dir(uint64_t request_id) {
    char subdir[ESB_SUBDIR_LEN + 1];
    const char *home;
    int home_fd = -1, tmp_fd = -1, outbox_fd = -1, req_fd = -1;
    esb_stat_t home_st, st;
    if (request_id == 0 || isws_docpicker_format_subdir(request_id, subdir) != 0) return;
    home = esb_home();
    if (!home) return;
    home_fd = esb_open_dir(AT_FDCWD, home);
    if (home_fd < 0 || esb_fstat(home_fd, &home_st) != 0) goto out;
    tmp_fd = esb_open_dir(home_fd, "tmp");
    if (tmp_fd < 0 || esb_fstat(tmp_fd, &st) != 0 || st.dev != home_st.dev) goto out;
    outbox_fd = esb_open_dir(tmp_fd, "Outbox");
    if (outbox_fd < 0 || esb_fstat(outbox_fd, &st) != 0 || st.dev != home_st.dev) goto out;
    req_fd = esb_open_dir(outbox_fd, subdir);
    if (req_fd < 0 || esb_fstat(req_fd, &st) != 0 || st.dev != home_st.dev) goto out;
    esb_unlink_children(req_fd);
    esb_close(req_fd);
    req_fd = -1;
    esb_rmdir_at(outbox_fd, subdir);
out:
    esb_close(req_fd);
    esb_close(outbox_fd);
    esb_close(tmp_fd);
    esb_close(home_fd);
}

/* ------------------------------------------------------------------ */
/* Classification                                                      */
/* ------------------------------------------------------------------ */

esb_picker_kind_t esb_classify_picker(uint64_t mode, uint64_t type_count, const char *first_type) {
    switch (mode) {
    case ESB_UIKIT_MODE_IMPORT:
        return ESB_PICKER_IMPORT;
    case ESB_UIKIT_MODE_OPEN:
        if (type_count == 1 && first_type &&
            esb_ieq(first_type, esb_strnlen(first_type, 64), "public.folder"))
            return ESB_PICKER_FOLDER;
        return ESB_PICKER_OPEN_IN_PLACE;
    case ESB_UIKIT_MODE_EXPORT:
        return ESB_PICKER_EXPORT;
    case ESB_UIKIT_MODE_MOVE:
        return ESB_PICKER_MOVE;
    default:
        return ESB_PICKER_UNKNOWN;
    }
}

const char *esb_reason_text(esb_reason_t r) {
    switch (r) {
    case ESB_REASON_NO_PRESENTER:    return "Android sharing unavailable";
    case ESB_REASON_FOLDER:          return "Folder access unavailable";
    case ESB_REASON_BAD_SOURCE:      return "File is outside the app container";
    case ESB_REASON_OVERSIZE:        return "File is larger than 64 MB";
    case ESB_REASON_BAD_ITEM:        return "Item cannot be shared";
    case ESB_REASON_STAGE_FAILED:    return "Could not prepare file";
    case ESB_REASON_SEND_FAILED:     return "Android sharing unavailable";
    case ESB_REASON_PRESENTER_LOST:  return "Android connection lost";
    case ESB_REASON_CANCELLED:       return "Cancelled";
    case ESB_REASON_ANDROID_ERROR:   return "Android could not save or share";
    case ESB_REASON_DONE:            return "Done";
    default:                         return "";
    }
}

/* ------------------------------------------------------------------ */
/* Session state machine                                               */
/* ------------------------------------------------------------------ */

static esb_session_t g_export, g_share;
static uint64_t g_next_request_id; /* shared: both stage under tmp/Outbox */
static esb_reason_t g_last_reason;

void esb_reset(void) {
    esb_memzero(&g_export, sizeof(g_export));
    esb_memzero(&g_share, sizeof(g_share));
    g_next_request_id = 0;
    g_last_reason = ESB_REASON_NONE;
}

void esb_get_export_session(esb_session_t *out) { if (out) *out = g_export; }
void esb_get_share_session(esb_session_t *out) { if (out) *out = g_share; }
esb_reason_t esb_last_reason(void) { return g_last_reason; }

static int sess_is(const esb_session_t *s, void *vc, void *presentation) {
    return s->active && vc && presentation && s->vc == vc && s->presentation == presentation;
}

static void sess_end(esb_session_t *s) {
    if (s->active && s->request_id && s->item_count) esb_cleanup_request_dir(s->request_id);
    esb_memzero(s, sizeof(*s));
}

static esb_action_t sess_finish(esb_session_t *s, esb_reason_t reason, esb_action_t action) {
    s->finished = 1;
    s->watchdog = 0;
    s->reason = reason;
    g_last_reason = reason;
    if (s->request_id && s->item_count) esb_cleanup_request_dir(s->request_id);
    return action;
}

static void sess_start(esb_session_t *s, void *vc, void *presentation, uint32_t kind,
                       uint64_t session_gen) {
    sess_end(s);
    g_next_request_id++;
    if (g_next_request_id == 0) g_next_request_id = 1;
    s->vc = vc;
    s->presentation = presentation;
    s->kind = kind;
    s->request_id = g_next_request_id;
    s->presenter_epoch = session_gen;
    s->active = 1;
}

static esb_action_t sess_send_failed(esb_session_t *s, void *vc, void *presentation) {
    if (!sess_is(s, vc, presentation) || s->finished || !s->sent) return ESB_ACTION_NONE;
    s->sent = 0;
    return sess_finish(s, ESB_REASON_SEND_FAILED, ESB_ACTION_CANCEL);
}

static esb_action_t sess_sync(esb_session_t *s, void *vc, void *presentation,
                              int still_presented, uint64_t session_gen) {
    if (!s->active) return ESB_ACTION_NONE;
    if (!sess_is(s, vc, presentation)) {
        sess_end(s);
        return ESB_ACTION_NONE;
    }
    if (!s->finished) {
        if (s->sent && s->presenter_epoch != 0 && session_gen != s->presenter_epoch)
            return sess_finish(s, ESB_REASON_PRESENTER_LOST, ESB_ACTION_CANCEL);
        return ESB_ACTION_NONE;
    }
    if (!still_presented || s->forced) {
        s->watchdog = 0;
        return ESB_ACTION_NONE;
    }
    if (++s->watchdog >= ESB_DISMISS_WATCHDOG_TICKS) {
        s->forced = 1;
        return ESB_ACTION_FORCE_DISMISS;
    }
    return ESB_ACTION_NONE;
}

static int sess_mark_local_cancel(esb_session_t *s, void *vc, void *presentation) {
    if (!vc || !presentation) return 0;
    if (!sess_is(s, vc, presentation)) return 1;
    if (s->finished) return 0;
    (void)sess_finish(s, ESB_REASON_CANCELLED, ESB_ACTION_CANCEL);
    return 1;
}

/* A result that does not belong to the live pending request: drop its
 * staging unless it is the live pending request id itself. */
static void sess_drop_stale(const esb_session_t *s, uint64_t request_id) {
    if (s->active && !s->finished && s->request_id == request_id) return;
    if (request_id != 0 && request_id <= g_next_request_id) esb_cleanup_request_dir(request_id);
}

static esb_reason_t esb_stage_reason(int rc) {
    if (rc == ESB_ERR_SIZE) return ESB_REASON_OVERSIZE;
    if (rc == ESB_ERR_IO) return ESB_REASON_STAGE_FAILED;
    return ESB_REASON_BAD_SOURCE;
}

/* ---- export ---- */

int esb_export_tracked(void *picker, void *presentation) {
    return sess_is(&g_export, picker, presentation);
}

esb_action_t esb_export_begin(void *picker, void *presentation, esb_picker_kind_t kind,
                              const char *const *paths, size_t path_count,
                              uint32_t ready_flags, uint64_t session_gen,
                              esb_export_open_t *out_req) {
    esb_session_t *s = &g_export;
    uint64_t budget = ESB_MAX_FILE_BYTES;
    if (!picker || !presentation) return ESB_ACTION_NONE;
    if (sess_is(s, picker, presentation)) return ESB_ACTION_NONE;
    if (kind != ESB_PICKER_FOLDER && kind != ESB_PICKER_EXPORT && kind != ESB_PICKER_MOVE)
        return ESB_ACTION_NONE;
    sess_start(s, picker, presentation, (uint32_t)kind, session_gen);
    if (kind == ESB_PICKER_FOLDER)
        return sess_finish(s, ESB_REASON_FOLDER, ESB_ACTION_CANCEL);
    if ((ready_flags & ISWS_READY_FLAG_FILE_EXPORT) == 0u || session_gen == 0)
        return sess_finish(s, ESB_REASON_NO_PRESENTER, ESB_ACTION_CANCEL);
    if (!out_req || !paths || path_count == 0 || path_count > ESB_MAX_ITEMS)
        return sess_finish(s, ESB_REASON_BAD_ITEM, ESB_ACTION_CANCEL);

    esb_memzero(out_req, sizeof(*out_req));
    s->item_count = (uint16_t)path_count; /* enables cleanup from here on */
    esb_cleanup_request_dir(s->request_id); /* ids restart per process */
    for (size_t i = 0; i < path_count; i++) {
        esb_export_item_t *it = &out_req->items[i];
        int rc = esb_stage_file(s->request_id, paths[i], &budget, it->leaf, &it->leaf_len,
                                it->mime, &it->mime_len, &it->size);
        if (rc != ESB_OK) {
            esb_memzero(out_req, sizeof(*out_req));
            return sess_finish(s, esb_stage_reason(rc), ESB_ACTION_CANCEL);
        }
    }
    out_req->request_id = s->request_id;
    out_req->mode = kind == ESB_PICKER_MOVE ? ESB_EXPORT_MODE_MOVE : ESB_EXPORT_MODE_COPY;
    out_req->flags = 0;
    out_req->item_count = (uint16_t)path_count;
    s->sent = 1;
    return ESB_ACTION_SEND;
}

esb_action_t esb_export_send_failed(void *picker, void *presentation) {
    return sess_send_failed(&g_export, picker, presentation);
}

esb_action_t esb_export_sync(void *picker, void *presentation, int still_presented,
                             uint64_t session_gen) {
    return sess_sync(&g_export, picker, presentation, still_presented, session_gen);
}

esb_action_t esb_export_handle_result(const esb_export_result_t *r, void *picker,
                                      void *presentation, uint64_t session_gen) {
    esb_session_t *s = &g_export;
    if (!r || r->request_id == 0) return ESB_ACTION_NONE;
    if (!sess_is(s, picker, presentation) || !s->sent || s->finished ||
        r->request_id != s->request_id) {
        sess_drop_stale(s, r->request_id);
        return ESB_ACTION_NONE;
    }
    if (s->presenter_epoch != 0 && session_gen != s->presenter_epoch)
        return sess_finish(s, ESB_REASON_PRESENTER_LOST, ESB_ACTION_CANCEL);
    if (r->status == ESB_STATUS_OK && r->exported == s->item_count)
        return sess_finish(s, ESB_REASON_DONE, ESB_ACTION_DELIVER);
    if (r->status == ESB_STATUS_CANCELLED)
        return sess_finish(s, ESB_REASON_CANCELLED, ESB_ACTION_CANCEL);
    return sess_finish(s, ESB_REASON_ANDROID_ERROR, ESB_ACTION_CANCEL);
}

int esb_export_mark_local_cancel(void *picker, void *presentation) {
    return sess_mark_local_cancel(&g_export, picker, presentation);
}

/* ---- share ---- */

int esb_share_tracked(void *vc, void *presentation) {
    return sess_is(&g_share, vc, presentation);
}

static int share_push(esb_share_open_t *req, uint8_t kind, const char *data, size_t len) {
    esb_share_item_t *it;
    if (req->item_count >= ESB_MAX_ITEMS || len > ESB_SHARE_MAX_DATA - req->data_used) return 0;
    it = &req->items[req->item_count++];
    it->kind = kind;
    it->data_off = req->data_used;
    it->data_len = (uint32_t)len;
    esb_memcpy(req->data + req->data_used, data, len);
    req->data_used += (uint32_t)len;
    req->data[req->data_used] = '\0';
    return 1;
}

static int esb_has_non_ascii(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++)
        if ((unsigned char)s[i] >= 0x80u) return 1;
    return 0;
}

/* Share text the way iOS share targets receive it: control characters that
 * the wire format rejects (NUL, ESC from terminal output, C1) become spaces,
 * and text beyond the remaining data budget is cut at a UTF-8 boundary
 * rather than refusing the whole share. Malformed UTF-8 is still refused. */
static int share_push_text(esb_share_open_t *req, const char *s, size_t len) {
    size_t room, i = 0, o = 0;
    char *dst;
    esb_share_item_t *it;
    if (req->item_count >= ESB_MAX_ITEMS) return 0;
    room = ESB_SHARE_MAX_DATA - req->data_used;
    if (room == 0) return 0;
    dst = req->data + req->data_used;
    while (i < len) {
        uint32_t cp = 0;
        size_t n = esb_utf8_seq(s, len, i, &cp);
        if (n == 0) return 0;
        if (o + n > room) break;
        if ((cp < 0x20u && cp != '\t' && cp != '\n' && cp != '\r') ||
            cp == 0x7fu || (cp >= 0x80u && cp <= 0x9fu)) {
            dst[o++] = ' ';
        } else {
            esb_memcpy(dst + o, s + i, n);
            o += n;
        }
        i += n;
    }
    if (o == 0 || !esb_text_valid(dst, o)) return 0;
    it = &req->items[req->item_count++];
    it->kind = ESB_SHARE_KIND_TEXT;
    it->data_off = req->data_used;
    it->data_len = (uint32_t)o;
    req->data_used += (uint32_t)o;
    req->data[req->data_used] = '\0';
    return 1;
}

static int share_push_file(esb_share_open_t *req, uint64_t request_id, const char *path,
                           uint64_t *budget, esb_reason_t *reason) {
    char leaf[ESB_MAX_LEAF + 1];
    char mime[ESB_MAX_MIME + 1];
    uint16_t leaf_len = 0, mime_len = 0;
    uint64_t size = 0;
    esb_share_item_t *it;
    int rc;
    if (req->item_count >= ESB_MAX_ITEMS) {
        *reason = ESB_REASON_BAD_ITEM;
        return 0;
    }
    rc = esb_stage_file(request_id, path, budget, leaf, &leaf_len, mime, &mime_len, &size);
    if (rc != ESB_OK) {
        *reason = esb_stage_reason(rc);
        return 0;
    }
    if (!share_push(req, ESB_SHARE_KIND_FILE, leaf, leaf_len)) {
        *reason = ESB_REASON_BAD_ITEM;
        return 0;
    }
    it = &req->items[req->item_count - 1];
    it->size = size;
    it->mime_len = mime_len;
    esb_memcpy(it->mime, mime, (size_t)mime_len + 1);
    return 1;
}

esb_action_t esb_share_begin(void *vc, void *presentation,
                             const esb_share_input_t *inputs, size_t input_count,
                             uint32_t ready_flags, uint64_t session_gen,
                             esb_share_open_t *out_req) {
    static char path[CONTAINER_MAX_PATH + 1];
    esb_session_t *s = &g_share;
    uint64_t budget = ESB_MAX_FILE_BYTES;
    esb_reason_t reason = ESB_REASON_BAD_ITEM;
    if (!vc || !presentation) return ESB_ACTION_NONE;
    if (sess_is(s, vc, presentation)) return ESB_ACTION_NONE;
    sess_start(s, vc, presentation, 0, session_gen);
    if ((ready_flags & ISWS_READY_FLAG_SHARE) == 0u || session_gen == 0)
        return sess_finish(s, ESB_REASON_NO_PRESENTER, ESB_ACTION_CANCEL);
    if (!out_req || !inputs || input_count == 0)
        return sess_finish(s, ESB_REASON_BAD_ITEM, ESB_ACTION_CANCEL);

    esb_memzero(out_req, sizeof(*out_req));
    s->item_count = ESB_MAX_ITEMS; /* staging may begin: enable cleanup */
    esb_cleanup_request_dir(s->request_id);
    for (size_t i = 0; i < input_count; i++) {
        const esb_share_input_t *in = &inputs[i];
        int ok = 0;
        if (in->type == ESB_IN_OTHER) continue;
        if (!in->s) goto refuse;
        if (in->len == 0 && in->type != ESB_IN_FILE_PATH) continue; /* @"" like iOS */
        switch (in->type) {
        case ESB_IN_TEXT:
            ok = share_push_text(out_req, in->s, in->len);
            break;
        case ESB_IN_URL:
            if (esb_iprefix(in->s, in->len, "file:")) {
                if (!esb_file_url_to_path(in->s, in->len, path, sizeof(path))) {
                    reason = ESB_REASON_BAD_SOURCE;
                    goto refuse;
                }
                ok = share_push_file(out_req, s->request_id, path, &budget, &reason);
            } else if (esb_share_url_valid(in->s, in->len)) {
                ok = share_push(out_req, ESB_SHARE_KIND_URL, in->s, in->len);
            } else if ((esb_iprefix(in->s, in->len, "http://") ||
                        esb_iprefix(in->s, in->len, "https://")) &&
                       esb_has_non_ascii(in->s, in->len)) {
                /* Non-ASCII/IDN link the strict URL kind rejects: share as text. */
                ok = share_push_text(out_req, in->s, in->len);
            }
            break;
        case ESB_IN_FILE_PATH:
            ok = share_push_file(out_req, s->request_id, in->s, &budget, &reason);
            break;
        default:
            ok = 0;
            break;
        }
        if (!ok) goto refuse;
    }
    if (out_req->item_count == 0) goto refuse;
    out_req->request_id = s->request_id;
    out_req->flags = 0;
    s->item_count = out_req->item_count;
    s->sent = 1;
    return ESB_ACTION_SEND;

refuse:
    esb_memzero(out_req, sizeof(*out_req));
    return sess_finish(s, reason, ESB_ACTION_CANCEL);
}

esb_action_t esb_share_send_failed(void *vc, void *presentation) {
    return sess_send_failed(&g_share, vc, presentation);
}

esb_action_t esb_share_sync(void *vc, void *presentation, int still_presented,
                            uint64_t session_gen) {
    return sess_sync(&g_share, vc, presentation, still_presented, session_gen);
}

esb_action_t esb_share_handle_result(const esb_share_result_t *r, void *vc,
                                     void *presentation, uint64_t session_gen) {
    esb_session_t *s = &g_share;
    if (!r || r->request_id == 0) return ESB_ACTION_NONE;
    if (!sess_is(s, vc, presentation) || !s->sent || s->finished ||
        r->request_id != s->request_id) {
        sess_drop_stale(s, r->request_id);
        return ESB_ACTION_NONE;
    }
    if (s->presenter_epoch != 0 && session_gen != s->presenter_epoch)
        return sess_finish(s, ESB_REASON_PRESENTER_LOST, ESB_ACTION_CANCEL);
    if (r->status == ESB_STATUS_OK) return sess_finish(s, ESB_REASON_DONE, ESB_ACTION_COMPLETE);
    if (r->status == ESB_STATUS_CANCELLED)
        return sess_finish(s, ESB_REASON_CANCELLED, ESB_ACTION_CANCEL);
    return sess_finish(s, ESB_REASON_ANDROID_ERROR, ESB_ACTION_CANCEL);
}

int esb_share_mark_local_cancel(void *vc, void *presentation) {
    return sess_mark_local_cancel(&g_share, vc, presentation);
}

#endif /* !ESB_CODEC_ONLY */
