/*
 * audiosession.c: in-process com.apple.audio.AudioSession service (083).
 *
 * AudioSession.framework (23G90) reaches its server through an
 * NSXPCConnection to "com.apple.audio.AudioSession" whose remote
 * interface is SessionManagerXPCProtocol. The NSXPC payload is the
 * Foundation bplist17 stream (_NSXPCSerialization*), carried as the
 * "root" data value of the XPC dictionary:
 *
 *   request: "bplist17" [ selector, method-type, [ args ] ]
 *   reply:   "bplist17" [ null, reply-block-type, [ reply args ] ]
 *
 * Markers (all multi-byte values little endian):
 *   0x1N int (N = 1/2/4/8 bytes)   0x22/0x23 float/double
 *   0x4N data   0x6N UTF-16 string   0x7N ASCII string incl. NUL
 *   (N = 0xf: an int marker follows with the length)
 *   0x8N reference (N-byte absolute offset of an earlier marker)
 *   0xa0/0xd0 array/dictionary + u64 index of the container's last byte
 *   0xb0 true   0xc0 false   0xe0 null
 *
 * Objects other than NSString/NSNumber/NSData are dictionaries with a
 * "$class" key followed by their keyed fields; NSDictionary carries
 * "NS.keys"/"NS.objects" arrays and NSError "NSCode"/"NSDomain".
 * Reply arguments are written in the order of the reply block type the
 * client sent in "replysig", so every reply has exactly the arguments
 * the client decodes.
 *
 * Freestanding C. No libc. No em dashes are used in this file.
 */
#include "audiosession.h"
#include "lsk_klock.h"
#include "linux.h"

/* ------------------------------------------------------------------ */
/* Freestanding helpers.                                               */
/* ------------------------------------------------------------------ */

static uint32_t as_strlen(const char *s) {
    uint32_t n = 0;
    if (s == NULL) return 0;
    while (s[n] != '\0') n++;
    return n;
}

static int as_streq(const char *a, const char *b) {
    if (a == NULL || b == NULL) return 0;
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int as_has_prefix(const char *s, const char *prefix) {
    while (*prefix != '\0') {
        if (*s != *prefix) return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void as_strcpy(char *dst, uint32_t cap, const char *src) {
    uint32_t i = 0;
    if (cap == 0) return;
    while (src != NULL && src[i] != '\0' && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void as_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static uint64_t as_rd_le(const uint8_t *p, uint32_t n) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++) v |= ((uint64_t)p[i]) << (8u * i);
    return v;
}

static void as_wr_le(uint8_t *p, uint64_t v, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8u * i));
}

static double as_u64_to_double(uint64_t bits) {
    double d;
    as_memcpy(&d, &bits, 8);
    return d;
}

static uint64_t as_double_bits(double d) {
    uint64_t bits;
    as_memcpy(&bits, &d, 8);
    return bits;
}

/* Trace output (IOSWINE_AUDIOSESSION_TRACE=1). */
static int g_as_trace = -1;

static int as_trace_on(void) {
    if (g_as_trace < 0) {
        const char *v = lsk_getenv(AUDIOSESSION_ENV_TRACE);
        g_as_trace = (v != NULL && v[0] == '1') ? 1 : 0;
    }
    return g_as_trace;
}

static void as_puts(const char *s) {
    sys_write(2, s, as_strlen(s));
}

static void as_puthex(uint64_t v) {
    char buf[19];
    int i = 18;
    buf[i--] = '\0';
    if (v == 0) buf[i--] = '0';
    while (v != 0 && i >= 2) {
        uint32_t d = (uint32_t)(v & 0xfu);
        buf[i--] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    }
    buf[i--] = 'x';
    buf[i] = '0';
    as_puts(&buf[i]);
}

static void as_putint(int64_t v) {
    char buf[24];
    int i = 23;
    uint64_t u = (v < 0) ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    buf[i--] = '\0';
    if (u == 0) buf[i--] = '0';
    while (u != 0 && i > 0) {
        buf[i--] = (char)('0' + (u % 10u));
        u /= 10u;
    }
    if (v < 0) buf[i--] = '-';
    as_puts(&buf[i + 1]);
}

/* ------------------------------------------------------------------ */
/* bplist17 reader.                                                    */
/* ------------------------------------------------------------------ */

#define BP_MAGIC      "bplist17"
#define BP_MAGIC_LEN  8u
#define BP_MAX_REF_DEPTH 4

enum {
    BPV_INT = 1,
    BPV_REAL,
    BPV_DATA,
    BPV_ASCII,
    BPV_UTF16,
    BPV_ARRAY,
    BPV_DICT,
    BPV_TRUE,
    BPV_FALSE,
    BPV_NULL
};

typedef struct {
    const uint8_t *buf;
    uint32_t len;
} bp_reader;

typedef struct {
    int kind;
    uint32_t next;       /* offset just past this value where it was read */
    uint64_t u;          /* BPV_INT raw value */
    double d;            /* BPV_REAL */
    const uint8_t *s;    /* string / data bytes */
    uint32_t slen;       /* ASCII/data: bytes (no trailing NUL); UTF-16: units */
    uint32_t first;      /* container: offset of the first item */
    uint32_t last;       /* container: index of the last byte */
} bp_val;

static int bp_int_at(const bp_reader *r, uint32_t off, uint64_t *out,
                     uint32_t *next) {
    uint8_t tag;
    uint32_t n;
    if (off >= r->len) return -1;
    tag = r->buf[off];
    if ((tag & 0xf0u) != 0x10u) return -1;
    n = tag & 0x0fu;
    if (n != 1 && n != 2 && n != 4 && n != 8) return -1;
    if ((uint64_t)off + 1u + n > r->len) return -1;
    *out = as_rd_le(r->buf + off + 1, n);
    *next = off + 1u + n;
    return 0;
}

static int bp_read(const bp_reader *r, uint32_t off, bp_val *v, int depth) {
    uint8_t tag, hi, lo;
    if (off >= r->len) return -1;
    tag = r->buf[off];
    hi = (uint8_t)(tag >> 4);
    lo = (uint8_t)(tag & 0x0fu);
    v->kind = 0;
    v->u = 0;
    v->d = 0.0;
    v->s = NULL;
    v->slen = 0;
    v->first = 0;
    v->last = 0;
    switch (hi) {
    case 0x1:
        if (bp_int_at(r, off, &v->u, &v->next) != 0) return -1;
        v->kind = BPV_INT;
        return 0;
    case 0x2:
        if (lo == 2) {
            uint32_t bits;
            float f;
            if ((uint64_t)off + 5u > r->len) return -1;
            bits = (uint32_t)as_rd_le(r->buf + off + 1, 4);
            as_memcpy(&f, &bits, 4);
            v->d = (double)f;
            v->next = off + 5u;
        } else if (lo == 3) {
            if ((uint64_t)off + 9u > r->len) return -1;
            v->d = as_u64_to_double(as_rd_le(r->buf + off + 1, 8));
            v->next = off + 9u;
        } else {
            return -1;
        }
        v->kind = BPV_REAL;
        return 0;
    case 0x4:
    case 0x5:
    case 0x6:
    case 0x7: {
        uint64_t count = lo;
        uint32_t start = off + 1u;
        uint64_t bytes;
        if (lo == 0x0f) {
            if (bp_int_at(r, off + 1u, &count, &start) != 0) return -1;
        }
        if (count > r->len) return -1;
        bytes = (hi == 0x6) ? count * 2u : count;
        if ((uint64_t)start + bytes > r->len) return -1;
        v->s = r->buf + start;
        v->slen = (uint32_t)count;
        v->next = start + (uint32_t)bytes;
        if (hi == 0x4) {
            v->kind = BPV_DATA;
        } else if (hi == 0x6) {
            v->kind = BPV_UTF16;
        } else {
            v->kind = BPV_ASCII;
            /* 0x7N strings count their terminating NUL. */
            if (hi == 0x7 && v->slen > 0 && v->s[v->slen - 1] == '\0')
                v->slen--;
        }
        return 0;
    }
    case 0x8: {
        uint64_t target;
        uint32_t n = lo;
        uint32_t after;
        if (n != 1 && n != 2 && n != 4 && n != 8) return -1;
        if ((uint64_t)off + 1u + n > r->len) return -1;
        if (depth >= BP_MAX_REF_DEPTH) return -1;
        target = as_rd_le(r->buf + off + 1, n);
        /* References only point back at an earlier marker. */
        if (target >= off) return -1;
        after = off + 1u + n;
        if (bp_read(r, (uint32_t)target, v, depth + 1) != 0) return -1;
        v->next = after;
        return 0;
    }
    case 0xa:
    case 0xd: {
        uint64_t last;
        if (lo != 0) return -1;
        if ((uint64_t)off + 9u > r->len) return -1;
        last = as_rd_le(r->buf + off + 1, 8);
        if (last < (uint64_t)off + 8u || last >= r->len) return -1;
        v->kind = (hi == 0xa) ? BPV_ARRAY : BPV_DICT;
        v->first = off + 9u;
        v->last = (uint32_t)last;
        v->next = (uint32_t)last + 1u;
        return 0;
    }
    case 0xb:
    case 0xc:
    case 0xe:
        if (lo != 0) return -1;
        v->kind = (hi == 0xb) ? BPV_TRUE : (hi == 0xc) ? BPV_FALSE : BPV_NULL;
        v->next = off + 1u;
        return 0;
    default:
        return -1;
    }
}

/* Container iteration: *cursor starts at c->first. Returns 1 with *out
 * set, 0 at the end, -1 on a malformed item. */
static int bp_next(const bp_reader *r, const bp_val *c, uint32_t *cursor,
                   bp_val *out) {
    if (*cursor > c->last) return 0;
    if (bp_read(r, *cursor, out, 0) != 0) return -1;
    if (out->next > c->last + 1u || out->next <= *cursor) return -1;
    *cursor = out->next;
    return 1;
}

static int bp_is_string(const bp_val *v) {
    return v->kind == BPV_ASCII || v->kind == BPV_UTF16;
}

static uint32_t bp_char_at(const bp_val *v, uint32_t i) {
    if (v->kind == BPV_UTF16)
        return (uint32_t)v->s[2u * i] | ((uint32_t)v->s[2u * i + 1u] << 8);
    return v->s[i];
}

static int bp_str_eq(const bp_val *v, const char *s) {
    uint32_t n = as_strlen(s);
    if (!bp_is_string(v) || v->slen != n) return 0;
    for (uint32_t i = 0; i < n; i++) {
        if (bp_char_at(v, i) != (uint8_t)s[i]) return 0;
    }
    return 1;
}

static int bp_str_contains(const bp_val *v, const char *needle) {
    uint32_t n = as_strlen(needle);
    if (!bp_is_string(v) || n == 0 || v->slen < n) return 0;
    for (uint32_t i = 0; i + n <= v->slen; i++) {
        uint32_t j = 0;
        while (j < n && bp_char_at(v, i + j) == (uint8_t)needle[j]) j++;
        if (j == n) return 1;
    }
    return 0;
}

/* Copy a string value as 7-bit ASCII. Returns 0, or -1 if it does not
 * fit or holds a non-ASCII character or a NUL. */
static int bp_str_copy(const bp_val *v, char *dst, uint32_t cap) {
    if (!bp_is_string(v) || v->slen + 1u > cap) return -1;
    for (uint32_t i = 0; i < v->slen; i++) {
        uint32_t c = bp_char_at(v, i);
        if (c == 0 || c > 0x7f) return -1;
        dst[i] = (char)c;
    }
    dst[v->slen] = '\0';
    return 0;
}

/* Keyed lookup in an object dictionary (key/value pairs). */
static int bp_dict_get(const bp_reader *r, const bp_val *dict, const char *key,
                       bp_val *out) {
    uint32_t cur;
    bp_val k;
    int rc;
    if (dict->kind != BPV_DICT) return -1;
    cur = dict->first;
    for (;;) {
        rc = bp_next(r, dict, &cur, &k);
        if (rc <= 0) return -1;
        rc = bp_next(r, dict, &cur, out);
        if (rc <= 0) return -1;
        if (bp_str_eq(&k, key)) return 0;
    }
}

/* An encoded NSDictionary: {"$class": "...Dictionary...", "NS.keys": [..],
 * "NS.objects": [..]}. Fills the two arrays. */
static int bp_nsdict(const bp_reader *r, const bp_val *obj, bp_val *keys,
                     bp_val *objs) {
    bp_val cls;
    if (obj->kind != BPV_DICT) return -1;
    if (bp_dict_get(r, obj, "$class", &cls) != 0) return -1;
    if (!bp_str_contains(&cls, "Dictionary")) return -1;
    if (bp_dict_get(r, obj, "NS.keys", keys) != 0 || keys->kind != BPV_ARRAY)
        return -1;
    if (bp_dict_get(r, obj, "NS.objects", objs) != 0 || objs->kind != BPV_ARRAY)
        return -1;
    return 0;
}

/* An encoded NSArray: {"$class": "...Array...", "NS.objects": [..]}. A
 * bare array container is accepted too. */
static int bp_nsarray(const bp_reader *r, const bp_val *obj, bp_val *items) {
    bp_val cls;
    if (obj->kind == BPV_ARRAY) {
        *items = *obj;
        return 0;
    }
    if (obj->kind != BPV_DICT) return -1;
    if (bp_dict_get(r, obj, "$class", &cls) != 0) return -1;
    if (!bp_str_contains(&cls, "Array")) return -1;
    if (bp_dict_get(r, obj, "NS.objects", items) != 0 || items->kind != BPV_ARRAY)
        return -1;
    return 0;
}

static int bp_as_i64(const bp_val *v, int64_t *out) {
    if (v->kind == BPV_INT) {
        *out = (int64_t)v->u;
        return 0;
    }
    if (v->kind == BPV_TRUE || v->kind == BPV_FALSE) {
        *out = (v->kind == BPV_TRUE) ? 1 : 0;
        return 0;
    }
    if (v->kind == BPV_REAL) {
        if (!(v->d >= -9.0e18 && v->d <= 9.0e18)) return -1;
        *out = (int64_t)v->d;
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* bplist17 writer.                                                    */
/* ------------------------------------------------------------------ */

#define BP_MAX_DEPTH 12

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
    int err;
    uint32_t stack[BP_MAX_DEPTH];
    uint32_t depth;
} bp_writer;

static void bw_init(bp_writer *w, uint8_t *buf, uint32_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0;
    w->err = 0;
    w->depth = 0;
    if (cap < BP_MAGIC_LEN) {
        w->err = 1;
        return;
    }
    as_memcpy(buf, BP_MAGIC, BP_MAGIC_LEN);
    w->len = BP_MAGIC_LEN;
}

static uint8_t *bw_reserve(bp_writer *w, uint32_t n) {
    uint8_t *p;
    if (w->err || n > w->cap - w->len) {
        w->err = 1;
        return NULL;
    }
    p = w->buf + w->len;
    w->len += n;
    return p;
}

static void bw_byte(bp_writer *w, uint8_t b) {
    uint8_t *p = bw_reserve(w, 1);
    if (p != NULL) p[0] = b;
}

/* _NSXPCSerializationAddInteger: the width is chosen on the unsigned
 * value, so negative values always take 8 bytes. */
static void bw_int(bp_writer *w, uint64_t v) {
    uint32_t n = (v < 0x100u) ? 1u : (v < 0x10000u) ? 2u
               : (v <= 0xffffffffu) ? 4u : 8u;
    uint8_t *p = bw_reserve(w, 1u + n);
    if (p == NULL) return;
    p[0] = (uint8_t)(0x10u | n);
    as_wr_le(p + 1, v, n);
}

static void bw_double(bp_writer *w, double d) {
    uint8_t *p = bw_reserve(w, 9);
    if (p == NULL) return;
    p[0] = 0x23;
    as_wr_le(p + 1, as_double_bits(d), 8);
}

static void bw_bool(bp_writer *w, int b) {
    bw_byte(w, b ? 0xb0 : 0xc0);
}

static void bw_null(bp_writer *w) {
    bw_byte(w, 0xe0);
}

static void bw_len_marker(bp_writer *w, uint8_t type, uint32_t count) {
    if (count < 15u) {
        bw_byte(w, (uint8_t)(type | count));
    } else {
        bw_byte(w, (uint8_t)(type | 0x0fu));
        bw_int(w, count);
    }
}

/* _NSXPCSerializationAddASCIIString: 0x7N, the count and the bytes
 * include the terminating NUL. Used for selectors, method types, keys
 * and class names. */
static uint32_t bw_ascii_at(bp_writer *w, const char *s) {
    uint32_t at = w->len;
    uint32_t n = as_strlen(s) + 1u;
    uint8_t *p;
    bw_len_marker(w, 0x70, n);
    p = bw_reserve(w, n);
    if (p != NULL) as_memcpy(p, s, n);
    return at;
}

static void bw_ascii(bp_writer *w, const char *s) {
    (void)bw_ascii_at(w, s);
}

/* NSString objects (_encodeObject: calls AddString with ASCII disabled):
 * 0x6N + UTF-16LE code units. */
static uint32_t bw_nsstring_at(bp_writer *w, const char *s) {
    uint32_t at = w->len;
    uint32_t n = as_strlen(s);
    uint8_t *p;
    bw_len_marker(w, 0x60, n);
    p = bw_reserve(w, 2u * n);
    if (p == NULL) return at;
    for (uint32_t i = 0; i < n; i++) {
        p[2u * i] = (uint8_t)s[i];
        p[2u * i + 1u] = 0;
    }
    return at;
}

static void bw_nsstring(bp_writer *w, const char *s) {
    (void)bw_nsstring_at(w, s);
}

/* 0x8N back-reference to an earlier marker at byte offset `off`. */
static void bw_ref(bp_writer *w, uint32_t off) {
    uint32_t n = (off < 0x100u) ? 1u : (off < 0x10000u) ? 2u : 4u;
    uint8_t *p = bw_reserve(w, 1u + n);
    if (p == NULL) return;
    p[0] = (uint8_t)(0x80u | n);
    as_wr_le(p + 1, off, n);
}

static void bw_begin(bp_writer *w, uint8_t marker) {
    uint8_t *p;
    if (w->depth >= BP_MAX_DEPTH) {
        w->err = 1;
        return;
    }
    p = bw_reserve(w, 9);
    if (p == NULL) return;
    p[0] = marker;
    as_wr_le(p + 1, 0, 8);
    w->stack[w->depth++] = (uint32_t)(p + 1 - w->buf);
}

/* _NSXPCSerializationEndArrayWrite: the u64 after the marker holds the
 * index of the container's last byte. */
static void bw_end(bp_writer *w) {
    if (w->err) return;
    if (w->depth == 0) {
        w->err = 1;
        return;
    }
    w->depth--;
    as_wr_le(w->buf + w->stack[w->depth], (uint64_t)(w->len - 1u), 8);
}

static void bw_nserror(bp_writer *w, int64_t code, const char *domain) {
    bw_begin(w, 0xd0);
    bw_ascii(w, "$class");
    bw_ascii(w, "NSError");
    bw_ascii(w, "NSCode");
    bw_int(w, (uint64_t)code);
    bw_ascii(w, "NSDomain");
    bw_nsstring(w, domain);
    bw_end(w);
}

/* ------------------------------------------------------------------ */
/* Session state.                                                      */
/* ------------------------------------------------------------------ */

#define AS_MAX_EXTRA 16
#define AS_SESSION_ID_BASE 0x1a5e0000u
#define AS_CLIENT_ID_BASE  0x0a110000u
#define AS_MIN_RATE 8000.0
#define AS_MAX_RATE 192000.0
#define AS_MAX_IO_DURATION 0.5
#define AS_MIN_IO_FRAMES 32u
#define AS_MAX_IO_FRAMES 4096u

enum { ASX_INT = 1, ASX_DOUBLE, ASX_BOOL, ASX_STRING, ASX_NULL, ASX_OPAQUE };

typedef struct {
    char key[AUDIOSESSION_NAME_MAX];
    int kind;
    int64_t i;
    double d;
    char s[AUDIOSESSION_NAME_MAX];
} as_extra;

typedef struct {
    int in_use;
    audiosession_info_t info;
    uint32_t preferred_input_channels;
    double input_gain;
    char override_route[AUDIOSESSION_NAME_MAX];
    as_extra extra[AS_MAX_EXTRA];
    uint32_t nextra;
} as_session;

static as_session g_sessions[AUDIOSESSION_MAX_SESSIONS];
static uint32_t g_next_session_seq = 1;
static uint32_t g_next_client_seq = 1;
static volatile uint32_t g_as_lock = 0;

static void as_lock(void) {
    lsk_kenter();
    while (__atomic_exchange_n(&g_as_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
    }
}

static void as_unlock(void) {
    __atomic_store_n(&g_as_lock, 0u, __ATOMIC_RELEASE);
    lsk_kexit();
}

static void as_session_defaults(as_session *s, uint32_t id, uint32_t type,
                                uint32_t source) {
    audiosession_info_t *in = &s->info;
    s->in_use = 1;
    s->nextra = 0;
    in->session_id = id;
    in->session_type = type;
    in->source_session_id = source ? source : id;
    in->is_primary = (type == AUDIOSESSION_TYPE_PRIMARY);
    in->active = 0;
    in->activations = 0;
    in->deactivations = 0;
    as_strcpy(in->category, sizeof(in->category), "SoloAmbientSound");
    as_strcpy(in->mode, sizeof(in->mode), "Default");
    in->route_sharing_policy = 0;
    in->interruption_style = 0;
    in->preferred_sample_rate = AUDIOSESSION_HW_SAMPLE_RATE;
    in->preferred_io_buffer_duration = AUDIOSESSION_DEFAULT_IO_DURATION;
    in->preferred_output_channels = AUDIOSESSION_HW_OUTPUT_CHANNELS;
    s->preferred_input_channels = AUDIOSESSION_HW_INPUT_CHANNELS;
    s->input_gain = 1.0;
    s->override_route[0] = '\0';
}

static as_session *as_find(uint32_t id) {
    if (id == 0) return NULL;
    for (uint32_t i = 0; i < AUDIOSESSION_MAX_SESSIONS; i++) {
        if (g_sessions[i].in_use && g_sessions[i].info.session_id == id)
            return &g_sessions[i];
    }
    return NULL;
}

static as_session *as_find_primary(void) {
    for (uint32_t i = 0; i < AUDIOSESSION_MAX_SESSIONS; i++) {
        if (g_sessions[i].in_use && g_sessions[i].info.is_primary)
            return &g_sessions[i];
    }
    return NULL;
}

static as_session *as_create(uint32_t type, uint32_t source) {
    if (type == AUDIOSESSION_TYPE_PRIMARY) {
        as_session *p = as_find_primary();
        if (p != NULL) return p;
    }
    for (uint32_t i = 0; i < AUDIOSESSION_MAX_SESSIONS; i++) {
        if (!g_sessions[i].in_use) {
            uint32_t id = AS_SESSION_ID_BASE + g_next_session_seq++;
            as_session_defaults(&g_sessions[i], id, type, source);
            return &g_sessions[i];
        }
    }
    return NULL;
}

static uint32_t as_io_frames(const as_session *s) {
    double f = s->info.preferred_io_buffer_duration * AUDIOSESSION_HW_SAMPLE_RATE;
    uint32_t frames;
    if (!(f > 0.0)) return AUDIOSESSION_DEFAULT_IO_FRAMES;
    if (f > (double)AS_MAX_IO_FRAMES) return AS_MAX_IO_FRAMES;
    frames = (uint32_t)(f + 0.5);
    if (frames < AS_MIN_IO_FRAMES) frames = AS_MIN_IO_FRAMES;
    return frames;
}

void audiosession_reset(void) {
    as_lock();
    for (uint32_t i = 0; i < AUDIOSESSION_MAX_SESSIONS; i++) {
        g_sessions[i].in_use = 0;
        g_sessions[i].nextra = 0;
    }
    g_next_session_seq = 1;
    g_next_client_seq = 1;
    as_unlock();
}

int audiosession_get_info(uint32_t session_id, audiosession_info_t *out) {
    as_session *s;
    int rc = -1;
    if (out == NULL) return -1;
    as_lock();
    s = as_find(session_id);
    if (s != NULL) {
        as_memcpy(out, &s->info, (uint32_t)sizeof(*out));
        rc = 0;
    }
    as_unlock();
    return rc;
}

uint32_t audiosession_session_count(void) {
    uint32_t n = 0;
    as_lock();
    for (uint32_t i = 0; i < AUDIOSESSION_MAX_SESSIONS; i++) {
        if (g_sessions[i].in_use) n++;
    }
    as_unlock();
    return n;
}

/* ------------------------------------------------------------------ */
/* Category / mode names.                                              */
/* ------------------------------------------------------------------ */

static const char *const k_mx_categories[] = {
    "AmbientSound", "SoloAmbientSound", "MediaPlayback", "Record",
    "PlayAndRecord", "AudioProcessing", "Multi", "VoiceOver",
    "VoiceCommand", "VoiceCommandThatMixes", "RingtonePreview", "Ringtone",
    "SystemSoundsAndHaptics", "MediaPlaybackNoSpeaker", "Alarm",
    "PhoneCall", "LiveAudio",
};

static const struct {
    const char *avas;
    const char *mx;
} k_avas_categories[] = {
    { "AVAudioSessionCategoryAmbient", "AmbientSound" },
    { "AVAudioSessionCategorySoloAmbient", "SoloAmbientSound" },
    { "AVAudioSessionCategoryPlayback", "MediaPlayback" },
    { "AVAudioSessionCategoryRecord", "Record" },
    { "AVAudioSessionCategoryPlayAndRecord", "PlayAndRecord" },
    { "AVAudioSessionCategoryAudioProcessing", "AudioProcessing" },
    { "AVAudioSessionCategoryMultiRoute", "Multi" },
};

static const char *const k_mx_modes[] = {
    "Default", "VoiceChat", "VideoChat", "GameChat", "VideoRecording",
    "Measurement", "MoviePlayback", "SpokenAudio", "VoicePrompt",
    "VoiceMessages", "SpeechRecognition", "SpatialRecording",
    "RemoteVoiceChat", "LowLatency", "Raw",
};

#define AS_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Map a category name (MX or AVAS spelling) to its MX name. */
static const char *as_category_mx(const char *name) {
    for (uint32_t i = 0; i < AS_COUNT(k_mx_categories); i++) {
        if (as_streq(name, k_mx_categories[i])) return k_mx_categories[i];
    }
    for (uint32_t i = 0; i < AS_COUNT(k_avas_categories); i++) {
        if (as_streq(name, k_avas_categories[i].avas))
            return k_avas_categories[i].mx;
    }
    return NULL;
}

static const char *as_mode_mx(const char *name) {
    const char *base = name;
    if (as_has_prefix(name, "AVAudioSessionMode")) base = name + 18;
    for (uint32_t i = 0; i < AS_COUNT(k_mx_modes); i++) {
        if (as_streq(base, k_mx_modes[i])) return k_mx_modes[i];
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Properties.                                                         */
/* ------------------------------------------------------------------ */

enum {
    ASP_CATEGORY = 1,
    ASP_MODE,
    ASP_ROUTE_SHARING,
    ASP_INTERRUPTION_STYLE,
    ASP_IS_ACTIVE,
    ASP_MAX_OUT_CH,
    ASP_MAX_IN_CH,
    ASP_CUR_OUT_CH,
    ASP_CUR_IN_CH,
    ASP_CUR_OUT_RATE,
    ASP_CUR_IN_RATE,
    ASP_CUR_HW_RATE,
    ASP_PREF_RATE,
    ASP_PREF_IO_DUR,
    ASP_PREF_IO_FRAMES,
    ASP_OUT_BUF_FRAMES,
    ASP_IN_BUF_FRAMES,
    ASP_IO_DURATION,
    ASP_PREF_OUT_CH,
    ASP_PREF_IN_CH,
    ASP_USER_VOLUME,
    ASP_OUT_LATENCY,
    ASP_IN_LATENCY,
    ASP_INPUT_AVAILABLE,
    ASP_INPUT_GAIN,
    ASP_INPUT_GAIN_SETTABLE,
    ASP_SECONDARY_SILENCED,
    ASP_OVERRIDE_ROUTE,
    ASP_CURRENT_ROUTE,
    ASP_AVAILABLE_INPUTS
};

/* Reported route latencies (seconds): one Android AAudio burst plus the
 * mixer period, close to a phone speaker route. AVPlayer subtracts the
 * output latency for A/V sync, so it must not read back as nil/0. */
#define AS_OUTPUT_LATENCY 0.02
#define AS_INPUT_LATENCY  0.01

/* MX names are the kMXSessionProperty_* string values verified in the
 * 23G90 MediaExperience cache image; the lower-case spellings are the
 * AVAudioSession property names used with MXProperty:NO. */
static const struct {
    const char *name;
    int id;
} k_props[] = {
    { "AudioCategory", ASP_CATEGORY },
    { "category", ASP_CATEGORY },
    { "AudioMode", ASP_MODE },
    { "mode", ASP_MODE },
    { "RouteSharingPolicy", ASP_ROUTE_SHARING },
    { "routeSharingPolicy", ASP_ROUTE_SHARING },
    { "InterruptionStyle", ASP_INTERRUPTION_STYLE },
    { "IsActive", ASP_IS_ACTIVE },
    { "MaximumNumberOfOutputChannels", ASP_MAX_OUT_CH },
    { "maximumOutputNumberOfChannels", ASP_MAX_OUT_CH },
    { "MaximumNumberOfInputChannels", ASP_MAX_IN_CH },
    { "maximumInputNumberOfChannels", ASP_MAX_IN_CH },
    { "CurrentAudioHardwareOutputNumberChannels", ASP_CUR_OUT_CH },
    { "outputNumberOfChannels", ASP_CUR_OUT_CH },
    { "currentHardwareOutputNumberOfChannels", ASP_CUR_OUT_CH },
    { "CurrentAudioHardwareInputNumberChannels", ASP_CUR_IN_CH },
    { "inputNumberOfChannels", ASP_CUR_IN_CH },
    { "currentHardwareInputNumberOfChannels", ASP_CUR_IN_CH },
    { "CurrentOutputSampleRate", ASP_CUR_OUT_RATE },
    { "outputSampleRate", ASP_CUR_OUT_RATE },
    { "sampleRate", ASP_CUR_OUT_RATE },
    { "CurrentInputSampleRate", ASP_CUR_IN_RATE },
    { "inputSampleRate", ASP_CUR_IN_RATE },
    { "CurrentAudioHardwareSampleRate", ASP_CUR_HW_RATE },
    { "currentHardwareSampleRate", ASP_CUR_HW_RATE },
    { "PreferredOutputSampleRate", ASP_PREF_RATE },
    { "PreferredInputSampleRate", ASP_PREF_RATE },
    { "preferredSampleRate", ASP_PREF_RATE },
    { "preferredHardwareSampleRate", ASP_PREF_RATE },
    { "PreferredAudioHardwareIOBufferFrameDuration", ASP_PREF_IO_DUR },
    { "preferredIOBufferDuration", ASP_PREF_IO_DUR },
    { "PreferredAudioHardwareIOBufferFrames", ASP_PREF_IO_FRAMES },
    { "preferredIOBufferFrameSize", ASP_PREF_IO_FRAMES },
    { "CurrentOutputDeviceBufferSize", ASP_OUT_BUF_FRAMES },
    { "IOBufferFrameSize", ASP_OUT_BUF_FRAMES },
    { "CurrentInputDeviceBufferSize", ASP_IN_BUF_FRAMES },
    { "IOBufferDuration", ASP_IO_DURATION },
    { "PreferredNumberOfOutputChannels", ASP_PREF_OUT_CH },
    { "preferredOutputNumberOfChannels", ASP_PREF_OUT_CH },
    { "PreferredNumberOfInputChannels", ASP_PREF_IN_CH },
    { "preferredInputNumberOfChannels", ASP_PREF_IN_CH },
    { "UserVolume", ASP_USER_VOLUME },
    { "outputVolume", ASP_USER_VOLUME },
    { "CurrentOutputLatency", ASP_OUT_LATENCY },
    { "outputLatency", ASP_OUT_LATENCY },
    { "CurrentInputLatency", ASP_IN_LATENCY },
    { "inputLatency", ASP_IN_LATENCY },
    { "SystemHasAudioInputDevice", ASP_INPUT_AVAILABLE },
    { "isInputAvailable", ASP_INPUT_AVAILABLE },
    { "inputAvailable", ASP_INPUT_AVAILABLE },
    { "InputGainScalar", ASP_INPUT_GAIN },
    { "inputGain", ASP_INPUT_GAIN },
    { "InputGainAvailable", ASP_INPUT_GAIN_SETTABLE },
    { "isInputGainSettable", ASP_INPUT_GAIN_SETTABLE },
    { "SomeOtherNonAmbientAudioCategoryClientIsPlaying", ASP_SECONDARY_SILENCED },
    { "secondaryAudioShouldBeSilencedHint", ASP_SECONDARY_SILENCED },
    { "OverrideRoute", ASP_OVERRIDE_ROUTE },
    { "AS_DetailedActiveAudioRoute", ASP_CURRENT_ROUTE },
    { "currentRoute", ASP_CURRENT_ROUTE },
    { "SelectableInputs", ASP_AVAILABLE_INPUTS },
    { "availableInputs", ASP_AVAILABLE_INPUTS },
};

static int as_prop_id(const char *name) {
    for (uint32_t i = 0; i < AS_COUNT(k_props); i++) {
        if (as_streq(name, k_props[i].name)) return k_props[i].id;
    }
    return 0;
}

/* A property value ready for encoding as an NSNumber/NSString. */
enum { ASO_NONE = 0, ASO_INT, ASO_DOUBLE, ASO_BOOL, ASO_STRING };

typedef struct {
    int kind;
    int64_t i;
    double d;
    char s[AUDIOSESSION_NAME_MAX];
} as_obj;

static as_extra *as_extra_find(as_session *s, const char *key) {
    for (uint32_t i = 0; i < s->nextra; i++) {
        if (as_streq(s->extra[i].key, key)) return &s->extra[i];
    }
    return NULL;
}

/* Value of property name for session s. Returns 0, or -1 if unknown. */
static int as_get_prop(as_session *s, const char *name, as_obj *o) {
    const audiosession_info_t *in = &s->info;
    o->kind = ASO_NONE;
    o->i = 0;
    o->d = 0.0;
    o->s[0] = '\0';
    switch (as_prop_id(name)) {
    case ASP_CATEGORY:
        o->kind = ASO_STRING;
        as_strcpy(o->s, sizeof(o->s), in->category);
        return 0;
    case ASP_MODE:
        o->kind = ASO_STRING;
        as_strcpy(o->s, sizeof(o->s), in->mode);
        return 0;
    case ASP_ROUTE_SHARING:
        o->kind = ASO_INT;
        o->i = in->route_sharing_policy;
        return 0;
    case ASP_INTERRUPTION_STYLE:
        o->kind = ASO_INT;
        o->i = in->interruption_style;
        return 0;
    case ASP_IS_ACTIVE:
        o->kind = ASO_BOOL;
        o->i = in->active ? 1 : 0;
        return 0;
    case ASP_MAX_OUT_CH:
    case ASP_CUR_OUT_CH:
        o->kind = ASO_INT;
        o->i = AUDIOSESSION_HW_OUTPUT_CHANNELS;
        return 0;
    case ASP_MAX_IN_CH:
    case ASP_CUR_IN_CH:
        o->kind = ASO_INT;
        o->i = AUDIOSESSION_HW_INPUT_CHANNELS;
        return 0;
    case ASP_CUR_OUT_RATE:
    case ASP_CUR_IN_RATE:
    case ASP_CUR_HW_RATE:
        o->kind = ASO_DOUBLE;
        o->d = AUDIOSESSION_HW_SAMPLE_RATE;
        return 0;
    case ASP_PREF_RATE:
        o->kind = ASO_DOUBLE;
        o->d = in->preferred_sample_rate;
        return 0;
    case ASP_PREF_IO_DUR:
        o->kind = ASO_DOUBLE;
        o->d = in->preferred_io_buffer_duration;
        return 0;
    case ASP_PREF_IO_FRAMES:
    case ASP_OUT_BUF_FRAMES:
    case ASP_IN_BUF_FRAMES:
        o->kind = ASO_INT;
        o->i = as_io_frames(s);
        return 0;
    case ASP_IO_DURATION:
        o->kind = ASO_DOUBLE;
        o->d = (double)as_io_frames(s) / AUDIOSESSION_HW_SAMPLE_RATE;
        return 0;
    case ASP_PREF_OUT_CH:
        o->kind = ASO_INT;
        o->i = in->preferred_output_channels;
        return 0;
    case ASP_PREF_IN_CH:
        o->kind = ASO_INT;
        o->i = s->preferred_input_channels;
        return 0;
    case ASP_USER_VOLUME:
        o->kind = ASO_DOUBLE;
        o->d = AUDIOSESSION_OUTPUT_VOLUME;
        return 0;
    case ASP_OUT_LATENCY:
        o->kind = ASO_DOUBLE;
        o->d = AS_OUTPUT_LATENCY;
        return 0;
    case ASP_IN_LATENCY:
        o->kind = ASO_DOUBLE;
        o->d = AS_INPUT_LATENCY;
        return 0;
    case ASP_INPUT_AVAILABLE:
        o->kind = ASO_BOOL;
        o->i = (AUDIOSESSION_HW_INPUT_CHANNELS > 0u) ? 1 : 0;
        return 0;
    case ASP_INPUT_GAIN:
        o->kind = ASO_DOUBLE;
        o->d = s->input_gain;
        return 0;
    case ASP_INPUT_GAIN_SETTABLE:
        o->kind = ASO_BOOL;
        o->i = 1;
        return 0;
    case ASP_SECONDARY_SILENCED:
        o->kind = ASO_BOOL;
        o->i = 0;
        return 0;
    case ASP_OVERRIDE_ROUTE:
        if (s->override_route[0] == '\0') return -1;
        o->kind = ASO_STRING;
        as_strcpy(o->s, sizeof(o->s), s->override_route);
        return 0;
    default:
        break;
    }
    {
        as_extra *x = as_extra_find(s, name);
        if (x == NULL) return -1;
        o->kind = (x->kind == ASX_INT) ? ASO_INT
                : (x->kind == ASX_DOUBLE) ? ASO_DOUBLE
                : (x->kind == ASX_BOOL) ? ASO_BOOL : ASO_STRING;
        o->i = x->i;
        o->d = x->d;
        as_strcpy(o->s, sizeof(o->s), x->s);
        return 0;
    }
}

static void bw_obj(bp_writer *w, const as_obj *o) {
    switch (o->kind) {
    case ASO_INT:
        bw_int(w, (uint64_t)o->i);
        break;
    case ASO_DOUBLE:
        bw_double(w, o->d);
        break;
    case ASO_BOOL:
        bw_bool(w, o->i != 0);
        break;
    case ASO_STRING:
        bw_nsstring(w, o->s);
        break;
    default:
        bw_null(w);
        break;
    }
}

/* One pending property change from setProperties:. */
typedef struct {
    char key[AUDIOSESSION_NAME_MAX];
    int id;
    int kind;            /* ASX_* of the wire value */
    int64_t i;
    double d;
    char s[AUDIOSESSION_NAME_MAX];
} as_change;

#define AS_MAX_CHANGES 24

/* Validate one change. Returns 0 or an AUDIOSESSION_ERR_* code. */
static int as_check_change(as_change *c) {
    switch (c->id) {
    case ASP_CATEGORY: {
        const char *mx;
        if (c->kind != ASX_STRING) return AUDIOSESSION_ERR_BAD_PARAM;
        mx = as_category_mx(c->s);
        if (mx == NULL) return AUDIOSESSION_ERR_BAD_PARAM;
        as_strcpy(c->s, sizeof(c->s), mx);
        return 0;
    }
    case ASP_MODE: {
        const char *mx;
        if (c->kind != ASX_STRING) return AUDIOSESSION_ERR_BAD_PARAM;
        mx = as_mode_mx(c->s);
        if (mx == NULL) return AUDIOSESSION_ERR_BAD_PARAM;
        as_strcpy(c->s, sizeof(c->s), mx);
        return 0;
    }
    case ASP_ROUTE_SHARING:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE && c->kind != ASX_BOOL)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (c->i < 0 || c->i > 3)
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_INTERRUPTION_STYLE:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE && c->kind != ASX_BOOL)
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_PREF_RATE:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE)
            return AUDIOSESSION_ERR_BAD_PARAM;
        /* 0 clears the preference. */
        if (c->d == 0.0) return 0;
        if (!(c->d >= AS_MIN_RATE && c->d <= AS_MAX_RATE))
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_PREF_IO_DUR:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (c->d == 0.0) return 0;
        if (!(c->d > 0.0 && c->d <= AS_MAX_IO_DURATION))
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_PREF_IO_FRAMES:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (c->kind == ASX_DOUBLE && c->d != (double)c->i)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (c->i < 0 || c->i > (int64_t)AS_MAX_IO_FRAMES)
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_PREF_OUT_CH:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (c->i < 0 || c->i > (int64_t)AUDIOSESSION_HW_OUTPUT_CHANNELS)
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_PREF_IN_CH:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (c->i < 0 || c->i > (int64_t)AUDIOSESSION_HW_INPUT_CHANNELS)
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_INPUT_GAIN:
        if (c->kind != ASX_INT && c->kind != ASX_DOUBLE)
            return AUDIOSESSION_ERR_BAD_PARAM;
        if (!(c->d >= 0.0 && c->d <= 1.0))
            return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case ASP_OVERRIDE_ROUTE:
        if (c->kind == ASX_NULL) return 0;
        if (c->kind != ASX_STRING) return AUDIOSESSION_ERR_BAD_PARAM;
        return 0;
    case 0:
        return 0;
    default:
        /* Read-only route properties. */
        return AUDIOSESSION_ERR_BAD_PARAM;
    }
}

static void as_apply_change(as_session *s, const as_change *c) {
    audiosession_info_t *in = &s->info;
    switch (c->id) {
    case ASP_CATEGORY:
        as_strcpy(in->category, sizeof(in->category), c->s);
        return;
    case ASP_MODE:
        as_strcpy(in->mode, sizeof(in->mode), c->s);
        return;
    case ASP_ROUTE_SHARING:
        in->route_sharing_policy = (uint32_t)c->i;
        return;
    case ASP_INTERRUPTION_STYLE:
        in->interruption_style = c->i;
        return;
    case ASP_PREF_RATE:
        in->preferred_sample_rate = (c->d == 0.0) ? AUDIOSESSION_HW_SAMPLE_RATE : c->d;
        return;
    case ASP_PREF_IO_DUR:
        in->preferred_io_buffer_duration =
            (c->d == 0.0) ? AUDIOSESSION_DEFAULT_IO_DURATION : c->d;
        return;
    case ASP_PREF_IO_FRAMES:
        in->preferred_io_buffer_duration = (c->i == 0)
            ? AUDIOSESSION_DEFAULT_IO_DURATION
            : (double)c->i / AUDIOSESSION_HW_SAMPLE_RATE;
        return;
    case ASP_PREF_OUT_CH:
        in->preferred_output_channels =
            (c->i == 0) ? AUDIOSESSION_HW_OUTPUT_CHANNELS : (uint32_t)c->i;
        return;
    case ASP_PREF_IN_CH:
        s->preferred_input_channels =
            (c->i == 0) ? AUDIOSESSION_HW_INPUT_CHANNELS : (uint32_t)c->i;
        return;
    case ASP_INPUT_GAIN:
        s->input_gain = c->d;
        return;
    case ASP_OVERRIDE_ROUTE:
        if (c->kind == ASX_NULL || c->s[0] == '\0' || as_streq(c->s, "None")) {
            s->override_route[0] = '\0';
        } else {
            as_strcpy(s->override_route, sizeof(s->override_route), c->s);
        }
        return;
    default:
        break;
    }
    if (c->kind == ASX_OPAQUE) return;
    if (c->kind == ASX_NULL) {
        for (uint32_t i = 0; i < s->nextra; i++) {
            if (as_streq(s->extra[i].key, c->key)) {
                s->extra[i] = s->extra[s->nextra - 1u];
                s->nextra--;
                return;
            }
        }
        return;
    }
    {
        as_extra *x = as_extra_find(s, c->key);
        if (x == NULL) {
            if (s->nextra >= AS_MAX_EXTRA) return;
            x = &s->extra[s->nextra++];
            as_strcpy(x->key, sizeof(x->key), c->key);
        }
        x->kind = c->kind;
        x->i = c->i;
        x->d = c->d;
        as_strcpy(x->s, sizeof(x->s), c->s);
    }
}

/* Fill a change from a decoded key/value pair. Returns 0 or -1. */
static int as_change_from(const bp_reader *rd, const bp_val *k,
                          const bp_val *v, as_change *c) {
    if (bp_str_copy(k, c->key, sizeof(c->key)) != 0) return -1;
    c->id = as_prop_id(c->key);
    c->i = 0;
    c->d = 0.0;
    c->s[0] = '\0';
    switch (v->kind) {
    case BPV_INT:
        c->kind = ASX_INT;
        c->i = (int64_t)v->u;
        c->d = (double)c->i;
        return 0;
    case BPV_REAL:
        c->kind = ASX_DOUBLE;
        c->d = v->d;
        if (bp_as_i64(v, &c->i) != 0) c->i = 0;
        return 0;
    case BPV_TRUE:
    case BPV_FALSE:
        c->kind = ASX_BOOL;
        c->i = (v->kind == BPV_TRUE);
        c->d = (double)c->i;
        return 0;
    case BPV_ASCII:
    case BPV_UTF16:
        c->kind = ASX_STRING;
        return bp_str_copy(v, c->s, sizeof(c->s));
    case BPV_NULL:
        c->kind = ASX_NULL;
        return 0;
    case BPV_DICT: {
        bp_val cls;
        if (rd != NULL && bp_dict_get(rd, v, "$class", &cls) == 0 &&
            bp_str_eq(&cls, "NSNull")) {
            c->kind = ASX_NULL;
            return 0;
        }
        c->kind = ASX_OPAQUE;
        return 0;
    }
    case BPV_ARRAY:
    case BPV_DATA:
        c->kind = ASX_OPAQUE;
        return 0;
    default:
        return -1;
    }
}

/* ------------------------------------------------------------------ */
/* Reply construction, driven by the reply block type.                 */
/* ------------------------------------------------------------------ */

/* Reply argument value supplied by a handler. The kind must agree with
 * the block type at that position; anything missing is written as the
 * type's zero value (nil, 0, NO). */
enum {
    ASR_DEFAULT = 0,
    ASR_INT,
    ASR_DOUBLE,
    ASR_BOOL,
    ASR_ERROR,            /* NSError with code i */
    ASR_OBJ,              /* as_obj */
    ASR_PROPDICT,         /* NSDictionary of the properties named in names[] */
    ASR_CURRENT_ROUTE,    /* NSDictionary for AS_DetailedActiveAudioRoute */
    ASR_AVAILABLE_INPUTS  /* NSArray of input port dicts for SelectableInputs */
};

#define AS_MAX_REPLY_ARGS 8
#define AS_MAX_DICT_PROPS 12

typedef struct {
    int kind;
    int64_t i;
    double d;
    as_obj obj;
} as_rarg;

typedef struct {
    as_rarg args[AS_MAX_REPLY_ARGS];
    /* ASR_PROPDICT payload. */
    char names[AS_MAX_DICT_PROPS][AUDIOSESSION_NAME_MAX];
    as_obj values[AS_MAX_DICT_PROPS];
    uint32_t nprops;
    /* ASR_CURRENT_ROUTE flags: bit 0 = has_input, bit 1 = has_output. */
    uint32_t route_flags;
} as_reply;

/* Skip one ObjC type in a method type string, including any quoted
 * class name and the trailing frame offset. Returns the pointer past
 * it, or NULL on a malformed string. *type receives the base type
 * character ('@', 'I', 'B', 'd', '{', ...), and *is_block is set for
 * '@?'. */
static const char *as_sig_next(const char *p, char *type, int *is_block) {
    int nest;
    while (*p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' ||
           *p == 'R' || *p == 'V' || *p == 'A' || *p == 'j')
        p++;
    if (*p == '\0') return NULL;
    *type = *p;
    *is_block = 0;
    switch (*p) {
    case '@':
        p++;
        if (*p == '?') {
            *is_block = 1;
            p++;
            if (*p == '<') {
                nest = 1;
                p++;
                while (*p != '\0' && nest > 0) {
                    if (*p == '<') nest++;
                    else if (*p == '>') nest--;
                    p++;
                }
                if (nest != 0) return NULL;
            }
        } else if (*p == '"') {
            p++;
            while (*p != '\0' && *p != '"') p++;
            if (*p != '"') return NULL;
            p++;
        }
        break;
    case '{':
    case '[':
    case '(': {
        char open = *p;
        char close = (open == '{') ? '}' : (open == '[') ? ']' : ')';
        nest = 1;
        p++;
        while (*p != '\0' && nest > 0) {
            if (*p == open) nest++;
            else if (*p == close) nest--;
            p++;
        }
        if (nest != 0) return NULL;
        break;
    }
    case '^':
        p++;
        {
            char t2;
            int b2;
            p = as_sig_next(p, &t2, &b2);
            if (p == NULL) return NULL;
            /* as_sig_next consumed the offset of the pointee position,
             * which is the pointer's own offset. */
            return p;
        }
    default:
        p++;
        break;
    }
    while (*p >= '0' && *p <= '9') p++;
    return p;
}

static void bw_propdict(bp_writer *w, const as_reply *r, uint32_t n) {
    bw_begin(w, 0xd0);
    bw_ascii(w, "$class");
    bw_ascii(w, "NSDictionary");
    bw_ascii(w, "NS.keys");
    bw_begin(w, 0xa0);
    for (uint32_t i = 0; i < n; i++) bw_nsstring(w, r->names[i]);
    bw_end(w);
    bw_ascii(w, "NS.objects");
    bw_begin(w, 0xa0);
    for (uint32_t i = 0; i < n; i++) bw_obj(w, &r->values[i]);
    bw_end(w);
    bw_end(w);
}

typedef struct {
    uint32_t k_class;
    uint32_t c_dict;
    uint32_t c_arr;
    uint32_t k_keys;
    uint32_t k_objs;
    uint32_t p_id;
    uint32_t p_type;
    uint32_t p_name;
    uint32_t p_uid;
} as_bp_refs;

static void bw_ascii_cached(bp_writer *w, uint32_t *slot, const char *s) {
    if (*slot != 0u) {
        bw_ref(w, *slot);
    } else {
        *slot = bw_ascii_at(w, s);
    }
}

static void bw_nsstring_cached(bp_writer *w, uint32_t *slot, const char *s) {
    if (*slot != 0u) {
        bw_ref(w, *slot);
    } else {
        *slot = bw_nsstring_at(w, s);
    }
}

static void bw_port_dict(bp_writer *w, as_bp_refs *refs,
                         const char *port_id, const char *port_type,
                         const char *port_name, const char *port_uid) {
    bw_begin(w, 0xd0);
    bw_ascii_cached(w, &refs->k_class, "$class");
    bw_ascii_cached(w, &refs->c_dict, "NSDictionary");
    bw_ascii_cached(w, &refs->k_keys, "NS.keys");
    bw_begin(w, 0xa0);
    bw_nsstring_cached(w, &refs->p_id, "RouteDetailedDescription_ID");
    bw_nsstring_cached(w, &refs->p_type, "RouteDetailedDescription_PortType");
    bw_nsstring_cached(w, &refs->p_name, "RouteDetailedDescription_Name");
    bw_nsstring_cached(w, &refs->p_uid, "RouteDetailedDescription_UID");
    bw_end(w);
    bw_ascii_cached(w, &refs->k_objs, "NS.objects");
    bw_begin(w, 0xa0);
    bw_nsstring(w, port_id);
    bw_nsstring(w, port_type);
    bw_nsstring(w, port_name);
    bw_nsstring(w, port_uid);
    bw_end(w);
    bw_end(w);
}

static void bw_current_route(bp_writer *w, uint32_t route_flags) {
    as_bp_refs refs;
    uint32_t has_in = (route_flags & 1u) != 0u;
    uint32_t has_out = (route_flags & 2u) != 0u;
    refs.k_class = refs.c_dict = refs.c_arr = refs.k_keys = refs.k_objs = 0u;
    refs.p_id = refs.p_type = refs.p_name = refs.p_uid = 0u;

    bw_begin(w, 0xd0);
    bw_ascii_cached(w, &refs.k_class, "$class");
    bw_ascii_cached(w, &refs.c_dict, "NSDictionary");
    bw_ascii_cached(w, &refs.k_keys, "NS.keys");
    bw_begin(w, 0xa0);
    bw_nsstring(w, "RouteDetailedDescription_Outputs");
    bw_nsstring(w, "RouteDetailedDescription_Inputs");
    bw_end(w);
    bw_ascii_cached(w, &refs.k_objs, "NS.objects");
    bw_begin(w, 0xa0);
    /* Outputs NSArray */
    bw_begin(w, 0xd0);
    bw_ascii_cached(w, &refs.k_class, "$class");
    bw_ascii_cached(w, &refs.c_arr, "NSArray");
    bw_ascii_cached(w, &refs.k_objs, "NS.objects");
    bw_begin(w, 0xa0);
    if (has_out) {
        bw_port_dict(w, &refs, "BuiltInSpeaker", "Speaker", "Speaker", "Speaker");
    }
    bw_end(w);
    bw_end(w);
    /* Inputs NSArray */
    bw_begin(w, 0xd0);
    bw_ascii_cached(w, &refs.k_class, "$class");
    bw_ascii_cached(w, &refs.c_arr, "NSArray");
    bw_ascii_cached(w, &refs.k_objs, "NS.objects");
    bw_begin(w, 0xa0);
    if (has_in) {
        bw_port_dict(w, &refs, "BuiltInMic", "MicrophoneBuiltIn",
                     "iPhone Microphone", "Built-In Microphone");
    }
    bw_end(w);
    bw_end(w);
    bw_end(w);
    bw_end(w);
}

static void bw_available_inputs(bp_writer *w) {
    as_bp_refs refs;
    refs.k_class = refs.c_dict = refs.c_arr = refs.k_keys = refs.k_objs = 0u;
    refs.p_id = refs.p_type = refs.p_name = refs.p_uid = 0u;

    bw_begin(w, 0xd0);
    bw_ascii_cached(w, &refs.k_class, "$class");
    bw_ascii_cached(w, &refs.c_arr, "NSArray");
    bw_ascii_cached(w, &refs.k_objs, "NS.objects");
    bw_begin(w, 0xa0);
    bw_port_dict(w, &refs, "BuiltInMic", "MicrophoneBuiltIn",
                 "iPhone Microphone", "Built-In Microphone");
    bw_end(w);
    bw_end(w);
}

/* Encode [null, sig, [args]] into buf. dict_props bounds the number of
 * dictionary entries written. Returns the length, or 0 on error. */
static uint32_t as_encode_reply(const char *sig, const as_reply *r,
                                uint32_t dict_props, uint8_t *buf,
                                uint32_t cap) {
    bp_writer w;
    const char *p;
    char t;
    int blk;
    uint32_t idx = 0;

    bw_init(&w, buf, cap);
    bw_begin(&w, 0xa0);
    bw_null(&w);
    bw_ascii(&w, sig);
    bw_begin(&w, 0xa0);

    /* Return type, then the block literal itself (argument 0). */
    p = as_sig_next(sig, &t, &blk);
    if (p == NULL || t != 'v') return 0;
    p = as_sig_next(p, &t, &blk);
    if (p == NULL || t != '@' || !blk) return 0;
    while (*p != '\0') {
        const as_rarg *a;
        p = as_sig_next(p, &t, &blk);
        if (p == NULL) return 0;
        if (idx >= AS_MAX_REPLY_ARGS) return 0;
        a = &r->args[idx++];
        switch (t) {
        case '@':
            if (blk) {
                bw_null(&w);
            } else if (a->kind == ASR_ERROR) {
                bw_nserror(&w, a->i, AUDIOSESSION_ERROR_DOMAIN);
            } else if (a->kind == ASR_OBJ) {
                bw_obj(&w, &a->obj);
            } else if (a->kind == ASR_PROPDICT) {
                bw_propdict(&w, r, dict_props);
            } else if (a->kind == ASR_CURRENT_ROUTE) {
                bw_current_route(&w, r->route_flags);
            } else if (a->kind == ASR_AVAILABLE_INPUTS) {
                bw_available_inputs(&w);
            } else {
                bw_null(&w);
            }
            break;
        case 'B':
            bw_bool(&w, a->kind == ASR_BOOL && a->i != 0);
            break;
        case 'c':
        case 'C':
        case 's':
        case 'S':
        case 'i':
        case 'I':
        case 'l':
        case 'L':
        case 'q':
        case 'Q': {
            int64_t v = (a->kind == ASR_INT || a->kind == ASR_BOOL) ? a->i : 0;
            /* Unsigned C types are zero extended by the encoder. */
            if (t == 'I' || t == 'L') v = (int64_t)(uint32_t)v;
            else if (t == 'S') v = (int64_t)(uint16_t)v;
            else if (t == 'C') v = (int64_t)(uint8_t)v;
            bw_int(&w, (uint64_t)v);
            break;
        }
        case 'd':
            bw_double(&w, (a->kind == ASR_DOUBLE) ? a->d : 0.0);
            break;
        case 'f': {
            float f = (a->kind == ASR_DOUBLE) ? (float)a->d : 0.0f;
            uint32_t bits;
            uint8_t *q = bw_reserve(&w, 5);
            as_memcpy(&bits, &f, 4);
            if (q != NULL) {
                q[0] = 0x22;
                as_wr_le(q + 1, bits, 4);
            }
            break;
        }
        default:
            /* Pointers, structs and the like have no value here. */
            bw_null(&w);
            break;
        }
    }
    bw_end(&w);
    bw_end(&w);
    if (w.err || w.depth != 0) return 0;
    return w.len;
}

#define AS_ROOT_MAX 900u

static int as_send_reply(xw_builder *out, const char *sig, const as_reply *r) {
    uint8_t buf[AS_ROOT_MAX];
    uint32_t n = r->nprops;
    uint32_t len;
    int rc;
    for (;;) {
        len = as_encode_reply(sig, r, n, buf, (uint32_t)sizeof(buf));
        if (len != 0 || n == 0) break;
        n--;
    }
    if (len == 0) return SVCHOST_ERR_NO_MEMORY;
    rc = xw_dict_begin(out);
    if (rc == XW_OK) rc = xw_dict_add_data(out, "root", buf, len);
    if (rc == XW_OK) rc = xw_dict_end(out);
    return (rc == XW_OK) ? 0 : SVCHOST_ERR_NO_MEMORY;
}

static void as_reply_init(as_reply *r) {
    for (uint32_t i = 0; i < AS_MAX_REPLY_ARGS; i++) {
        r->args[i].kind = ASR_DEFAULT;
        r->args[i].i = 0;
        r->args[i].d = 0.0;
        r->args[i].obj.kind = ASO_NONE;
    }
    r->nprops = 0;
    r->route_flags = 0;
}

static void as_reply_error(as_reply *r, int64_t code) {
    r->args[0].kind = ASR_ERROR;
    r->args[0].i = code;
}

/* ------------------------------------------------------------------ */
/* Request parsing.                                                    */
/* ------------------------------------------------------------------ */

#define AS_MAX_ARGS 24
#define AS_SEL_MAX 160

typedef struct {
    bp_reader rd;
    char selector[AS_SEL_MAX];
    bp_val args[AS_MAX_ARGS];
    uint32_t nargs;
} as_request;

static int as_parse_request(xw_reader *msg, as_request *q) {
    xw_value root;
    const uint8_t *p = NULL;
    uint32_t len = 0, desc = 0, cur;
    bp_val top, sel, mtype, arr, a;
    int rc;

    if (xw_dict_find(msg, "root", &root) != XW_OK) return -1;
    if (xw_as_data(&root, &p, &len, &desc) != XW_OK || p == NULL) return -1;
    if (len < BP_MAGIC_LEN + 9u) return -1;
    for (uint32_t i = 0; i < BP_MAGIC_LEN; i++) {
        if (p[i] != (uint8_t)BP_MAGIC[i]) return -1;
    }
    q->rd.buf = p;
    q->rd.len = len;
    if (bp_read(&q->rd, BP_MAGIC_LEN, &top, 0) != 0 || top.kind != BPV_ARRAY)
        return -1;
    cur = top.first;
    if (bp_next(&q->rd, &top, &cur, &sel) != 1 || sel.kind != BPV_ASCII)
        return -1;
    if (bp_str_copy(&sel, q->selector, sizeof(q->selector)) != 0) return -1;
    if (bp_next(&q->rd, &top, &cur, &mtype) != 1 || !bp_is_string(&mtype))
        return -1;
    if (bp_next(&q->rd, &top, &cur, &arr) != 1 || arr.kind != BPV_ARRAY)
        return -1;
    /* The argument array is the invocation's last item. */
    if (cur != top.last + 1u) return -1;
    q->nargs = 0;
    cur = arr.first;
    for (;;) {
        rc = bp_next(&q->rd, &arr, &cur, &a);
        if (rc < 0) return -1;
        if (rc == 0) break;
        if (q->nargs >= AS_MAX_ARGS) return -1;
        q->args[q->nargs++] = a;
    }
    return 0;
}

static int as_arg_u32(const as_request *q, uint32_t i, uint32_t *out) {
    if (i >= q->nargs || q->args[i].kind != BPV_INT) return -1;
    *out = (uint32_t)q->args[i].u;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Selector handlers. Called with the state lock held.                 */
/* ------------------------------------------------------------------ */

/* Fallback reply block types (the request normally carries "replysig").
 * These are the 23G90 AudioSession.framework block type strings. */
#define SIG_ERR          "v16@?0@\"NSError\"8"
#define SIG_ERR_U32      "v20@?0@\"NSError\"8I16"
#define SIG_ERR_BOOL     "v20@?0@\"NSError\"8B16"
#define SIG_ERR_STRING   "v24@?0@\"NSError\"8@\"NSString\"16"
#define SIG_ERR_ARRAY    "v24@?0@\"NSError\"8@\"NSArray\"16"
#define SIG_ERR_DICT     "v24@?0@\"NSError\"8@\"NSDictionary\"16"
#define SIG_ERR_DICT2    "v32@?0@\"NSError\"8@\"NSDictionary\"16@\"NSDictionary\"24"
#define SIG_ERR_VALUE    "v28@?0@\"NSError\"8@\"<NSSecureCoding>\"16I24"
#define SIG_ERR_PERIOD   "v32@?0@\"NSError\"8d16Q24"
#define SIG_ERR_SPATIAL  "v24@?0@\"NSError\"8@\"AVAudioSessionSpatialPreferences\"16"
#define SIG_CREATE       "v44@?0@\"NSError\"8I16@\"NSObject<OS_xpc_object>\"20I28I32@\"NSString\"36"

static const struct {
    const char *sel;
    const char *sig;
} k_sigs[] = {
    { "createSession:sourceAuditToken:sourceSessionID:nameOrDeviceUID:"
      "clientProcessName:clientProcessBundleID:useCaseIdentifier:reply:",
      SIG_CREATE },
    { "getPropertiesForCache:reply:", SIG_ERR_DICT2 },
    { "getProperties:properties:reply:", SIG_ERR_DICT2 },
    { "getPropertiesIONode:properties:reply:", SIG_ERR_DICT2 },
    { "setProperties:values:MXProperties:batchStrategy:genericMXPipe:reply:",
      SIG_ERR_ARRAY },
    { "getDeferredMessages:reply:", SIG_ERR_ARRAY },
    { "sessionIDs:clientID:reply:", SIG_ERR_ARRAY },
    { "getApplicationMessages:clientID:reply:", SIG_ERR_ARRAY },
    { "getProperty:propertyName:MXProperty:reply:", SIG_ERR_VALUE },
    { "getApplicationProperty:clientID:propertyID:isMXProperty:reply:",
      SIG_ERR_VALUE },
    { "getMXPropertyGenericPipe:propertyName:reply:", SIG_ERR_VALUE },
    { "getEnhanceDialogueLevelWithReply:", SIG_ERR_VALUE },
    { "pingWithReply:", SIG_ERR_STRING },
    { "sleepWithReply:reply:", SIG_ERR_STRING },
    { "createAudioApplicationForSpecification:reply:", SIG_ERR_U32 },
    { "createIONodeWithSourceSession:sessionOwnerPID:playerType:reply:",
      SIG_ERR_U32 },
    { "reconfigureIONode:withSourceSession:sessionOwnerPID:playerType:reply:",
      SIG_ERR_U32 },
    { "simulatePrimarySessionCreationInsideServerWithReply:", SIG_ERR_U32 },
    { "setIOProperties:values:reply:", SIG_ERR_DICT },
    { "setPropertiesIONode:values:reply:", SIG_ERR_ARRAY },
    { "muteInputForRecordingProcesses:", SIG_ERR_DICT },
    { "getIOControllerPeriod:decoupledInput:reply:", SIG_ERR_PERIOD },
    { "verifySessionExists:reply:", SIG_ERR_BOOL },
    { "getSpatialPreferencesForSession:reply:", SIG_ERR_SPATIAL },
    { "getSpatialPreferencesForSession:contentType:reply:", SIG_ERR_SPATIAL },
};

static const char *as_fallback_sig(const char *sel) {
    for (uint32_t i = 0; i < AS_COUNT(k_sigs); i++) {
        if (as_streq(sel, k_sigs[i].sel)) return k_sigs[i].sig;
    }
    return SIG_ERR;
}

#define SEL_CREATE   "createSession:sourceAuditToken:sourceSessionID:" \
                     "nameOrDeviceUID:clientProcessName:clientProcessBundleID:" \
                     "useCaseIdentifier:reply:"

static void h_create_session(const as_request *q, as_reply *r) {
    uint32_t type = 0, source = 0;
    as_session *s;
    (void)as_arg_u32(q, 0, &type);
    /* Arguments: Q type, 8 x I audit token (structs are flattened by
     * _xpc_walkDataStructure), I sourceSessionID, 3 x NSString, I use
     * case, null for the reply block. */
    if (q->nargs >= 10) (void)as_arg_u32(q, 9, &source);
    s = as_create(type, source);
    if (s == NULL) {
        as_reply_error(r, AUDIOSESSION_ERR_NO_RESOURCE);
        return;
    }
    r->args[1].kind = ASR_INT;
    r->args[1].i = s->info.session_id;
    /* args[2]: no device-time shared block (nil skips the client's
     * DeviceTimeClient setup); args[3]: timing slot 0. */
    r->args[4].kind = ASR_INT;
    r->args[4].i = s->info.source_session_id;
}

static as_session *as_session_arg(const as_request *q, as_reply *r) {
    uint32_t id = 0;
    as_session *s;
    if (as_arg_u32(q, 0, &id) != 0) {
        as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
        return NULL;
    }
    s = as_find(id);
    if (s == NULL) as_reply_error(r, AUDIOSESSION_ERR_EXPIRED);
    return s;
}

static void h_set_properties(const as_request *q, as_reply *r) {
    static as_change changes[AS_MAX_CHANGES];
    as_session *s = as_session_arg(q, r);
    bp_val keys, objs, k, v;
    uint32_t ck, cv, n = 0;
    int rk, rv;
    if (s == NULL) return;
    if (q->nargs < 2 || bp_nsdict(&q->rd, &q->args[1], &keys, &objs) != 0) {
        as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
        return;
    }
    ck = keys.first;
    cv = objs.first;
    for (;;) {
        rk = bp_next(&q->rd, &keys, &ck, &k);
        rv = bp_next(&q->rd, &objs, &cv, &v);
        if (rk == 0 && rv == 0) break;
        if (rk != 1 || rv != 1 || n >= AS_MAX_CHANGES ||
            as_change_from(&q->rd, &k, &v, &changes[n]) != 0) {
            as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
            return;
        }
        n++;
    }
    /* All or nothing: validate the whole batch before applying it. */
    for (uint32_t i = 0; i < n; i++) {
        int err = as_check_change(&changes[i]);
        if (err != 0) {
            as_reply_error(r, err);
            return;
        }
    }
    for (uint32_t i = 0; i < n; i++) as_apply_change(s, &changes[i]);
}

static uint32_t as_route_flags_for_category(const char *cat) {
    uint32_t flags = 0u;
    if (as_streq(cat, "Record")) {
        flags = 1u; /* input only */
    } else if (as_streq(cat, "PlayAndRecord") || as_streq(cat, "Multi") ||
               as_streq(cat, "VoiceCommand") || as_streq(cat, "VoiceCommandThatMixes") ||
               as_streq(cat, "PhoneCall") || as_streq(cat, "LiveAudio")) {
        flags = 3u; /* input + output */
    } else {
        flags = 2u; /* output only */
    }
    return flags;
}

static void h_get_property(const as_request *q, as_reply *r) {
    char name[AUDIOSESSION_NAME_MAX];
    as_session *s = as_session_arg(q, r);
    int pid;
    if (s == NULL) return;
    if (q->nargs < 2 || bp_str_copy(&q->args[1], name, sizeof(name)) != 0) {
        as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
        return;
    }
    pid = as_prop_id(name);
    if (pid == ASP_CURRENT_ROUTE) {
        r->route_flags = as_route_flags_for_category(s->info.category);
        r->args[1].kind = ASR_CURRENT_ROUTE;
        return;
    }
    if (pid == ASP_AVAILABLE_INPUTS) {
        r->args[1].kind = ASR_AVAILABLE_INPUTS;
        return;
    }
    if (as_get_prop(s, name, &r->args[1].obj) == 0) r->args[1].kind = ASR_OBJ;
}

static void h_get_properties(const as_request *q, as_reply *r) {
    as_session *s = as_session_arg(q, r);
    bp_val items, it;
    uint32_t cur;
    int rc;
    if (s == NULL) return;
    if (q->nargs < 2 || bp_nsarray(&q->rd, &q->args[1], &items) != 0) {
        as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
        return;
    }
    cur = items.first;
    for (;;) {
        char name[AUDIOSESSION_NAME_MAX];
        rc = bp_next(&q->rd, &items, &cur, &it);
        if (rc == 0) break;
        if (rc < 0 || bp_str_copy(&it, name, sizeof(name)) != 0) {
            as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
            r->nprops = 0;
            return;
        }
        if (r->nprops < AS_MAX_DICT_PROPS &&
            as_get_prop(s, name, &r->values[r->nprops]) == 0) {
            as_strcpy(r->names[r->nprops], AUDIOSESSION_NAME_MAX, name);
            r->nprops++;
        }
    }
    r->args[1].kind = ASR_PROPDICT;
}

static void h_activate(const as_request *q, as_reply *r, int on) {
    as_session *s = as_session_arg(q, r);
    if (s == NULL) return;
    if (on) {
        s->info.active = 1;
        s->info.activations++;
    } else {
        s->info.active = 0;
        s->info.deactivations++;
    }
}

static void h_destroy(const as_request *q, as_reply *r) {
    as_session *s = as_session_arg(q, r);
    if (s == NULL) return;
    s->in_use = 0;
    s->nextra = 0;
}

static void h_verify(const as_request *q, as_reply *r) {
    uint32_t id = 0;
    if (as_arg_u32(q, 0, &id) != 0) {
        as_reply_error(r, AUDIOSESSION_ERR_BAD_PARAM);
        return;
    }
    r->args[1].kind = ASR_BOOL;
    r->args[1].i = (as_find(id) != NULL);
}

static void h_primary(as_reply *r) {
    as_session *s = as_create(AUDIOSESSION_TYPE_PRIMARY, 0);
    if (s == NULL) {
        as_reply_error(r, AUDIOSESSION_ERR_NO_RESOURCE);
        return;
    }
    r->args[1].kind = ASR_INT;
    r->args[1].i = s->info.session_id;
}

static void h_io_period(const as_request *q, as_reply *r) {
    as_session *s = as_session_arg(q, r);
    uint32_t frames;
    if (s == NULL) return;
    frames = as_io_frames(s);
    r->args[1].kind = ASR_DOUBLE;
    r->args[1].d = (double)frames / AUDIOSESSION_HW_SAMPLE_RATE;
    r->args[2].kind = ASR_INT;
    r->args[2].i = frames;
}

static void as_dispatch(const as_request *q, as_reply *r) {
    const char *sel = q->selector;
    if (as_streq(sel, SEL_CREATE)) {
        h_create_session(q, r);
    } else if (as_streq(sel, "setProperties:values:MXProperties:batchStrategy:"
                             "genericMXPipe:reply:")) {
        h_set_properties(q, r);
    } else if (as_streq(sel, "getProperty:propertyName:MXProperty:reply:") ||
               as_streq(sel, "getMXPropertyGenericPipe:propertyName:reply:")) {
        h_get_property(q, r);
    } else if (as_streq(sel, "getProperties:properties:reply:")) {
        h_get_properties(q, r);
    } else if (as_streq(sel, "activateSession:options:requestID:reply:")) {
        h_activate(q, r, 1);
    } else if (as_streq(sel, "deactivateSession:options:priority:requestID:reply:")) {
        h_activate(q, r, 0);
    } else if (as_streq(sel, "destroySession:reply:")) {
        h_destroy(q, r);
    } else if (as_streq(sel, "verifySessionExists:reply:")) {
        h_verify(q, r);
    } else if (as_streq(sel, "simulatePrimarySessionCreationInsideServerWithReply:")) {
        h_primary(r);
    } else if (as_streq(sel, "createAudioApplicationForSpecification:reply:")) {
        r->args[1].kind = ASR_INT;
        r->args[1].i = AS_CLIENT_ID_BASE + g_next_client_seq++;
    } else if (as_streq(sel, "getIOControllerPeriod:decoupledInput:reply:")) {
        h_io_period(q, r);
    } else if (as_streq(sel, "getPropertiesForCache:reply:")) {
        /* Nil dictionaries: the client then reads properties one by one
         * with getProperty:, which stays consistent with set calls. */
        (void)as_session_arg(q, r);
    }
    /* Everything else (ping, listeners, play state, IO nodes, ...) is a
     * success with zero values. */
}

/* ------------------------------------------------------------------ */
/* Entry points.                                                       */
/* ------------------------------------------------------------------ */

static void as_trace(const as_request *q, const as_reply *r) {
    as_puts("[audiosession] ");
    as_puts(q->selector);
    if (q->nargs > 0 && q->args[0].kind == BPV_INT) {
        as_puts(" arg0=");
        as_puthex(q->args[0].u);
    }
    if (r->args[0].kind == ASR_ERROR) {
        as_puts(" error=");
        as_putint(r->args[0].i);
    } else {
        as_puts(" ok");
        if (r->args[1].kind == ASR_INT) {
            as_puts(" ret=");
            as_puthex((uint64_t)r->args[1].i);
        }
    }
    as_puts("\n");
}

int audiosession_svchost_handler(xw_reader *msg, xw_builder *reply,
                                 void *ctx) {
    static as_request q;
    static as_reply r;
    const char *sig = NULL;
    xw_value v;
    int rc;
    (void)ctx;
    if (msg == NULL || reply == NULL) return SVCHOST_ERR_BAD_MESSAGE;

    as_lock();
    if (as_parse_request(msg, &q) != 0) {
        as_unlock();
        if (as_trace_on()) as_puts("[audiosession] malformed request\n");
        return SVCHOST_ERR_BAD_MESSAGE;
    }
    if (xw_dict_find(msg, "replysig", &v) == XW_OK) {
        const char *s = NULL;
        uint32_t slen = 0;
        if (xw_as_string(&v, &s, &slen) == XW_OK && s != NULL && s[0] == 'v')
            sig = s;
    }
    if (sig == NULL) sig = as_fallback_sig(q.selector);

    as_reply_init(&r);
    as_dispatch(&q, &r);
    if (as_trace_on()) as_trace(&q, &r);
    rc = as_send_reply(reply, sig, &r);
    as_unlock();
    return rc;
}

int audiosession_init(void) {
    const char *en = lsk_getenv(AUDIOSESSION_ENV_ENABLE);
    int rc;
    if (en != NULL && en[0] == '0' && en[1] == '\0') return KERN_SUCCESS;
    rc = svchost_register(AUDIOSESSION_SERVICE_NAME,
                          audiosession_svchost_handler, NULL, NULL);
    return rc;
}
